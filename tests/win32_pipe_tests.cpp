#include "pipe_win32_common.hpp"
#include "pipe_win32_internal.hpp"

#include <setupapi.h>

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
    bool signal_event_on_pending = true;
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
        if (act.signal_event_on_pending && ov->hEvent != nullptr) {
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

// ============================================================================
// Audit regression tests (Bugs #1-#13)
// ============================================================================

struct ConcurrentWinUsbWriteState {
    std::mutex mu;
    std::condition_variable cv;
    int active_writes = 0;
    int max_concurrent_writes = 0;
    int total_writes = 0;
    bool saw_overlap_conflict = false;
    bool trigger_close_on_first_write = false;
    openport2::detail::BytePipe* pipe_to_close = nullptr;
    std::thread closer_thread;
    HANDLE first_write_done_ev = nullptr;
    bool close_initiated = false;
};

ConcurrentWinUsbWriteState* g_conc_winusb = nullptr;

BOOL WINAPI conc_winusb_free(w32::WinUsbInterfaceHandle /*iface*/) {
    return TRUE;
}

BOOL WINAPI conc_winusb_abort(w32::WinUsbInterfaceHandle /*iface*/, UCHAR /*pipe_id*/) {
    return TRUE;
}

BOOL WINAPI conc_winusb_read(
    w32::WinUsbInterfaceHandle /*iface*/,
    UCHAR /*pipe_id*/,
    PUCHAR /*buf*/,
    ULONG /*len*/,
    PULONG /*transferred*/,
    LPOVERLAPPED /*ov*/) {
    SetLastError(ERROR_IO_PENDING);
    return FALSE;
}

BOOL WINAPI conc_winusb_write(
    w32::WinUsbInterfaceHandle /*iface*/,
    UCHAR /*pipe_id*/,
    PUCHAR /*buf*/,
    ULONG len,
    PULONG transferred,
    LPOVERLAPPED ov) {
    if (g_conc_winusb == nullptr) {
        return FALSE;
    }
    int cur = 0;
    int seq = 0;
    {
        std::lock_guard<std::mutex> lock(g_conc_winusb->mu);
        cur = ++g_conc_winusb->active_writes;
        if (cur > g_conc_winusb->max_concurrent_writes) {
            g_conc_winusb->max_concurrent_writes = cur;
        }
        if (cur > 1) {
            g_conc_winusb->saw_overlap_conflict = true;
        }
        seq = ++g_conc_winusb->total_writes;
    }

    if (g_conc_winusb->trigger_close_on_first_write && seq == 1 &&
        g_conc_winusb->pipe_to_close != nullptr) {
        g_conc_winusb->close_initiated = true;
        g_conc_winusb->closer_thread = std::thread([p = g_conc_winusb->pipe_to_close] {
            p->close();
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        {
            std::lock_guard<std::mutex> lock(g_conc_winusb->mu);
            --g_conc_winusb->active_writes;
        }
        if (transferred != nullptr) {
            *transferred = len;
        }
        return TRUE;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    if (ov != nullptr && ov->hEvent != nullptr) {
        SetEvent(ov->hEvent);
    }
    SetLastError(ERROR_IO_PENDING);
    return FALSE;
}

BOOL WINAPI conc_winusb_get_ov(
    w32::WinUsbInterfaceHandle /*iface*/,
    LPOVERLAPPED /*ov*/,
    LPDWORD transferred,
    BOOL /*wait*/) {
    if (g_conc_winusb != nullptr) {
        std::lock_guard<std::mutex> lock(g_conc_winusb->mu);
        if (g_conc_winusb->active_writes > 0) {
            --g_conc_winusb->active_writes;
        }
    }
    if (transferred != nullptr) {
        *transferred = 256U;
    }
    return TRUE;
}

void test_audit_01_concurrent_overlapped_serialization() {
    // Part A: WinUsbPipe::write_all() serializes concurrent writers cleanly.
    {
        ConcurrentWinUsbWriteState state;
        g_conc_winusb = &state;

        w32::WinUsbApi api;
        api.free_iface = &conc_winusb_free;
        api.abort_pipe = &conc_winusb_abort;
        api.read_pipe = &conc_winusb_read;
        api.write_pipe = &conc_winusb_write;
        api.get_overlapped_result = &conc_winusb_get_ov;

        auto pipe = w32::make_winusb_pipe(
            std::move(api),
            nullptr,
            fake_iface_handle(),
            nullptr,
            fake_iface_handle(),
            default_test_endpoints(),
            false);
        CHECK(pipe != nullptr);
        if (pipe) {
            std::array<std::uint8_t, 256> payload{};
            openport2::Status s1;
            openport2::Status s2;
            std::thread t1([&] { s1 = pipe->write_all(payload); });
            std::thread t2([&] { s2 = pipe->write_all(payload); });
            t1.join();
            t2.join();
            CHECK(s1.ok());
            CHECK(s2.ok());
            CHECK(state.max_concurrent_writes == 1);
            CHECK(!state.saw_overlap_conflict);
            pipe->close();
        }
        g_conc_winusb = nullptr;
    }

    // Part B: WinOverlappedFilePipe serializes concurrent read_some() and write_all() on real
    // FILE_FLAG_OVERLAPPED named pipes (no ERROR_IO_INCOMPLETE / dangling stack OVERLAPPED).
    {
        const std::wstring pipe_name =
            L"\\\\.\\pipe\\openport2_audit01_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
            std::to_wstring(GetTickCount64());
        openport2::detail::win32::ScopedHandle server(CreateNamedPipeW(
            pipe_name.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1U,
            4096U,
            4096U,
            0U,
            nullptr));
        CHECK(server.valid());
        if (server.valid()) {
            HANDLE client_raw = CreateFileW(
                pipe_name.c_str(),
                GENERIC_READ | GENERIC_WRITE,
                0U,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                nullptr);
            CHECK(openport2::detail::win32::is_valid_handle(client_raw));
            if (openport2::detail::win32::is_valid_handle(client_raw)) {
                auto pipe = w32::make_overlapped_file_pipe(
                    client_raw,
                    w32::kDirectMaxWriteChunk,
                    false,
                    w32::default_win_file_io_ops());
                CHECK(pipe != nullptr);
                if (pipe) {
                    // Concurrent reads
                    std::array<std::uint8_t, 8> rbuf1{};
                    std::array<std::uint8_t, 8> rbuf2{};
                    openport2::detail::PipeReadResult r1{};
                    openport2::detail::PipeReadResult r2{};
                    std::thread rt1([&] { r1 = pipe->read_some(rbuf1, 2000U); });
                    std::thread rt2([&] { r2 = pipe->read_some(rbuf2, 2000U); });

                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    const std::array<std::uint8_t, 8> msg1{'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H'};
                    const std::array<std::uint8_t, 8> msg2{'1', '2', '3', '4', '5', '6', '7', '8'};
                    DWORD written = 0U;
                    OVERLAPPED sov1{};
                    sov1.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                    (void)WriteFile(server.handle, msg1.data(), 8U, &written, &sov1);
                    (void)GetOverlappedResult(server.handle, &sov1, &written, TRUE);
                    CloseHandle(sov1.hEvent);

                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    OVERLAPPED sov2{};
                    sov2.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                    (void)WriteFile(server.handle, msg2.data(), 8U, &written, &sov2);
                    (void)GetOverlappedResult(server.handle, &sov2, &written, TRUE);
                    CloseHandle(sov2.hEvent);

                    rt1.join();
                    rt2.join();
                    CHECK(r1.status == openport2::detail::PipeReadStatus::Ok);
                    CHECK(r2.status == openport2::detail::PipeReadStatus::Ok);
                    CHECK(r1.bytes_read + r2.bytes_read == 16U);

                    // Concurrent writes
                    const std::array<std::uint8_t, 16> wbuf1{};
                    const std::array<std::uint8_t, 16> wbuf2{};
                    openport2::Status w1;
                    openport2::Status w2;
                    std::thread wt1([&] { w1 = pipe->write_all(wbuf1); });
                    std::thread wt2([&] { w2 = pipe->write_all(wbuf2); });

                    std::array<std::uint8_t, 32> sink{};
                    std::size_t total_rx = 0U;
                    while (total_rx < 32U) {
                        OVERLAPPED rov{};
                        rov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                        DWORD got = 0U;
                        const BOOL ok = ReadFile(
                            server.handle,
                            sink.data() + total_rx,
                            static_cast<DWORD>(32U - total_rx),
                            &got,
                            &rov);
                        if (ok == FALSE && GetLastError() == ERROR_IO_PENDING) {
                            (void)GetOverlappedResult(server.handle, &rov, &got, TRUE);
                        }
                        CloseHandle(rov.hEvent);
                        if (got == 0U) {
                            break;
                        }
                        total_rx += static_cast<std::size_t>(got);
                    }
                    wt1.join();
                    wt2.join();
                    CHECK(w1.ok());
                    CHECK(w2.ok());
                    CHECK(total_rx == 32U);

                    pipe->close();
                }
            }
        }
    }
}

void test_audit_02_operation_aborted_maps_to_disconnected() {
    const auto payload = as_bytes("ati\r\n");

    // 1. WinOverlappedFilePipe immediate WriteFile/ReadFile ERROR_OPERATION_ABORTED & unplug overlapped 995
    {
        MockFileIoState state;
        const ScopedMockFileIo guard(state);

        HANDLE dummy_handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(dummy_handle != nullptr);
        auto pipe = w32::make_overlapped_file_pipe(
            dummy_handle,
            w32::kSerialMaxWriteChunk,
            true,
            make_mock_file_io_ops());
        CHECK(pipe != nullptr);
        if (pipe) {
            state.write_ret = FALSE;
            state.write_err = ERROR_OPERATION_ABORTED;
            CHECK(pipe->write_all(payload).err == openport2::Err::Disconnected);

            state.read_ret = FALSE;
            state.read_err = ERROR_OPERATION_ABORTED;
            std::array<std::uint8_t, 16> buf{};
            CHECK(pipe->read_some(buf, 50U).status ==
                  openport2::detail::PipeReadStatus::Disconnected);

            // Overlapped ReadFile completing with ERROR_OPERATION_ABORTED while closed_ == false (unplug)
            state.read_ret = FALSE;
            state.read_err = ERROR_IO_PENDING;
            state.wait_return = WAIT_OBJECT_0 + 1U;
            state.last_read_buf = nullptr;
            state.write_ov_ret = FALSE;
            state.write_ov_err = ERROR_OPERATION_ABORTED;
            auto ops = make_mock_file_io_ops();
            ops.get_overlapped_result = [](HANDLE, LPOVERLAPPED, LPDWORD transferred, BOOL) -> BOOL {
                if (transferred != nullptr) {
                    *transferred = 0U;
                }
                SetLastError(ERROR_OPERATION_ABORTED);
                return FALSE;
            };
            pipe->close();

            HANDLE dummy_handle2 = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            CHECK(dummy_handle2 != nullptr);
            auto unplug_pipe = w32::make_overlapped_file_pipe(
                dummy_handle2,
                w32::kSerialMaxWriteChunk,
                true,
                ops);
            CHECK(unplug_pipe != nullptr);
            if (unplug_pipe) {
                CHECK(unplug_pipe->read_some(buf, 50U).status ==
                      openport2::detail::PipeReadStatus::Disconnected);
                unplug_pipe->close();
            }
        }
    }

    // 2. WinUsbPipe immediate WritePipe ERROR_OPERATION_ABORTED -> Err::Disconnected
    {
        MockWinUsbState state;
        state.next_write_action.sync_complete = false;
        state.next_write_action.immediate_error = ERROR_OPERATION_ABORTED;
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
            CHECK(pipe->write_all(payload).err == openport2::Err::Disconnected);
            pipe->close();
        }
    }
}

void test_audit_03_winusb_pump_classifies_ioerror_vs_disconnected() {
    // Non-disconnect ERROR_CRC (23) -> PipeReadStatus::IoError
    {
        MockWinUsbState state;
        state.read_call_script[0U] =
            MockReadAction{false, {}, true, ERROR_SUCCESS, ERROR_CRC};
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
            std::array<std::uint8_t, 32> buf{};
            const auto res = pipe->read_some(buf, 1000U);
            CHECK(res.status == openport2::detail::PipeReadStatus::IoError);
            CHECK(res.detail.find("23") != std::string::npos);
            pipe->close();
        }
    }

    // Disconnect ERROR_DEVICE_NOT_CONNECTED (1167) -> PipeReadStatus::Disconnected
    {
        MockWinUsbState state;
        state.read_call_script[0U] =
            MockReadAction{false, {}, true, ERROR_SUCCESS, ERROR_DEVICE_NOT_CONNECTED};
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
            std::array<std::uint8_t, 32> buf{};
            const auto res = pipe->read_some(buf, 1000U);
            CHECK(res.status == openport2::detail::PipeReadStatus::Disconnected);
            pipe->close();
        }
    }
}

void test_audit_04_winusb_read_some_after_close_discards_stale_ring() {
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
    CHECK(state.complete_slot(0U, "STALE_DATA"));
    CHECK(state.wait_for_read_submits(w32::kWinUsbReadSlots + 1U, 1000U));

    pipe->close();

    std::array<std::uint8_t, 32> buf{};
    const auto res = pipe->read_some(buf, 0U);
    CHECK(res.status == openport2::detail::PipeReadStatus::Disconnected);
    CHECK(res.bytes_read == 0U);
}

void test_audit_05_write_all_stops_chunks_after_concurrent_close() {
    ConcurrentWinUsbWriteState state;
    state.trigger_close_on_first_write = true;
    g_conc_winusb = &state;

    w32::WinUsbApi api;
    api.free_iface = &conc_winusb_free;
    api.abort_pipe = &conc_winusb_abort;
    api.read_pipe = &conc_winusb_read;
    api.write_pipe = &conc_winusb_write;
    api.get_overlapped_result = &conc_winusb_get_ov;

    auto pipe = w32::make_winusb_pipe(
        std::move(api),
        nullptr,
        fake_iface_handle(),
        nullptr,
        fake_iface_handle(),
        default_test_endpoints(),
        false);
    CHECK(pipe != nullptr);
    if (pipe) {
        state.pipe_to_close = pipe.get();
        std::vector<std::uint8_t> payload(1024U, 0x55U); // 4 chunks of 256B
        const auto st = pipe->write_all(payload);
        if (state.closer_thread.joinable()) {
            state.closer_thread.join();
        }
        CHECK(st.err == openport2::Err::Disconnected);
        CHECK(state.total_writes == 1);
    }
    g_conc_winusb = nullptr;
}

void test_audit_06_wait_failure_preserves_get_last_error() {
    w32::WinFileIoOps ops{};
    ops.write_file = [](HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED) -> BOOL {
        SetLastError(ERROR_IO_PENDING);
        return FALSE;
    };
    ops.read_file = [](HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED) -> BOOL {
        SetLastError(ERROR_IO_PENDING);
        return FALSE;
    };
    ops.wait_for_multiple_objects = [](DWORD, const HANDLE*, BOOL, DWORD) -> DWORD {
        SetLastError(ERROR_INVALID_HANDLE);
        return WAIT_FAILED;
    };
    ops.cancel_io_ex = [](HANDLE, LPOVERLAPPED) -> BOOL {
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    };
    ops.get_overlapped_result = [](HANDLE, LPOVERLAPPED, LPDWORD transferred, BOOL) -> BOOL {
        if (transferred != nullptr) {
            *transferred = 0U;
        }
        SetLastError(ERROR_OPERATION_ABORTED);
        return FALSE;
    };

    HANDLE dummy_handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CHECK(dummy_handle != nullptr);
    auto pipe = w32::make_overlapped_file_pipe(
        dummy_handle,
        w32::kDirectMaxWriteChunk,
        false,
        ops);
    CHECK(pipe != nullptr);
    if (!pipe) {
        return;
    }

    const auto payload = as_bytes("ati\r\n");
    const auto wr = pipe->write_all(payload);
    CHECK(wr.err == openport2::Err::IoError);
    CHECK(wr.detail.find("Win32 error 6") != std::string::npos);

    std::array<std::uint8_t, 16> buf{};
    const auto rd = pipe->read_some(buf, 100U);
    CHECK(rd.status == openport2::detail::PipeReadStatus::IoError);
    CHECK(rd.detail.find("Win32 error 6") != std::string::npos);

    pipe->close();
}

void test_audit_07_scoped_handle_self_reset() {
    openport2::detail::win32::ScopedHandle h(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    CHECK(h.valid());
    const HANDLE orig = h.handle;
    h.reset(orig);
    CHECK(h.valid());
    CHECK(h.handle == orig);
    CHECK(SetEvent(h.handle) != FALSE);
    h.reset();
    CHECK(!h.valid());
}

void test_audit_08_winusb_api_reload_and_unload_cleanup() {
    const bool loaded_before = (GetModuleHandleW(L"winusb.dll") != nullptr);
    w32::WinUsbApi api;
    if (!api.load()) {
        // System has no System32\winusb.dll; verify partial/failed load leaves clean null pointers.
        CHECK(api.module == nullptr);
        CHECK(api.initialize == nullptr);
        return;
    }
    CHECK(api.load());
    api.unload();
    CHECK(api.module == nullptr);
    CHECK(api.initialize == nullptr);
    CHECK(api.free_iface == nullptr);
    CHECK(api.get_associated_interface == nullptr);
    CHECK(api.query_interface_settings == nullptr);
    CHECK(api.query_pipe == nullptr);
    CHECK(api.set_pipe_policy == nullptr);
    CHECK(api.read_pipe == nullptr);
    CHECK(api.write_pipe == nullptr);
    CHECK(api.reset_pipe == nullptr);
    CHECK(api.abort_pipe == nullptr);
    CHECK(api.get_overlapped_result == nullptr);
    if (!loaded_before) {
        CHECK(GetModuleHandleW(L"winusb.dll") == nullptr);
    }
}

void test_audit_09_read_some_clamps_buffer_size_above_maxdword() {
    static DWORD g_observed_read_len = 0U;
    g_observed_read_len = 0U;

    w32::WinFileIoOps ops{};
    ops.write_file = &mock_write_file;
    ops.read_file = [](HANDLE, LPVOID, DWORD len, LPDWORD bytes_read, LPOVERLAPPED) -> BOOL {
        g_observed_read_len = len;
        if (bytes_read != nullptr) {
            *bytes_read = 1U;
        }
        return TRUE;
    };
    ops.get_overlapped_result = &mock_file_get_overlapped_result;
    ops.wait_for_multiple_objects = &mock_wait_for_multiple_objects;
    ops.cancel_io_ex = &mock_cancel_io_ex;

    // Serial mode clamps caller buffer directly to DWORD::max().
    {
        HANDLE dummy_handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(dummy_handle != nullptr);
        auto pipe = w32::make_overlapped_file_pipe(
            dummy_handle,
            w32::kSerialMaxWriteChunk,
            true,
            ops);
        CHECK(pipe != nullptr);
        if (pipe) {
            std::uint8_t dummy_byte = 0U;
            const std::size_t huge_size =
                static_cast<std::size_t>(std::numeric_limits<DWORD>::max()) + 1U;
            const auto res = pipe->read_some(std::span<std::uint8_t>(&dummy_byte, huge_size), 10U);
            CHECK(res.status == openport2::detail::PipeReadStatus::Ok);
            CHECK(g_observed_read_len == std::numeric_limits<DWORD>::max());
            pipe->close();
        }
    }

    // Direct mode reads into its fixed internal buffer (kDirectReadBufferBytes).
    {
        g_observed_read_len = 0U;
        HANDLE dummy_handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(dummy_handle != nullptr);
        auto pipe = w32::make_overlapped_file_pipe(
            dummy_handle,
            w32::kDirectMaxWriteChunk,
            false,
            ops);
        CHECK(pipe != nullptr);
        if (pipe) {
            std::uint8_t dummy_byte = 0U;
            const std::size_t huge_size =
                static_cast<std::size_t>(std::numeric_limits<DWORD>::max()) + 1U;
            const auto res = pipe->read_some(std::span<std::uint8_t>(&dummy_byte, huge_size), 10U);
            CHECK(res.status == openport2::detail::PipeReadStatus::Ok);
            CHECK(g_observed_read_len == static_cast<DWORD>(w32::kDirectReadBufferBytes));
            pipe->close();
        }
    }
}

void test_direct_read_keeps_irp_armed_across_timeouts_and_drains_on_close() {
    struct DirectReadMock {
        int read_submits = 0;
        int cancel_calls = 0;
        int wait_calls = 0;
        int ov_drain_calls = 0;
        LPVOID armed_buf = nullptr;
        LPOVERLAPPED armed_ov = nullptr;
        bool ready_to_deliver = false;
        std::string payload;
    };
    static DirectReadMock* g_direct_mock = nullptr;

    DirectReadMock mock;
    g_direct_mock = &mock;

    w32::WinFileIoOps ops{};
    ops.write_file = &mock_write_file;
    ops.read_file = [](HANDLE, LPVOID buf, DWORD, LPDWORD, LPOVERLAPPED ov) -> BOOL {
        ++g_direct_mock->read_submits;
        g_direct_mock->armed_buf = buf;
        g_direct_mock->armed_ov = ov;
        SetLastError(ERROR_IO_PENDING);
        return FALSE;
    };
    ops.wait_for_multiple_objects = [](DWORD, const HANDLE*, BOOL, DWORD) -> DWORD {
        ++g_direct_mock->wait_calls;
        if (!g_direct_mock->ready_to_deliver) {
            return WAIT_TIMEOUT;
        }
        return WAIT_OBJECT_0 + 1U;
    };
    ops.cancel_io_ex = [](HANDLE, LPOVERLAPPED) -> BOOL {
        ++g_direct_mock->cancel_calls;
        return TRUE;
    };
    ops.get_overlapped_result = [](HANDLE, LPOVERLAPPED ov, LPDWORD transferred, BOOL wait) -> BOOL {
        if (wait != FALSE) {
            ++g_direct_mock->ov_drain_calls;
            if (transferred != nullptr) {
                *transferred = 0U;
            }
            SetLastError(ERROR_OPERATION_ABORTED);
            return FALSE;
        }
        if (ov == g_direct_mock->armed_ov && g_direct_mock->ready_to_deliver) {
            const std::size_t n = g_direct_mock->payload.size();
            if (n > 0U && g_direct_mock->armed_buf != nullptr) {
                std::memcpy(g_direct_mock->armed_buf, g_direct_mock->payload.data(), n);
            }
            if (transferred != nullptr) {
                *transferred = static_cast<DWORD>(n);
            }
            return TRUE;
        }
        SetLastError(ERROR_IO_INCOMPLETE);
        return FALSE;
    };

    HANDLE dummy_handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CHECK(dummy_handle != nullptr);
    auto pipe = w32::make_overlapped_file_pipe(
        dummy_handle,
        w32::kDirectMaxWriteChunk,
        false,
        ops);
    CHECK(pipe != nullptr);
    if (pipe) {
        std::array<std::uint8_t, 4> small_buf{};

        // Three consecutive idle timeouts must keep the same IRP armed with zero CancelIoEx calls.
        for (int i = 0; i < 3; ++i) {
            const auto res = pipe->read_some(small_buf, 10U);
            CHECK(res.status == openport2::detail::PipeReadStatus::Timeout);
        }
        CHECK(mock.read_submits == 1);
        CHECK(mock.cancel_calls == 0);
        CHECK(mock.wait_calls == 3);

        // When data arrives larger than small_buf (10 bytes > 4 bytes), overflow is buffered cleanly.
        mock.payload = "0123456789";
        mock.ready_to_deliver = true;

        std::string collected;
        while (collected.size() < mock.payload.size()) {
            const auto res = pipe->read_some(small_buf, 10U);
            CHECK(res.status == openport2::detail::PipeReadStatus::Ok);
            for (std::size_t i = 0U; i < res.bytes_read; ++i) {
                collected.push_back(static_cast<char>(small_buf[i]));
            }
        }
        CHECK(collected == "0123456789");
        CHECK(mock.read_submits == 1);
        CHECK(mock.cancel_calls == 0);

        // Next idle poll arms a second ReadFile IRP; close() must cancel and drain it cleanly.
        mock.ready_to_deliver = false;
        CHECK(pipe->read_some(small_buf, 10U).status == openport2::detail::PipeReadStatus::Timeout);
        CHECK(mock.read_submits == 2);
        CHECK(mock.cancel_calls == 0);

        pipe->close();
        CHECK(mock.cancel_calls >= 1);
        CHECK(mock.ov_drain_calls == 1);
    }
    g_direct_mock = nullptr;
}

void test_audit_10_discovery_helpers_code48_instid_and_detail_path() {
    // Code 1, 10, 19, 28, 39, 48 (CM_PROB_DRIVER_BLOCKED), 52 -> DriverBlocked
    CHECK(w32::is_blocked_driver_problem(1U));
    CHECK(w32::is_blocked_driver_problem(10U));
    CHECK(w32::is_blocked_driver_problem(19U));
    CHECK(w32::is_blocked_driver_problem(28U));
    CHECK(w32::is_blocked_driver_problem(39U));
    CHECK(w32::is_blocked_driver_problem(48U));
    CHECK(w32::is_blocked_driver_problem(52U));
    CHECK(!w32::is_blocked_driver_problem(0U));
    CHECK(!w32::is_blocked_driver_problem(22U));
    CHECK(!w32::is_blocked_driver_problem(43U));
    CHECK(!w32::is_blocked_driver_problem(45U));

    // Empty instance IDs must never match
    CHECK(!w32::devnode_instance_ids_match("", ""));
    CHECK(!w32::devnode_instance_ids_match("", "USB\\VID_0403&PID_CC4D\\01"));
    CHECK(!w32::devnode_instance_ids_match("USB\\VID_0403&PID_CC4D\\01", ""));
    CHECK(w32::devnode_instance_ids_match("USB\\VID_0403&PID_CC4D\\01", "usb\\vid_0403&pid_cc4d\\01"));
    CHECK(!w32::devnode_instance_ids_match("USB\\VID_0403&PID_CC4D\\01", "USB\\VID_0403&PID_CC4D\\02"));

    // Undersized detail buffers must be rejected cleanly
    const std::vector<std::uint8_t> small_buf(sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) - 1U, 0U);
    CHECK(!w32::extract_interface_detail_path({}).has_value());
    CHECK(!w32::extract_interface_detail_path(small_buf).has_value());

    // Valid NUL-terminated detail buffer
    constexpr std::size_t kPathOff = offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_W, DevicePath);
    const std::wstring sample = L"\\\\?\\usb#vid_0403&pid_cc4d";
    std::vector<std::uint8_t> valid_buf(kPathOff + (sample.size() + 1U) * sizeof(wchar_t), 0U);
    std::memcpy(valid_buf.data() + kPathOff, sample.data(), sample.size() * sizeof(wchar_t));
    const auto extracted = w32::extract_interface_detail_path(valid_buf);
    CHECK(extracted.has_value() && *extracted == sample);

    // Unterminated detail buffer must not over-read
    std::vector<std::uint8_t> unterminated_buf(kPathOff + sample.size() * sizeof(wchar_t), 0U);
    std::memcpy(unterminated_buf.data() + kPathOff, sample.data(), sample.size() * sizeof(wchar_t));
    const auto extracted_unterm = w32::extract_interface_detail_path(unterminated_buf);
    CHECK(extracted_unterm.has_value() && *extracted_unterm == sample);

    // Empty DevicePath string is rejected
    const std::vector<std::uint8_t> empty_path_buf(sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W), 0U);
    CHECK(!w32::extract_interface_detail_path(empty_path_buf).has_value());
}

