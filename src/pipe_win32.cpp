#include "byte_pipe.hpp"
#include "pipe_win32_internal.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <cfgmgr32.h>
#include <setupapi.h>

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
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace openport2::detail {

namespace {

// Tactrix OpenPort 2.0 device interface GUID: {6D1781B7-C987-4F6C-8D4F-1EFC098BEA67}
constexpr GUID kOpenPortInterfaceGuid{
    0x6D1781B7U,
    0xC987U,
    0x4F6CU,
    {0x8DU, 0x4FU, 0x1EU, 0xFCU, 0x09U, 0x8BU, 0xEAU, 0x67U}};

// Standard COM port interface GUID: {86E0D1E0-8089-11D0-9CE4-08003E301F73}
constexpr GUID kComPortInterfaceGuid{
    0x86E0D1E0U,
    0x8089U,
    0x11D0U,
    {0x9CU, 0xE4U, 0x08U, 0x00U, 0x3EU, 0x30U, 0x1FU, 0x73U}};

constexpr ULONG kProbDriverFailedLoad = 39U;
constexpr ULONG kProbUnsignedDriver = 52U;

using win32_test::BulkEndpoints;
using win32_test::kDirectMaxWriteChunk;
using win32_test::kDriverWriteTimeoutMs;
using win32_test::kSerialMaxWriteChunk;
using win32_test::kWinUsbDefaultPacketBytes;
using win32_test::kWinUsbReadSlots;
using win32_test::kWinUsbRingCapacity;
using win32_test::kWriteTimeoutMs;
using win32_test::UsbInterfaceDescriptor;
using win32_test::WinFileIoOps;
using win32_test::WinUsbApi;
using win32_test::WinUsbInterfaceHandle;
using win32_test::WinUsbPipeInfo;

constexpr ULONG kWinUsbPolicyAutoClearStall = 0x02U;
constexpr ULONG kWinUsbPolicyPipeTransferTimeout = 0x03U;
constexpr ULONG kWinUsbPolicyRawIo = 0x07U;
constexpr std::uint32_t kUsbdPipeTypeBulk = 2U;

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

template <typename Fn>
[[nodiscard]] bool load_winusb_proc(HMODULE mod, const char* name, Fn& out) noexcept {
    const FARPROC proc = GetProcAddress(mod, name);
    if (proc == nullptr) {
        return false;
    }
    out = reinterpret_cast<Fn>(proc);
    return true;
}

[[nodiscard]] HANDLE invalid_handle() noexcept {
    return reinterpret_cast<HANDLE>(static_cast<std::intptr_t>(-1));
}

[[nodiscard]] bool is_valid_handle(HANDLE h) noexcept {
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
        if (is_valid_handle(handle)) {
            CloseHandle(handle);
        }
        handle = next;
    }

    [[nodiscard]] HANDLE release() noexcept { return std::exchange(handle, nullptr); }
    [[nodiscard]] bool valid() const noexcept { return is_valid_handle(handle); }
};

struct ScopedDevInfo {
    HDEVINFO info = invalid_handle();

    explicit ScopedDevInfo(HDEVINFO h) noexcept : info(h) {}
    ~ScopedDevInfo() {
        if (info != invalid_handle() && info != nullptr) {
            SetupDiDestroyDeviceInfoList(info);
        }
    }

    ScopedDevInfo(const ScopedDevInfo&) = delete;
    ScopedDevInfo& operator=(const ScopedDevInfo&) = delete;
    ScopedDevInfo(ScopedDevInfo&&) = delete;
    ScopedDevInfo& operator=(ScopedDevInfo&&) = delete;

    [[nodiscard]] bool valid() const noexcept { return info != invalid_handle() && info != nullptr; }
};

struct ScopedRegKey {
    HKEY key = nullptr;

    explicit ScopedRegKey(HKEY k) noexcept : key(k) {}
    ~ScopedRegKey() {
        if (key != nullptr && key != reinterpret_cast<HKEY>(static_cast<std::intptr_t>(-1))) {
            RegCloseKey(key);
        }
    }

    ScopedRegKey(const ScopedRegKey&) = delete;
    ScopedRegKey& operator=(const ScopedRegKey&) = delete;
    ScopedRegKey(ScopedRegKey&&) = delete;
    ScopedRegKey& operator=(ScopedRegKey&&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return key != nullptr && key != reinterpret_cast<HKEY>(static_cast<std::intptr_t>(-1));
    }
};

[[nodiscard]] std::string wide_to_utf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8,
        0,
        wide.data(),
        static_cast<int>(wide.size()),
        nullptr,
        0,
        nullptr,
        nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    const int written = WideCharToMultiByte(
        CP_UTF8,
        0,
        wide.data(),
        static_cast<int>(wide.size()),
        out.data(),
        needed,
        nullptr,
        nullptr);
    if (written <= 0) {
        return {};
    }
    return out;
}

[[nodiscard]] std::string to_lower_ascii(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char ch : input) {
        if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

[[nodiscard]] bool contains_openport_vid_pid(std::string_view text) {
    const std::string lower = to_lower_ascii(text);
    return lower.find("vid_0403&pid_cc4d") != std::string::npos ||
           lower.find("vid_0403&pid_cc4c") != std::string::npos;
}

[[nodiscard]] std::string format_win32_error(std::string_view prefix, DWORD err) {
    return std::string(prefix) + " (Win32 error " + std::to_string(err) + ")";
}

[[nodiscard]] bool is_disconnect_error(DWORD err) noexcept {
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
        return true;
    default:
        return false;
    }
}

