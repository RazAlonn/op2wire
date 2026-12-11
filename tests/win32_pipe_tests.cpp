#include "pipe_win32_internal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

namespace w32 = openport2::detail::win32_test;

int g_failures = 0;

void check_impl(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL win32_pipe_tests.cpp:" << line << ": " << expr << '\n';
        ++g_failures;
    }
}

#define CHECK(expr) check_impl((expr), #expr, __LINE__)

std::vector<std::uint8_t> as_bytes(std::string_view text) {
    std::vector<std::uint8_t> out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(static_cast<std::uint8_t>(ch));
    }
    return out;
}

std::string to_lower_wide_ascii(std::wstring_view s) {
    std::string out;
    out.reserve(s.size());
    for (const wchar_t ch : s) {
        if (ch >= L'A' && ch <= L'Z') {
            out.push_back(static_cast<char>(ch - L'A' + L'a'));
        } else if (ch >= 0 && ch <= 127) {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('?');
        }
    }
    return out;
}

std::string read_exact(openport2::detail::BytePipe& pipe, std::size_t expected_bytes, std::uint32_t timeout_ms) {
    std::string out;
    out.reserve(expected_bytes);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::vector<std::uint8_t> buf(256U, 0U);
    while (out.size() < expected_bytes) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }
        const auto rem =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const auto wait_ms = rem > 0 ? static_cast<std::uint32_t>(rem) : 1U;
        const std::size_t want = std::min<std::size_t>(buf.size(), expected_bytes - out.size());
        const auto res = pipe.read_some(std::span<std::uint8_t>(buf.data(), want), wait_ms);
        if (res.status == openport2::detail::PipeReadStatus::Ok) {
            for (std::size_t i = 0U; i < res.bytes_read; ++i) {
                out.push_back(static_cast<char>(buf[i]));
            }
            continue;
        }
        if (res.status == openport2::detail::PipeReadStatus::Timeout) {
            continue;
        }
        break;
    }
    return out;
}

// ============================================================================
// Mock WinUSB infrastructure
// ============================================================================

struct MockReadAction {
    bool sync_complete = false;
    std::string sync_payload;
    bool leave_length_transferred_zero = true;
    DWORD sync_ov_error = ERROR_SUCCESS;
    DWORD immediate_error = ERROR_IO_PENDING;
};

struct MockWriteAction {
    bool sync_complete = false;
    bool leave_length_transferred_zero = true;
    DWORD immediate_error = ERROR_SUCCESS;
    DWORD ov_error = ERROR_SUCCESS;
    DWORD ov_bytes = 0U;
    bool use_requested_len_for_ov = true;
};

struct MockWinUsbState {
    struct PendingSlot {
        std::size_t slot_idx = 0U;
        PUCHAR buf = nullptr;
        ULONG cap = 0U;
        HANDLE event = nullptr;
        bool pending = false;
        bool sync_completed = false;
        bool ready = false;
        bool failed = false;
        DWORD err = ERROR_SUCCESS;
        DWORD bytes = 0U;
    };

    std::mutex mu;
    std::condition_variable cv;

    std::unordered_map<LPOVERLAPPED, PendingSlot> read_slots;
    std::vector<LPOVERLAPPED> slot_order;
    std::unordered_map<std::size_t, MockReadAction> read_call_script;
    std::size_t total_read_submits = 0U;

    MockWriteAction next_write_action{};
    LPOVERLAPPED active_write_ov = nullptr;
    DWORD active_write_len = 0U;
    bool sync_write_get_ov_called = false;
    bool sync_read_get_ov_called = false;

    bool aborted = false;
    std::atomic<bool> abort_entered{false};
    std::atomic<bool> freed_iface{false};
    DWORD drain_sleep_ms = 0U;

    bool wait_for_read_submits(std::size_t target, std::uint32_t timeout_ms) {
        std::unique_lock<std::mutex> lock(mu);
        return cv.wait_for(
            lock,
            std::chrono::milliseconds(timeout_ms),
            [&] { return total_read_submits >= target; });
    }

    bool complete_slot(std::size_t slot_idx, std::string_view payload) {
        std::lock_guard<std::mutex> lock(mu);
        if (slot_idx >= slot_order.size()) {
            return false;
        }
        auto it = read_slots.find(slot_order[slot_idx]);
        if (it == read_slots.end() || !it->second.pending) {
            return false;
        }
        const std::size_t n = std::min<std::size_t>(payload.size(), it->second.cap);
        if (n > 0U) {
            std::memcpy(it->second.buf, payload.data(), n);
        }
        it->second.bytes = static_cast<DWORD>(n);
        it->second.ready = true;
        it->second.failed = false;
        it->second.err = ERROR_SUCCESS;
        if (it->second.event != nullptr) {
            SetEvent(it->second.event);
        }
        return true;
    }
};

MockWinUsbState* g_mock_winusb = nullptr;

