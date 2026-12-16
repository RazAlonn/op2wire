#pragma once

#include "byte_pipe.hpp"
#include "pipe_win32_common.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace openport2::detail::win32_test {

inline constexpr std::size_t kDirectMaxWriteChunk = 256U;
inline constexpr std::size_t kDirectReadBufferBytes = 8192U;
inline constexpr std::size_t kSerialMaxWriteChunk = 4096U;
inline constexpr DWORD kWriteTimeoutMs = 2000U;
inline constexpr DWORD kDriverWriteTimeoutMs = kWriteTimeoutMs + 500U;
inline constexpr std::size_t kWinUsbReadSlots = 10U;
inline constexpr std::size_t kWinUsbDefaultPacketBytes = 64U;
inline constexpr std::size_t kWinUsbRingCapacity = 16384U;

using WinUsbInterfaceHandle = PVOID;

#pragma pack(push, 1)
struct UsbInterfaceDescriptor {
    UCHAR bLength = 0U;
    UCHAR bDescriptorType = 0U;
    UCHAR bInterfaceNumber = 0U;
    UCHAR bAlternateSetting = 0U;
    UCHAR bNumEndpoints = 0U;
    UCHAR bInterfaceClass = 0U;
    UCHAR bInterfaceSubClass = 0U;
    UCHAR bInterfaceProtocol = 0U;
    UCHAR iInterface = 0U;
};
#pragma pack(pop)
static_assert(sizeof(UsbInterfaceDescriptor) == 9U);

struct WinUsbPipeInfo {
    std::uint32_t pipe_type = 0U;
    UCHAR pipe_id = 0U;
    USHORT maximum_packet_size = 0U;
    UCHAR interval = 0U;
};
static_assert(sizeof(WinUsbPipeInfo) == 12U);

struct WinUsbApi {
    using FnInitialize = BOOL(WINAPI*)(HANDLE, WinUsbInterfaceHandle*);
    using FnFree = BOOL(WINAPI*)(WinUsbInterfaceHandle);
    using FnGetAssociatedInterface =
        BOOL(WINAPI*)(WinUsbInterfaceHandle, UCHAR, WinUsbInterfaceHandle*);
    using FnQueryInterfaceSettings =
        BOOL(WINAPI*)(WinUsbInterfaceHandle, UCHAR, UsbInterfaceDescriptor*);
    using FnQueryPipe = BOOL(WINAPI*)(WinUsbInterfaceHandle, UCHAR, UCHAR, WinUsbPipeInfo*);
    using FnSetPipePolicy = BOOL(WINAPI*)(WinUsbInterfaceHandle, UCHAR, ULONG, ULONG, PVOID);
    using FnReadPipe =
        BOOL(WINAPI*)(WinUsbInterfaceHandle, UCHAR, PUCHAR, ULONG, PULONG, LPOVERLAPPED);
    using FnWritePipe =
        BOOL(WINAPI*)(WinUsbInterfaceHandle, UCHAR, PUCHAR, ULONG, PULONG, LPOVERLAPPED);
    using FnResetPipe = BOOL(WINAPI*)(WinUsbInterfaceHandle, UCHAR);
    using FnAbortPipe = BOOL(WINAPI*)(WinUsbInterfaceHandle, UCHAR);
    using FnGetOverlappedResult =
        BOOL(WINAPI*)(WinUsbInterfaceHandle, LPOVERLAPPED, LPDWORD, BOOL);

    HMODULE module = nullptr;
    FnInitialize initialize = nullptr;
    FnFree free_iface = nullptr;
    FnGetAssociatedInterface get_associated_interface = nullptr;
    FnQueryInterfaceSettings query_interface_settings = nullptr;
    FnQueryPipe query_pipe = nullptr;
    FnSetPipePolicy set_pipe_policy = nullptr;
    FnReadPipe read_pipe = nullptr;
    FnWritePipe write_pipe = nullptr;
    FnResetPipe reset_pipe = nullptr;
    FnAbortPipe abort_pipe = nullptr;
    FnGetOverlappedResult get_overlapped_result = nullptr;

    ~WinUsbApi() { unload(); }

    WinUsbApi() = default;
    WinUsbApi(const WinUsbApi&) = delete;
    WinUsbApi& operator=(const WinUsbApi&) = delete;
    WinUsbApi(WinUsbApi&& other) noexcept
        : module(std::exchange(other.module, nullptr)),
          initialize(std::exchange(other.initialize, nullptr)),
          free_iface(std::exchange(other.free_iface, nullptr)),
          get_associated_interface(std::exchange(other.get_associated_interface, nullptr)),
          query_interface_settings(std::exchange(other.query_interface_settings, nullptr)),
          query_pipe(std::exchange(other.query_pipe, nullptr)),
          set_pipe_policy(std::exchange(other.set_pipe_policy, nullptr)),
          read_pipe(std::exchange(other.read_pipe, nullptr)),
          write_pipe(std::exchange(other.write_pipe, nullptr)),
          reset_pipe(std::exchange(other.reset_pipe, nullptr)),
          abort_pipe(std::exchange(other.abort_pipe, nullptr)),
          get_overlapped_result(std::exchange(other.get_overlapped_result, nullptr)) {}