void test_audit_11_winusb_rtc_init_fails_when_pump_dies_on_startup() {
    // 1. Pump dies immediately with ERROR_GEN_FAILURE (disconnect) while RTC write succeeds
    {
        MockWinUsbState state;
        state.next_write_action.sync_complete = true;
        state.next_write_action.use_requested_len_for_ov = true;
        state.read_call_script[0U] =
            MockReadAction{false, {}, true, ERROR_SUCCESS, ERROR_GEN_FAILURE};
        const ScopedMockWinUsb guard(state);

        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st = w32::make_winusb_pipe_and_init_rtc(
            make_mock_winusb_api(),
            nullptr,
            fake_iface_handle(),
            nullptr,
            fake_iface_handle(),
            default_test_endpoints(),
            pipe);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::Disconnected);
        CHECK(pipe == nullptr);
    }

    // 2. Pump dies immediately with ERROR_CRC (IoError) while RTC write succeeds
    {
        MockWinUsbState state;
        state.next_write_action.sync_complete = true;
        state.next_write_action.use_requested_len_for_ov = true;
        state.read_call_script[0U] =
            MockReadAction{false, {}, true, ERROR_SUCCESS, ERROR_CRC};
        const ScopedMockWinUsb guard(state);

        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st = w32::make_winusb_pipe_and_init_rtc(
            make_mock_winusb_api(),
            nullptr,
            fake_iface_handle(),
            nullptr,
            fake_iface_handle(),
            default_test_endpoints(),
            pipe);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::IoError);
        CHECK(pipe == nullptr);
    }
}