struct ScopedMockWinUsb {
    explicit ScopedMockWinUsb(MockWinUsbState& state) noexcept { g_mock_winusb = &state; }
    ~ScopedMockWinUsb() { g_mock_winusb = nullptr; }
    ScopedMockWinUsb(const ScopedMockWinUsb&) = delete;
    ScopedMockWinUsb& operator=(const ScopedMockWinUsb&) = delete;
};

BOOL WINAPI mock_winusb_free(w32::WinUsbInterfaceHandle /*iface*/) {
    if (g_mock_winusb != nullptr) {
        g_mock_winusb->freed_iface.store(true, std::memory_order_release);
    }
    return TRUE;
}

BOOL WINAPI mock_winusb_abort_pipe(w32::WinUsbInterfaceHandle /*iface*/, UCHAR /*pipe_id*/) {
    if (g_mock_winusb == nullptr) {
        return TRUE;
    }
    {
        std::lock_guard<std::mutex> lock(g_mock_winusb->mu);
        g_mock_winusb->aborted = true;
        for (auto& [ov, slot] : g_mock_winusb->read_slots) {
            (void)ov;
            if (slot.pending) {
                slot.ready = true;
                slot.failed = true;
                slot.err = ERROR_OPERATION_ABORTED;
                if (slot.event != nullptr) {
                    SetEvent(slot.event);
                }
            }
        }
    }
    g_mock_winusb->abort_entered.store(true, std::memory_order_release);
    g_mock_winusb->cv.notify_all();
    return TRUE;
}

BOOL WINAPI mock_winusb_read_pipe(
    w32::WinUsbInterfaceHandle /*iface*/,
    UCHAR /*pipe_id*/,
    PUCHAR buf,
    ULONG len,
    PULONG transferred,
    LPOVERLAPPED ov) {
    if (g_mock_winusb == nullptr || ov == nullptr) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    std::lock_guard<std::mutex> lock(g_mock_winusb->mu);
    const std::size_t call_idx = g_mock_winusb->total_read_submits++;
    auto it = g_mock_winusb->read_slots.find(ov);
    if (it == g_mock_winusb->read_slots.end()) {
        MockWinUsbState::PendingSlot s{};
        s.slot_idx = g_mock_winusb->slot_order.size();
        g_mock_winusb->slot_order.push_back(ov);
        it = g_mock_winusb->read_slots.emplace(ov, s).first;
    }

    auto& slot = it->second;
    slot.buf = buf;
    slot.cap = len;
    slot.event = ov->hEvent;
    slot.pending = false;
    slot.sync_completed = false;
    slot.ready = false;
    slot.failed = false;
    slot.err = ERROR_SUCCESS;
    slot.bytes = 0U;

    if (g_mock_winusb->aborted) {
        g_mock_winusb->cv.notify_all();
        SetLastError(ERROR_OPERATION_ABORTED);
        return FALSE;
    }

    MockReadAction action{};
    const auto act_it = g_mock_winusb->read_call_script.find(call_idx);
    if (act_it != g_mock_winusb->read_call_script.end()) {
        action = act_it->second;
    }

    if (action.sync_complete) {
        const std::size_t n = std::min<std::size_t>(action.sync_payload.size(), len);
        if (n > 0U) {
            std::memcpy(buf, action.sync_payload.data(), n);
        }
        slot.sync_completed = true;
        slot.ready = true;
        slot.bytes = static_cast<DWORD>(n);
        if (action.sync_ov_error != ERROR_SUCCESS) {
            slot.failed = true;
            slot.err = action.sync_ov_error;
        }
        if (transferred != nullptr) {
            *transferred = action.leave_length_transferred_zero ? 0U : static_cast<ULONG>(n);
        }
        g_mock_winusb->cv.notify_all();
        return TRUE;
    }

    if (action.immediate_error == ERROR_IO_PENDING) {
        slot.pending = true;
        g_mock_winusb->cv.notify_all();
        SetLastError(ERROR_IO_PENDING);
        return FALSE;
    }

    g_mock_winusb->cv.notify_all();
    SetLastError(action.immediate_error);
    return FALSE;
}

BOOL WINAPI mock_winusb_write_pipe(
    w32::WinUsbInterfaceHandle /*iface*/,
    UCHAR /*pipe_id*/,
    PUCHAR /*buf*/,
    ULONG len,
    PULONG transferred,
    LPOVERLAPPED ov) {
    if (g_mock_winusb == nullptr || ov == nullptr) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::lock_guard<std::mutex> lock(g_mock_winusb->mu);
    const MockWriteAction& act = g_mock_winusb->next_write_action;
    g_mock_winusb->active_write_ov = ov;
    g_mock_winusb->active_write_len = act.use_requested_len_for_ov ? len : act.ov_bytes;

    if (act.sync_complete) {
        if (transferred != nullptr) {
            *transferred = act.leave_length_transferred_zero ? 0U : g_mock_winusb->active_write_len;
        }
        return TRUE;
    }

    if (act.immediate_error == ERROR_IO_PENDING) {
        if (ov->hEvent != nullptr) {
            SetEvent(ov->hEvent);
        }
        SetLastError(ERROR_IO_PENDING);
        return FALSE;
    }

    SetLastError(act.immediate_error);
    return FALSE;
}

