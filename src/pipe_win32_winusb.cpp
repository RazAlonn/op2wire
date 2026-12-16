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
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace openport2::detail {

namespace {

using win32::ScopedHandle;
using win32::format_win32_error;
using win32::is_disconnect_error;
using win32::map_open_error;
using win32_test::BulkEndpoints;
using win32_test::kDirectMaxWriteChunk;
using win32_test::kDriverWriteTimeoutMs;
using win32_test::kWinUsbDefaultPacketBytes;
using win32_test::kWinUsbReadSlots;
using win32_test::kWinUsbRingCapacity;
using win32_test::kWriteTimeoutMs;
using win32_test::UsbInterfaceDescriptor;
using win32_test::WinUsbApi;
using win32_test::WinUsbInterfaceHandle;
using win32_test::WinUsbPipeInfo;

constexpr ULONG kWinUsbPolicyAutoClearStall = 0x02U;
constexpr ULONG kWinUsbPolicyPipeTransferTimeout = 0x03U;
constexpr ULONG kWinUsbPolicyRawIo = 0x07U;
constexpr std::uint32_t kUsbdPipeTypeBulk = 2U;

template <typename Fn>
[[nodiscard]] bool load_winusb_proc(HMODULE mod, const char* name, Fn& out) noexcept {
    const FARPROC proc = GetProcAddress(mod, name);
    if (proc == nullptr) {
        return false;
    }
    out = reinterpret_cast<Fn>(proc);
    return true;
}

// ============================================================================
// Dynamic WinUSB Pipe (10x64B Overlapped Read Pump into 16 KB Ring Buffer)
// ============================================================================

[[nodiscard]] std::optional<BulkEndpoints> find_bulk_endpoints(
    const WinUsbApi& api,
    WinUsbInterfaceHandle iface) noexcept {
    UsbInterfaceDescriptor desc{};
    if (api.query_interface_settings(iface, 0U, &desc) == FALSE) {
        return std::nullopt;
    }

    BulkEndpoints found;
    bool has_in = false;
    bool has_out = false;
    for (UCHAR i = 0U; i < desc.bNumEndpoints; ++i) {
        WinUsbPipeInfo info{};
        if (api.query_pipe(iface, 0U, i, &info) == FALSE) {
            continue;
        }
        if (info.pipe_type != kUsbdPipeTypeBulk) {
            continue;
        }
        if ((info.pipe_id & 0x80U) != 0U) {
            found.bulk_in = info.pipe_id;
            found.in_packet_size =
                info.maximum_packet_size > 0U
                    ? info.maximum_packet_size
                    : static_cast<USHORT>(kWinUsbDefaultPacketBytes);
            has_in = true;
        } else {
            found.bulk_out = info.pipe_id;
            has_out = true;
        }
    }

    if (!has_in || !has_out) {
        return std::nullopt;
    }
    return found;
}

class WinUsbPipe final : public BytePipe {
public:
    WinUsbPipe(
        WinUsbApi api,
        ScopedHandle dev_handle,
        WinUsbInterfaceHandle primary_iface,
        WinUsbInterfaceHandle assoc_iface,
        WinUsbInterfaceHandle data_iface,
        BulkEndpoints endpoints,
        ScopedHandle cancel_event,
        ScopedHandle write_event,
        DWORD write_timeout_ms = kWriteTimeoutMs) noexcept
        : api_(std::move(api)),
          dev_handle_(std::move(dev_handle)),
          primary_iface_(primary_iface),
          assoc_iface_(assoc_iface),
          data_iface_(data_iface),
          endpoints_(endpoints),
          cancel_event_(std::move(cancel_event)),
          write_event_(std::move(write_event)),
          write_timeout_ms_(write_timeout_ms) {}

    ~WinUsbPipe() override { close(); }

    WinUsbPipe(const WinUsbPipe&) = delete;
    WinUsbPipe& operator=(const WinUsbPipe&) = delete;
    WinUsbPipe(WinUsbPipe&&) = delete;
    WinUsbPipe& operator=(WinUsbPipe&&) = delete;

    void start_pump_only() {
        pump_thread_ = std::thread([this] { pump_loop(); });
    }

    [[nodiscard]] Status start_pump_and_init_rtc() {
        pump_thread_ = std::thread([this] { pump_loop(); });

        auto check_pump_failure = [this](bool wait_for_startup) -> std::optional<Status> {
            bool pump_dead = false;
            PipeReadStatus stop_status = PipeReadStatus::Disconnected;
            std::string stop_error;
            {
                std::unique_lock<std::mutex> lock(ring_mutex_);
                if (wait_for_startup) {
                    ring_cv_.wait(lock, [this] {
                        return pump_startup_done_ || pump_failed_ || pump_stopped_ ||
                               closed_.load(std::memory_order_acquire);
                    });
                }
                if (pump_failed_ || pump_stopped_) {
                    pump_dead = true;
                    stop_status = pump_stop_status_;
                    stop_error = pump_error_;
                }
            }
            if (pump_dead) {
                close();
                return Status::failure(
                    stop_status == PipeReadStatus::IoError ? Err::IoError : Err::Disconnected,
                    stop_error.empty()
                        ? "OpenPort 2.0 WinUSB read pump stopped during initialization"
                        : std::move(stop_error));
            }
            return std::nullopt;
        };

        if (auto fail = check_pump_failure(true); fail.has_value()) {
            return *fail;
        }

        // OpenPort 2.0 WinUSB requires sending RTC clock param init and swallowing its arp reply.
        constexpr std::string_view kRtcInit = "atp 5 34\r\n";
        std::array<std::uint8_t, 10> init_bytes{};
        for (std::size_t i = 0U; i < kRtcInit.size(); ++i) {
            init_bytes[i] = static_cast<std::uint8_t>(kRtcInit[i]);
        }
        const Status wr = write_all(init_bytes);
        if (!wr.ok()) {
            close();
            return wr;
        }

        swallow_arp_reply(150U);

        if (auto fail = check_pump_failure(false); fail.has_value()) {
            return *fail;
        }

        return Status::success();
    }

    [[nodiscard]] Status write_all(std::span<const std::uint8_t> data) override {
        if (data.empty()) {
            return Status::success();
        }

        const std::lock_guard<std::mutex> write_op_lock(write_op_mutex_);
        const WriteGuard wg(*this);
        if (!wg.active()) {
            return Status::failure(Err::Disconnected, "OpenPort 2.0 WinUSB handle is closed");
        }

        std::size_t offset = 0U;
        while (offset < data.size()) {
            if (closed_.load(std::memory_order_acquire)) {
                return Status::failure(Err::Disconnected, "OpenPort 2.0 WinUSB handle is closed");
            }
            const std::size_t chunk = std::min(data.size() - offset, kDirectMaxWriteChunk);
            ResetEvent(write_event_.handle);

            OVERLAPPED ov{};
            ov.hEvent = write_event_.handle;

            ULONG written = 0U;
            // WinUsb_WritePipe takes non-const PUCHAR by Win32 signature but only reads from it.
            std::array<UCHAR, kDirectMaxWriteChunk> tx_buf{};
            std::memcpy(tx_buf.data(), data.data() + offset, chunk);

            const BOOL ok = api_.write_pipe(
                data_iface_,
                endpoints_.bulk_out,
                tx_buf.data(),
                static_cast<ULONG>(chunk),
                &written,
                &ov);

            if (ok != FALSE) {
                DWORD ov_written = 0U;
                if (api_.get_overlapped_result(overlapped_iface(), &ov, &ov_written, TRUE) ==
                    FALSE) {
                    const DWORD ov_err = GetLastError();
                    if (ov_err == ERROR_SEM_TIMEOUT) {
                        return Status::failure(
                            Err::Timeout,
                            format_win32_error("WinUSB write timed out", ov_err));
                    }
                    if (is_disconnect_error(ov_err)) {
                        return Status::failure(
                            Err::Disconnected,
                            format_win32_error("WinUSB write failed", ov_err));
                    }
                    return Status::failure(
                        Err::IoError,
                        format_win32_error("WinUSB overlapped write failed", ov_err));
                }
                written = ov_written;
            } else {
                const DWORD err = GetLastError();
                if (err != ERROR_IO_PENDING) {
                    if (err == ERROR_SEM_TIMEOUT) {
                        return Status::failure(
                            Err::Timeout,
                            format_win32_error("WinUSB write timed out", err));
                    }
                    if (is_disconnect_error(err)) {
                        return Status::failure(
                            Err::Disconnected,
                            format_win32_error("WinUSB write disconnected", err));
                    }
                    return Status::failure(
                        Err::IoError,
                        format_win32_error("WinUSB write failed", err));
                }

                const std::array<HANDLE, 2> waits = {cancel_event_.handle, write_event_.handle};
                const DWORD wait_rc =
                    WaitForMultipleObjects(2U, waits.data(), FALSE, write_timeout_ms_);
                if (wait_rc == WAIT_OBJECT_0) {
                    api_.abort_pipe(data_iface_, endpoints_.bulk_out);
                    DWORD drained = 0U;
                    api_.get_overlapped_result(overlapped_iface(), &ov, &drained, TRUE);
                    return Status::failure(Err::Disconnected, "WinUSB write cancelled");
                }
                if (wait_rc == WAIT_TIMEOUT) {
                    api_.abort_pipe(data_iface_, endpoints_.bulk_out);
                    DWORD drained = 0U;
                    if (api_.get_overlapped_result(overlapped_iface(), &ov, &drained, TRUE) !=
                        FALSE) {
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
                                    format_win32_error("WinUSB write disconnected", ov_err));
                            }
                            return Status::failure(
                                Err::IoError,
                                format_win32_error("WinUSB overlapped write failed", ov_err));
                        }
                    }
                    return Status::failure(Err::Timeout, "WinUSB write timed out");
                }
                if (wait_rc != WAIT_OBJECT_0 + 1U) {
                    const DWORD wait_err = GetLastError();
                    api_.abort_pipe(data_iface_, endpoints_.bulk_out);
                    DWORD drained = 0U;
                    api_.get_overlapped_result(overlapped_iface(), &ov, &drained, TRUE);
                    return Status::failure(
                        Err::IoError,
                        format_win32_error("WinUSB write wait failed", wait_err));
                }

                DWORD ov_written = 0U;
                if (api_.get_overlapped_result(overlapped_iface(), &ov, &ov_written, FALSE) ==
                    FALSE) {
                    const DWORD ov_err = GetLastError();
                    if (ov_err == ERROR_SEM_TIMEOUT) {
                        return Status::failure(
                            Err::Timeout,
                            format_win32_error("WinUSB overlapped write timed out", ov_err));
                    }
                    if (is_disconnect_error(ov_err)) {
                        return Status::failure(
                            Err::Disconnected,
                            format_win32_error("WinUSB write failed", ov_err));
                    }
                    return Status::failure(
                        Err::IoError,
                        format_win32_error("WinUSB overlapped write failed", ov_err));
                }
                written = ov_written;
            }

            if (written == 0U) {
                return Status::failure(Err::IoError, "WinUSB write transferred zero bytes");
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

        std::unique_lock<std::mutex> lock(ring_mutex_);
        if (closed_.load(std::memory_order_acquire)) {
            return PipeReadResult{
                PipeReadStatus::Disconnected,
                0U,
                pump_error_.empty() ? "OpenPort 2.0 WinUSB closed" : pump_error_};
        }

        if (ring_size_ == 0U && !pump_failed_ && !pump_stopped_ && timeout_ms > 0U) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
            ring_cv_.wait_until(lock, deadline, [this] {
                return ring_size_ > 0U || pump_failed_ || pump_stopped_ ||
                       closed_.load(std::memory_order_acquire);
            });
        }

        if (closed_.load(std::memory_order_acquire)) {
            return PipeReadResult{
                PipeReadStatus::Disconnected,
                0U,
                pump_error_.empty() ? "OpenPort 2.0 WinUSB closed" : pump_error_};
        }

        if (ring_size_ > 0U) {
            const std::size_t to_copy = std::min(buffer.size(), ring_size_);
            for (std::size_t i = 0U; i < to_copy; ++i) {
                buffer[i] = ring_[ring_head_];
                ring_head_ = (ring_head_ + 1U) % kWinUsbRingCapacity;
            }
            ring_size_ -= to_copy;
            return PipeReadResult{PipeReadStatus::Ok, to_copy, {}};
        }

        if (pump_failed_ || pump_stopped_) {
            return PipeReadResult{
                pump_stop_status_,
                0U,
                pump_error_.empty() ? "OpenPort 2.0 WinUSB disconnected" : pump_error_};
        }

        return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
    }

    void close() noexcept override {
        std::lock_guard<std::mutex> close_lock(close_mutex_);
        if (close_complete_) {
            return;
        }

        closed_.store(true, std::memory_order_release);
        if (cancel_event_.valid()) {
            SetEvent(cancel_event_.handle);
        }
        if (data_iface_ != nullptr) {
            api_.abort_pipe(data_iface_, endpoints_.bulk_in);
            api_.abort_pipe(data_iface_, endpoints_.bulk_out);
        }
        if (dev_handle_.valid()) {
            CancelIoEx(dev_handle_.handle, nullptr);
        }

        {
            std::lock_guard<std::mutex> ring_lock(ring_mutex_);
            ring_head_ = 0U;
            ring_size_ = 0U;
        }
        ring_cv_.notify_all();

        if (pump_thread_.joinable()) {
            pump_thread_.join();
        }

        {
            std::unique_lock<std::mutex> lock(write_mutex_);
            write_done_cv_.wait(lock, [this] { return active_writes_ == 0U; });
        }

        if (assoc_iface_ != nullptr) {
            api_.free_iface(assoc_iface_);
            assoc_iface_ = nullptr;
        }
        if (primary_iface_ != nullptr) {
            api_.free_iface(primary_iface_);
            primary_iface_ = nullptr;
        }
        data_iface_ = nullptr;
        dev_handle_.reset();
        api_.unload();
        close_complete_ = true;
    }

private:
    struct ReadSlot {
        std::vector<UCHAR> buf;
        OVERLAPPED ov{};
        ScopedHandle event;
        bool pending = false;
        bool sync_ready = false;
        std::size_t sync_bytes = 0U;
    };

    class WriteGuard {
    public:
        explicit WriteGuard(WinUsbPipe& owner) : owner_(owner) {
            std::lock_guard<std::mutex> lock(owner_.write_mutex_);
            if (!owner_.closed_.load(std::memory_order_acquire) && owner_.data_iface_ != nullptr) {
                ++owner_.active_writes_;
                active_ = true;
            }
        }

        ~WriteGuard() {
            if (active_) {
                std::lock_guard<std::mutex> lock(owner_.write_mutex_);
                --owner_.active_writes_;
                if (owner_.active_writes_ == 0U) {
                    owner_.write_done_cv_.notify_all();
                }
            }
        }

        WriteGuard(const WriteGuard&) = delete;
        WriteGuard& operator=(const WriteGuard&) = delete;

        [[nodiscard]] bool active() const noexcept { return active_; }

    private:
        WinUsbPipe& owner_;
        bool active_ = false;
    };

    [[nodiscard]] WinUsbInterfaceHandle overlapped_iface() const noexcept {
        return primary_iface_ != nullptr ? primary_iface_ : data_iface_;
    }

    [[nodiscard]] bool push_ring_bytes(const UCHAR* bytes, std::size_t count) {
        if (count == 0U) {
            return true;
        }
        bool ok = true;
        {
            std::lock_guard<std::mutex> lock(ring_mutex_);
            if (closed_.load(std::memory_order_acquire)) {
                return false;
            }
            if (count > kWinUsbRingCapacity - ring_size_) {
                ring_head_ = 0U;
                ring_size_ = 0U;
                pump_failed_ = true;
                pump_stop_status_ = PipeReadStatus::IoError;
                pump_error_ = "OpenPort 2.0 WinUSB receive ring buffer overflowed";
                ok = false;
            } else {
                for (std::size_t i = 0U; i < count; ++i) {
                    const std::size_t tail = (ring_head_ + ring_size_) % kWinUsbRingCapacity;
                    ring_[tail] = bytes[i];
                    ++ring_size_;
                }
            }
        }
        ring_cv_.notify_all();
        return ok;
    }

    void swallow_arp_reply(std::uint32_t timeout_ms) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        std::unique_lock<std::mutex> lock(ring_mutex_);
        for (;;) {
            if (ring_size_ > 0U) {
                std::size_t nl_offset = kWinUsbRingCapacity;
                for (std::size_t i = 0U; i < ring_size_; ++i) {
                    const std::uint8_t b = ring_[(ring_head_ + i) % kWinUsbRingCapacity];
                    if (b == static_cast<std::uint8_t>('\n')) {
                        nl_offset = i;
                        break;
                    }
                }
                if (nl_offset < kWinUsbRingCapacity) {
                    std::string line;
                    line.reserve(nl_offset + 1U);
                    for (std::size_t i = 0U; i <= nl_offset; ++i) {
                        line.push_back(
                            static_cast<char>(ring_[(ring_head_ + i) % kWinUsbRingCapacity]));
                    }
                    if (line.find("arp") != std::string::npos) {
                        ring_head_ = (ring_head_ + nl_offset + 1U) % kWinUsbRingCapacity;
                        ring_size_ -= (nl_offset + 1U);
                    }
                    return;
                }
            }

            if (pump_failed_ || pump_stopped_ || closed_.load(std::memory_order_acquire) ||
                std::chrono::steady_clock::now() >= deadline) {
                return;
            }
            ring_cv_.wait_until(lock, deadline);
        }
    }

    [[nodiscard]] bool submit_slot(ReadSlot& slot) {
        ResetEvent(slot.event.handle);
        slot.ov = OVERLAPPED{};
        slot.ov.hEvent = slot.event.handle;
        slot.pending = false;
        slot.sync_ready = false;
        slot.sync_bytes = 0U;

        ULONG immediate = 0U;
        const BOOL ok = api_.read_pipe(
            data_iface_,
            endpoints_.bulk_in,
            slot.buf.data(),
            static_cast<ULONG>(slot.buf.size()),
            &immediate,
            &slot.ov);
        if (ok != FALSE) {
            DWORD transferred = 0U;
            if (api_.get_overlapped_result(overlapped_iface(), &slot.ov, &transferred, TRUE) ==
                FALSE) {
                const DWORD err = GetLastError();
                if (!closed_.load(std::memory_order_acquire)) {
                    {
                        std::lock_guard<std::mutex> lock(ring_mutex_);
                        pump_failed_ = true;
                        pump_stop_status_ =
                            is_disconnect_error(err) ? PipeReadStatus::Disconnected
                                                     : PipeReadStatus::IoError;
                        pump_error_ = format_win32_error("WinUSB bulk read failed", err);
                    }
                    ring_cv_.notify_all();
                }
                return false;
            }
            slot.pending = false;
            slot.sync_ready = true;
            slot.sync_bytes = static_cast<std::size_t>(transferred);
            SetEvent(slot.event.handle);
            return true;
        }

        const DWORD err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            slot.pending = true;
            slot.sync_ready = false;
            return true;
        }

        slot.pending = false;
        slot.sync_ready = false;
        if (!closed_.load(std::memory_order_acquire)) {
            {
                std::lock_guard<std::mutex> lock(ring_mutex_);
                pump_failed_ = true;
                pump_stop_status_ =
                    is_disconnect_error(err) ? PipeReadStatus::Disconnected
                                             : PipeReadStatus::IoError;
                pump_error_ = format_win32_error("WinUSB bulk read submit failed", err);
            }
            ring_cv_.notify_all();
        }
        return false;
    }

    void pump_loop() {
        const std::size_t packet_bytes = std::max<std::size_t>(
            endpoints_.in_packet_size,
            kWinUsbDefaultPacketBytes);

        std::array<ReadSlot, kWinUsbReadSlots> slots;
        for (ReadSlot& slot : slots) {
            slot.buf.assign(packet_bytes, 0U);
            slot.event = ScopedHandle(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (!slot.event.valid()) {
                {
                    std::lock_guard<std::mutex> lock(ring_mutex_);
                    pump_failed_ = true;
                    pump_stopped_ = true;
                    pump_stop_status_ = PipeReadStatus::IoError;
                    pump_error_ = "Failed to create WinUSB read slot event";
                }
                ring_cv_.notify_all();
                return;
            }
        }

        bool fatal = false;
        for (ReadSlot& slot : slots) {
            if (closed_.load(std::memory_order_acquire) || !submit_slot(slot)) {
                fatal = true;
                break;
            }
        }
        if (!fatal) {
            {
                std::lock_guard<std::mutex> lock(ring_mutex_);
                pump_startup_done_ = true;
            }
            ring_cv_.notify_all();
        }

        std::size_t head = 0U;
        while (!fatal && !closed_.load(std::memory_order_acquire)) {
            const std::array<HANDLE, 2> waits = {cancel_event_.handle, slots[head].event.handle};
            const DWORD rc = WaitForMultipleObjects(2U, waits.data(), FALSE, INFINITE);
            if (rc == WAIT_OBJECT_0) {
                break;
            }
            if (rc != WAIT_OBJECT_0 + 1U) {
                const DWORD wait_err = GetLastError();
                {
                    std::lock_guard<std::mutex> lock(ring_mutex_);
                    pump_failed_ = true;
                    pump_stop_status_ = PipeReadStatus::IoError;
                    pump_error_ = format_win32_error("WinUSB wait failed", wait_err);
                }
                ring_cv_.notify_all();
                break;
            }

            ReadSlot& slot = slots[head];
            if (slot.sync_ready) {
                const std::size_t bytes = slot.sync_bytes;
                slot.sync_ready = false;
                slot.sync_bytes = 0U;
                if (bytes > 0U && !push_ring_bytes(slot.buf.data(), bytes)) {
                    fatal = true;
                    break;
                }
            } else if (slot.pending) {
                DWORD transferred = 0U;
                const BOOL ok =
                    api_.get_overlapped_result(overlapped_iface(), &slot.ov, &transferred, FALSE);
                if (ok == FALSE) {
                    const DWORD err = GetLastError();
                    if (err == ERROR_IO_INCOMPLETE) {
                        continue;
                    }
                    slot.pending = false;
                    if (!closed_.load(std::memory_order_acquire)) {
                        {
                            std::lock_guard<std::mutex> lock(ring_mutex_);
                            pump_failed_ = true;
                            pump_stop_status_ =
                                is_disconnect_error(err) ? PipeReadStatus::Disconnected
                                                         : PipeReadStatus::IoError;
                            pump_error_ = format_win32_error("WinUSB bulk read failed", err);
                        }
                        ring_cv_.notify_all();
                    }
                    fatal = true;
                    break;
                }

                slot.pending = false;
                if (transferred > 0U &&
                    !push_ring_bytes(slot.buf.data(), static_cast<std::size_t>(transferred))) {
                    fatal = true;
                    break;
                }
            }

            if (closed_.load(std::memory_order_acquire) || !submit_slot(slot)) {
                fatal = true;
                break;
            }
            head = (head + 1U) % kWinUsbReadSlots;
        }

        // Cancel and drain all pending overlapped reads before releasing slot buffers.
        if (data_iface_ != nullptr) {
            api_.abort_pipe(data_iface_, endpoints_.bulk_in);
        }
        if (dev_handle_.valid()) {
            CancelIoEx(dev_handle_.handle, nullptr);
        }
        for (ReadSlot& slot : slots) {
            if (slot.pending) {
                DWORD drained = 0U;
                api_.get_overlapped_result(overlapped_iface(), &slot.ov, &drained, TRUE);
                slot.pending = false;
            }
            slot.sync_ready = false;
            slot.sync_bytes = 0U;
        }

        {
            std::lock_guard<std::mutex> lock(ring_mutex_);
            pump_stopped_ = true;
        }
        ring_cv_.notify_all();
    }

    WinUsbApi api_;
    ScopedHandle dev_handle_;
    WinUsbInterfaceHandle primary_iface_ = nullptr;
    WinUsbInterfaceHandle assoc_iface_ = nullptr;
    WinUsbInterfaceHandle data_iface_ = nullptr;
    BulkEndpoints endpoints_;

    ScopedHandle cancel_event_;
    ScopedHandle write_event_;
    DWORD write_timeout_ms_ = kWriteTimeoutMs;

    std::mutex close_mutex_;
    bool close_complete_ = false;
    std::atomic<bool> closed_{false};

    std::mutex write_op_mutex_;
    std::mutex write_mutex_;
    std::condition_variable write_done_cv_;
    std::size_t active_writes_ = 0U;

    std::mutex ring_mutex_;
    std::condition_variable ring_cv_;
    std::array<std::uint8_t, kWinUsbRingCapacity> ring_{};
    std::size_t ring_head_ = 0U;
    std::size_t ring_size_ = 0U;
    bool pump_startup_done_ = false;
    bool pump_failed_ = false;
    bool pump_stopped_ = false;
    PipeReadStatus pump_stop_status_ = PipeReadStatus::Disconnected;
    std::string pump_error_;

    std::thread pump_thread_;
};

} // namespace

