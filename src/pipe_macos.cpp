#include "byte_pipe.hpp"
#include "posix_serial.hpp"
#include "posix_serial_internal.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/serial/IOSerialKeys.h>
#include <IOKit/usb/IOUSBLib.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace openport2::detail {

namespace {

constexpr std::int32_t kOpenPortVid = 0x0403;
constexpr std::int32_t kOpenPortPidMain = 0xCC4D;
constexpr std::int32_t kOpenPortPidAlt = 0xCC4C;

std::atomic<macos_test::AccessFn> g_access_fn{nullptr};

int call_access(const char* path, int mode) noexcept {
    const auto fn = g_access_fn.load(std::memory_order_acquire);
    if (fn != nullptr) {
        return fn(path, mode);
    }
    return ::access(path, mode);
}

struct ScopedIoObject {
    io_object_t obj = 0U;

    explicit ScopedIoObject(io_object_t o = 0U) noexcept : obj(o) {}
    ~ScopedIoObject() {
        if (obj != 0U) {
            IOObjectRelease(obj);
        }
    }

    ScopedIoObject(const ScopedIoObject&) = delete;
    ScopedIoObject& operator=(const ScopedIoObject&) = delete;
    ScopedIoObject(ScopedIoObject&& other) noexcept : obj(std::exchange(other.obj, 0U)) {}
    ScopedIoObject& operator=(ScopedIoObject&&) = delete;
};

struct ScopedCfRef {
    CFTypeRef ref = nullptr;

    explicit ScopedCfRef(CFTypeRef r = nullptr) noexcept : ref(r) {}
    ~ScopedCfRef() {
        if (ref != nullptr) {
            CFRelease(ref);
        }
    }

    ScopedCfRef(const ScopedCfRef&) = delete;
    ScopedCfRef& operator=(const ScopedCfRef&) = delete;
    ScopedCfRef(ScopedCfRef&& other) noexcept : ref(std::exchange(other.ref, nullptr)) {}
    ScopedCfRef& operator=(ScopedCfRef&&) = delete;
};

[[nodiscard]] std::optional<std::string> cf_string_to_std(CFTypeRef value) {
    if (value == nullptr || CFGetTypeID(value) != CFStringGetTypeID()) {
        return std::nullopt;
    }
    const auto cf_str = static_cast<CFStringRef>(value);
    const CFIndex length = CFStringGetLength(cf_str);
    const CFIndex max_size = CFStringGetMaximumSizeForEncoding(length, kCFStringEncodingUTF8) + 1;
    if (max_size <= 1) {
        return std::nullopt;
    }
    std::string out(static_cast<std::size_t>(max_size), '\0');
    if (CFStringGetCString(cf_str, out.data(), max_size, kCFStringEncodingUTF8) == FALSE) {
        return std::nullopt;
    }
    out.resize(std::char_traits<char>::length(out.c_str()));
    return out;
}

[[nodiscard]] std::optional<std::int32_t> query_usb_int_property(
    io_registry_entry_t entry,
    const char* key_name) {
    const ScopedCfRef key(
        CFStringCreateWithCString(kCFAllocatorDefault, key_name, kCFStringEncodingUTF8));
    if (key.ref == nullptr) {
        return std::nullopt;
    }
    const ScopedCfRef prop(IORegistryEntrySearchCFProperty(
        entry,
        kIOServicePlane,
        static_cast<CFStringRef>(key.ref),
        kCFAllocatorDefault,
        kIORegistryIterateRecursively | kIORegistryIterateParents));
    if (prop.ref == nullptr || CFGetTypeID(prop.ref) != CFNumberGetTypeID()) {
        return std::nullopt;
    }
    std::int32_t out = 0;
    if (CFNumberGetValue(static_cast<CFNumberRef>(prop.ref), kCFNumberSInt32Type, &out) == FALSE) {
        return std::nullopt;
    }
    return out;
}

[[nodiscard]] std::string basename_of(std::string_view path) {
    const std::size_t slash = path.find_last_of('/');
    if (slash == std::string_view::npos) {
        return std::string(path);
    }
    return std::string(path.substr(slash + 1U));
}

struct MacCandidate {
    std::string id;
    std::string label;
    std::string path;
    EndpointHealth health = EndpointHealth::Ready;
    std::string guidance;
};

struct MacEnumerationResult {
    std::vector<MacCandidate> candidates;
    bool scan_failed = false;
    std::string error_detail;
};

[[nodiscard]] MacEnumerationResult enumerate_mac_candidates() {
    MacEnumerationResult scan;

    CFMutableDictionaryRef matching = IOServiceMatching(kIOSerialBSDServiceValue);
    if (matching == nullptr) {
        scan.scan_failed = true;
        scan.error_detail = "IOServiceMatching failed for macOS serial devices";
        return scan;
    }

    io_iterator_t raw_iter = 0U;
    const kern_return_t kr = IOServiceGetMatchingServices(MACH_PORT_NULL, matching, &raw_iter);
    if (kr != KERN_SUCCESS) {
        scan.scan_failed = true;
        scan.error_detail =
            "IOServiceGetMatchingServices failed with kern_return_t " + std::to_string(kr);
        return scan;
    }
    const ScopedIoObject iter(raw_iter);

    const ScopedCfRef callout_key(
        CFStringCreateWithCString(kCFAllocatorDefault, kIOCalloutDeviceKey, kCFStringEncodingUTF8));
    if (callout_key.ref == nullptr) {
        scan.scan_failed = true;
        scan.error_detail = "Failed to create CoreFoundation key for macOS serial enumeration";
        return scan;
    }

    constexpr int kMaxIteratorRetries = 4;
    for (int attempt = 0; attempt < kMaxIteratorRetries; ++attempt) {
        bool invalidated = false;

        for (;;) {
            const ScopedIoObject service(IOIteratorNext(iter.obj));
            if (service.obj == 0U) {
                if (IOIteratorIsValid(iter.obj) == FALSE) {
                    scan.candidates.clear();
                    IOIteratorReset(iter.obj);
                    invalidated = true;
                }
                break;
            }

            const auto vid = query_usb_int_property(service.obj, "idVendor");
            const auto pid = query_usb_int_property(service.obj, "idProduct");
            if (!vid.has_value() || !pid.has_value()) {
                continue;
            }
            if (*vid != kOpenPortVid || (*pid != kOpenPortPidMain && *pid != kOpenPortPidAlt)) {
                continue;
            }

            const ScopedCfRef callout_prop(IORegistryEntryCreateCFProperty(
                service.obj,
                static_cast<CFStringRef>(callout_key.ref),
                kCFAllocatorDefault,
                0U));
            const auto callout_path = cf_string_to_std(callout_prop.ref);
            if (!callout_path.has_value() || callout_path->empty()) {
                continue;
            }

            MacCandidate cand;
            cand.id = "macos-serial:" + *callout_path;
            cand.label = "OpenPort 2.0 (" + basename_of(*callout_path) + ")";
            cand.path = *callout_path;

            if (call_access(cand.path.c_str(), R_OK | W_OK) != 0) {
                const int err = errno;
                if (err == EACCES || err == EPERM) {
                    cand.health = EndpointHealth::PermissionDenied;
                    cand.guidance = "Grant read/write access to " + cand.path +
                                    " or check macOS USB accessory permissions.";
                } else {
                    // Skip vanished (ENOENT/ENODEV/ENXIO) or unreadable (e.g. EIO) nodes
                    // rather than misclassifying them as Ready.
                    continue;
                }
            }

            scan.candidates.push_back(std::move(cand));
        }

        if (!invalidated) {
            break;
        }
    }

    std::sort(
        scan.candidates.begin(),
        scan.candidates.end(),
        [](const MacCandidate& lhs, const MacCandidate& rhs) { return lhs.id < rhs.id; });

    return scan;
}

} // namespace