BOOL WINAPI mock_winusb_get_overlapped_result(
    w32::WinUsbInterfaceHandle /*iface*/,
    LPOVERLAPPED ov,
    LPDWORD transferred,
    BOOL wait) {
    if (g_mock_winusb == nullptr || ov == nullptr || transferred == nullptr) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    DWORD sleep_ms = 0U;
    {
        std::lock_guard<std::mutex> lock(g_mock_winusb->mu);
        if (ov == g_mock_winusb->active_write_ov) {
            const MockWriteAction& act = g_mock_winusb->next_write_action;
            if (act.sync_complete && wait != FALSE) {
                g_mock_winusb->sync_write_get_ov_called = true;
            }
            g_mock_winusb->active_write_ov = nullptr;
            if (act.ov_error != ERROR_SUCCESS) {
                *transferred = 0U;
                SetLastError(act.ov_error);
                return FALSE;
            }
            *transferred = g_mock_winusb->active_write_len;
            return TRUE;
        }

        const auto it = g_mock_winusb->read_slots.find(ov);
        if (it == g_mock_winusb->read_slots.end()) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }

        auto& slot = it->second;
        if (slot.sync_completed) {
            if (wait != FALSE) {
                g_mock_winusb->sync_read_get_ov_called = true;
            }
            slot.sync_completed = false;
            if (slot.failed) {
                *transferred = 0U;
                SetLastError(slot.err);
                return FALSE;
            }
            *transferred = slot.bytes;
            return TRUE;
        }

        if (!slot.ready) {
            if (wait == FALSE) {
                SetLastError(ERROR_IO_INCOMPLETE);
                return FALSE;
            }
            sleep_ms = g_mock_winusb->drain_sleep_ms;
        } else if (wait != FALSE && slot.failed && g_mock_winusb->drain_sleep_ms > 0U) {
            sleep_ms = g_mock_winusb->drain_sleep_ms;
        }

        if (sleep_ms == 0U) {
            slot.pending = false;
            if (slot.failed) {
                *transferred = 0U;
                SetLastError(slot.err);
                return FALSE;
            }
            *transferred = slot.bytes;
            return TRUE;
        }
    }

    Sleep(sleep_ms);

    std::lock_guard<std::mutex> lock(g_mock_winusb->mu);
    const auto it = g_mock_winusb->read_slots.find(ov);
    if (it == g_mock_winusb->read_slots.end()) {
        SetLastError(ERROR_OPERATION_ABORTED);
        return FALSE;
    }
    it->second.pending = false;
    *transferred = 0U;
    SetLastError(ERROR_OPERATION_ABORTED);
    return FALSE;
}

w32::WinUsbApi make_mock_winusb_api() noexcept {
    w32::WinUsbApi api;
    api.free_iface = &mock_winusb_free;
    api.read_pipe = &mock_winusb_read_pipe;
    api.write_pipe = &mock_winusb_write_pipe;
    api.abort_pipe = &mock_winusb_abort_pipe;
    api.get_overlapped_result = &mock_winusb_get_overlapped_result;
    return api;
}

w32::WinUsbInterfaceHandle fake_iface_handle() noexcept {
    static int sentinel = 1;
    return &sentinel;
}

w32::BulkEndpoints default_test_endpoints() noexcept {
    w32::BulkEndpoints eps{};
    eps.bulk_in = 0x81U;
    eps.bulk_out = 0x02U;
    eps.in_packet_size = 64U;
    return eps;
}

// ============================================================================
// Mock WinOverlappedFilePipe infrastructure
// ============================================================================

struct MockFileIoState {
    BOOL write_ret = TRUE;
    DWORD write_err = ERROR_SUCCESS;
    DWORD write_bytes = 0U;
    BOOL write_ov_ret = TRUE;
    DWORD write_ov_err = ERROR_SUCCESS;
    DWORD write_ov_bytes = 0U;

    BOOL read_ret = FALSE;
    DWORD read_err = ERROR_IO_PENDING;
    DWORD read_ov_bytes = 1U;
    std::uint8_t read_byte = 0x5AU;

    DWORD wait_return = WAIT_OBJECT_0 + 1U;
    std::vector<DWORD> recorded_wait_timeouts;
    LPVOID last_read_buf = nullptr;
};

MockFileIoState* g_mock_file_io = nullptr;

struct ScopedMockFileIo {
    explicit ScopedMockFileIo(MockFileIoState& state) noexcept { g_mock_file_io = &state; }
    ~ScopedMockFileIo() { g_mock_file_io = nullptr; }
    ScopedMockFileIo(const ScopedMockFileIo&) = delete;
    ScopedMockFileIo& operator=(const ScopedMockFileIo&) = delete;
};

