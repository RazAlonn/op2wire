#include "byte_pipe.hpp"
#include "pipe_win32_common.hpp"
#include "pipe_win32_internal.hpp"

#include <cfgmgr32.h>
#include <setupapi.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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

constexpr ULONG kProbNotConfigured = 1U;     // CM_PROB_NOT_CONFIGURED (Code 1)
constexpr ULONG kProbFailedStart = 10U;      // CM_PROB_FAILED_START (Code 10)
constexpr ULONG kProbRegistry = 19U;         // CM_PROB_REGISTRY (Code 19)
constexpr ULONG kProbFailedInstall = 28U;    // CM_PROB_FAILED_INSTALL (Code 28)
constexpr ULONG kProbDriverFailedLoad = 39U; // CM_PROB_DRIVER_FAILED_LOAD (Code 39)
constexpr ULONG kProbDriverBlocked = 48U;    // CM_PROB_DRIVER_BLOCKED (Code 48)
constexpr ULONG kProbUnsignedDriver = 52U;   // CM_PROB_UNSIGNED_DRIVER (Code 52)

struct ScopedDevInfo {
    HDEVINFO info = win32::invalid_handle();

    explicit ScopedDevInfo(HDEVINFO h) noexcept : info(h) {}
    ~ScopedDevInfo() {
        if (info != win32::invalid_handle() && info != nullptr) {
            SetupDiDestroyDeviceInfoList(info);
        }
    }