void test_direct_read_io_incomplete_resets_event_no_spin() {
    struct IncompleteMock {
        int ov_calls = 0;
        bool complete_on_second_check = false;
        LPVOID armed_buf = nullptr;
    };
    static IncompleteMock* g_inc_mock = nullptr;

    // 1. Spurious manual-reset event signal with ERROR_IO_INCOMPLETE does not tight-spin.
    {
        IncompleteMock mock;
        g_inc_mock = &mock;

        w32::WinFileIoOps ops = w32::default_win_file_io_ops();
        ops.read_file = [](HANDLE, LPVOID buf, DWORD, LPDWORD, LPOVERLAPPED ov) -> BOOL {
            g_inc_mock->armed_buf = buf;
            if (ov != nullptr && ov->hEvent != nullptr) {
                // Leave manual-reset read_event_ signaled while returning ERROR_IO_PENDING.
                SetEvent(ov->hEvent);
            }
            SetLastError(ERROR_IO_PENDING);
            return FALSE;
        };
        ops.cancel_io_ex = [](HANDLE, LPOVERLAPPED) -> BOOL { return TRUE; };
        ops.get_overlapped_result = [](HANDLE, LPOVERLAPPED, LPDWORD transferred, BOOL wait) -> BOOL {
            if (wait != FALSE) {
                if (transferred != nullptr) {
                    *transferred = 0U;
                }
                SetLastError(ERROR_OPERATION_ABORTED);
                return FALSE;
            }
            ++g_inc_mock->ov_calls;
            SetLastError(ERROR_IO_INCOMPLETE);
            return FALSE;
        };

        HANDLE dummy_handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(dummy_handle != nullptr);
        auto pipe = w32::make_overlapped_file_pipe(
            dummy_handle,
            w32::kDirectMaxWriteChunk,
            false,
            ops);
        CHECK(pipe != nullptr);
        if (pipe) {
            std::array<std::uint8_t, 16> buf{};
            const auto t0 = std::chrono::steady_clock::now();
            const auto res = pipe->read_some(buf, 25U);
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - t0)
                                        .count();
            CHECK(res.status == openport2::detail::PipeReadStatus::Timeout);
            CHECK(mock.ov_calls <= 4);
            CHECK(elapsed_ms >= 15);
            pipe->close();
        }
        g_inc_mock = nullptr;
    }

    // 2. Completion arriving right before ResetEvent is captured on the post-reset re-check.
    {
        IncompleteMock mock;
        mock.complete_on_second_check = true;
        g_inc_mock = &mock;

        w32::WinFileIoOps ops = w32::default_win_file_io_ops();
        ops.read_file = [](HANDLE, LPVOID buf, DWORD, LPDWORD, LPOVERLAPPED ov) -> BOOL {
            g_inc_mock->armed_buf = buf;
            if (ov != nullptr && ov->hEvent != nullptr) {
                SetEvent(ov->hEvent);
            }
            SetLastError(ERROR_IO_PENDING);
            return FALSE;
        };
        ops.cancel_io_ex = [](HANDLE, LPOVERLAPPED) -> BOOL { return TRUE; };
        ops.get_overlapped_result = [](HANDLE, LPOVERLAPPED, LPDWORD transferred, BOOL wait) -> BOOL {
            if (wait != FALSE) {
                if (transferred != nullptr) {
                    *transferred = 0U;
                }
                SetLastError(ERROR_OPERATION_ABORTED);
                return FALSE;
            }
            ++g_inc_mock->ov_calls;
            if (g_inc_mock->complete_on_second_check && g_inc_mock->ov_calls == 2) {
                if (g_inc_mock->armed_buf != nullptr) {
                    std::memcpy(g_inc_mock->armed_buf, "OK", 2U);
                }
                if (transferred != nullptr) {
                    *transferred = 2U;
                }
                return TRUE;
            }
            SetLastError(ERROR_IO_INCOMPLETE);
            return FALSE;
        };

        HANDLE dummy_handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(dummy_handle != nullptr);
        auto pipe = w32::make_overlapped_file_pipe(
            dummy_handle,
            w32::kDirectMaxWriteChunk,
            false,
            ops);
        CHECK(pipe != nullptr);
        if (pipe) {
            std::array<std::uint8_t, 16> buf{};
            const auto res = pipe->read_some(buf, 50U);
            CHECK(res.status == openport2::detail::PipeReadStatus::Ok);
            CHECK(res.bytes_read == 2U);
            CHECK(buf[0] == 'O' && buf[1] == 'K');
            CHECK(mock.ov_calls == 2);
            pipe->close();
        }
        g_inc_mock = nullptr;
    }
}