BOOL WINAPI mock_write_file(
    HANDLE /*h*/,
    LPCVOID /*buf*/,
    DWORD /*len*/,
    LPDWORD written,
    LPOVERLAPPED /*ov*/) {
    if (g_mock_file_io == nullptr) {
        return FALSE;
    }
    if (written != nullptr) {
        *written = g_mock_file_io->write_bytes;
    }
    if (g_mock_file_io->write_ret == FALSE) {
        SetLastError(g_mock_file_io->write_err);
    }
    return g_mock_file_io->write_ret;
}

BOOL WINAPI mock_read_file(
    HANDLE /*h*/,
    LPVOID buf,
    DWORD /*len*/,
    LPDWORD bytes_read,
    LPOVERLAPPED /*ov*/) {
    if (g_mock_file_io == nullptr) {
        return FALSE;
    }
    g_mock_file_io->last_read_buf = buf;
    if (bytes_read != nullptr) {
        *bytes_read = 0U;
    }
    if (g_mock_file_io->read_ret == FALSE) {
        SetLastError(g_mock_file_io->read_err);
    }
    return g_mock_file_io->read_ret;
}

BOOL WINAPI mock_file_get_overlapped_result(
    HANDLE /*h*/,
    LPOVERLAPPED /*ov*/,
    LPDWORD transferred,
    BOOL /*wait*/) {
    if (g_mock_file_io == nullptr || transferred == nullptr) {
        return FALSE;
    }
    if (g_mock_file_io->last_read_buf != nullptr) {
        auto* out = static_cast<std::uint8_t*>(g_mock_file_io->last_read_buf);
        if (g_mock_file_io->read_ov_bytes > 0U) {
            out[0] = g_mock_file_io->read_byte;
        }
        *transferred = g_mock_file_io->read_ov_bytes;
        g_mock_file_io->last_read_buf = nullptr;
        return TRUE;
    }
    *transferred = g_mock_file_io->write_ov_bytes;
    if (g_mock_file_io->write_ov_ret == FALSE) {
        SetLastError(g_mock_file_io->write_ov_err);
    }
    return g_mock_file_io->write_ov_ret;
}

DWORD WINAPI mock_wait_for_multiple_objects(
    DWORD /*count*/,
    const HANDLE* /*handles*/,
    BOOL /*wait_all*/,
    DWORD timeout_ms) {
    if (g_mock_file_io == nullptr) {
        return WAIT_FAILED;
    }
    g_mock_file_io->recorded_wait_timeouts.push_back(timeout_ms);
    return g_mock_file_io->wait_return;
}

BOOL WINAPI mock_cancel_io_ex(HANDLE /*h*/, LPOVERLAPPED /*ov*/) {
    return TRUE;
}

w32::WinFileIoOps make_mock_file_io_ops() noexcept {
    w32::WinFileIoOps ops{};
    ops.write_file = &mock_write_file;
    ops.read_file = &mock_read_file;
    ops.get_overlapped_result = &mock_file_get_overlapped_result;
    ops.wait_for_multiple_objects = &mock_wait_for_multiple_objects;
    ops.cancel_io_ex = &mock_cancel_io_ex;
    return ops;
}

// ============================================================================
// Regression tests for U01, U02, U03, U04, U05 (Win32), U09, U10
// ============================================================================

void test_u01_winusb_fifo_wraparound() {
    MockWinUsbState state;
    const ScopedMockWinUsb guard(state);

    auto pipe = w32::make_winusb_pipe(
        make_mock_winusb_api(),
        nullptr,
        fake_iface_handle(),
        nullptr,
        fake_iface_handle(),
        default_test_endpoints(),
        true);
    CHECK(pipe != nullptr);
    if (!pipe) {
        return;
    }

    CHECK(state.wait_for_read_submits(w32::kWinUsbReadSlots, 1000U));

    std::string expected_prefix;
    for (std::size_t i = 0U; i < w32::kWinUsbReadSlots - 1U; ++i) {
        const std::string pkt = "S" + std::to_string(i) + "|";
        expected_prefix += pkt;
        CHECK(state.complete_slot(i, pkt));
    }

    CHECK(state.wait_for_read_submits(w32::kWinUsbReadSlots + (w32::kWinUsbReadSlots - 1U), 1000U));
    const std::string prefix = read_exact(*pipe, expected_prefix.size(), 1000U);
    CHECK(prefix == expected_prefix);

    // Slot 9 is now oldest; slot 0 is newer. Signal slot 0 FIRST and wait briefly before slot 9.
    CHECK(state.complete_slot(0U, "NEWER0|"));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(state.complete_slot(w32::kWinUsbReadSlots - 1U, "OLDER9|"));

    const std::string tail = read_exact(*pipe, 14U, 1000U);
    CHECK(tail == "OLDER9|NEWER0|");

    pipe->close();
}