[[nodiscard]] Status map_open_error(DWORD err, std::string_view label) {
    switch (err) {
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
        return Status::failure(
            Err::Busy,
            std::string(label) + " is in use by another application (Win32 error " +
                std::to_string(err) + ")",
            "Close other tuning or diagnostic apps using the OpenPort 2.0 cable and try again.");
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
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

[[nodiscard]] std::wstring query_devnode_instance_id(DEVINST dev_inst) {
    ULONG len = 0U;
    if (CM_Get_Device_ID_Size(&len, dev_inst, 0U) != CR_SUCCESS || len == 0U) {
        return {};
    }
    std::wstring id(static_cast<std::size_t>(len) + 1U, L'\0');
    if (CM_Get_Device_IDW(dev_inst, id.data(), len + 1U, 0U) != CR_SUCCESS) {
        return {};
    }
    id.resize(std::wcslen(id.c_str()));
    return id;
}

[[nodiscard]] bool devnode_or_ancestor_matches_openport(DEVINST dev_inst) {
    DEVINST cur = dev_inst;
    for (int depth = 0; depth < 3; ++depth) {
        const std::string id = wide_to_utf8(query_devnode_instance_id(cur));
        if (contains_openport_vid_pid(id)) {
            return true;
        }
        DEVINST parent = 0U;
        if (CM_Get_Parent(&parent, cur, 0U) != CR_SUCCESS) {
            break;
        }
        cur = parent;
    }
    return false;
}

[[nodiscard]] std::string query_registry_property_utf8(
    HDEVINFO dev_info,
    SP_DEVINFO_DATA& dev_data,
    DWORD prop) {
    DWORD reg_type = 0U;
    DWORD required = 0U;
    SetupDiGetDeviceRegistryPropertyW(dev_info, &dev_data, prop, &reg_type, nullptr, 0U, &required);
    if (required == 0U) {
        return {};
    }
    std::vector<BYTE> buf(required, 0U);
    if (SetupDiGetDeviceRegistryPropertyW(
            dev_info,
            &dev_data,
            prop,
            &reg_type,
            buf.data(),
            required,
            nullptr) == FALSE) {
        return {};
    }
    if (reg_type == REG_SZ || reg_type == REG_EXPAND_SZ) {
        const auto* wstr = reinterpret_cast<const wchar_t*>(buf.data());
        const std::size_t max_chars = buf.size() / sizeof(wchar_t);
        const std::size_t len = wcsnlen(wstr, max_chars);
        return wide_to_utf8(std::wstring_view(wstr, len));
    }
    if (reg_type == REG_MULTI_SZ) {
        const auto* wstr = reinterpret_cast<const wchar_t*>(buf.data());
        const std::size_t max_chars = buf.size() / sizeof(wchar_t);
        std::string joined;
        std::size_t pos = 0U;
        while (pos < max_chars && wstr[pos] != L'\0') {
            const std::size_t len = wcsnlen(wstr + pos, max_chars - pos);
            if (!joined.empty()) {
                joined.push_back(';');
            }
            joined += wide_to_utf8(std::wstring_view(wstr + pos, len));
            pos += len + 1U;
        }
        return joined;
    }
    return {};
}

[[nodiscard]] std::vector<std::wstring> read_dev_reg_strings(
    HDEVINFO dev_info,
    SP_DEVINFO_DATA& dev_data,
    const wchar_t* value_name) {
    ScopedRegKey key(SetupDiOpenDevRegKey(
        dev_info,
        &dev_data,
        DICS_FLAG_GLOBAL,
        0U,
        DIREG_DEV,
        KEY_READ));
    if (!key.valid()) {
        return {};
    }

    DWORD type = 0U;
    DWORD bytes = 0U;
    if (RegQueryValueExW(key.key, value_name, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS ||
        bytes == 0U) {
        return {};
    }
    if (type != REG_SZ && type != REG_MULTI_SZ && type != REG_EXPAND_SZ) {
        return {};
    }

    std::vector<BYTE> buf(bytes + sizeof(wchar_t), 0U);
    if (RegQueryValueExW(key.key, value_name, nullptr, &type, buf.data(), &bytes) !=
        ERROR_SUCCESS) {
        return {};
    }
    if (type != REG_SZ && type != REG_MULTI_SZ && type != REG_EXPAND_SZ) {
        return {};
    }

    const auto* wstr = reinterpret_cast<const wchar_t*>(buf.data());
    const std::size_t max_chars = bytes / sizeof(wchar_t);
    if (type == REG_MULTI_SZ) {
        return win32_test::parse_reg_multi_sz(std::span<const wchar_t>(wstr, max_chars));
    }

    const std::size_t len = wcsnlen(wstr, max_chars);
    if (len == 0U) {
        return {};
    }
    return {std::wstring(wstr, len)};
}

[[nodiscard]] std::optional<std::wstring> read_dev_reg_string(
    HDEVINFO dev_info,
    SP_DEVINFO_DATA& dev_data,
    const wchar_t* value_name) {
    auto strings = read_dev_reg_strings(dev_info, dev_data, value_name);
    if (strings.empty()) {
        return std::nullopt;
    }
    return std::move(strings.front());
}

[[nodiscard]] std::optional<std::uint8_t> hex_nibble(wchar_t ch) noexcept {
    if (ch >= L'0' && ch <= L'9') {
        return static_cast<std::uint8_t>(ch - L'0');
    }
    if (ch >= L'a' && ch <= L'f') {
        return static_cast<std::uint8_t>(10 + (ch - L'a'));
    }
    if (ch >= L'A' && ch <= L'F') {
        return static_cast<std::uint8_t>(10 + (ch - L'A'));
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<GUID> parse_guid_string(std::wstring_view text) noexcept {
    if (text.size() == 38U && text.front() == L'{' && text.back() == L'}') {
        text.remove_prefix(1U);
        text.remove_suffix(1U);
    }
    if (text.size() != 36U || text[8] != L'-' || text[13] != L'-' || text[18] != L'-' ||
        text[23] != L'-') {
        return std::nullopt;
    }

    auto parse_hex = [](std::wstring_view s, std::uint64_t& out) -> bool {
        out = 0U;
        for (const wchar_t ch : s) {
            const auto nib = hex_nibble(ch);
            if (!nib.has_value()) {
                return false;
            }
            out = (out << 4U) | *nib;
        }
        return true;
    };

    std::uint64_t d1 = 0U;
    std::uint64_t d2 = 0U;
    std::uint64_t d3 = 0U;
    std::uint64_t d4a = 0U;
    std::uint64_t d4b = 0U;
    if (!parse_hex(text.substr(0U, 8U), d1) || !parse_hex(text.substr(9U, 4U), d2) ||
        !parse_hex(text.substr(14U, 4U), d3) || !parse_hex(text.substr(19U, 4U), d4a) ||
        !parse_hex(text.substr(24U, 12U), d4b)) {
        return std::nullopt;
    }

    GUID guid{};
    guid.Data1 = static_cast<unsigned long>(d1);
    guid.Data2 = static_cast<unsigned short>(d2);
    guid.Data3 = static_cast<unsigned short>(d3);
    guid.Data4[0] = static_cast<unsigned char>((d4a >> 8U) & 0xFFU);
    guid.Data4[1] = static_cast<unsigned char>(d4a & 0xFFU);
    guid.Data4[2] = static_cast<unsigned char>((d4b >> 40U) & 0xFFU);
    guid.Data4[3] = static_cast<unsigned char>((d4b >> 32U) & 0xFFU);
    guid.Data4[4] = static_cast<unsigned char>((d4b >> 24U) & 0xFFU);
    guid.Data4[5] = static_cast<unsigned char>((d4b >> 16U) & 0xFFU);
    guid.Data4[6] = static_cast<unsigned char>((d4b >> 8U) & 0xFFU);
    guid.Data4[7] = static_cast<unsigned char>(d4b & 0xFFU);
    return guid;
}

[[nodiscard]] std::optional<std::wstring> query_interface_path(
    HDEVINFO dev_info,
    SP_DEVICE_INTERFACE_DATA& iface_data,
    SP_DEVINFO_DATA* out_dev_data) {
    DWORD required = 0U;
    SetupDiGetDeviceInterfaceDetailW(
        dev_info,
        &iface_data,
        nullptr,
        0U,
        &required,
        nullptr);
    if (required == 0U) {
        return std::nullopt;
    }

    std::vector<BYTE> detail_buf(required, 0U);
    auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detail_buf.data());
    detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

    if (out_dev_data != nullptr) {
        out_dev_data->cbSize = sizeof(SP_DEVINFO_DATA);
    }
    if (SetupDiGetDeviceInterfaceDetailW(
            dev_info,
            &iface_data,
            detail,
            required,
            nullptr,
            out_dev_data) == FALSE) {
        return std::nullopt;
    }

    return std::wstring(detail->DevicePath);
}

enum class WinTransportKind : std::uint8_t {
    Direct = 0U,
    WinUsb = 1U,
    Serial = 2U,
    Blocked = 3U,
};

struct WinCandidate {
    WinTransportKind kind = WinTransportKind::Direct;
    std::string id;
    std::string label;
    std::wstring open_path;
    EndpointHealth health = EndpointHealth::Ready;
    std::string guidance;
};

[[nodiscard]] std::vector<WinCandidate> enumerate_win_candidates() {
    std::vector<WinCandidate> results;
    std::unordered_set<std::string> seen_instances;
    std::unordered_set<std::string> seen_ids;

    auto add_candidate = [&](WinCandidate cand, std::string_view instance_key) {
        const std::string id_key = to_lower_ascii(cand.id);
        if (!seen_ids.insert(id_key).second) {
            return;
        }
        if (!instance_key.empty()) {
            seen_instances.insert(to_lower_ascii(instance_key));
        }
        results.push_back(std::move(cand));
    };

    // 1. Tactrix openport.sys and openport-winusb devices exposing kOpenPortInterfaceGuid.
    {
        const ScopedDevInfo dev_info(SetupDiGetClassDevsW(
            &kOpenPortInterfaceGuid,
            nullptr,
            nullptr,
            DIGCF_PRESENT | DIGCF_DEVICEINTERFACE));
        if (dev_info.valid()) {
            SP_DEVICE_INTERFACE_DATA iface_data{};
            iface_data.cbSize = sizeof(SP_DEVICE_INTERFACE_DATA);
            for (DWORD idx = 0U; SetupDiEnumDeviceInterfaces(
                     dev_info.info,
                     nullptr,
                     &kOpenPortInterfaceGuid,
                     idx,
                     &iface_data) != FALSE;
                 ++idx) {
                SP_DEVINFO_DATA dev_data{};
                const auto path = query_interface_path(dev_info.info, iface_data, &dev_data);
                if (!path.has_value()) {
                    continue;
                }

                const std::string service = to_lower_ascii(
                    query_registry_property_utf8(dev_info.info, dev_data, SPDRP_SERVICE));
                const std::string inst_id = wide_to_utf8(query_devnode_instance_id(dev_data.DevInst));
                const std::string path_utf8 = wide_to_utf8(*path);

                WinCandidate cand;
                cand.open_path = *path;
                cand.health = EndpointHealth::Ready;
                if (service == "winusb") {
                    cand.kind = WinTransportKind::WinUsb;
                    cand.id = "winusb:" + to_lower_ascii(path_utf8);
                    cand.label = "OpenPort 2.0 (WinUSB)";
                } else {
                    cand.kind = WinTransportKind::Direct;
                    cand.id = "win-direct:" + to_lower_ascii(path_utf8);
                    cand.label = "OpenPort 2.0 (openport.sys)";
                }
                add_candidate(std::move(cand), inst_id);
            }
        }
    }

    // 2. Inbox usbser.sys COM ports filtered strictly to OpenPort 2.0 VID 0403 / PID CC4D|CC4C.
    {
        const ScopedDevInfo dev_info(SetupDiGetClassDevsW(
            &kComPortInterfaceGuid,
            nullptr,
            nullptr,
            DIGCF_PRESENT | DIGCF_DEVICEINTERFACE));
        if (dev_info.valid()) {
            SP_DEVICE_INTERFACE_DATA iface_data{};
            iface_data.cbSize = sizeof(SP_DEVICE_INTERFACE_DATA);
            for (DWORD idx = 0U; SetupDiEnumDeviceInterfaces(
                     dev_info.info,
                     nullptr,
                     &kComPortInterfaceGuid,
                     idx,
                     &iface_data) != FALSE;
                 ++idx) {
                SP_DEVINFO_DATA dev_data{};
                const auto path = query_interface_path(dev_info.info, iface_data, &dev_data);
                if (!path.has_value()) {
                    continue;
                }
                if (!devnode_or_ancestor_matches_openport(dev_data.DevInst)) {
                    continue;
                }

                const std::string inst_id = wide_to_utf8(query_devnode_instance_id(dev_data.DevInst));
                const auto port_w = read_dev_reg_string(dev_info.info, dev_data, L"PortName");

                WinCandidate cand;
                cand.kind = WinTransportKind::Serial;
                cand.health = EndpointHealth::Ready;
                if (port_w.has_value() && !port_w->empty()) {
                    const std::string port_utf8 = wide_to_utf8(*port_w);
                    cand.id = "win-serial:" + port_utf8;
                    cand.label = "OpenPort 2.0 (" + port_utf8 + ", USB Serial)";
                    cand.open_path = L"\\\\.\\" + *port_w;
                } else {
                    const std::string path_utf8 = wide_to_utf8(*path);
                    cand.id = "win-serial:" + to_lower_ascii(path_utf8);
                    cand.label = "OpenPort 2.0 (USB Serial)";
                    cand.open_path = *path;
                }
                add_candidate(std::move(cand), inst_id);
            }
        }
    }

    // 3. Scan present USB devnodes for VID_0403&PID_CC4D|CC4C to catch:
    //    (a) Win11 Code 39 / Code 52 blocked openport.sys driver
    //    (b) Zadig-bound WinUSB devices using a custom DeviceInterfaceGUID
    {
        const ScopedDevInfo dev_info(SetupDiGetClassDevsW(
            nullptr,
            L"USB",
            nullptr,
            DIGCF_ALLCLASSES | DIGCF_PRESENT));
        if (dev_info.valid()) {
            SP_DEVINFO_DATA dev_data{};
            dev_data.cbSize = sizeof(SP_DEVINFO_DATA);
            for (DWORD idx = 0U;
                 SetupDiEnumDeviceInfo(dev_info.info, idx, &dev_data) != FALSE;
                 ++idx) {
                const std::string inst_id = wide_to_utf8(query_devnode_instance_id(dev_data.DevInst));
                const std::string hw_ids =
                    query_registry_property_utf8(dev_info.info, dev_data, SPDRP_HARDWAREID);
                if (!contains_openport_vid_pid(inst_id) && !contains_openport_vid_pid(hw_ids)) {
                    continue;
                }

                ULONG status = 0U;
                ULONG problem = 0U;
                if (CM_Get_DevNode_Status(&status, &problem, dev_data.DevInst, 0U) == CR_SUCCESS &&
                    (status & DN_HAS_PROBLEM) != 0U &&
                    (problem == kProbDriverFailedLoad || problem == kProbUnsignedDriver)) {
                    WinCandidate cand;
                    cand.kind = WinTransportKind::Blocked;
                    cand.id = "win-blocked:" + to_lower_ascii(inst_id);
                    cand.label = "OpenPort 2.0 (Driver Blocked, Code " +
                                 std::to_string(problem) + ")";
                    cand.health = EndpointHealth::DriverBlocked;
                    cand.guidance =
                        "Uninstall legacy openport.sys in Device Manager to use inbox USB serial, "
                        "or install openport-winusb.";
                    add_candidate(std::move(cand), inst_id);
                    continue;
                }

                if (seen_instances.contains(to_lower_ascii(inst_id))) {
                    continue;
                }

                const std::string service = to_lower_ascii(
                    query_registry_property_utf8(dev_info.info, dev_data, SPDRP_SERVICE));
                if (service != "winusb") {
                    continue;
                }

                std::vector<std::wstring> guid_strs =
                    read_dev_reg_strings(dev_info.info, dev_data, L"DeviceInterfaceGUIDs");
                if (guid_strs.empty()) {
                    guid_strs = read_dev_reg_strings(dev_info.info, dev_data, L"DeviceInterfaceGUID");
                }
                if (guid_strs.empty()) {
                    continue;
                }

                bool matched = false;
                for (const std::wstring& guid_str : guid_strs) {
                    const auto parsed_guid = parse_guid_string(guid_str);
                    if (!parsed_guid.has_value()) {
                        continue;
                    }

                    const ScopedDevInfo custom_info(SetupDiGetClassDevsW(
                        &(*parsed_guid),
                        nullptr,
                        nullptr,
                        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE));
                    if (!custom_info.valid()) {
                        continue;
                    }

                    SP_DEVICE_INTERFACE_DATA iface_data{};
                    iface_data.cbSize = sizeof(SP_DEVICE_INTERFACE_DATA);
                    for (DWORD if_idx = 0U; SetupDiEnumDeviceInterfaces(
                             custom_info.info,
                             nullptr,
                             &(*parsed_guid),
                             if_idx,
                             &iface_data) != FALSE;
                         ++if_idx) {
                        SP_DEVINFO_DATA matched_dev{};
                        const auto path =
                            query_interface_path(custom_info.info, iface_data, &matched_dev);
                        if (!path.has_value()) {
                            continue;
                        }
                        const std::string matched_inst =
                            wide_to_utf8(query_devnode_instance_id(matched_dev.DevInst));
                        if (to_lower_ascii(matched_inst) != to_lower_ascii(inst_id)) {
                            continue;
                        }

                        WinCandidate cand;
                        cand.kind = WinTransportKind::WinUsb;
                        cand.id = "winusb:" + to_lower_ascii(wide_to_utf8(*path));
                        cand.label = "OpenPort 2.0 (WinUSB)";
                        cand.open_path = *path;
                        cand.health = EndpointHealth::Ready;
                        add_candidate(std::move(cand), inst_id);
                        matched = true;
                        break;
                    }
                    if (matched) {
                        break;
                    }
                }
            }
        }
    }

    std::sort(
        results.begin(),
        results.end(),
        [](const WinCandidate& lhs, const WinCandidate& rhs) {
            if (lhs.kind != rhs.kind) {
                return static_cast<std::uint8_t>(lhs.kind) < static_cast<std::uint8_t>(rhs.kind);
            }
            return lhs.id < rhs.id;
        });

    return results;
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

        const IoGuard io(*this);
        if (!io.active()) {
            return Status::failure(Err::Disconnected, "OpenPort 2.0 handle is closed");
        }

        std::size_t offset = 0U;
        while (offset < data.size()) {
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
                    ops_.get_overlapped_result(io.handle(), &ov, &drained, TRUE);
                    return Status::failure(Err::Timeout, "OpenPort 2.0 write timed out");
                }
                if (wait_rc != WAIT_OBJECT_0 + 1U) {
                    ops_.cancel_io_ex(io.handle(), &ov);
                    DWORD drained = 0U;
                    ops_.get_overlapped_result(io.handle(), &ov, &drained, TRUE);
                    return Status::failure(
                        Err::IoError,
                        format_win32_error("OpenPort 2.0 write wait failed", GetLastError()));
                }

                if (ops_.get_overlapped_result(io.handle(), &ov, &written, FALSE) == FALSE) {
                    const DWORD ov_err = GetLastError();
                    if (ov_err == ERROR_SEM_TIMEOUT) {
                        return Status::failure(
                            Err::Timeout,
                            format_win32_error("OpenPort 2.0 overlapped write timed out", ov_err));
                    }
                    if (is_disconnect_error(ov_err) || ov_err == ERROR_OPERATION_ABORTED) {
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

        const IoGuard io(*this);
        if (!io.active()) {
            return PipeReadResult{PipeReadStatus::Disconnected, 0U, "OpenPort 2.0 handle is closed"};
        }

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            DWORD remaining_ms = 0U;
            bool clamped = false;
            if (timeout_ms > 0U) {
                if (now >= deadline) {
                    return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
                }
                const auto rem =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                clamped = rem > static_cast<std::int64_t>(INFINITE - 1U);
                remaining_ms = win32_test::clamp_win32_wait_timeout_ms(rem);
            }

            ResetEvent(read_event_.handle);
            OVERLAPPED ov{};
            ov.hEvent = read_event_.handle;

            DWORD bytes_read = 0U;
            const BOOL ok = ops_.read_file(
                io.handle(),
                buffer.data(),
                static_cast<DWORD>(buffer.size()),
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

                const std::array<HANDLE, 2> waits = {cancel_event_.handle, read_event_.handle};
                const DWORD wait_rc =
                    ops_.wait_for_multiple_objects(2U, waits.data(), FALSE, remaining_ms);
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
                    if (ops_.get_overlapped_result(io.handle(), &ov, &drained, TRUE) != FALSE &&
                        drained > 0U) {
                        return PipeReadResult{
                            PipeReadStatus::Ok,
                            static_cast<std::size_t>(drained),
                            {}};
                    }
                    if (clamped && std::chrono::steady_clock::now() < deadline) {
                        continue;
                    }
                    return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
                }
                if (wait_rc != WAIT_OBJECT_0 + 1U) {
                    ops_.cancel_io_ex(io.handle(), &ov);
                    DWORD drained = 0U;
                    ops_.get_overlapped_result(io.handle(), &ov, &drained, TRUE);
                    return PipeReadResult{
                        PipeReadStatus::IoError,
                        0U,
                        format_win32_error("OpenPort 2.0 read wait failed", GetLastError())};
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
            if (!is_serial_ || timeout_ms == 0U || std::chrono::steady_clock::now() >= deadline) {
                return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
            }
            if (closed_.load(std::memory_order_acquire)) {
                return PipeReadResult{PipeReadStatus::Disconnected, 0U, "OpenPort 2.0 closed"};
            }
        }
    }

    void close() noexcept override {
        std::unique_lock<std::mutex> lock(handle_mutex_);
        closed_.store(true, std::memory_order_release);
        if (cancel_event_.valid()) {
            SetEvent(cancel_event_.handle);
        }
        if (handle_.valid()) {
            ops_.cancel_io_ex(handle_.handle, nullptr);
        }
        io_done_cv_.wait(lock, [this] { return active_ops_ == 0U; });
        handle_.reset();
    }

private:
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
};

[[nodiscard]] Status open_direct_or_serial(
    const WinCandidate& cand,
    std::unique_ptr<BytePipe>& out_pipe) {
    const bool is_serial = (cand.kind == WinTransportKind::Serial);
    ScopedHandle file(CreateFileW(
        cand.open_path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0U,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
        nullptr));
    if (!file.valid()) {
        return map_open_error(GetLastError(), cand.label);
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

        EscapeCommFunction(file.handle, SETDTR);
        EscapeCommFunction(file.handle, SETRTS);
        PurgeComm(
            file.handle,
            PURGE_RXABORT | PURGE_TXABORT | PURGE_RXCLEAR | PURGE_TXCLEAR);
    }

    ScopedHandle cancel_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle read_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle write_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!cancel_ev.valid() || !read_ev.valid() || !write_ev.valid()) {
        return Status::failure(
            Err::IoError,
            format_win32_error("Failed to create overlapped events", GetLastError()));
    }

    out_pipe = std::make_unique<WinOverlappedFilePipe>(
        std::move(file),
        std::move(cancel_ev),
        std::move(read_ev),
        std::move(write_ev),
        is_serial ? kSerialMaxWriteChunk : kDirectMaxWriteChunk,
        is_serial);
    return Status::success();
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
        ScopedHandle write_event) noexcept
        : api_(std::move(api)),
          dev_handle_(std::move(dev_handle)),
          primary_iface_(primary_iface),
          assoc_iface_(assoc_iface),
          data_iface_(data_iface),
          endpoints_(endpoints),
          cancel_event_(std::move(cancel_event)),
          write_event_(std::move(write_event)) {}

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
        return Status::success();
    }

    [[nodiscard]] Status write_all(std::span<const std::uint8_t> data) override {
        if (data.empty()) {
            return Status::success();
        }

        const WriteGuard wg(*this);
        if (!wg.active()) {
            return Status::failure(Err::Disconnected, "OpenPort 2.0 WinUSB handle is closed");
        }

        std::size_t offset = 0U;
        while (offset < data.size()) {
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
                if (api_.get_overlapped_result(data_iface_, &ov, &ov_written, TRUE) == FALSE) {
                    const DWORD ov_err = GetLastError();
                    if (ov_err == ERROR_SEM_TIMEOUT) {
                        return Status::failure(
                            Err::Timeout,
                            format_win32_error("WinUSB write timed out", ov_err));
                    }
                    if (is_disconnect_error(ov_err) || ov_err == ERROR_OPERATION_ABORTED) {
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
                    WaitForMultipleObjects(2U, waits.data(), FALSE, kWriteTimeoutMs);
                if (wait_rc == WAIT_OBJECT_0) {
                    api_.abort_pipe(data_iface_, endpoints_.bulk_out);
                    DWORD drained = 0U;
                    api_.get_overlapped_result(data_iface_, &ov, &drained, TRUE);
                    return Status::failure(Err::Disconnected, "WinUSB write cancelled");
                }
                if (wait_rc == WAIT_TIMEOUT) {
                    api_.abort_pipe(data_iface_, endpoints_.bulk_out);
                    DWORD drained = 0U;
                    api_.get_overlapped_result(data_iface_, &ov, &drained, TRUE);
                    return Status::failure(Err::Timeout, "WinUSB write timed out");
                }
                if (wait_rc != WAIT_OBJECT_0 + 1U) {
                    api_.abort_pipe(data_iface_, endpoints_.bulk_out);
                    DWORD drained = 0U;
                    api_.get_overlapped_result(data_iface_, &ov, &drained, TRUE);
                    return Status::failure(
                        Err::IoError,
                        format_win32_error("WinUSB write wait failed", GetLastError()));
                }

                DWORD ov_written = 0U;
                if (api_.get_overlapped_result(data_iface_, &ov, &ov_written, FALSE) == FALSE) {
                    const DWORD ov_err = GetLastError();
                    if (ov_err == ERROR_SEM_TIMEOUT) {
                        return Status::failure(
                            Err::Timeout,
                            format_win32_error("WinUSB overlapped write timed out", ov_err));
                    }
                    if (is_disconnect_error(ov_err) || ov_err == ERROR_OPERATION_ABORTED) {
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
        if (ring_size_ == 0U && !pump_stopped_ && !closed_.load(std::memory_order_acquire) &&
            timeout_ms > 0U) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
            ring_cv_.wait_until(lock, deadline, [this] {
                return ring_size_ > 0U || pump_stopped_ || closed_.load(std::memory_order_acquire);
            });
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

        if (pump_stopped_ || closed_.load(std::memory_order_acquire)) {
            return PipeReadResult{
                PipeReadStatus::Disconnected,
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

    void push_ring_bytes(const UCHAR* bytes, std::size_t count) {
        if (count == 0U) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(ring_mutex_);
            for (std::size_t i = 0U; i < count; ++i) {
                if (ring_size_ == kWinUsbRingCapacity) {
                    ring_head_ = (ring_head_ + 1U) % kWinUsbRingCapacity;
                    --ring_size_;
                }
                const std::size_t tail = (ring_head_ + ring_size_) % kWinUsbRingCapacity;
                ring_[tail] = bytes[i];
                ++ring_size_;
            }
        }
        ring_cv_.notify_all();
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

            if (pump_stopped_ || closed_.load(std::memory_order_acquire) ||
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
            if (api_.get_overlapped_result(data_iface_, &slot.ov, &transferred, TRUE) == FALSE) {
                const DWORD err = GetLastError();
                if (!closed_.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> lock(ring_mutex_);
                    pump_error_ = format_win32_error("WinUSB bulk read failed", err);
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
            std::lock_guard<std::mutex> lock(ring_mutex_);
            pump_error_ = format_win32_error("WinUSB bulk read submit failed", err);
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
                std::lock_guard<std::mutex> lock(ring_mutex_);
                pump_stopped_ = true;
                pump_error_ = "Failed to create WinUSB read slot event";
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

        std::size_t head = 0U;
        while (!fatal && !closed_.load(std::memory_order_acquire)) {
            const std::array<HANDLE, 2> waits = {cancel_event_.handle, slots[head].event.handle};
            const DWORD rc = WaitForMultipleObjects(2U, waits.data(), FALSE, INFINITE);
            if (rc == WAIT_OBJECT_0) {
                break;
            }
            if (rc != WAIT_OBJECT_0 + 1U) {
                std::lock_guard<std::mutex> lock(ring_mutex_);
                pump_error_ = format_win32_error("WinUSB wait failed", GetLastError());
                break;
            }

            ReadSlot& slot = slots[head];
            if (slot.sync_ready) {
                const std::size_t bytes = slot.sync_bytes;
                slot.sync_ready = false;
                slot.sync_bytes = 0U;
                if (bytes > 0U) {
                    push_ring_bytes(slot.buf.data(), bytes);
                }
            } else if (slot.pending) {
                DWORD transferred = 0U;
                const BOOL ok =
                    api_.get_overlapped_result(data_iface_, &slot.ov, &transferred, FALSE);
                if (ok == FALSE) {
                    const DWORD err = GetLastError();
                    if (err == ERROR_IO_INCOMPLETE) {
                        continue;
                    }
                    slot.pending = false;
                    if (!closed_.load(std::memory_order_acquire)) {
                        std::lock_guard<std::mutex> lock(ring_mutex_);
                        pump_error_ = format_win32_error("WinUSB bulk read failed", err);
                    }
                    fatal = true;
                    break;
                }

                slot.pending = false;
                if (transferred > 0U) {
                    push_ring_bytes(slot.buf.data(), static_cast<std::size_t>(transferred));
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
                api_.get_overlapped_result(data_iface_, &slot.ov, &drained, TRUE);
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

    std::mutex close_mutex_;
    bool close_complete_ = false;
    std::atomic<bool> closed_{false};

    std::mutex write_mutex_;
    std::condition_variable write_done_cv_;
    std::size_t active_writes_ = 0U;

    std::mutex ring_mutex_;
    std::condition_variable ring_cv_;
    std::array<std::uint8_t, kWinUsbRingCapacity> ring_{};
    std::size_t ring_head_ = 0U;
    std::size_t ring_size_ = 0U;
    bool pump_stopped_ = false;
    std::string pump_error_;

    std::thread pump_thread_;
};

[[nodiscard]] Status open_winusb(
    const WinCandidate& cand,
    std::unique_ptr<BytePipe>& out_pipe) {
    WinUsbApi api;
    if (!api.load()) {
        return Status::failure(
            Err::IoError,
            "Failed to load winusb.dll dynamically for OpenPort 2.0 WinUSB endpoint");
    }

    ScopedHandle dev_handle(CreateFileW(
        cand.open_path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0U,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
        nullptr));
    if (!dev_handle.valid()) {
        return map_open_error(GetLastError(), cand.label);
    }

    WinUsbInterfaceHandle primary_iface = nullptr;
    if (api.initialize(dev_handle.handle, &primary_iface) == FALSE || primary_iface == nullptr) {
        return Status::failure(
            Err::IoError,
            format_win32_error("WinUsb_Initialize failed", GetLastError()));
    }

    WinUsbInterfaceHandle assoc_iface = nullptr;
    WinUsbInterfaceHandle data_iface = nullptr;
    std::optional<BulkEndpoints> endpoints = find_bulk_endpoints(api, primary_iface);
    if (endpoints.has_value()) {
        data_iface = primary_iface;
    } else {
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

    ScopedHandle cancel_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle write_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!cancel_ev.valid() || !write_ev.valid()) {
        if (assoc_iface != nullptr) {
            api.free_iface(assoc_iface);
        }
        api.free_iface(primary_iface);
        return Status::failure(
            Err::IoError,
            format_win32_error("Failed to create WinUSB synchronization events", GetLastError()));
    }

    auto pipe = std::make_unique<WinUsbPipe>(
        std::move(api),
        std::move(dev_handle),
        primary_iface,
        assoc_iface,
        data_iface,
        *endpoints,
        std::move(cancel_ev),
        std::move(write_ev));

    const Status init_st = pipe->start_pump_and_init_rtc();
    if (!init_st.ok()) {
        return init_st;
    }

    out_pipe = std::move(pipe);
    return Status::success();
}

} // namespace

ProbeResult platform_probe() {
    const std::vector<WinCandidate> candidates = enumerate_win_candidates();

    ProbeResult result;
    result.endpoints.reserve(candidates.size());

    bool has_ready = false;
    std::string blocked_guidance;
    for (const WinCandidate& cand : candidates) {
        Endpoint ep;
        ep.id = cand.id;
        ep.label = cand.label;
        ep.health = cand.health;
        ep.guidance = cand.guidance;
        if (cand.health == EndpointHealth::Ready) {
            has_ready = true;
        } else if (cand.health == EndpointHealth::DriverBlocked && blocked_guidance.empty()) {
            blocked_guidance = cand.guidance;
        }
        result.endpoints.push_back(std::move(ep));
    }

    if (has_ready) {
        result.summary = ProbeSummary::Ready;
    } else if (!blocked_guidance.empty()) {
        result.summary = ProbeSummary::DriverBlocked;
        result.guidance = std::move(blocked_guidance);
    } else {
        result.summary = ProbeSummary::NotFound;
        result.guidance = "Connect an OpenPort 2.0 cable over USB.";
    }

    return result;
}

Status platform_open_pipe(
    std::string_view endpoint_id,
    std::unique_ptr<BytePipe>& out_pipe,
    std::string& out_label) {
    out_pipe.reset();
    out_label.clear();

    const std::vector<WinCandidate> candidates = enumerate_win_candidates();
    if (candidates.empty()) {
        return Status::failure(
            Err::NotFound,
            "No OpenPort 2.0 device found",
            "Connect an OpenPort 2.0 cable over USB.");
    }

    const WinCandidate* chosen = nullptr;
    if (!endpoint_id.empty()) {
        const std::string target = to_lower_ascii(endpoint_id);
        for (const WinCandidate& cand : candidates) {
            if (to_lower_ascii(cand.id) == target) {
                chosen = &cand;
                break;
            }
        }
        if (chosen == nullptr) {
            return Status::failure(
                Err::NotFound,
                "Requested OpenPort 2.0 endpoint was not found: " + std::string(endpoint_id));
        }
    } else {
        for (const WinCandidate& cand : candidates) {
            if (cand.health == EndpointHealth::Ready) {
                chosen = &cand;
                break;
            }
        }
        if (chosen == nullptr) {
            chosen = &candidates.front();
        }
    }

    if (chosen->health == EndpointHealth::DriverBlocked) {
        return Status::failure(
            Err::DriverBlocked,
            "OpenPort 2.0 driver is blocked by Windows",
            chosen->guidance);
    }

    Status st = Status::success();
    switch (chosen->kind) {
    case WinTransportKind::Direct:
    case WinTransportKind::Serial:
        st = open_direct_or_serial(*chosen, out_pipe);
        break;
    case WinTransportKind::WinUsb:
        st = open_winusb(*chosen, out_pipe);
        break;
    case WinTransportKind::Blocked:
        return Status::failure(
            Err::DriverBlocked,
            "OpenPort 2.0 driver is blocked by Windows",
            chosen->guidance);
    }

    if (st.ok()) {
        out_label = chosen->label;
    }
    return st;
}

namespace win32_test {

void WinUsbApi::unload() noexcept {
    if (module != nullptr) {
        FreeLibrary(module);
        module = nullptr;
    }
}

bool WinUsbApi::load() noexcept {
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

WinFileIoOps default_win_file_io_ops() noexcept {
    WinFileIoOps ops{};
    ops.write_file = &default_write_file;
    ops.read_file = &default_read_file;
    ops.get_overlapped_result = &default_get_overlapped_result;
    ops.wait_for_multiple_objects = &default_wait_for_multiple_objects;
    ops.cancel_io_ex = &default_cancel_io_ex;
    return ops;
}

std::unique_ptr<BytePipe> make_winusb_pipe(
    WinUsbApi api,
    HANDLE dev_handle,
    WinUsbInterfaceHandle primary_iface,
    WinUsbInterfaceHandle assoc_iface,
    WinUsbInterfaceHandle data_iface,
    BulkEndpoints endpoints,
    bool start_pump) {
    ScopedHandle cancel_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle write_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!cancel_ev.valid() || !write_ev.valid()) {
        return nullptr;
    }
    auto pipe = std::make_unique<WinUsbPipe>(
        std::move(api),
        ScopedHandle(dev_handle),
        primary_iface,
        assoc_iface,
        data_iface,
        endpoints,
        std::move(cancel_ev),
        std::move(write_ev));
    if (start_pump) {
        pipe->start_pump_only();
    }
    return pipe;
}

std::unique_ptr<BytePipe> make_overlapped_file_pipe(
    HANDLE file_handle,
    std::size_t max_write_chunk,
    bool is_serial,
    WinFileIoOps ops) {
    ScopedHandle cancel_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle read_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle write_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!cancel_ev.valid() || !read_ev.valid() || !write_ev.valid()) {
        return nullptr;
    }
    return std::make_unique<WinOverlappedFilePipe>(
        ScopedHandle(file_handle),
        std::move(cancel_ev),
        std::move(read_ev),
        std::move(write_ev),
        max_write_chunk,
        is_serial,
        ops);
}

std::vector<std::wstring> parse_reg_multi_sz(std::span<const wchar_t> buf) {
    std::vector<std::wstring> out;
    std::size_t pos = 0U;
    while (pos < buf.size() && buf[pos] != L'\0') {
        const std::size_t len = wcsnlen(buf.data() + pos, buf.size() - pos);
        if (len == 0U) {
            break;
        }
        out.emplace_back(buf.data() + pos, len);
        pos += len + 1U;
    }
    return out;
}

std::optional<GUID> parse_guid_string(std::wstring_view text) noexcept {
    return openport2::detail::parse_guid_string(text);
}

std::vector<GUID> parse_reg_multi_sz_guids(std::span<const wchar_t> buf) {
    std::vector<GUID> guids;
    for (const std::wstring& entry : parse_reg_multi_sz(buf)) {
        const auto parsed = openport2::detail::parse_guid_string(entry);
        if (parsed.has_value()) {
            guids.push_back(*parsed);
        }
    }
    return guids;
}

DWORD clamp_win32_wait_timeout_ms(std::int64_t remaining_ms) noexcept {
    return static_cast<DWORD>(std::clamp<std::int64_t>(
        remaining_ms,
        1,
        static_cast<std::int64_t>(INFINITE - 1U)));
}

} // namespace win32_test

} // namespace openport2::detail