void test_direct_read_zero_byte_completion_respects_timeout() {
    // 1. Synchronous 0-byte ReadFile completion waits until timeout_ms instead of returning instantly.
    {
        w32::WinFileIoOps ops = make_mock_file_io_ops();
        ops.read_file = [](HANDLE, LPVOID, DWORD, LPDWORD bytes_read, LPOVERLAPPED) -> BOOL {
            if (bytes_read != nullptr) {
                *bytes_read = 0U;
            }
            return TRUE;
        };

        HANDLE dummy_handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(dummy_handle != nullptr);
        auto pipe = w32::make_overlapped_file_pipe(
            dummy_handle,
            w32::kDirectMaxWriteChunk,
            false,
            ops);
        CHECK(pipe != nullptr);
        if (pipe) {
            std::array<std::uint8_t, 16> buf{};
            const auto t0 = std::chrono::steady_clock::now();
            const auto res = pipe->read_some(buf, 30U);
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - t0)
                                        .count();
            CHECK(res.status == openport2::detail::PipeReadStatus::Timeout);
            CHECK(elapsed_ms >= 20);
            pipe->close();
        }
    }

    // 2. Overlapped 0-byte GetOverlappedResult completion also respects timeout_ms.
    {
        w32::WinFileIoOps ops = make_mock_file_io_ops();
        ops.read_file = [](HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED) -> BOOL {
            SetLastError(ERROR_IO_PENDING);
            return FALSE;
        };
        ops.wait_for_multiple_objects = [](DWORD, const HANDLE*, BOOL, DWORD) -> DWORD {
            return WAIT_OBJECT_0 + 1U;
        };
        ops.get_overlapped_result = [](HANDLE, LPOVERLAPPED, LPDWORD transferred, BOOL) -> BOOL {
            if (transferred != nullptr) {
                *transferred = 0U;
            }
            return TRUE;
        };

        HANDLE dummy_handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(dummy_handle != nullptr);
        auto pipe = w32::make_overlapped_file_pipe(
            dummy_handle,
            w32::kDirectMaxWriteChunk,
            false,
            ops);
        CHECK(pipe != nullptr);
        if (pipe) {
            std::array<std::uint8_t, 16> buf{};
            const auto t0 = std::chrono::steady_clock::now();
            const auto res = pipe->read_some(buf, 30U);
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - t0)
                                        .count();
            CHECK(res.status == openport2::detail::PipeReadStatus::Timeout);
            CHECK(elapsed_ms >= 20);
            pipe->close();
        }
    }
}

void test_direct_read_recovers_after_issuing_thread_exit_995() {
    const std::wstring pipe_name =
        L"\\\\.\\pipe\\openport2_thread_exit_995_" + std::to_wstring(GetCurrentProcessId()) +
        L"_" + std::to_wstring(GetTickCount64());

    openport2::detail::win32::ScopedHandle server(CreateNamedPipeW(
        pipe_name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        1U,
        4096U,
        4096U,
        0U,
        nullptr));
    CHECK(server.valid());
    if (!server.valid()) {
        return;
    }

    openport2::detail::win32::ScopedHandle connect_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    CHECK(connect_ev.valid());
    OVERLAPPED connect_ov{};
    connect_ov.hEvent = connect_ev.handle;
    const BOOL conn_ok = ConnectNamedPipe(server.handle, &connect_ov);
    const DWORD conn_err = conn_ok == FALSE ? GetLastError() : ERROR_SUCCESS;
    CHECK(conn_ok != FALSE || conn_err == ERROR_IO_PENDING || conn_err == ERROR_PIPE_CONNECTED);

    HANDLE client = CreateFileW(
        pipe_name.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0U,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED,
        nullptr);
    CHECK(openport2::detail::win32::is_valid_handle(client));
    if (!openport2::detail::win32::is_valid_handle(client)) {
        return;
    }

    if (conn_ok == FALSE && conn_err == ERROR_IO_PENDING) {
        DWORD unused = 0U;
        CHECK(GetOverlappedResult(server.handle, &connect_ov, &unused, TRUE) != FALSE);
    }

    auto pipe = w32::make_overlapped_file_pipe(
        client,
        w32::kDirectMaxWriteChunk,
        false,
        w32::default_win_file_io_ops());
    CHECK(pipe != nullptr);
    if (!pipe) {
        return;
    }

    // Thread A arms the persistent direct-mode ReadFile IRP, times out, and exits.
    // Windows aborts Thread A's pending IRP with ERROR_OPERATION_ABORTED (995).
    std::thread thread_a([&] {
        std::array<std::uint8_t, 32> buf{};
        const auto res = pipe->read_some(buf, 20U);
        CHECK(res.status == openport2::detail::PipeReadStatus::Timeout);
    });
    thread_a.join();

    // Server sends peer data over the still-healthy named pipe.
    constexpr std::string_view kPayload = "HELLO_AFTER_995";
    openport2::detail::win32::ScopedHandle write_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    OVERLAPPED write_ov{};
    write_ov.hEvent = write_ev.handle;
    DWORD written = 0U;
    const BOOL wr_ok = WriteFile(
        server.handle,
        kPayload.data(),
        static_cast<DWORD>(kPayload.size()),
        &written,
        &write_ov);
    if (wr_ok == FALSE) {
        CHECK(GetLastError() == ERROR_IO_PENDING);
        CHECK(GetOverlappedResult(server.handle, &write_ov, &written, TRUE) != FALSE);
    }
    CHECK(written == static_cast<DWORD>(kPayload.size()));

    // Thread B must recover from the thread-exit 995 once and deliver the peer data.
    const std::string got = read_exact(*pipe, kPayload.size(), 1000U);
    CHECK(got == kPayload);

    pipe->close();
}