void test_u01_winusb_fifo_sync_submit() {
    MockWinUsbState state;
    state.read_call_script[0U] = MockReadAction{true, "PKT0|", false, ERROR_SUCCESS, ERROR_IO_PENDING};
    state.read_call_script[2U] = MockReadAction{true, "PKT2|", false, ERROR_SUCCESS, ERROR_IO_PENDING};
    const ScopedMockWinUsb guard(state);

    auto pipe = w32::make_winusb_pipe(
        make_mock_winusb_api(),
        nullptr,
        fake_iface_handle(),
        nullptr,
        fake_iface_handle(),
        default_test_endpoints(),
        true);
    CHECK(pipe != nullptr);
    if (!pipe) {
        return;
    }

    CHECK(state.wait_for_read_submits(w32::kWinUsbReadSlots, 1000U));
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    CHECK(state.complete_slot(1U, "PKT1|"));

    const std::string received = read_exact(*pipe, 15U, 1000U);
    CHECK(received == "PKT0|PKT1|PKT2|");

    pipe->close();
}

void test_u01_winusb_fifo_resubmit_sync_burst() {
    MockWinUsbState state;
    state.read_call_script[10U] = MockReadAction{true, "P10|", true, ERROR_SUCCESS, ERROR_IO_PENDING};
    state.read_call_script[11U] = MockReadAction{true, "P11|", true, ERROR_SUCCESS, ERROR_IO_PENDING};
    const ScopedMockWinUsb guard(state);

    auto pipe = w32::make_winusb_pipe(
        make_mock_winusb_api(),
        nullptr,
        fake_iface_handle(),
        nullptr,
        fake_iface_handle(),
        default_test_endpoints(),
        true);
    CHECK(pipe != nullptr);
    if (!pipe) {
        return;
    }

    CHECK(state.wait_for_read_submits(w32::kWinUsbReadSlots, 1000U));
    for (std::size_t i = 0U; i < w32::kWinUsbReadSlots; ++i) {
        const std::string pkt = "P0" + std::to_string(i) + "|";
        CHECK(state.complete_slot(i, pkt));
    }

    const std::string expected =
        "P00|P01|P02|P03|P04|P05|P06|P07|P08|P09|P10|P11|";
    const std::string received = read_exact(*pipe, expected.size(), 1000U);
    CHECK(received == expected);

    pipe->close();
}

void test_u03_winusb_sync_completion_uses_get_overlapped_result() {
    // Part 1: WinUsbPipe::write_all() synchronous TRUE with *LengthTransferred == 0.
    {
        MockWinUsbState state;
        state.next_write_action.sync_complete = true;
        state.next_write_action.leave_length_transferred_zero = true;
        state.next_write_action.ov_error = ERROR_SUCCESS;
        state.next_write_action.use_requested_len_for_ov = true;
        const ScopedMockWinUsb guard(state);

        auto pipe = w32::make_winusb_pipe(
            make_mock_winusb_api(),
            nullptr,
            fake_iface_handle(),
            nullptr,
            fake_iface_handle(),
            default_test_endpoints(),
            false);
        CHECK(pipe != nullptr);
        if (pipe) {
            const auto payload = as_bytes("ati\r\n");
            const auto st = pipe->write_all(payload);
            CHECK(st.ok());
            CHECK(state.sync_write_get_ov_called);

            // Synchronous TRUE write where GetOverlappedResult reports ERROR_SEM_TIMEOUT.
            state.next_write_action.ov_error = ERROR_SEM_TIMEOUT;
            const auto st_to = pipe->write_all(payload);
            CHECK(st_to.err == openport2::Err::Timeout);
            pipe->close();
        }
    }

    // Part 2: WinUsbPipe::submit_slot() synchronous TRUE with *LengthTransferred == 0.
    {
        MockWinUsbState state;
        state.read_call_script[0U] =
            MockReadAction{true, "SYNC_READ", true, ERROR_SUCCESS, ERROR_IO_PENDING};
        const ScopedMockWinUsb guard(state);

        auto pipe = w32::make_winusb_pipe(
            make_mock_winusb_api(),
            nullptr,
            fake_iface_handle(),
            nullptr,
            fake_iface_handle(),
            default_test_endpoints(),
            true);
        CHECK(pipe != nullptr);
        if (pipe) {
            const std::string got = read_exact(*pipe, 9U, 1000U);
            CHECK(got == "SYNC_READ");
            CHECK(state.sync_read_get_ov_called);
            pipe->close();
        }
    }
}

