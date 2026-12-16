#include "pipe_win32_common.hpp"
#include "pipe_win32_internal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace openport2::detail {

namespace {

using win32::ScopedHandle;
using win32::format_win32_error;
using win32::is_disconnect_error;
using win32::map_open_error;
using win32_test::kDirectMaxWriteChunk;
using win32_test::kDirectReadBufferBytes;
using win32_test::kDriverWriteTimeoutMs;
using win32_test::kSerialMaxWriteChunk;
using win32_test::kWriteTimeoutMs;
using win32_test::WinFileIoOps;

BOOL WINAPI default_write_file(
    HANDLE h,
    LPCVOID buf,
    DWORD len,
    LPDWORD written,
    LPOVERLAPPED ov) {
    return ::WriteFile(h, buf, len, written, ov);
}

BOOL WINAPI default_read_file(
    HANDLE h,
    LPVOID buf,
    DWORD len,
    LPDWORD bytes_read,
    LPOVERLAPPED ov) {
    return ::ReadFile(h, buf, len, bytes_read, ov);
}

BOOL WINAPI default_get_overlapped_result(
    HANDLE h,
    LPOVERLAPPED ov,
    LPDWORD transferred,
    BOOL wait) {
    return ::GetOverlappedResult(h, ov, transferred, wait);
}

DWORD WINAPI default_wait_for_multiple_objects(
    DWORD count,
    const HANDLE* handles,
    BOOL wait_all,
    DWORD timeout_ms) {
    return ::WaitForMultipleObjects(count, handles, wait_all, timeout_ms);
}

BOOL WINAPI default_cancel_io_ex(HANDLE h, LPOVERLAPPED ov) {
    return ::CancelIoEx(h, ov);
}

BOOL WINAPI default_escape_comm_function(HANDLE h, DWORD func) {
    return ::EscapeCommFunction(h, func);
}

BOOL WINAPI default_purge_comm(HANDLE h, DWORD flags) {
    return ::PurgeComm(h, flags);
}

HANDLE WINAPI default_create_event_w(
    LPSECURITY_ATTRIBUTES attrs,
    BOOL manual_reset,
    BOOL initial_state,
    LPCWSTR name) {
    return ::CreateEventW(attrs, manual_reset, initial_state, name);
}

struct WaitBudget {
    DWORD wait_ms = 0U;
    bool clamped = false;
};

[[nodiscard]] WaitBudget compute_post_submit_wait_budget(
    std::chrono::steady_clock::time_point deadline,
    std::uint32_t timeout_ms) noexcept {
    if (timeout_ms == 0U) {
        return WaitBudget{0U, false};
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
        return WaitBudget{0U, false};
    }
    const auto rem =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    return WaitBudget{
        win32_test::clamp_win32_wait_timeout_ms(rem),
        rem > static_cast<std::int64_t>(INFINITE - 1U)};
}

// ============================================================================
// Overlapped Handle Pipe (shared by openport.sys direct and usbser.sys COM)
// ============================================================================

class WinOverlappedFilePipe final : public BytePipe {
public:
    WinOverlappedFilePipe(
        ScopedHandle file_handle,
        ScopedHandle cancel_event,
        ScopedHandle read_event,
        ScopedHandle write_event,
        std::size_t max_write_chunk,
        bool is_serial,
        WinFileIoOps ops = win32_test::default_win_file_io_ops()) noexcept
        : handle_(std::move(file_handle)),
          cancel_event_(std::move(cancel_event)),
          read_event_(std::move(read_event)),
          write_event_(std::move(write_event)),
          max_write_chunk_(max_write_chunk),
          is_serial_(is_serial),
          ops_(ops) {}

    ~WinOverlappedFilePipe() override { close(); }

    WinOverlappedFilePipe(const WinOverlappedFilePipe&) = delete;
    WinOverlappedFilePipe& operator=(const WinOverlappedFilePipe&) = delete;
    WinOverlappedFilePipe(WinOverlappedFilePipe&&) = delete;
    WinOverlappedFilePipe& operator=(WinOverlappedFilePipe&&) = delete;