void test_winusb_initialize_busy_and_access_denied_map_to_busy() {
    static DWORD g_init_err = ERROR_SUCCESS;

    auto make_failing_init_api = []() {
        w32::WinUsbApi api = make_mock_winusb_api();
        api.initialize = [](HANDLE, w32::WinUsbInterfaceHandle*) -> BOOL {
            SetLastError(g_init_err);
            return FALSE;
        };
        return api;
    };

    // 1. ERROR_BUSY (170, STATUS_DEVICE_BUSY from winusb.sys) -> Err::Busy
    {
        g_init_err = ERROR_BUSY;
        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st = w32::open_winusb_pipe_with_api(
            make_failing_init_api(),
            nullptr,
            "OpenPort 2.0 (WinUSB)",
            pipe);
        CHECK(st.err == openport2::Err::Busy);
        CHECK(pipe == nullptr);
        CHECK(st.detail.find("170") != std::string::npos);
        CHECK(st.detail.find("OpenPort 2.0 (WinUSB)") != std::string::npos);
        CHECK(!st.guidance.empty());
    }

    // 2. ERROR_ACCESS_DENIED (5) -> Err::Busy
    {
        g_init_err = ERROR_ACCESS_DENIED;
        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st = w32::open_winusb_pipe_with_api(
            make_failing_init_api(),
            nullptr,
            "OpenPort 2.0 (WinUSB)",
            pipe);
        CHECK(st.err == openport2::Err::Busy);
        CHECK(pipe == nullptr);
        CHECK(st.detail.find("5") != std::string::npos);
        CHECK(!st.guidance.empty());
    }

    // 3. ERROR_SHARING_VIOLATION (32) -> Err::Busy
    {
        g_init_err = ERROR_SHARING_VIOLATION;
        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st = w32::open_winusb_pipe_with_api(
            make_failing_init_api(),
            nullptr,
            "OpenPort 2.0 (WinUSB)",
            pipe);
        CHECK(st.err == openport2::Err::Busy);
        CHECK(pipe == nullptr);
    }

    // 4. ERROR_DEVICE_NOT_CONNECTED (1167) -> Err::NotFound
    {
        g_init_err = ERROR_DEVICE_NOT_CONNECTED;
        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st = w32::open_winusb_pipe_with_api(
            make_failing_init_api(),
            nullptr,
            "OpenPort 2.0 (WinUSB)",
            pipe);
        CHECK(st.err == openport2::Err::NotFound);
        CHECK(pipe == nullptr);
    }

    // 5. Other Win32 errors preserve "WinUsb_Initialize failed" detail as Err::IoError.
    {
        g_init_err = ERROR_GEN_FAILURE;
        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st = w32::open_winusb_pipe_with_api(
            make_failing_init_api(),
            nullptr,
            "OpenPort 2.0 (WinUSB)",
            pipe);
        CHECK(st.err == openport2::Err::IoError);
        CHECK(st.detail.find("WinUsb_Initialize failed") != std::string::npos);
        CHECK(st.detail.find("31") != std::string::npos);
        CHECK(pipe == nullptr);
    }
}

void test_remediation_01_winusb_ring_overflow_errors_without_splicing() {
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

    // Packet 0: 64 bytes -> read 12 bytes, leaving 52 bytes unread in ring.
    const std::string pkt0 = std::string("PREFIX_12345") + std::string(52U, 'A');
    CHECK(state.complete_slot(0U, pkt0));
    CHECK(state.wait_for_read_submits(w32::kWinUsbReadSlots + 1U, 1000U));
    CHECK(read_exact(*pipe, 12U, 1000U) == "PREFIX_12345");

    // Fill 255 more 64-byte packets: 52 + 255*64 = 16372 bytes (12 bytes free in 16384-byte ring).
    const std::string filler(64U, 'B');
    for (std::size_t k = 1U; k <= 255U; ++k) {
        CHECK(state.complete_slot(k % w32::kWinUsbReadSlots, filler));
        CHECK(state.wait_for_read_submits(w32::kWinUsbReadSlots + k + 1U, 1000U));
    }

    // Make slot drain slow so we also prove read_some surfaces IoError immediately via pump_failed_.
    {
        std::lock_guard<std::mutex> lock(state.mu);
        state.drain_sleep_ms = 25U;
    }

    // Packet 256 (64 bytes > 12 bytes free) triggers overflow.
    const std::string overflow_pkt(64U, 'C');
    CHECK(state.complete_slot(256U % w32::kWinUsbReadSlots, overflow_pkt));

    // Wait until the pump detects overflow and enters teardown (before slow drain finishes).
    {
        std::unique_lock<std::mutex> lock(state.mu);
        const bool entered_abort = state.cv.wait_for(
            lock,
            std::chrono::milliseconds(1000),
            [&] { return state.abort_entered.load(std::memory_order_acquire); });
        CHECK(entered_abort);
    }

    std::array<std::uint8_t, 64> buf{};
    const auto res = pipe->read_some(buf, 1000U);
    CHECK(res.status == openport2::detail::PipeReadStatus::IoError);
    CHECK(res.bytes_read == 0U);
    CHECK(res.detail.find("overflowed") != std::string::npos);

    // Subsequent immediate poll also returns IoError with zero spliced bytes.
    const auto res2 = pipe->read_some(buf, 0U);
    CHECK(res2.status == openport2::detail::PipeReadStatus::IoError);
    CHECK(res2.bytes_read == 0U);

    pipe->close();
}

void test_remediation_10_openport_interface_service_routing() {
    CHECK(!w32::classify_openport_interface_service(std::nullopt).has_value());
    CHECK(!w32::classify_openport_interface_service(std::string_view{}).has_value());

    const auto winusb_lower = w32::classify_openport_interface_service(std::string_view{"winusb"});
    CHECK(winusb_lower.has_value() && *winusb_lower == w32::OpenPortInterfaceRoute::WinUsb);

    const auto winusb_mixed = w32::classify_openport_interface_service(std::string_view{"WinUSB"});
    CHECK(winusb_mixed.has_value() && *winusb_mixed == w32::OpenPortInterfaceRoute::WinUsb);

    const auto direct_openport =
        w32::classify_openport_interface_service(std::string_view{"openport"});
    CHECK(direct_openport.has_value() && *direct_openport == w32::OpenPortInterfaceRoute::Direct);

    const auto direct_op20 = w32::classify_openport_interface_service(std::string_view{"op20drv"});
    CHECK(direct_op20.has_value() && *direct_op20 == w32::OpenPortInterfaceRoute::Direct);
}

void test_remediation_m4_vid_pid_device_id_segment_only() {
    // Valid standard & composite device instance IDs
    CHECK(w32::contains_openport_vid_pid("USB\\VID_0403&PID_CC4D\\TI123456"));
    CHECK(w32::contains_openport_vid_pid("usb\\vid_0403&pid_cc4c\\0001"));
    CHECK(w32::contains_openport_vid_pid("USB\\VID_0403&PID_CC4D&MI_00\\6&123456&0&0000"));
    CHECK(w32::contains_openport_vid_pid("USB\\VID_0403&PID_CC4C&MI_01\\6&abcdef&0&0001"));

    // Valid ';'-joined SPDRP_HARDWAREID entries (single backslash)
    CHECK(w32::contains_openport_vid_pid(
        "USB\\VID_0403&PID_CC4D&REV_0600;USB\\VID_0403&PID_CC4D"));
    CHECK(w32::contains_openport_vid_pid(
        "USB\\VID_1234&PID_5678;USB\\VID_0403&PID_CC4C&REV_0200"));
    CHECK(!w32::contains_openport_vid_pid("USB\\VID_1234&PID_5678;USB\\VID_2341&PID_0043"));

    // Spoofed serial / instance segment must NOT match
    CHECK(!w32::contains_openport_vid_pid("USB\\VID_2341&PID_0043\\VID_0403&PID_CC4D"));
    CHECK(!w32::contains_openport_vid_pid("USB\\VID_2341&PID_0043\\VID_0403&PID_CC4C"));
    CHECK(!w32::contains_openport_vid_pid("USB\\VID_2341&PID_0043\\SER_VID_0403&PID_CC4D_END"));
    CHECK(!w32::contains_openport_vid_pid(
        "USB\\VID_2341&PID_0043\\VID_0403&PID_CC4D;USB\\VID_2341&PID_0043"));

    // Token boundary & malformed paths must NOT match
    CHECK(!w32::contains_openport_vid_pid("USB\\VID_0403&PID_CC4D0\\1234"));
    CHECK(!w32::contains_openport_vid_pid("USB\\XVID_0403&PID_CC4D\\1234"));
    CHECK(!w32::contains_openport_vid_pid("VID_0403&PID_CC4D"));
    CHECK(!w32::contains_openport_vid_pid("\\VID_0403&PID_CC4D\\1234"));
    CHECK(!w32::contains_openport_vid_pid(""));
}