void test_u02_driver_write_timeouts_map_to_timeout() {
    CHECK(w32::kDriverWriteTimeoutMs == w32::kWriteTimeoutMs + 500U);

    const auto payload = as_bytes("atp 5 34\r\n");

    // 1. WinUSB overlapped ERROR_SEM_TIMEOUT -> Err::Timeout
    {
        MockWinUsbState state;
        state.next_write_action.sync_complete = false;
        state.next_write_action.immediate_error = ERROR_IO_PENDING;
        state.next_write_action.ov_error = ERROR_SEM_TIMEOUT;
        const ScopedMockWinUsb guard(state);

        auto pipe = w32::make_winusb_pipe(
            make_mock_winusb_api(),
            nullptr,
            fake_iface_handle(),
            nullptr,
            fake_iface_handle(),
            default_test_endpoints(),
            false);
        CHECK(pipe != nullptr);
        if (pipe) {
            const auto st = pipe->write_all(payload);
            CHECK(st.err == openport2::Err::Timeout);

            // 2. WinUSB immediate ERROR_SEM_TIMEOUT -> Err::Timeout
            state.next_write_action.immediate_error = ERROR_SEM_TIMEOUT;
            const auto st_imm = pipe->write_all(payload);
            CHECK(st_imm.err == openport2::Err::Timeout);
            pipe->close();
        }
    }

    // 3. WinOverlappedFilePipe (serial) 0-byte sync & async completions + ERROR_SEM_TIMEOUT
    {
        MockFileIoState state;
        const ScopedMockFileIo guard(state);

        HANDLE dummy_handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(dummy_handle != nullptr);
        auto serial_pipe = w32::make_overlapped_file_pipe(
            dummy_handle,
            w32::kSerialMaxWriteChunk,
            true,
            make_mock_file_io_ops());
        CHECK(serial_pipe != nullptr);
        if (serial_pipe) {
            // Sync 0-byte WriteFile completion on serial -> Err::Timeout
            state.write_ret = TRUE;
            state.write_bytes = 0U;
            CHECK(serial_pipe->write_all(payload).err == openport2::Err::Timeout);

            // Overlapped 0-byte GetOverlappedResult completion on serial -> Err::Timeout
            state.write_ret = FALSE;
            state.write_err = ERROR_IO_PENDING;
            state.wait_return = WAIT_OBJECT_0 + 1U;
            state.write_ov_ret = TRUE;
            state.write_ov_bytes = 0U;
            CHECK(serial_pipe->write_all(payload).err == openport2::Err::Timeout);

            // Overlapped ERROR_SEM_TIMEOUT -> Err::Timeout
            state.write_ov_ret = FALSE;
            state.write_ov_err = ERROR_SEM_TIMEOUT;
            CHECK(serial_pipe->write_all(payload).err == openport2::Err::Timeout);

            // Immediate ERROR_SEM_TIMEOUT -> Err::Timeout
            state.write_ret = FALSE;
            state.write_err = ERROR_SEM_TIMEOUT;
            CHECK(serial_pipe->write_all(payload).err == openport2::Err::Timeout);

            serial_pipe->close();
        }
    }

    // 4. WinOverlappedFilePipe (non-serial direct) 0-byte completion still maps to Err::IoError
    {
        MockFileIoState state;
        state.write_ret = TRUE;
        state.write_bytes = 0U;
        const ScopedMockFileIo guard(state);

        HANDLE dummy_handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(dummy_handle != nullptr);
        auto direct_pipe = w32::make_overlapped_file_pipe(
            dummy_handle,
            w32::kDirectMaxWriteChunk,
            false,
            make_mock_file_io_ops());
        CHECK(direct_pipe != nullptr);
        if (direct_pipe) {
            CHECK(direct_pipe->write_all(payload).err == openport2::Err::IoError);

            state.write_ret = FALSE;
            state.write_err = ERROR_SEM_TIMEOUT;
            CHECK(direct_pipe->write_all(payload).err == openport2::Err::Timeout);

            direct_pipe->close();
        }
    }
}

int run_u04_child() {
    wchar_t sys_dir[MAX_PATH]{};
    const UINT sys_len = GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (sys_len == 0U || sys_len >= MAX_PATH) {
        std::cerr << "U04 child: GetSystemDirectoryW failed\n";
        return 2;
    }

    const std::filesystem::path system_winusb =
        std::filesystem::path(sys_dir) / L"winusb.dll";
    const bool system_has_winusb = std::filesystem::exists(system_winusb);

    w32::WinUsbApi api;
    const bool loaded = api.load();

    if (!system_has_winusb) {
        // Even if System32\winusb.dll is absent, the decoy in the app directory must never load.
        if (loaded || api.module != nullptr) {
            std::cerr << "U04 child: loaded decoy winusb.dll when System32 winusb.dll is absent\n";
            return 1;
        }
        return 0;
    }

    if (!loaded || api.module == nullptr) {
        std::cerr << "U04 child: WinUsbApi::load() failed (likely hijacked by decoy app-dir winusb.dll)\n";
        return 1;
    }

    wchar_t mod_path[MAX_PATH]{};
    const DWORD mod_len = GetModuleFileNameW(api.module, mod_path, MAX_PATH);
    if (mod_len == 0U || mod_len >= MAX_PATH) {
        std::cerr << "U04 child: GetModuleFileNameW failed\n";
        return 1;
    }

    const std::string got = to_lower_wide_ascii(std::wstring_view(mod_path, mod_len));
    const std::string expected = to_lower_wide_ascii(system_winusb.wstring());
    if (got != expected) {
        std::cerr << "U04 child: expected System32 winusb.dll '" << expected
                  << "', got '" << got << "'\n";
        return 1;
    }

    api.unload();
    return 0;
}