    [[nodiscard]] Status write_all(std::span<const std::uint8_t> data) override {
        if (data.empty()) {
            return Status::success();
        }

        const std::lock_guard<std::mutex> write_op_lock(write_op_mutex_);
        const IoGuard io(*this);
        if (!io.active()) {
            return Status::failure(Err::Disconnected, "OpenPort 2.0 handle is closed");
        }

        std::size_t offset = 0U;
        while (offset < data.size()) {
            if (closed_.load(std::memory_order_acquire)) {
                return Status::failure(Err::Disconnected, "OpenPort 2.0 handle is closed");
            }
            const std::size_t chunk = std::min(data.size() - offset, max_write_chunk_);
            ResetEvent(write_event_.handle);

            OVERLAPPED ov{};
            ov.hEvent = write_event_.handle;

            DWORD written = 0U;
            const BOOL ok = ops_.write_file(
                io.handle(),
                data.data() + offset,
                static_cast<DWORD>(chunk),
                &written,
                &ov);

            if (ok == FALSE) {
                const DWORD err = GetLastError();
                if (err != ERROR_IO_PENDING) {
                    if (err == ERROR_SEM_TIMEOUT) {
                        return Status::failure(
                            Err::Timeout,
                            format_win32_error("OpenPort 2.0 write timed out", err));
                    }
                    if (is_disconnect_error(err)) {
                        return Status::failure(
                            Err::Disconnected,
                            format_win32_error("OpenPort 2.0 write disconnected", err));
                    }
                    return Status::failure(
                        Err::IoError,
                        format_win32_error("OpenPort 2.0 write failed", err));
                }

                const std::array<HANDLE, 2> waits = {cancel_event_.handle, write_event_.handle};
                const DWORD wait_rc =
                    ops_.wait_for_multiple_objects(2U, waits.data(), FALSE, kWriteTimeoutMs);
                if (wait_rc == WAIT_OBJECT_0) {
                    ops_.cancel_io_ex(io.handle(), &ov);
                    DWORD drained = 0U;
                    ops_.get_overlapped_result(io.handle(), &ov, &drained, TRUE);
                    return Status::failure(Err::Disconnected, "OpenPort 2.0 write cancelled");
                }
                if (wait_rc == WAIT_TIMEOUT) {
                    ops_.cancel_io_ex(io.handle(), &ov);
                    DWORD drained = 0U;
                    if (ops_.get_overlapped_result(io.handle(), &ov, &drained, TRUE) != FALSE) {
                        if (drained > 0U) {
                            offset += std::min<std::size_t>(
                                static_cast<std::size_t>(drained),
                                chunk);
                            continue;
                        }
                    } else {
                        const DWORD ov_err = GetLastError();
                        if (ov_err != ERROR_OPERATION_ABORTED && ov_err != ERROR_SEM_TIMEOUT) {
                            if (is_disconnect_error(ov_err)) {
                                return Status::failure(
                                    Err::Disconnected,
                                    format_win32_error("OpenPort 2.0 write disconnected", ov_err));
                            }
                            return Status::failure(
                                Err::IoError,
                                format_win32_error("OpenPort 2.0 overlapped write failed", ov_err));
                        }
                    }
                    return Status::failure(Err::Timeout, "OpenPort 2.0 write timed out");
                }
                if (wait_rc != WAIT_OBJECT_0 + 1U) {
                    const DWORD wait_err = GetLastError();
                    ops_.cancel_io_ex(io.handle(), &ov);
                    DWORD drained = 0U;
                    ops_.get_overlapped_result(io.handle(), &ov, &drained, TRUE);
                    return Status::failure(
                        Err::IoError,
                        format_win32_error("OpenPort 2.0 write wait failed", wait_err));
                }

                if (ops_.get_overlapped_result(io.handle(), &ov, &written, FALSE) == FALSE) {
                    const DWORD ov_err = GetLastError();
                    if (ov_err == ERROR_SEM_TIMEOUT) {
                        return Status::failure(
                            Err::Timeout,
                            format_win32_error("OpenPort 2.0 overlapped write timed out", ov_err));
                    }
                    if (is_disconnect_error(ov_err)) {
                        return Status::failure(
                            Err::Disconnected,
                            format_win32_error("OpenPort 2.0 write failed", ov_err));
                    }
                    return Status::failure(
                        Err::IoError,
                        format_win32_error("OpenPort 2.0 overlapped write failed", ov_err));
                }
            }

            if (written == 0U) {
                if (is_serial_) {
                    return Status::failure(
                        Err::Timeout,
                        "OpenPort 2.0 serial write timed out (zero bytes transferred)");
                }
                return Status::failure(Err::IoError, "OpenPort 2.0 write transferred zero bytes");
            }
            offset += static_cast<std::size_t>(written);
        }

        return Status::success();
    }