void test_remediation_11_timeout_drain_propagates_disconnect_and_completion() {
    struct TimeoutDrainMock {
        BOOL ov_ret = FALSE;
        DWORD ov_err = ERROR_DEVICE_NOT_CONNECTED;
        DWORD ov_bytes = 0U;
        int write_calls = 0;
        std::vector<DWORD> write_lens;
        bool partial_then_finish = false;
    };
    static TimeoutDrainMock* g_td = nullptr;

    auto make_td_ops = []() {
        w32::WinFileIoOps ops{};
        ops.write_file = [](HANDLE, LPCVOID, DWORD len, LPDWORD, LPOVERLAPPED) -> BOOL {
            ++g_td->write_calls;
            g_td->write_lens.push_back(len);
            SetLastError(ERROR_IO_PENDING);
            return FALSE;
        };
        ops.read_file = [](HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED) -> BOOL {
            SetLastError(ERROR_IO_PENDING);
            return FALSE;
        };
        ops.wait_for_multiple_objects = [](DWORD, const HANDLE*, BOOL, DWORD) -> DWORD {
            return WAIT_TIMEOUT;
        };
        ops.cancel_io_ex = [](HANDLE, LPOVERLAPPED) -> BOOL { return TRUE; };
        ops.get_overlapped_result = [](HANDLE, LPOVERLAPPED, LPDWORD transferred, BOOL) -> BOOL {
            if (g_td->partial_then_finish) {
                if (transferred != nullptr) {
                    *transferred = (g_td->write_calls == 1) ? 2U : 3U;
                }
                return TRUE;
            }
            if (transferred != nullptr) {
                *transferred = g_td->ov_bytes;
            }
            if (g_td->ov_ret == FALSE) {
                SetLastError(g_td->ov_err);
            }
            return g_td->ov_ret;
        };
        return ops;
    };

    const auto payload = as_bytes("12345");
    std::array<std::uint8_t, 16> rbuf{};

    // 1. Serial read & serial write timeout drain
    {
        TimeoutDrainMock mock;
        g_td = &mock;

        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(h != nullptr);
        auto serial_pipe = w32::make_overlapped_file_pipe(
            h,
            w32::kSerialMaxWriteChunk,
            true,
            make_td_ops());
        CHECK(serial_pipe != nullptr);
        if (serial_pipe) {
            // Serial read: 1167 -> Disconnected, 23 -> IoError, 995 -> Timeout
            mock.ov_ret = FALSE;
            mock.ov_err = ERROR_DEVICE_NOT_CONNECTED;
            CHECK(serial_pipe->read_some(rbuf, 20U).status ==
                  openport2::detail::PipeReadStatus::Disconnected);

            mock.ov_err = ERROR_CRC;
            CHECK(serial_pipe->read_some(rbuf, 20U).status ==
                  openport2::detail::PipeReadStatus::IoError);

            mock.ov_err = ERROR_OPERATION_ABORTED;
            CHECK(serial_pipe->read_some(rbuf, 20U).status ==
                  openport2::detail::PipeReadStatus::Timeout);

            // Serial write: 1167 -> Disconnected, 23 -> IoError, 995 -> Timeout
            mock.ov_ret = FALSE;
            mock.ov_err = ERROR_DEVICE_NOT_CONNECTED;
            CHECK(serial_pipe->write_all(payload).err == openport2::Err::Disconnected);

            mock.ov_err = ERROR_CRC;
            CHECK(serial_pipe->write_all(payload).err == openport2::Err::IoError);

            mock.ov_err = ERROR_OPERATION_ABORTED;
            CHECK(serial_pipe->write_all(payload).err == openport2::Err::Timeout);

            // Serial write completed on drain (partial 2 bytes, then remaining 3 bytes)
            mock.write_calls = 0;
            mock.write_lens.clear();
            mock.partial_then_finish = true;
            CHECK(serial_pipe->write_all(payload).ok());
            CHECK(mock.write_calls == 2);
            CHECK(mock.write_lens.size() == 2U && mock.write_lens[0] == 5U &&
                  mock.write_lens[1] == 3U);

            serial_pipe->close();
        }
        g_td = nullptr;
    }

    // 2. Direct write timeout drain
    {
        TimeoutDrainMock mock;
        g_td = &mock;

        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(h != nullptr);
        auto direct_pipe = w32::make_overlapped_file_pipe(
            h,
            w32::kDirectMaxWriteChunk,
            false,
            make_td_ops());
        CHECK(direct_pipe != nullptr);
        if (direct_pipe) {
            mock.ov_ret = FALSE;
            mock.ov_err = ERROR_DEVICE_NOT_CONNECTED;
            CHECK(direct_pipe->write_all(payload).err == openport2::Err::Disconnected);

            mock.ov_ret = TRUE;
            mock.ov_bytes = static_cast<DWORD>(payload.size());
            CHECK(direct_pipe->write_all(payload).ok());

            direct_pipe->close();
        }
        g_td = nullptr;
    }

    // 3. WinUSB write timeout drain (using short 20 ms write timeout)
    {
        MockWinUsbState state;
        state.next_write_action.sync_complete = false;
        state.next_write_action.immediate_error = ERROR_IO_PENDING;
        state.next_write_action.signal_event_on_pending = false;
        const ScopedMockWinUsb guard(state);

        auto winusb_pipe = w32::make_winusb_pipe(
            make_mock_winusb_api(),
            nullptr,
            fake_iface_handle(),
            nullptr,
            fake_iface_handle(),
            default_test_endpoints(),
            false,
            20U);
        CHECK(winusb_pipe != nullptr);
        if (winusb_pipe) {
            // 1167 on drain -> Disconnected
            state.next_write_action.ov_error = ERROR_DEVICE_NOT_CONNECTED;
            CHECK(winusb_pipe->write_all(payload).err == openport2::Err::Disconnected);

            // 23 on drain -> IoError
            state.next_write_action.ov_error = ERROR_CRC;
            CHECK(winusb_pipe->write_all(payload).err == openport2::Err::IoError);

            // 995 on drain -> Timeout
            state.next_write_action.ov_error = ERROR_OPERATION_ABORTED;
            CHECK(winusb_pipe->write_all(payload).err == openport2::Err::Timeout);

            // Completed on drain (TRUE && drained == payload.size()) -> success
            state.next_write_action.ov_error = ERROR_SUCCESS;
            state.next_write_action.use_requested_len_for_ov = true;
            CHECK(winusb_pipe->write_all(payload).ok());

            winusb_pipe->close();
        }
    }
}

void test_remediation_12_purge_comm_and_escape_comm_error_mapping() {
    struct SerialCtrlMock {
        BOOL dtr_ret = TRUE;
        DWORD dtr_err = ERROR_SUCCESS;
        BOOL rts_ret = TRUE;
        DWORD rts_err = ERROR_SUCCESS;
        BOOL purge_ret = TRUE;
        DWORD purge_err = ERROR_SUCCESS;
        int purge_calls = 0;
    };
    static SerialCtrlMock* g_sc = nullptr;

    w32::SerialControlOps ops{};
    ops.escape_comm_function = [](HANDLE, DWORD func) -> BOOL {
        if (func == SETDTR) {
            if (g_sc->dtr_ret == FALSE) {
                SetLastError(g_sc->dtr_err);
            }
            return g_sc->dtr_ret;
        }
        if (g_sc->rts_ret == FALSE) {
            SetLastError(g_sc->rts_err);
        }
        return g_sc->rts_ret;
    };
    ops.purge_comm = [](HANDLE, DWORD) -> BOOL {
        ++g_sc->purge_calls;
        if (g_sc->purge_ret == FALSE) {
            SetLastError(g_sc->purge_err);
        }
        return g_sc->purge_ret;
    };

    // 1. PurgeComm ERROR_DEVICE_NOT_CONNECTED (1167) -> NotFound
    {
        SerialCtrlMock mock;
        mock.purge_ret = FALSE;
        mock.purge_err = ERROR_DEVICE_NOT_CONNECTED;
        g_sc = &mock;
        const auto st = w32::finalize_serial_port_setup(nullptr, "OpenPort 2.0 (COM3)", ops);
        CHECK(st.err == openport2::Err::NotFound);
        CHECK(mock.purge_calls == 1);
    }

    // 2. PurgeComm ERROR_NO_SUCH_DEVICE (433) -> NotFound
    {
        SerialCtrlMock mock;
        mock.purge_ret = FALSE;
        mock.purge_err = ERROR_NO_SUCH_DEVICE;
        g_sc = &mock;
        const auto st = w32::finalize_serial_port_setup(nullptr, "OpenPort 2.0 (COM3)", ops);
        CHECK(st.err == openport2::Err::NotFound);
    }

    // 3. PurgeComm other error (ERROR_GEN_FAILURE = 31) -> IoError
    {
        SerialCtrlMock mock;
        mock.purge_ret = FALSE;
        mock.purge_err = ERROR_GEN_FAILURE;
        g_sc = &mock;
        const auto st = w32::finalize_serial_port_setup(nullptr, "OpenPort 2.0 (COM3)", ops);
        CHECK(st.err == openport2::Err::IoError);
        CHECK(st.detail.find("PurgeComm") != std::string::npos);
        CHECK(st.detail.find("31") != std::string::npos);
    }

    // 4. EscapeCommFunction disconnect (1167) -> NotFound before PurgeComm
    {
        SerialCtrlMock mock;
        mock.dtr_ret = FALSE;
        mock.dtr_err = ERROR_DEVICE_NOT_CONNECTED;
        g_sc = &mock;
        const auto st = w32::finalize_serial_port_setup(nullptr, "OpenPort 2.0 (COM3)", ops);
        CHECK(st.err == openport2::Err::NotFound);
        CHECK(mock.purge_calls == 0);
    }

    // 5. Unsupported EscapeCommFunction (ERROR_INVALID_FUNCTION) ignored when PurgeComm succeeds
    {
        SerialCtrlMock mock;
        mock.dtr_ret = FALSE;
        mock.dtr_err = ERROR_INVALID_FUNCTION;
        mock.rts_ret = FALSE;
        mock.rts_err = ERROR_NOT_SUPPORTED;
        mock.purge_ret = TRUE;
        g_sc = &mock;
        const auto st = w32::finalize_serial_port_setup(nullptr, "OpenPort 2.0 (COM3)", ops);
        CHECK(st.ok());
        CHECK(mock.purge_calls == 1);
    }

    g_sc = nullptr;
}