void test_u04_winusb_dll_ignores_app_dir_hijack() {
    wchar_t self_path[MAX_PATH]{};
    const DWORD self_len = GetModuleFileNameW(nullptr, self_path, MAX_PATH);
    CHECK(self_len > 0U && self_len < MAX_PATH);
    if (self_len == 0U || self_len >= MAX_PATH) {
        return;
    }

    wchar_t sys_dir[MAX_PATH]{};
    const UINT sys_len = GetSystemDirectoryW(sys_dir, MAX_PATH);
    CHECK(sys_len > 0U && sys_len < MAX_PATH);
    if (sys_len == 0U || sys_len >= MAX_PATH) {
        return;
    }

    const std::filesystem::path decoy_src = std::filesystem::path(sys_dir) / L"version.dll";
    CHECK(std::filesystem::exists(decoy_src));
    if (!std::filesystem::exists(decoy_src)) {
        return;
    }

    const std::filesystem::path temp_dir =
        std::filesystem::temp_directory_path() /
        (L"openport2_u04_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
         std::to_wstring(GetTickCount64()));

    struct DirCleanup {
        std::filesystem::path path;
        ~DirCleanup() {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    } cleanup{temp_dir};

    std::error_code ec;
    std::filesystem::create_directories(temp_dir, ec);
    CHECK(!ec);
    if (ec) {
        return;
    }

    const std::filesystem::path child_exe = temp_dir / L"u04_probe.exe";
    const std::filesystem::path decoy_dll = temp_dir / L"winusb.dll";
    std::filesystem::copy_file(
        std::wstring(self_path, self_len),
        child_exe,
        std::filesystem::copy_options::overwrite_existing,
        ec);
    CHECK(!ec);
    std::filesystem::copy_file(
        decoy_src,
        decoy_dll,
        std::filesystem::copy_options::overwrite_existing,
        ec);
    CHECK(!ec);
    if (ec) {
        return;
    }

    // Ensure the child can locate any CRT/ASan DLLs that live next to the original test executable.
    const std::filesystem::path orig_dir =
        std::filesystem::path(std::wstring(self_path, self_len)).parent_path();
    std::wstring old_path;
    const DWORD path_needed = GetEnvironmentVariableW(L"PATH", nullptr, 0U);
    if (path_needed > 0U) {
        old_path.resize(path_needed, L'\0');
        const DWORD copied = GetEnvironmentVariableW(L"PATH", old_path.data(), path_needed);
        old_path.resize(copied);
    }
    const std::wstring new_path = orig_dir.wstring() + L";" + old_path;
    SetEnvironmentVariableW(L"PATH", new_path.c_str());

    std::wstring cmdline = L"\"" + child_exe.wstring() + L"\" --u04-child";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessW(
        child_exe.c_str(),
        cmdline.data(),
        nullptr,
        nullptr,
        FALSE,
        0U,
        nullptr,
        temp_dir.c_str(),
        &si,
        &pi);

    SetEnvironmentVariableW(L"PATH", old_path.c_str());

    CHECK(created != FALSE);
    if (created == FALSE) {
        return;
    }

    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 10000U);
    DWORD exit_code = 1U;
    if (wait_rc == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &exit_code);
    } else {
        TerminateProcess(pi.hProcess, 1U);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    CHECK(wait_rc == WAIT_OBJECT_0);
    CHECK(exit_code == 0U);
}

void test_u05_win32_read_timeout_avoids_infinite() {
    CHECK(w32::clamp_win32_wait_timeout_ms(-100) == 1U);
    CHECK(w32::clamp_win32_wait_timeout_ms(0) == 1U);
    CHECK(w32::clamp_win32_wait_timeout_ms(1) == 1U);
    CHECK(w32::clamp_win32_wait_timeout_ms(250) == 250U);
    CHECK(w32::clamp_win32_wait_timeout_ms(static_cast<std::int64_t>(INFINITE - 1U)) ==
          INFINITE - 1U);
    CHECK(w32::clamp_win32_wait_timeout_ms(static_cast<std::int64_t>(INFINITE)) ==
          INFINITE - 1U);
    CHECK(w32::clamp_win32_wait_timeout_ms(static_cast<std::int64_t>(INFINITE) + 12345) ==
          INFINITE - 1U);

    MockFileIoState state;
    state.read_ret = FALSE;
    state.read_err = ERROR_IO_PENDING;
    state.wait_return = WAIT_OBJECT_0 + 1U;
    state.read_ov_bytes = 1U;
    state.read_byte = 0xA5U;
    const ScopedMockFileIo guard(state);

    HANDLE dummy_handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CHECK(dummy_handle != nullptr);
    auto pipe = w32::make_overlapped_file_pipe(
        dummy_handle,
        w32::kDirectMaxWriteChunk,
        false,
        make_mock_file_io_ops());
    CHECK(pipe != nullptr);
    if (!pipe) {
        return;
    }

    std::array<std::uint8_t, 16> buf{};
    for (int i = 0; i < 200; ++i) {
        const auto res = pipe->read_some(buf, std::numeric_limits<std::uint32_t>::max());
        CHECK(res.status == openport2::detail::PipeReadStatus::Ok);
        CHECK(res.bytes_read == 1U);
    }

    CHECK(state.recorded_wait_timeouts.size() == 200U);
    for (const DWORD dw : state.recorded_wait_timeouts) {
        CHECK(dw != INFINITE);
        CHECK(dw <= INFINITE - 1U);
        CHECK(dw >= INFINITE - 60000U);
    }

    pipe->close();
}