    [[nodiscard]] PipeReadResult read_some(
        std::span<std::uint8_t> buffer,
        std::uint32_t timeout_ms) override {
        if (buffer.empty()) {
            return PipeReadResult{PipeReadStatus::Ok, 0U, {}};
        }

        const std::lock_guard<std::mutex> read_op_lock(read_op_mutex_);
        const IoGuard io(*this);
        if (!io.active()) {
            return PipeReadResult{PipeReadStatus::Disconnected, 0U, "OpenPort 2.0 handle is closed"};
        }

        if (!is_serial_) {
            return read_some_direct_locked(io.handle(), buffer, timeout_ms);
        }

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        const DWORD read_len = static_cast<DWORD>(
            std::min<std::size_t>(buffer.size(), std::numeric_limits<DWORD>::max()));

        for (;;) {
            if (closed_.load(std::memory_order_acquire)) {
                return PipeReadResult{PipeReadStatus::Disconnected, 0U, "OpenPort 2.0 closed"};
            }
            if (timeout_ms > 0U && std::chrono::steady_clock::now() >= deadline) {
                return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
            }

            ResetEvent(read_event_.handle);
            OVERLAPPED ov{};
            ov.hEvent = read_event_.handle;

            DWORD bytes_read = 0U;
            const BOOL ok = ops_.read_file(
                io.handle(),
                buffer.data(),
                read_len,
                &bytes_read,
                &ov);

            if (ok == FALSE) {
                const DWORD err = GetLastError();
                if (err != ERROR_IO_PENDING) {
                    if (is_disconnect_error(err)) {
                        return PipeReadResult{
                            PipeReadStatus::Disconnected,
                            0U,
                            format_win32_error("OpenPort 2.0 read disconnected", err)};
                    }
                    return PipeReadResult{
                        PipeReadStatus::IoError,
                        0U,
                        format_win32_error("OpenPort 2.0 read failed", err)};
                }

                const WaitBudget budget = compute_post_submit_wait_budget(deadline, timeout_ms);
                const std::array<HANDLE, 2> waits = {cancel_event_.handle, read_event_.handle};
                const DWORD wait_rc =
                    ops_.wait_for_multiple_objects(2U, waits.data(), FALSE, budget.wait_ms);
                if (wait_rc == WAIT_OBJECT_0) {
                    ops_.cancel_io_ex(io.handle(), &ov);
                    DWORD drained = 0U;
                    ops_.get_overlapped_result(io.handle(), &ov, &drained, TRUE);
                    return PipeReadResult{
                        PipeReadStatus::Disconnected,
                        0U,
                        "OpenPort 2.0 closed"};
                }
                if (wait_rc == WAIT_TIMEOUT) {
                    ops_.cancel_io_ex(io.handle(), &ov);
                    DWORD drained = 0U;
                    if (ops_.get_overlapped_result(io.handle(), &ov, &drained, TRUE) != FALSE) {
                        if (drained > 0U) {
                            return PipeReadResult{
                                PipeReadStatus::Ok,
                                static_cast<std::size_t>(drained),
                                {}};
                        }
                    } else {
                        const DWORD ov_err = GetLastError();
                        if (ov_err != ERROR_OPERATION_ABORTED && ov_err != ERROR_SEM_TIMEOUT) {
                            if (is_disconnect_error(ov_err)) {
                                return PipeReadResult{
                                    PipeReadStatus::Disconnected,
                                    0U,
                                    format_win32_error("OpenPort 2.0 read disconnected", ov_err)};
                            }
                            return PipeReadResult{
                                PipeReadStatus::IoError,
                                0U,
                                format_win32_error("OpenPort 2.0 overlapped read failed", ov_err)};
                        }
                    }
                    if (budget.clamped && std::chrono::steady_clock::now() < deadline) {
                        continue;
                    }
                    return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
                }
                if (wait_rc != WAIT_OBJECT_0 + 1U) {
                    const DWORD wait_err = GetLastError();
                    ops_.cancel_io_ex(io.handle(), &ov);
                    DWORD drained = 0U;
                    ops_.get_overlapped_result(io.handle(), &ov, &drained, TRUE);
                    return PipeReadResult{
                        PipeReadStatus::IoError,
                        0U,
                        format_win32_error("OpenPort 2.0 read wait failed", wait_err)};
                }

                if (ops_.get_overlapped_result(io.handle(), &ov, &bytes_read, FALSE) == FALSE) {
                    const DWORD ov_err = GetLastError();
                    if (ov_err == ERROR_OPERATION_ABORTED &&
                        closed_.load(std::memory_order_acquire)) {
                        return PipeReadResult{
                            PipeReadStatus::Disconnected,
                            0U,
                            "OpenPort 2.0 closed"};
                    }
                    if (is_disconnect_error(ov_err)) {
                        return PipeReadResult{
                            PipeReadStatus::Disconnected,
                            0U,
                            format_win32_error("OpenPort 2.0 read disconnected", ov_err)};
                    }
                    return PipeReadResult{
                        PipeReadStatus::IoError,
                        0U,
                        format_win32_error("OpenPort 2.0 overlapped read failed", ov_err)};
                }
            }

            if (bytes_read > 0U) {
                return PipeReadResult{PipeReadStatus::Ok, static_cast<std::size_t>(bytes_read), {}};
            }

            // On usbser.sys, ReadTotalTimeoutConstant causes zero-byte completions on idle ticks.
            if (timeout_ms == 0U || std::chrono::steady_clock::now() >= deadline) {
                return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
            }
            if (closed_.load(std::memory_order_acquire)) {
                return PipeReadResult{PipeReadStatus::Disconnected, 0U, "OpenPort 2.0 closed"};
            }
        }
    }