void test_remediation_13_winusb_slot9_fail_with_slow_drain_fails_init() {
    MockWinUsbState state;
    state.next_write_action.sync_complete = true;
    state.next_write_action.use_requested_len_for_ov = true;
    // Slots 0..8 submit pending; slot 9 fails immediately with ERROR_CRC.
    // Draining 9 slots at 45 ms each takes ~405 ms (> 150 ms swallow_arp_reply window).
    state.read_call_script[w32::kWinUsbReadSlots - 1U] =
        MockReadAction{false, {}, true, ERROR_SUCCESS, ERROR_CRC};
    state.drain_sleep_ms = 45U;
    const ScopedMockWinUsb guard(state);

    std::unique_ptr<openport2::detail::BytePipe> pipe;
    const auto st = w32::make_winusb_pipe_and_init_rtc(
        make_mock_winusb_api(),
        nullptr,
        fake_iface_handle(),
        nullptr,
        fake_iface_handle(),
        default_test_endpoints(),
        pipe);
    CHECK(!st.ok());
    CHECK(st.err == openport2::Err::IoError);
    CHECK(st.detail.find("23") != std::string::npos);
    CHECK(pipe == nullptr);
}

void test_remediation_14_winusb_get_overlapped_result_uses_primary_iface() {
    struct StrictAssocMock {
        int primary_sentinel = 1;
        int assoc_sentinel = 2;
        std::atomic<int> ov_calls{0};
        std::atomic<int> wrong_ov_iface_calls{0};
        std::atomic<int> wrong_data_iface_calls{0};
    };
    static StrictAssocMock* g_assoc = nullptr;

    MockWinUsbState inner_state;
    inner_state.next_write_action.sync_complete = true;
    inner_state.next_write_action.use_requested_len_for_ov = true;
    inner_state.read_call_script[0U] =
        MockReadAction{true, "arp 5 34\r\nDATA!", true, ERROR_SUCCESS, ERROR_IO_PENDING};
    const ScopedMockWinUsb guard(inner_state);

    StrictAssocMock assoc_mock;
    g_assoc = &assoc_mock;

    w32::WinUsbApi api;
    api.initialize = [](HANDLE, w32::WinUsbInterfaceHandle* out_iface) -> BOOL {
        *out_iface = &g_assoc->primary_sentinel;
        return TRUE;
    };
    api.free_iface = [](w32::WinUsbInterfaceHandle iface) -> BOOL {
        return mock_winusb_free(iface);
    };
    api.get_associated_interface =
        [](w32::WinUsbInterfaceHandle iface, UCHAR idx, w32::WinUsbInterfaceHandle* out) -> BOOL {
        if (iface == &g_assoc->primary_sentinel && idx == 0U) {
            *out = &g_assoc->assoc_sentinel;
            return TRUE;
        }
        SetLastError(ERROR_NO_MORE_ITEMS);
        return FALSE;
    };
    api.query_interface_settings =
        [](w32::WinUsbInterfaceHandle iface, UCHAR, w32::UsbInterfaceDescriptor* desc) -> BOOL {
        *desc = w32::UsbInterfaceDescriptor{};
        if (iface == &g_assoc->assoc_sentinel) {
            desc->bNumEndpoints = 2U;
        } else {
            desc->bNumEndpoints = 0U;
        }
        return TRUE;
    };
    api.query_pipe = [](w32::WinUsbInterfaceHandle iface,
                        UCHAR,
                        UCHAR pipe_idx,
                        w32::WinUsbPipeInfo* info) -> BOOL {
        if (iface != &g_assoc->assoc_sentinel) {
            return FALSE;
        }
        *info = w32::WinUsbPipeInfo{};
        info->pipe_type = 2U; // UsbdPipeTypeBulk
        info->maximum_packet_size = 64U;
        if (pipe_idx == 0U) {
            info->pipe_id = 0x81U;
            return TRUE;
        }
        if (pipe_idx == 1U) {
            info->pipe_id = 0x02U;
            return TRUE;
        }
        return FALSE;
    };
    api.set_pipe_policy =
        [](w32::WinUsbInterfaceHandle iface, UCHAR, ULONG, ULONG, PVOID) -> BOOL {
        if (iface != &g_assoc->assoc_sentinel) {
            g_assoc->wrong_data_iface_calls.fetch_add(1, std::memory_order_relaxed);
            SetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        return TRUE;
    };
    api.reset_pipe = [](w32::WinUsbInterfaceHandle iface, UCHAR) -> BOOL {
        if (iface != &g_assoc->assoc_sentinel) {
            g_assoc->wrong_data_iface_calls.fetch_add(1, std::memory_order_relaxed);
            SetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        return TRUE;
    };
    api.abort_pipe = [](w32::WinUsbInterfaceHandle iface, UCHAR pipe_id) -> BOOL {
        if (iface != &g_assoc->assoc_sentinel) {
            g_assoc->wrong_data_iface_calls.fetch_add(1, std::memory_order_relaxed);
            SetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        return mock_winusb_abort_pipe(iface, pipe_id);
    };
    api.read_pipe = [](w32::WinUsbInterfaceHandle iface,
                       UCHAR pipe_id,
                       PUCHAR buf,
                       ULONG len,
                       PULONG transferred,
                       LPOVERLAPPED ov) -> BOOL {
        if (iface != &g_assoc->assoc_sentinel) {
            g_assoc->wrong_data_iface_calls.fetch_add(1, std::memory_order_relaxed);
            SetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        return mock_winusb_read_pipe(iface, pipe_id, buf, len, transferred, ov);
    };
    api.write_pipe = [](w32::WinUsbInterfaceHandle iface,
                        UCHAR pipe_id,
                        PUCHAR buf,
                        ULONG len,
                        PULONG transferred,
                        LPOVERLAPPED ov) -> BOOL {
        if (iface != &g_assoc->assoc_sentinel) {
            g_assoc->wrong_data_iface_calls.fetch_add(1, std::memory_order_relaxed);
            SetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        return mock_winusb_write_pipe(iface, pipe_id, buf, len, transferred, ov);
    };
    api.get_overlapped_result = [](w32::WinUsbInterfaceHandle iface,
                                   LPOVERLAPPED ov,
                                   LPDWORD transferred,
                                   BOOL wait) -> BOOL {
        g_assoc->ov_calls.fetch_add(1, std::memory_order_relaxed);
        if (iface != &g_assoc->primary_sentinel) {
            g_assoc->wrong_ov_iface_calls.fetch_add(1, std::memory_order_relaxed);
            SetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        return mock_winusb_get_overlapped_result(iface, ov, transferred, wait);
    };

    std::unique_ptr<openport2::detail::BytePipe> pipe;
    const auto st = w32::open_winusb_pipe_with_api(
        std::move(api),
        nullptr,
        "OpenPort 2.0 (WinUSB)",
        pipe);
    CHECK(st.ok());
    CHECK(pipe != nullptr);
    if (pipe) {
        CHECK(read_exact(*pipe, 5U, 1000U) == "DATA!");
        const auto wr_st = pipe->write_all(as_bytes("ati\r\n"));
        CHECK(wr_st.ok());
        pipe->close();
    }
    CHECK(assoc_mock.ov_calls.load(std::memory_order_acquire) >= 2);
    CHECK(assoc_mock.wrong_ov_iface_calls.load(std::memory_order_acquire) == 0);
    CHECK(assoc_mock.wrong_data_iface_calls.load(std::memory_order_acquire) == 0);

    g_assoc = nullptr;
}

void test_remediation_22_error_no_such_device_maps_to_not_found() {
    const auto mapped =
        openport2::detail::win32::map_open_error(ERROR_NO_SUCH_DEVICE, "OpenPort 2.0 (COM3)");
    CHECK(mapped.err == openport2::Err::NotFound);
    CHECK(mapped.detail.find("433") != std::string::npos);

    w32::WinUsbApi api = make_mock_winusb_api();
    api.initialize = [](HANDLE, w32::WinUsbInterfaceHandle*) -> BOOL {
        SetLastError(ERROR_NO_SUCH_DEVICE);
        return FALSE;
    };
    std::unique_ptr<openport2::detail::BytePipe> pipe;
    const auto st = w32::open_winusb_pipe_with_api(
        std::move(api),
        nullptr,
        "OpenPort 2.0 (WinUSB)",
        pipe);
    CHECK(st.err == openport2::Err::NotFound);
    CHECK(st.detail.find("433") != std::string::npos);
    CHECK(pipe == nullptr);
}

void test_remediation_23_read_recomputes_wait_budget_after_slow_submit() {
    static std::vector<DWORD>* g_waits = nullptr;

    auto make_delayed_read_ops = []() {
        w32::WinFileIoOps ops{};
        ops.write_file = &mock_write_file;
        ops.read_file = [](HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED) -> BOOL {
            std::this_thread::sleep_for(std::chrono::milliseconds(35));
            SetLastError(ERROR_IO_PENDING);
            return FALSE;
        };
        ops.wait_for_multiple_objects =
            [](DWORD, const HANDLE*, BOOL, DWORD timeout_ms) -> DWORD {
            g_waits->push_back(timeout_ms);
            return WAIT_TIMEOUT;
        };
        ops.cancel_io_ex = [](HANDLE, LPOVERLAPPED) -> BOOL { return TRUE; };
        ops.get_overlapped_result = [](HANDLE, LPOVERLAPPED, LPDWORD transferred, BOOL) -> BOOL {
            if (transferred != nullptr) {
                *transferred = 0U;
            }
            SetLastError(ERROR_OPERATION_ABORTED);
            return FALSE;
        };
        return ops;
    };

    // 1. Serial mode
    {
        std::vector<DWORD> waits;
        g_waits = &waits;

        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(h != nullptr);
        auto pipe = w32::make_overlapped_file_pipe(
            h,
            w32::kSerialMaxWriteChunk,
            true,
            make_delayed_read_ops());
        CHECK(pipe != nullptr);
        if (pipe) {
            std::array<std::uint8_t, 16> buf{};
            const auto res = pipe->read_some(buf, 15U);
            CHECK(res.status == openport2::detail::PipeReadStatus::Timeout);
            CHECK(waits.size() == 1U && waits[0] == 0U);
            pipe->close();
        }
        g_waits = nullptr;
    }

    // 2. Direct mode
    {
        std::vector<DWORD> waits;
        g_waits = &waits;

        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(h != nullptr);
        auto pipe = w32::make_overlapped_file_pipe(
            h,
            w32::kDirectMaxWriteChunk,
            false,
            make_delayed_read_ops());
        CHECK(pipe != nullptr);
        if (pipe) {
            std::array<std::uint8_t, 16> buf{};
            const auto res = pipe->read_some(buf, 15U);
            CHECK(res.status == openport2::detail::PipeReadStatus::Timeout);
            CHECK(waits.size() == 1U && waits[0] == 0U);
            pipe->close();
        }
        g_waits = nullptr;
    }
}

void test_remediation_24_create_overlapped_events_preserves_first_error() {
    struct EventFailMock {
        int fail_on_call = 0;
        DWORD fail_err = ERROR_NOT_ENOUGH_MEMORY;
        int calls = 0;
    };
    static EventFailMock* g_ev_mock = nullptr;

    auto mock_create_event =
        [](LPSECURITY_ATTRIBUTES, BOOL manual_reset, BOOL initial_state, LPCWSTR) -> HANDLE {
        const int idx = ++g_ev_mock->calls;
        if (idx == g_ev_mock->fail_on_call) {
            SetLastError(g_ev_mock->fail_err);
            return nullptr;
        }
        SetLastError(ERROR_SUCCESS);
        return ::CreateEventW(nullptr, manual_reset, initial_state, nullptr);
    };

    // 1. Fail on 1st call -> short-circuits (only 1 call) and preserves error 8
    {
        EventFailMock mock{1, ERROR_NOT_ENOUGH_MEMORY, 0};
        g_ev_mock = &mock;
        w32::OverlappedEvents events;
        const auto st = w32::create_overlapped_events(events, mock_create_event);
        CHECK(st.err == openport2::Err::IoError);
        CHECK(st.detail.find("Win32 error 8") != std::string::npos);
        CHECK(mock.calls == 1);
        CHECK(!events.cancel_ev.valid() && !events.read_ev.valid() && !events.write_ev.valid());
    }

    // 2. Fail on 2nd call -> short-circuits (only 2 calls) and preserves error 1450
    {
        EventFailMock mock{2, ERROR_NO_SYSTEM_RESOURCES, 0};
        g_ev_mock = &mock;
        w32::OverlappedEvents events;
        const auto st = w32::create_overlapped_events(events, mock_create_event);
        CHECK(st.err == openport2::Err::IoError);
        CHECK(st.detail.find("Win32 error 1450") != std::string::npos);
        CHECK(mock.calls == 2);
        CHECK(!events.cancel_ev.valid() && !events.read_ev.valid() && !events.write_ev.valid());
    }

    // 3. Fail on 3rd call -> 3 calls and preserves error 14
    {
        EventFailMock mock{3, ERROR_OUTOFMEMORY, 0};
        g_ev_mock = &mock;
        w32::OverlappedEvents events;
        const auto st = w32::create_overlapped_events(events, mock_create_event);
        CHECK(st.err == openport2::Err::IoError);
        CHECK(st.detail.find("Win32 error 14") != std::string::npos);
        CHECK(mock.calls == 3);
        CHECK(!events.cancel_ev.valid() && !events.read_ev.valid() && !events.write_ev.valid());
    }

    // 4. All 3 succeed -> valid handles
    {
        EventFailMock mock{0, ERROR_SUCCESS, 0};
        g_ev_mock = &mock;
        w32::OverlappedEvents events;
        const auto st = w32::create_overlapped_events(events, mock_create_event);
        CHECK(st.ok());
        CHECK(mock.calls == 3);
        CHECK(events.cancel_ev.valid() && events.read_ev.valid() && events.write_ev.valid());
    }

    g_ev_mock = nullptr;
}

void test_driver_problem_classification_labels_and_guidance() {
    constexpr std::array<ULONG, 7> kBlockedCodes = {39U, 48U, 52U, 19U, 28U, 1U, 10U};
    for (const ULONG code : kBlockedCodes) {
        CHECK(w32::is_blocked_driver_problem(code));
    }

    constexpr std::array<ULONG, 4> kNonBlockedCodes = {0U, 22U, 43U, 45U};
    for (const ULONG code : kNonBlockedCodes) {
        CHECK(!w32::is_blocked_driver_problem(code));
    }

    // Per-code labels
    CHECK(w32::format_driver_problem_label(39U) == "OpenPort 2.0 (Driver Blocked, Code 39)");
    CHECK(w32::format_driver_problem_label(48U) == "OpenPort 2.0 (Driver Blocked, Code 48)");
    CHECK(w32::format_driver_problem_label(52U) == "OpenPort 2.0 (Driver Blocked, Code 52)");
    CHECK(w32::format_driver_problem_label(28U) == "OpenPort 2.0 (Driver Missing, Code 28)");
    CHECK(w32::format_driver_problem_label(1U) == "OpenPort 2.0 (Driver Not Configured, Code 1)");
    CHECK(w32::format_driver_problem_label(19U) == "OpenPort 2.0 (Driver Registry Error, Code 19)");
    CHECK(w32::format_driver_problem_label(10U) == "OpenPort 2.0 (Driver Error, Code 10)");
    CHECK(w32::format_driver_problem_label(43U) == "OpenPort 2.0 (Driver Error, Code 43)");

    // Per-code guidance: recommends openport-winusb (Microsoft-signed WinUSB, Win11 Memory
    // Integrity compatible) and does not advise deleting openport.sys in Device Manager.
    for (const ULONG code : kBlockedCodes) {
        const std::string guidance = w32::format_driver_problem_guidance(code);
        const std::string expected_code = "Code " + std::to_string(code);
        CHECK(guidance.find(expected_code) != std::string::npos);
        CHECK(guidance.find("openport-winusb") != std::string::npos);
        CHECK(guidance.find("Microsoft-signed WinUSB") != std::string::npos);
        CHECK(guidance.find("Memory Integrity") != std::string::npos);
        CHECK(guidance.find("openport.sys") == std::string::npos);
        CHECK(guidance.find("Device Manager") == std::string::npos);
        CHECK(guidance.find("inbox USB serial") == std::string::npos);
        CHECK(guidance.find("Uninstall") == std::string::npos);
    }

    CHECK(w32::format_driver_problem_guidance(39U).find("blocked") != std::string::npos);
    CHECK(w32::format_driver_problem_guidance(48U).find("blocked") != std::string::npos);
    CHECK(w32::format_driver_problem_guidance(52U).find("blocked") != std::string::npos);
    CHECK(w32::format_driver_problem_guidance(28U).find("No driver is installed") !=
          std::string::npos);
    CHECK(w32::format_driver_problem_guidance(1U).find("not configured") != std::string::npos);
    CHECK(w32::format_driver_problem_guidance(19U).find("registry error") != std::string::npos);
    CHECK(w32::format_driver_problem_guidance(10U).find("failed to start") != std::string::npos);

    const std::string fallback_guidance = w32::format_driver_problem_guidance(43U);
    CHECK(fallback_guidance.find("Code 43") != std::string::npos);
    CHECK(fallback_guidance.find("openport-winusb") != std::string::npos);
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
    test_audit_01_concurrent_overlapped_serialization();
    test_audit_02_operation_aborted_maps_to_disconnected();
    test_audit_03_winusb_pump_classifies_ioerror_vs_disconnected();
    test_audit_04_winusb_read_some_after_close_discards_stale_ring();
    test_audit_05_write_all_stops_chunks_after_concurrent_close();
    test_audit_06_wait_failure_preserves_get_last_error();
    test_audit_07_scoped_handle_self_reset();
    test_audit_08_winusb_api_reload_and_unload_cleanup();
    test_audit_09_read_some_clamps_buffer_size_above_maxdword();
    test_direct_read_keeps_irp_armed_across_timeouts_and_drains_on_close();
    test_audit_10_discovery_helpers_code48_instid_and_detail_path();
    test_audit_11_winusb_rtc_init_fails_when_pump_dies_on_startup();
    test_direct_read_io_incomplete_resets_event_no_spin();
    test_direct_read_zero_byte_completion_respects_timeout();
    test_direct_read_recovers_after_issuing_thread_exit_995();
    test_winusb_initialize_busy_and_access_denied_map_to_busy();
    test_remediation_01_winusb_ring_overflow_errors_without_splicing();
    test_remediation_10_openport_interface_service_routing();
    test_remediation_m4_vid_pid_device_id_segment_only();
    test_remediation_11_timeout_drain_propagates_disconnect_and_completion();
    test_remediation_12_purge_comm_and_escape_comm_error_mapping();
    test_remediation_13_winusb_slot9_fail_with_slow_drain_fails_init();
    test_remediation_14_winusb_get_overlapped_result_uses_primary_iface();
    test_remediation_22_error_no_such_device_maps_to_not_found();
    test_remediation_23_read_recomputes_wait_budget_after_slow_submit();
    test_remediation_24_create_overlapped_events_preserves_first_error();
    test_driver_problem_classification_labels_and_guidance();

    if (g_failures != 0) {
        std::cerr << g_failures << " win32 pipe test failure(s)\n";
        return 1;
    }
    std::cout << "All win32 pipe tests passed.\n";
    return 0;
}