namespace win32 {

Status open_winusb_pipe(
    const std::wstring& open_path,
    std::string_view label,
    std::unique_ptr<BytePipe>& out_pipe) {
    out_pipe.reset();
    WinUsbApi api;
    if (!api.load()) {
        return Status::failure(
            Err::IoError,
            "Failed to load winusb.dll dynamically for OpenPort 2.0 WinUSB endpoint");
    }

    ScopedHandle dev_handle(CreateFileW(
        open_path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
        nullptr));
    if (!dev_handle.valid()) {
        return map_open_error(GetLastError(), label);
    }

    return win32_test::open_winusb_pipe_with_api(
        std::move(api),
        dev_handle.release(),
        label,
        out_pipe);
}

} // namespace win32

namespace win32_test {

void WinUsbApi::unload() noexcept {
    if (module != nullptr) {
        FreeLibrary(module);
        module = nullptr;
    }
    initialize = nullptr;
    free_iface = nullptr;
    get_associated_interface = nullptr;
    query_interface_settings = nullptr;
    query_pipe = nullptr;
    set_pipe_policy = nullptr;
    read_pipe = nullptr;
    write_pipe = nullptr;
    reset_pipe = nullptr;
    abort_pipe = nullptr;
    get_overlapped_result = nullptr;
}

bool WinUsbApi::load() noexcept {
    unload();
    module = LoadLibraryExW(L"winusb.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (module == nullptr) {
        return false;
    }
    const bool ok = load_winusb_proc(module, "WinUsb_Initialize", initialize) &&
                    load_winusb_proc(module, "WinUsb_Free", free_iface) &&
                    load_winusb_proc(
                        module, "WinUsb_GetAssociatedInterface", get_associated_interface) &&
                    load_winusb_proc(
                        module, "WinUsb_QueryInterfaceSettings", query_interface_settings) &&
                    load_winusb_proc(module, "WinUsb_QueryPipe", query_pipe) &&
                    load_winusb_proc(module, "WinUsb_SetPipePolicy", set_pipe_policy) &&
                    load_winusb_proc(module, "WinUsb_ReadPipe", read_pipe) &&
                    load_winusb_proc(module, "WinUsb_WritePipe", write_pipe) &&
                    load_winusb_proc(module, "WinUsb_ResetPipe", reset_pipe) &&
                    load_winusb_proc(module, "WinUsb_AbortPipe", abort_pipe) &&
                    load_winusb_proc(module, "WinUsb_GetOverlappedResult", get_overlapped_result);
    if (!ok) {
        unload();
    }
    return ok;
}

std::unique_ptr<BytePipe> make_winusb_pipe(
    WinUsbApi api,
    HANDLE dev_handle,
    WinUsbInterfaceHandle primary_iface,
    WinUsbInterfaceHandle assoc_iface,
    WinUsbInterfaceHandle data_iface,
    BulkEndpoints endpoints,
    bool start_pump,
    DWORD write_timeout_ms) {
    ScopedHandle owned_dev(dev_handle);
    ScopedHandle cancel_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle write_ev(
        cancel_ev.valid() ? CreateEventW(nullptr, TRUE, FALSE, nullptr) : nullptr);
    if (!cancel_ev.valid() || !write_ev.valid()) {
        if (api.free_iface != nullptr) {
            if (assoc_iface != nullptr) {
                api.free_iface(assoc_iface);
            }
            if (primary_iface != nullptr) {
                api.free_iface(primary_iface);
            }
        }
        return nullptr;
    }
    auto pipe = std::make_unique<WinUsbPipe>(
        std::move(api),
        std::move(owned_dev),
        primary_iface,
        assoc_iface,
        data_iface,
        endpoints,
        std::move(cancel_ev),
        std::move(write_ev),
        write_timeout_ms);
    if (start_pump) {
        pipe->start_pump_only();
    }
    return pipe;
}

Status make_winusb_pipe_and_init_rtc(
    WinUsbApi api,
    HANDLE dev_handle,
    WinUsbInterfaceHandle primary_iface,
    WinUsbInterfaceHandle assoc_iface,
    WinUsbInterfaceHandle data_iface,
    BulkEndpoints endpoints,
    std::unique_ptr<BytePipe>& out_pipe) {
    out_pipe.reset();
    ScopedHandle owned_dev(dev_handle);
    ScopedHandle cancel_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    const DWORD cancel_err = cancel_ev.valid() ? ERROR_SUCCESS : GetLastError();
    ScopedHandle write_ev(
        cancel_ev.valid() ? CreateEventW(nullptr, TRUE, FALSE, nullptr) : nullptr);
    const DWORD ev_err = !cancel_ev.valid()
                             ? cancel_err
                             : (write_ev.valid() ? ERROR_SUCCESS : GetLastError());
    if (!cancel_ev.valid() || !write_ev.valid()) {
        if (api.free_iface != nullptr) {
            if (assoc_iface != nullptr) {
                api.free_iface(assoc_iface);
            }
            if (primary_iface != nullptr) {
                api.free_iface(primary_iface);
            }
        }
        return Status::failure(
            Err::IoError,
            format_win32_error("Failed to create WinUSB synchronization events", ev_err));
    }
    auto pipe = std::make_unique<WinUsbPipe>(
        std::move(api),
        std::move(owned_dev),
        primary_iface,
        assoc_iface,
        data_iface,
        endpoints,
        std::move(cancel_ev),
        std::move(write_ev));
    const Status init_st = pipe->start_pump_and_init_rtc();
    if (!init_st.ok()) {
        return init_st;
    }
    out_pipe = std::move(pipe);
    return Status::success();
}

Status open_winusb_pipe_with_api(
    WinUsbApi api,
    HANDLE dev_handle,
    std::string_view label,
    std::unique_ptr<BytePipe>& out_pipe) {
    out_pipe.reset();
    ScopedHandle owned_dev(dev_handle);

    WinUsbInterfaceHandle primary_iface = nullptr;
    if (api.initialize == nullptr) {
        return Status::failure(Err::IoError, "WinUsb_Initialize function pointer is null");
    }
    if (api.initialize(owned_dev.handle, &primary_iface) == FALSE) {
        const DWORD err = GetLastError();
        switch (err) {
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:
        case ERROR_BUSY:
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_NO_SUCH_DEVICE:
        case ERROR_DEV_NOT_EXIST:
        case ERROR_DEVICE_NOT_CONNECTED:
            return map_open_error(err, label);
        default:
            return Status::failure(
                Err::IoError,
                format_win32_error("WinUsb_Initialize failed", err));
        }
    }
    if (primary_iface == nullptr) {
        return Status::failure(Err::IoError, "WinUsb_Initialize returned null interface handle");
    }

    WinUsbInterfaceHandle assoc_iface = nullptr;
    WinUsbInterfaceHandle data_iface = nullptr;
    std::optional<BulkEndpoints> endpoints = find_bulk_endpoints(api, primary_iface);
    if (endpoints.has_value()) {
        data_iface = primary_iface;
    } else if (api.get_associated_interface != nullptr) {
        for (UCHAR assoc_idx = 0U; assoc_idx < 4U; ++assoc_idx) {
            WinUsbInterfaceHandle candidate_iface = nullptr;
            if (api.get_associated_interface(primary_iface, assoc_idx, &candidate_iface) == FALSE) {
                break;
            }
            const auto found = find_bulk_endpoints(api, candidate_iface);
            if (found.has_value()) {
                assoc_iface = candidate_iface;
                data_iface = candidate_iface;
                endpoints = found;
                break;
            }
            api.free_iface(candidate_iface);
        }
    }

    if (!endpoints.has_value() || data_iface == nullptr) {
        if (assoc_iface != nullptr) {
            api.free_iface(assoc_iface);
        }
        api.free_iface(primary_iface);
        return Status::failure(
            Err::IoError,
            "OpenPort 2.0 WinUSB interface does not expose bulk IN and OUT pipes");
    }

    UCHAR enable = 1U;
    ULONG tx_timeout = kDriverWriteTimeoutMs;
    api.set_pipe_policy(
        data_iface,
        endpoints->bulk_in,
        kWinUsbPolicyRawIo,
        sizeof(enable),
        &enable);
    api.set_pipe_policy(
        data_iface,
        endpoints->bulk_in,
        kWinUsbPolicyAutoClearStall,
        sizeof(enable),
        &enable);
    api.set_pipe_policy(
        data_iface,
        endpoints->bulk_out,
        kWinUsbPolicyAutoClearStall,
        sizeof(enable),
        &enable);
    api.set_pipe_policy(
        data_iface,
        endpoints->bulk_out,
        kWinUsbPolicyPipeTransferTimeout,
        sizeof(tx_timeout),
        &tx_timeout);

    api.reset_pipe(data_iface, endpoints->bulk_in);
    api.reset_pipe(data_iface, endpoints->bulk_out);

    return make_winusb_pipe_and_init_rtc(
        std::move(api),
        owned_dev.release(),
        primary_iface,
        assoc_iface,
        data_iface,
        *endpoints,
        out_pipe);
}

} // namespace win32_test

} // namespace openport2::detail