    void close() noexcept override {
        {
            std::unique_lock<std::mutex> lock(handle_mutex_);
            closed_.store(true, std::memory_order_release);
            if (cancel_event_.valid()) {
                SetEvent(cancel_event_.handle);
            }
            if (handle_.valid()) {
                ops_.cancel_io_ex(handle_.handle, nullptr);
            }
            io_done_cv_.wait(lock, [this] { return active_ops_ == 0U; });
        }
        // No new IoGuard can become active once closed_ is set and active_ops_ == 0.
        // Cancel and drain any persistent direct-mode ReadFile IRP before closing handle_.
        {
            const std::lock_guard<std::mutex> read_lock(read_op_mutex_);
            const std::lock_guard<std::mutex> handle_lock(handle_mutex_);
            if (rx_pending_ && handle_.valid()) {
                ops_.cancel_io_ex(handle_.handle, &rx_ov_);
                DWORD drained = 0U;
                ops_.get_overlapped_result(handle_.handle, &rx_ov_, &drained, TRUE);
                rx_pending_ = false;
                rx_owner_thread_id_ = 0U;
            }
            rx_offset_ = 0U;
            rx_len_ = 0U;
            handle_.reset();
        }
    }

private:
    [[nodiscard]] PipeReadResult deliver_direct_bytes_locked(
        std::span<std::uint8_t> dst,
        std::size_t received) noexcept {
        const std::size_t got = std::min(received, rx_buf_.size());
        const std::size_t copied = std::min(dst.size(), got);
        if (copied > 0U) {
            std::memcpy(dst.data(), rx_buf_.data(), copied);
        }
        if (copied < got) {
            rx_offset_ = copied;
            rx_len_ = got;
        } else {
            rx_offset_ = 0U;
            rx_len_ = 0U;
        }
        return PipeReadResult{PipeReadStatus::Ok, copied, {}};
    }