namespace macos_test {

void set_access_fn(AccessFn fn) noexcept {
    g_access_fn.store(fn, std::memory_order_release);
}

} // namespace macos_test

ProbeResult platform_probe() {
    const MacEnumerationResult scan = enumerate_mac_candidates();

    ProbeResult result;
    if (scan.scan_failed) {
        result.summary = ProbeSummary::NotFound;
        result.guidance =
            "macOS IOKit serial device enumeration failed (" + scan.error_detail +
            "). Check macOS USB/IOKit permissions or retry.";
        return result;
    }

    result.endpoints.reserve(scan.candidates.size());

    bool has_ready = false;
    std::string denied_guidance;
    for (const MacCandidate& cand : scan.candidates) {
        Endpoint ep;
        ep.id = cand.id;
        ep.label = cand.label;
        ep.health = cand.health;
        ep.guidance = cand.guidance;
        if (cand.health == EndpointHealth::Ready) {
            has_ready = true;
        } else if (cand.health == EndpointHealth::PermissionDenied && denied_guidance.empty()) {
            denied_guidance = cand.guidance;
        }
        result.endpoints.push_back(std::move(ep));
    }

    if (has_ready) {
        result.summary = ProbeSummary::Ready;
    } else if (!denied_guidance.empty()) {
        result.summary = ProbeSummary::PermissionDenied;
        result.guidance = std::move(denied_guidance);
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

    const MacEnumerationResult scan = enumerate_mac_candidates();
    if (scan.scan_failed) {
        return Status::failure(
            Err::IoError,
            "Failed to enumerate macOS OpenPort 2.0 devices: " + scan.error_detail,
            "macOS IOKit serial device enumeration failed. Check macOS USB/IOKit permissions or retry.");
    }
    if (scan.candidates.empty()) {
        return Status::failure(
            Err::NotFound,
            "No OpenPort 2.0 device found",
            "Connect an OpenPort 2.0 cable over USB.");
    }

    const MacCandidate* chosen = nullptr;
    if (!endpoint_id.empty()) {
        for (const MacCandidate& cand : scan.candidates) {
            if (cand.id == endpoint_id) {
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
        for (const MacCandidate& cand : scan.candidates) {
            if (cand.health == EndpointHealth::Ready) {
                chosen = &cand;
                break;
            }
        }
        if (chosen == nullptr) {
            chosen = &scan.candidates.front();
        }
    }

    const std::string perm_guidance =
        chosen->guidance.empty()
            ? ("Grant read/write access to " + chosen->path +
               " or check macOS USB accessory permissions.")
            : chosen->guidance;

    const Status st = open_posix_serial_pipe(chosen->path, perm_guidance, out_pipe);
    if (st.ok()) {
        out_label = chosen->label;
    }
    return st;
}

} // namespace openport2::detail