void test_u09_winusb_concurrent_close_blocks_until_teardown_complete() {
    MockWinUsbState state;
    state.drain_sleep_ms = 15U;
    const ScopedMockWinUsb guard(state);

    auto pipe = w32::make_winusb_pipe(
        make_mock_winusb_api(),
        nullptr,
        fake_iface_handle(),
        nullptr,
        fake_iface_handle(),
        default_test_endpoints(),
        true);
    CHECK(pipe != nullptr);
    if (!pipe) {
        return;
    }

    CHECK(state.wait_for_read_submits(w32::kWinUsbReadSlots, 1000U));

    std::atomic<bool> t1_done{false};
    std::thread t1([&] {
        pipe->close();
        t1_done.store(true, std::memory_order_release);
    });

    {
        std::unique_lock<std::mutex> lock(state.mu);
        const bool entered = state.cv.wait_for(
            lock,
            std::chrono::milliseconds(1000),
            [&] { return state.abort_entered.load(std::memory_order_acquire); });
        CHECK(entered);
    }

    // Second concurrent caller must block until Thread 1 finishes pump_thread_.join() and free_iface().
    pipe->close();
    const bool freed_when_t2_returned = state.freed_iface.load(std::memory_order_acquire);

    t1.join();

    CHECK(freed_when_t2_returned);
    CHECK(t1_done.load(std::memory_order_acquire));
}

void test_u10_parse_reg_multi_sz_all_guids() {
    // Multi-entry REG_MULTI_SZ where 1st entry is invalid and 2nd & 3rd are valid GUIDs.
    const std::wstring multi(
        L"invalid-first-entry\0"
        L"{12345678-1234-1234-1234-123456789abc}\0"
        L"{6d1781b7-c987-4f6c-8d4f-1efc098bea67}\0\0",
        19U + 1U + 38U + 1U + 38U + 2U);

    const auto entries = w32::parse_reg_multi_sz(multi);
    CHECK(entries.size() == 3U);
    if (entries.size() == 3U) {
        CHECK(entries[0] == L"invalid-first-entry");
        CHECK(entries[1] == L"{12345678-1234-1234-1234-123456789abc}");
        CHECK(entries[2] == L"{6d1781b7-c987-4f6c-8d4f-1efc098bea67}");
    }

    const auto guids = w32::parse_reg_multi_sz_guids(multi);
    CHECK(guids.size() == 2U);
    if (guids.size() == 2U) {
        CHECK(guids[0].Data1 == 0x12345678UL);
        CHECK(guids[0].Data2 == 0x1234U);
        CHECK(guids[0].Data3 == 0x1234U);
        CHECK(guids[0].Data4[0] == 0x12U);
        CHECK(guids[0].Data4[1] == 0x34U);
        CHECK(guids[0].Data4[2] == 0x12U);
        CHECK(guids[0].Data4[7] == 0xBCU);

        CHECK(guids[1].Data1 == 0x6D1781B7UL);
        CHECK(guids[1].Data2 == 0xC987U);
        CHECK(guids[1].Data3 == 0x4F6CU);
        CHECK(guids[1].Data4[7] == 0x67U);
    }

    // Missing trailing NUL terminator must not over-read.
    const std::wstring unterminated(L"first\0second", 12U);
    const auto unterminated_entries = w32::parse_reg_multi_sz(unterminated);
    CHECK(unterminated_entries.size() == 2U);
    if (unterminated_entries.size() == 2U) {
        CHECK(unterminated_entries[0] == L"first");
        CHECK(unterminated_entries[1] == L"second");
    }

    // Empty / NUL-only buffers yield empty vectors.
    CHECK(w32::parse_reg_multi_sz({}).empty());
    const std::wstring nul_only(L"\0\0", 2U);
    CHECK(w32::parse_reg_multi_sz(nul_only).empty());
    CHECK(w32::parse_reg_multi_sz_guids(nul_only).empty());
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--u04-child") {
        return run_u04_child();
    }

    test_u01_winusb_fifo_wraparound();
    test_u01_winusb_fifo_sync_submit();
    test_u01_winusb_fifo_resubmit_sync_burst();
    test_u03_winusb_sync_completion_uses_get_overlapped_result();
    test_u02_driver_write_timeouts_map_to_timeout();
    test_u04_winusb_dll_ignores_app_dir_hijack();
    test_u05_win32_read_timeout_avoids_infinite();
    test_u09_winusb_concurrent_close_blocks_until_teardown_complete();
    test_u10_parse_reg_multi_sz_all_guids();

    if (g_failures != 0) {
        std::cerr << g_failures << " win32 pipe test failure(s)\n";
        return 1;
    }
    std::cout << "All win32 pipe tests passed.\n";
    return 0;
}