    // Keep one ReadFile IRP continuously armed on openport.sys instead of calling CancelIoEx
    // on every idle poll tick, matching how Tactrix's op20pt32.dll drives the kernel driver.
    [[nodiscard]] PipeReadResult read_some_direct_locked(
        HANDLE handle,
        std::span<std::uint8_t> buffer,
        std::uint32_t timeout_ms) {
        if (rx_offset_ < rx_len_) {
            const std::size_t avail = rx_len_ - rx_offset_;
            const std::size_t copied = std::min(buffer.size(), avail);
            std::memcpy(buffer.data(), rx_buf_.data() + rx_offset_, copied);
            rx_offset_ += copied;
            if (rx_offset_ >= rx_len_) {
                rx_offset_ = 0U;
                rx_len_ = 0U;
            }
            return PipeReadResult{PipeReadStatus::Ok, copied, {}};
        }

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        bool recovered_aborted_irp = false;

        for (;;) {
            if (closed_.load(std::memory_order_acquire)) {
                return PipeReadResult{PipeReadStatus::Disconnected, 0U, "OpenPort 2.0 closed"};
            }
            if (timeout_ms > 0U && std::chrono::steady_clock::now() >= deadline) {
                return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
            }

            if (!rx_pending_) {
                ResetEvent(read_event_.handle);
                rx_ov_ = OVERLAPPED{};
                rx_ov_.hEvent = read_event_.handle;

                DWORD bytes_read = 0U;
                const BOOL ok = ops_.read_file(
                    handle,
                    rx_buf_.data(),
                    static_cast<DWORD>(rx_buf_.size()),
                    &bytes_read,
                    &rx_ov_);

                if (ok != FALSE) {
                    if (bytes_read > 0U) {
                        return deliver_direct_bytes_locked(buffer, static_cast<std::size_t>(bytes_read));
                    }
                    if (timeout_ms == 0U || std::chrono::steady_clock::now() >= deadline) {
                        return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
                    }
                    if (WaitForSingleObject(cancel_event_.handle, 1U) == WAIT_OBJECT_0) {
                        return PipeReadResult{
                            PipeReadStatus::Disconnected,
                            0U,
                            "OpenPort 2.0 closed"};
                    }
                    continue;
                }

                const DWORD err = GetLastError();
                if (err != ERROR_IO_PENDING) {
                    if (is_disconnect_error(err)) {
                        return PipeReadResult{
                            PipeReadStatus::Disconnected,
                            0U,
                            format_win32_error("OpenPort 2.0 read disconnected", err)};
                    }
                    return PipeReadResult{
                        PipeReadStatus::IoError,
                        0U,
                        format_win32_error("OpenPort 2.0 read failed", err)};
                }
                rx_pending_ = true;
                rx_owner_thread_id_ = GetCurrentThreadId();
            }

            const WaitBudget budget = compute_post_submit_wait_budget(deadline, timeout_ms);
            const std::array<HANDLE, 2> waits = {cancel_event_.handle, read_event_.handle};
            const DWORD wait_rc =
                ops_.wait_for_multiple_objects(2U, waits.data(), FALSE, budget.wait_ms);
            if (wait_rc == WAIT_OBJECT_0) {
                ops_.cancel_io_ex(handle, &rx_ov_);
                DWORD drained = 0U;
                ops_.get_overlapped_result(handle, &rx_ov_, &drained, TRUE);
                rx_pending_ = false;
                rx_owner_thread_id_ = 0U;
                return PipeReadResult{
                    PipeReadStatus::Disconnected,
                    0U,
                    "OpenPort 2.0 closed"};
            }
            if (wait_rc == WAIT_TIMEOUT) {
                if (budget.clamped && std::chrono::steady_clock::now() < deadline) {
                    continue;
                }
                return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
            }
            if (wait_rc != WAIT_OBJECT_0 + 1U) {
                const DWORD wait_err = GetLastError();
                ops_.cancel_io_ex(handle, &rx_ov_);
                DWORD drained = 0U;
                ops_.get_overlapped_result(handle, &rx_ov_, &drained, TRUE);
                rx_pending_ = false;
                rx_owner_thread_id_ = 0U;
                return PipeReadResult{
                    PipeReadStatus::IoError,
                    0U,
                    format_win32_error("OpenPort 2.0 read wait failed", wait_err)};
            }

            DWORD bytes_read = 0U;
            BOOL ov_ok = ops_.get_overlapped_result(handle, &rx_ov_, &bytes_read, FALSE);
            if (ov_ok == FALSE) {
                DWORD ov_err = GetLastError();
                if (ov_err == ERROR_IO_INCOMPLETE) {
                    // Clear a stale manual-reset event signal so WaitForMultipleObjects blocks,
                    // then re-check once so a completion right before ResetEvent is not lost.
                    ResetEvent(read_event_.handle);
                    ov_ok = ops_.get_overlapped_result(handle, &rx_ov_, &bytes_read, FALSE);
                    if (ov_ok == FALSE) {
                        ov_err = GetLastError();
                        if (ov_err == ERROR_IO_INCOMPLETE) {
                            if (timeout_ms == 0U || std::chrono::steady_clock::now() >= deadline) {
                                return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
                            }
                            continue;
                        }
                    }
                }
                if (ov_ok == FALSE) {
                    const DWORD owner_tid = rx_owner_thread_id_;
                    rx_pending_ = false;
                    rx_owner_thread_id_ = 0U;
                    if (ov_err == ERROR_OPERATION_ABORTED) {
                        if (closed_.load(std::memory_order_acquire)) {
                            return PipeReadResult{
                                PipeReadStatus::Disconnected,
                                0U,
                                "OpenPort 2.0 closed"};
                        }
                        if (!recovered_aborted_irp &&
                            owner_tid != 0U &&
                            GetCurrentThreadId() != owner_tid &&
                            WaitForSingleObject(cancel_event_.handle, 0U) != WAIT_OBJECT_0) {
                            // Windows aborts pending IRPs when the issuing thread exits.
                            // Re-arm once on the current thread before declaring a disconnect.
                            recovered_aborted_irp = true;
                            continue;
                        }
                    }
                    if (is_disconnect_error(ov_err)) {
                        return PipeReadResult{
                            PipeReadStatus::Disconnected,
                            0U,
                            format_win32_error("OpenPort 2.0 read disconnected", ov_err)};
                    }
                    return PipeReadResult{
                        PipeReadStatus::IoError,
                        0U,
                        format_win32_error("OpenPort 2.0 overlapped read failed", ov_err)};
                }
            }

            rx_pending_ = false;
            rx_owner_thread_id_ = 0U;
            if (bytes_read > 0U) {
                return deliver_direct_bytes_locked(buffer, static_cast<std::size_t>(bytes_read));
            }
            if (timeout_ms == 0U || std::chrono::steady_clock::now() >= deadline) {
                return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
            }
            if (WaitForSingleObject(cancel_event_.handle, 1U) == WAIT_OBJECT_0) {
                return PipeReadResult{
                    PipeReadStatus::Disconnected,
                    0U,
                    "OpenPort 2.0 closed"};
            }
        }
    }
    class IoGuard {
    public:
        explicit IoGuard(WinOverlappedFilePipe& owner) : owner_(owner) {
            std::lock_guard<std::mutex> lock(owner_.handle_mutex_);
            if (!owner_.closed_.load(std::memory_order_acquire) && owner_.handle_.valid()) {
                handle_ = owner_.handle_.handle;
                ++owner_.active_ops_;
            }
        }