    WinUsbApi& operator=(WinUsbApi&&) = delete;

    void unload() noexcept;
    [[nodiscard]] bool load() noexcept;
};

struct BulkEndpoints {
    UCHAR bulk_in = 0U;
    UCHAR bulk_out = 0U;
    USHORT in_packet_size = static_cast<USHORT>(kWinUsbDefaultPacketBytes);
};

struct WinFileIoOps {
    using FnWriteFile = BOOL(WINAPI*)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
    using FnReadFile = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
    using FnGetOverlappedResult = BOOL(WINAPI*)(HANDLE, LPOVERLAPPED, LPDWORD, BOOL);
    using FnWaitForMultipleObjects = DWORD(WINAPI*)(DWORD, const HANDLE*, BOOL, DWORD);
    using FnCancelIoEx = BOOL(WINAPI*)(HANDLE, LPOVERLAPPED);

    FnWriteFile write_file = nullptr;
    FnReadFile read_file = nullptr;
    FnGetOverlappedResult get_overlapped_result = nullptr;
    FnWaitForMultipleObjects wait_for_multiple_objects = nullptr;
    FnCancelIoEx cancel_io_ex = nullptr;
};

struct SerialControlOps {
    using FnEscapeCommFunction = BOOL(WINAPI*)(HANDLE, DWORD);
    using FnPurgeComm = BOOL(WINAPI*)(HANDLE, DWORD);

    FnEscapeCommFunction escape_comm_function = nullptr;
    FnPurgeComm purge_comm = nullptr;
};

using FnCreateEventW = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCWSTR);

struct OverlappedEvents {
    win32::ScopedHandle cancel_ev;
    win32::ScopedHandle read_ev;
    win32::ScopedHandle write_ev;
};

enum class OpenPortInterfaceRoute : std::uint8_t {
    Direct = 0U,
    WinUsb = 1U,
};

[[nodiscard]] WinFileIoOps default_win_file_io_ops() noexcept;

[[nodiscard]] Status finalize_serial_port_setup(
    HANDLE file_handle,
    std::string_view label,
    SerialControlOps ops);

[[nodiscard]] Status create_overlapped_events(
    OverlappedEvents& out_events,
    FnCreateEventW create_event_fn = nullptr);

[[nodiscard]] std::unique_ptr<BytePipe> make_winusb_pipe(
    WinUsbApi api,
    HANDLE dev_handle,
    WinUsbInterfaceHandle primary_iface,
    WinUsbInterfaceHandle assoc_iface,
    WinUsbInterfaceHandle data_iface,
    BulkEndpoints endpoints,
    bool start_pump,
    DWORD write_timeout_ms = kWriteTimeoutMs);

[[nodiscard]] Status make_winusb_pipe_and_init_rtc(
    WinUsbApi api,
    HANDLE dev_handle,
    WinUsbInterfaceHandle primary_iface,
    WinUsbInterfaceHandle assoc_iface,
    WinUsbInterfaceHandle data_iface,
    BulkEndpoints endpoints,
    std::unique_ptr<BytePipe>& out_pipe);

[[nodiscard]] Status open_winusb_pipe_with_api(
    WinUsbApi api,
    HANDLE dev_handle,
    std::string_view label,
    std::unique_ptr<BytePipe>& out_pipe);

[[nodiscard]] std::unique_ptr<BytePipe> make_overlapped_file_pipe(
    HANDLE file_handle,
    std::size_t max_write_chunk,
    bool is_serial,
    WinFileIoOps ops);

[[nodiscard]] std::vector<std::wstring> parse_reg_multi_sz(std::span<const wchar_t> buf);
[[nodiscard]] std::optional<GUID> parse_guid_string(std::wstring_view text) noexcept;
[[nodiscard]] std::vector<GUID> parse_reg_multi_sz_guids(std::span<const wchar_t> buf);
[[nodiscard]] DWORD clamp_win32_wait_timeout_ms(std::int64_t remaining_ms) noexcept;
[[nodiscard]] bool is_blocked_driver_problem(ULONG problem) noexcept;
[[nodiscard]] std::string format_driver_problem_label(ULONG problem);
[[nodiscard]] std::string format_driver_problem_guidance(ULONG problem);
[[nodiscard]] bool devnode_instance_ids_match(std::string_view lhs, std::string_view rhs) noexcept;
[[nodiscard]] bool contains_openport_vid_pid(std::string_view text);
[[nodiscard]] std::optional<OpenPortInterfaceRoute> classify_openport_interface_service(
    std::optional<std::string_view> service);
[[nodiscard]] std::optional<std::wstring> extract_interface_detail_path(
    std::span<const std::uint8_t> detail_buf);

} // namespace openport2::detail::win32_test