    ScopedDevInfo(const ScopedDevInfo&) = delete;
    ScopedDevInfo& operator=(const ScopedDevInfo&) = delete;
    ScopedDevInfo(ScopedDevInfo&&) = delete;
    ScopedDevInfo& operator=(ScopedDevInfo&&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return info != win32::invalid_handle() && info != nullptr;
    }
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

[[nodiscard]] bool device_id_matches_target(
    std::string_view dev_lower,
    std::string_view target) noexcept {
    std::size_t pos = 0U;
    while ((pos = dev_lower.find(target, pos)) != std::string_view::npos) {
        const bool left_ok = (pos == 0U || dev_lower[pos - 1U] == '&');
        const std::size_t end = pos + target.size();
        const bool right_ok = (end == dev_lower.size() || dev_lower[end] == '&');
        if (left_ok && right_ok) {
            return true;
        }
        ++pos;
    }
    return false;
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
        if (win32_test::contains_openport_vid_pid(id)) {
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

[[nodiscard]] std::optional<std::string> query_registry_property_utf8(
    HDEVINFO dev_info,
    SP_DEVINFO_DATA& dev_data,
    DWORD prop) {
    DWORD reg_type = 0U;
    DWORD required = 0U;
    SetupDiGetDeviceRegistryPropertyW(dev_info, &dev_data, prop, &reg_type, nullptr, 0U, &required);
    if (required == 0U) {
        return std::nullopt;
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
        return std::nullopt;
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
    return std::nullopt;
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
    if (required < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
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

    return win32_test::extract_interface_detail_path(
        std::span<const std::uint8_t>(detail_buf.data(), detail_buf.size()));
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

                const auto service_opt =
                    query_registry_property_utf8(dev_info.info, dev_data, SPDRP_SERVICE);
                const auto route = win32_test::classify_openport_interface_service(
                    service_opt.has_value()
                        ? std::optional<std::string_view>(*service_opt)
                        : std::nullopt);
                if (!route.has_value()) {
                    continue;
                }

                const std::string inst_id = wide_to_utf8(query_devnode_instance_id(dev_data.DevInst));
                const std::string path_utf8 = wide_to_utf8(*path);

                WinCandidate cand;
                cand.open_path = *path;
                cand.health = EndpointHealth::Ready;
                if (*route == win32_test::OpenPortInterfaceRoute::WinUsb) {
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
    //    (a) Broken, missing, or blocked driver states (Codes 1, 10, 19, 28, 39, 48, 52)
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
                const auto hw_ids_opt =
                    query_registry_property_utf8(dev_info.info, dev_data, SPDRP_HARDWAREID);
                const std::string_view hw_ids =
                    hw_ids_opt.has_value() ? std::string_view(*hw_ids_opt) : std::string_view{};
                if (!win32_test::contains_openport_vid_pid(inst_id) &&
                    !win32_test::contains_openport_vid_pid(hw_ids)) {
                    continue;
                }

                if (!inst_id.empty() && seen_instances.contains(to_lower_ascii(inst_id))) {
                    continue;
                }

                ULONG status = 0U;
                ULONG problem = 0U;
                if (CM_Get_DevNode_Status(&status, &problem, dev_data.DevInst, 0U) == CR_SUCCESS &&
                    (status & DN_HAS_PROBLEM) != 0U &&
                    win32_test::is_blocked_driver_problem(problem)) {
                    WinCandidate cand;
                    cand.kind = WinTransportKind::Blocked;
                    const std::string blocked_key =
                        !inst_id.empty()
                            ? to_lower_ascii(inst_id)
                            : ("devinst-" + std::to_string(dev_data.DevInst));
                    cand.id = "win-blocked:" + blocked_key;
                    cand.label = win32_test::format_driver_problem_label(problem);
                    cand.health = EndpointHealth::DriverBlocked;
                    cand.guidance = win32_test::format_driver_problem_guidance(problem);
                    add_candidate(std::move(cand), inst_id);
                    continue;
                }

                if (inst_id.empty()) {
                    continue;
                }

                const auto service_opt =
                    query_registry_property_utf8(dev_info.info, dev_data, SPDRP_SERVICE);
                if (!service_opt.has_value() || to_lower_ascii(*service_opt) != "winusb") {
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
                    const auto parsed_guid = win32_test::parse_guid_string(guid_str);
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
                        if (!win32_test::devnode_instance_ids_match(matched_inst, inst_id)) {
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
        st = win32::open_overlapped_pipe(chosen->open_path, chosen->label, false, out_pipe);
        break;
    case WinTransportKind::Serial:
        st = win32::open_overlapped_pipe(chosen->open_path, chosen->label, true, out_pipe);
        break;
    case WinTransportKind::WinUsb:
        st = win32::open_winusb_pipe(chosen->open_path, chosen->label, out_pipe);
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

std::vector<GUID> parse_reg_multi_sz_guids(std::span<const wchar_t> buf) {
    std::vector<GUID> guids;
    for (const std::wstring& entry : parse_reg_multi_sz(buf)) {
        const auto parsed = parse_guid_string(entry);
        if (parsed.has_value()) {
            guids.push_back(*parsed);
        }
    }
    return guids;
}

bool is_blocked_driver_problem(ULONG problem) noexcept {
    switch (problem) {
    case kProbNotConfigured:
    case kProbFailedStart:
    case kProbRegistry:
    case kProbFailedInstall:
    case kProbDriverFailedLoad:
    case kProbDriverBlocked:
    case kProbUnsignedDriver:
        return true;
    default:
        return false;
    }
}

std::string format_driver_problem_label(ULONG problem) {
    const std::string code_str = std::to_string(problem);
    switch (problem) {
    case kProbDriverFailedLoad:
    case kProbDriverBlocked:
    case kProbUnsignedDriver:
        return "OpenPort 2.0 (Driver Blocked, Code " + code_str + ")";
    case kProbFailedInstall:
        return "OpenPort 2.0 (Driver Missing, Code " + code_str + ")";
    case kProbNotConfigured:
        return "OpenPort 2.0 (Driver Not Configured, Code " + code_str + ")";
    case kProbRegistry:
        return "OpenPort 2.0 (Driver Registry Error, Code " + code_str + ")";
    case kProbFailedStart:
    default:
        return "OpenPort 2.0 (Driver Error, Code " + code_str + ")";
    }
}

std::string format_driver_problem_guidance(ULONG problem) {
    constexpr std::string_view kInstallWinUsb =
        "Install openport-winusb (Microsoft-signed WinUSB driver, "
        "works with Windows 11 Memory Integrity enabled).";
    switch (problem) {
    case kProbDriverFailedLoad:
    case kProbDriverBlocked:
    case kProbUnsignedDriver:
        return "Windows blocked the OpenPort 2.0 driver (Code " + std::to_string(problem) +
               "). " + std::string(kInstallWinUsb);
    case kProbFailedInstall:
        return "No driver is installed for the OpenPort 2.0 cable (Code 28). " +
               std::string(kInstallWinUsb);
    case kProbNotConfigured:
        return "The OpenPort 2.0 driver is not configured properly (Code 1). " +
               std::string(kInstallWinUsb);
    case kProbRegistry:
        return "Windows reported a driver registry error for OpenPort 2.0 (Code 19). " +
               std::string(kInstallWinUsb);
    case kProbFailedStart:
        return "The OpenPort 2.0 driver failed to start (Code 10). " +
               std::string(kInstallWinUsb);
    default:
        return "Windows reported a driver error for OpenPort 2.0 (Code " +
               std::to_string(problem) + "). " + std::string(kInstallWinUsb);
    }
}

bool devnode_instance_ids_match(std::string_view lhs, std::string_view rhs) noexcept {
    if (lhs.empty() || rhs.empty() || lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t i = 0U; i < lhs.size(); ++i) {
        const char a = (lhs[i] >= 'A' && lhs[i] <= 'Z')
                           ? static_cast<char>(lhs[i] - 'A' + 'a')
                           : lhs[i];
        const char b = (rhs[i] >= 'A' && rhs[i] <= 'Z')
                           ? static_cast<char>(rhs[i] - 'A' + 'a')
                           : rhs[i];
        if (a != b) {
            return false;
        }
    }
    return true;
}

bool contains_openport_vid_pid(std::string_view text) {
    std::size_t start = 0U;
    while (start <= text.size()) {
        const std::size_t semi = text.find(';', start);
        const std::string_view entry = (semi == std::string_view::npos)
                                           ? text.substr(start)
                                           : text.substr(start, semi - start);
        const std::size_t first_sep = entry.find('\\');
        if (first_sep != std::string_view::npos && first_sep > 0U) {
            const std::size_t dev_start = first_sep + 1U;
            const std::size_t second_sep = entry.find('\\', dev_start);
            const std::string_view device_id =
                (second_sep == std::string_view::npos)
                    ? entry.substr(dev_start)
                    : entry.substr(dev_start, second_sep - dev_start);
            if (!device_id.empty()) {
                const std::string dev_lower = to_lower_ascii(device_id);
                if (device_id_matches_target(dev_lower, "vid_0403&pid_cc4d") ||
                    device_id_matches_target(dev_lower, "vid_0403&pid_cc4c")) {
                    return true;
                }
            }
        }
        if (semi == std::string_view::npos) {
            break;
        }
        start = semi + 1U;
    }
    return false;
}

std::optional<OpenPortInterfaceRoute> classify_openport_interface_service(
    std::optional<std::string_view> service) {
    if (!service.has_value() || service->empty()) {
        return std::nullopt;
    }
    if (to_lower_ascii(*service) == "winusb") {
        return OpenPortInterfaceRoute::WinUsb;
    }
    return OpenPortInterfaceRoute::Direct;
}

std::optional<std::wstring> extract_interface_detail_path(
    std::span<const std::uint8_t> detail_buf) {
    if (detail_buf.size() < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
        return std::nullopt;
    }
    constexpr std::size_t kPathOffset = offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_W, DevicePath);
    const std::size_t avail_bytes = detail_buf.size() - kPathOffset;
    const std::size_t max_chars = avail_bytes / sizeof(wchar_t);
    if (max_chars == 0U) {
        return std::nullopt;
    }
    std::wstring path(max_chars, L'\0');
    std::memcpy(path.data(), detail_buf.data() + kPathOffset, max_chars * sizeof(wchar_t));
    const std::size_t len = wcsnlen(path.data(), max_chars);
    if (len == 0U) {
        return std::nullopt;
    }
    path.resize(len);
    return path;
}

} // namespace win32_test

} // namespace openport2::detail