        ~IoGuard() {
            if (handle_ != nullptr) {
                std::lock_guard<std::mutex> lock(owner_.handle_mutex_);
                --owner_.active_ops_;
                if (owner_.active_ops_ == 0U) {
                    owner_.io_done_cv_.notify_all();
                }
            }
        }

        IoGuard(const IoGuard&) = delete;
        IoGuard& operator=(const IoGuard&) = delete;

        [[nodiscard]] bool active() const noexcept { return handle_ != nullptr; }
        [[nodiscard]] HANDLE handle() const noexcept { return handle_; }

    private:
        WinOverlappedFilePipe& owner_;
        HANDLE handle_ = nullptr;
    };

    std::mutex write_op_mutex_;
    std::mutex read_op_mutex_;
    std::mutex handle_mutex_;
    std::condition_variable io_done_cv_;
    std::size_t active_ops_ = 0U;
    std::atomic<bool> closed_{false};

    ScopedHandle handle_;
    ScopedHandle cancel_event_;
    ScopedHandle read_event_;
    ScopedHandle write_event_;
    std::size_t max_write_chunk_ = kDirectMaxWriteChunk;
    bool is_serial_ = false;
    WinFileIoOps ops_;
    std::array<std::uint8_t, kDirectReadBufferBytes> rx_buf_{};
    std::size_t rx_offset_ = 0U;
    std::size_t rx_len_ = 0U;
    OVERLAPPED rx_ov_{};
    bool rx_pending_ = false;
    DWORD rx_owner_thread_id_ = 0U;
};

} // namespace

