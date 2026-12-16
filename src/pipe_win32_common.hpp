#pragma once

#include "byte_pipe.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace openport2::detail::win32 {

[[nodiscard]] inline HANDLE invalid_handle() noexcept {
    return reinterpret_cast<HANDLE>(static_cast<std::intptr_t>(-1));
}

[[nodiscard]] inline bool is_valid_handle(HANDLE h) noexcept {
    return h != nullptr && h != invalid_handle();
}

struct ScopedHandle {
    HANDLE handle = nullptr;

    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE h) noexcept : handle(h) {}
    ~ScopedHandle() { reset(); }

    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    ScopedHandle(ScopedHandle&& other) noexcept : handle(std::exchange(other.handle, nullptr)) {}
    ScopedHandle& operator=(ScopedHandle&& other) noexcept {
        if (this != &other) {
            reset();
            handle = std::exchange(other.handle, nullptr);
        }
        return *this;
    }

    void reset(HANDLE next = nullptr) noexcept {
        if (handle == next) {
            return;
        }
        if (is_valid_handle(handle)) {
            CloseHandle(handle);
        }
        handle = next;
    }

    [[nodiscard]] HANDLE release() noexcept { return std::exchange(handle, nullptr); }
    [[nodiscard]] bool valid() const noexcept { return is_valid_handle(handle); }
};

[[nodiscard]] inline std::string format_win32_error(std::string_view prefix, DWORD err) {
    return std::string(prefix) + " (Win32 error " + std::to_string(err) + ")";
}

[[nodiscard]] inline bool is_disconnect_error(DWORD err) noexcept {
    switch (err) {
    case ERROR_GEN_FAILURE:
    case ERROR_DEVICE_NOT_CONNECTED:
    case ERROR_BAD_COMMAND:
    case ERROR_NO_SUCH_DEVICE:
    case ERROR_DEV_NOT_EXIST:
    case ERROR_FILE_NOT_FOUND:
    case ERROR_INVALID_HANDLE:
    case ERROR_NOT_READY:
    case ERROR_BROKEN_PIPE:
    case ERROR_OPERATION_ABORTED:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] inline Status map_open_error(DWORD err, std::string_view label) {
    switch (err) {
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_BUSY:
        return Status::failure(
            Err::Busy,
            std::string(label) + " is in use by another application (Win32 error " +
                std::to_string(err) + ")",
            "Close other tuning or diagnostic apps using the OpenPort 2.0 cable and try again.");
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_NO_SUCH_DEVICE:
    case ERROR_DEV_NOT_EXIST:
    case ERROR_DEVICE_NOT_CONNECTED:
        return Status::failure(
            Err::NotFound,
            format_win32_error("OpenPort 2.0 device disappeared before open", err));
    default:
        return Status::failure(
            Err::IoError,
            format_win32_error("Failed to open OpenPort 2.0 device", err));
    }
}

[[nodiscard]] Status open_overlapped_pipe(
    const std::wstring& open_path,
    std::string_view label,
    bool is_serial,
    std::unique_ptr<BytePipe>& out_pipe);

[[nodiscard]] Status open_winusb_pipe(
    const std::wstring& open_path,
    std::string_view label,
    std::unique_ptr<BytePipe>& out_pipe);

} // namespace openport2::detail::win32