namespace win32 {

Status open_overlapped_pipe(
    const std::wstring& open_path,
    std::string_view label,
    bool is_serial,
    std::unique_ptr<BytePipe>& out_pipe) {
    const DWORD flags =
        is_serial ? (FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED) : FILE_FLAG_OVERLAPPED;
    ScopedHandle file(CreateFileW(
        open_path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0U,
        nullptr,
        OPEN_EXISTING,
        flags,
        nullptr));
    if (!file.valid()) {
        return map_open_error(GetLastError(), label);
    }

    if (is_serial) {
        SetupComm(file.handle, 16384U, 4096U);

        DCB dcb{};
        dcb.DCBlength = sizeof(DCB);
        if (GetCommState(file.handle, &dcb) == FALSE) {
            return Status::failure(
                Err::IoError,
                format_win32_error("GetCommState failed on OpenPort 2.0 serial port", GetLastError()));
        }
        dcb.BaudRate = CBR_115200;
        dcb.fBinary = TRUE;
        dcb.fParity = FALSE;
        dcb.fOutxCtsFlow = FALSE;
        dcb.fOutxDsrFlow = FALSE;
        dcb.fDtrControl = DTR_CONTROL_ENABLE;
        dcb.fDsrSensitivity = FALSE;
        dcb.fOutX = FALSE;
        dcb.fInX = FALSE;
        dcb.fErrorChar = FALSE;
        dcb.fNull = FALSE;
        dcb.fRtsControl = RTS_CONTROL_ENABLE;
        dcb.fAbortOnError = FALSE;
        dcb.ByteSize = 8U;
        dcb.Parity = NOPARITY;
        dcb.StopBits = ONESTOPBIT;
        if (SetCommState(file.handle, &dcb) == FALSE) {
            return Status::failure(
                Err::IoError,
                format_win32_error("SetCommState failed on OpenPort 2.0 serial port", GetLastError()));
        }

        COMMTIMEOUTS timeouts{};
        timeouts.ReadIntervalTimeout = MAXDWORD;
        timeouts.ReadTotalTimeoutMultiplier = MAXDWORD;
        timeouts.ReadTotalTimeoutConstant = 25U;
        timeouts.WriteTotalTimeoutMultiplier = 0U;
        timeouts.WriteTotalTimeoutConstant = kDriverWriteTimeoutMs;
        if (SetCommTimeouts(file.handle, &timeouts) == FALSE) {
            return Status::failure(
                Err::IoError,
                format_win32_error("SetCommTimeouts failed on OpenPort 2.0 serial port", GetLastError()));
        }

        const Status ctrl_st = win32_test::finalize_serial_port_setup(
            file.handle,
            label,
            win32_test::SerialControlOps{&default_escape_comm_function, &default_purge_comm});
        if (!ctrl_st.ok()) {
            return ctrl_st;
        }
    }

    win32_test::OverlappedEvents events;
    const Status ev_st = win32_test::create_overlapped_events(events);
    if (!ev_st.ok()) {
        return ev_st;
    }

    out_pipe = std::make_unique<WinOverlappedFilePipe>(
        std::move(file),
        std::move(events.cancel_ev),
        std::move(events.read_ev),
        std::move(events.write_ev),
        is_serial ? kSerialMaxWriteChunk : kDirectMaxWriteChunk,
        is_serial);
    return Status::success();
}

} // namespace win32

namespace win32_test {

WinFileIoOps default_win_file_io_ops() noexcept {
    WinFileIoOps ops{};
    ops.write_file = &default_write_file;
    ops.read_file = &default_read_file;
    ops.get_overlapped_result = &default_get_overlapped_result;
    ops.wait_for_multiple_objects = &default_wait_for_multiple_objects;
    ops.cancel_io_ex = &default_cancel_io_ex;
    return ops;
}

Status finalize_serial_port_setup(
    HANDLE file_handle,
    std::string_view label,
    SerialControlOps ops) {
    const auto check_escape = [&](DWORD func) -> Status {
        if (ops.escape_comm_function != nullptr &&
            ops.escape_comm_function(file_handle, func) == FALSE) {
            const DWORD err = GetLastError();
            const Status mapped = map_open_error(err, label);
            if (mapped.err == Err::NotFound) {
                return mapped;
            }
        }
        return Status::success();
    };

    if (const Status dtr_st = check_escape(SETDTR); !dtr_st.ok()) {
        return dtr_st;
    }
    if (const Status rts_st = check_escape(SETRTS); !rts_st.ok()) {
        return rts_st;
    }

    if (ops.purge_comm == nullptr ||
        ops.purge_comm(
            file_handle,
            PURGE_RXABORT | PURGE_TXABORT | PURGE_RXCLEAR | PURGE_TXCLEAR) == FALSE) {
        const DWORD err = ops.purge_comm == nullptr ? ERROR_INVALID_FUNCTION : GetLastError();
        const Status mapped = map_open_error(err, label);
        if (mapped.err == Err::NotFound || mapped.err == Err::Busy) {
            return mapped;
        }
        return Status::failure(
            Err::IoError,
            format_win32_error("PurgeComm failed on OpenPort 2.0 serial port", err));
    }

    return Status::success();
}

Status create_overlapped_events(
    OverlappedEvents& out_events,
    FnCreateEventW create_event_fn) {
    out_events = OverlappedEvents{};
    const FnCreateEventW fn =
        create_event_fn != nullptr ? create_event_fn : &default_create_event_w;

    ScopedHandle cancel_ev(fn(nullptr, TRUE, FALSE, nullptr));
    if (!cancel_ev.valid()) {
        const DWORD err = GetLastError();
        return Status::failure(
            Err::IoError,
            format_win32_error("Failed to create overlapped events", err));
    }

    ScopedHandle read_ev(fn(nullptr, TRUE, FALSE, nullptr));
    if (!read_ev.valid()) {
        const DWORD err = GetLastError();
        return Status::failure(
            Err::IoError,
            format_win32_error("Failed to create overlapped events", err));
    }

    ScopedHandle write_ev(fn(nullptr, TRUE, FALSE, nullptr));
    if (!write_ev.valid()) {
        const DWORD err = GetLastError();
        return Status::failure(
            Err::IoError,
            format_win32_error("Failed to create overlapped events", err));
    }

    out_events.cancel_ev = std::move(cancel_ev);
    out_events.read_ev = std::move(read_ev);
    out_events.write_ev = std::move(write_ev);
    return Status::success();
}

std::unique_ptr<BytePipe> make_overlapped_file_pipe(
    HANDLE file_handle,
    std::size_t max_write_chunk,
    bool is_serial,
    WinFileIoOps ops) {
    ScopedHandle owned_file(file_handle);
    OverlappedEvents events;
    if (!create_overlapped_events(events).ok()) {
        return nullptr;
    }
    return std::make_unique<WinOverlappedFilePipe>(
        std::move(owned_file),
        std::move(events.cancel_ev),
        std::move(events.read_ev),
        std::move(events.write_ev),
        max_write_chunk,
        is_serial,
        ops);
}

DWORD clamp_win32_wait_timeout_ms(std::int64_t remaining_ms) noexcept {
    return static_cast<DWORD>(std::clamp<std::int64_t>(
        remaining_ms,
        1,
        static_cast<std::int64_t>(INFINITE - 1U)));
}

} // namespace win32_test

} // namespace openport2::detail
