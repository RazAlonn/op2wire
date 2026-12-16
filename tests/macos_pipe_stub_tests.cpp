#include "byte_pipe.hpp"
#include "posix_serial_internal.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/serial/IOSerialKeys.h>
#include <IOKit/usb/IOUSBLib.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

void check_impl(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL macos_pipe_stub_tests.cpp:" << line << ": " << expr << '\n';
        ++g_failures;
    }
}

#define CHECK(expr) check_impl((expr), #expr, __LINE__)

constexpr CFTypeID kCfStringTypeId = 100UL;
constexpr CFTypeID kCfNumberTypeId = 101UL;
constexpr CFTypeID kCfDictTypeId = 102UL;

struct FakeCfObject {
    CFTypeID type_id = 0UL;
    std::string str_val;
    std::int32_t int_val = 0;
};

struct FakeServiceDesc {
    std::int32_t vid = 0;
    std::int32_t pid = 0;
    std::string callout_path;
};

struct MockIoKitState {
    std::vector<std::vector<FakeServiceDesc>> attempts;
    std::vector<bool> invalidate_after_attempt;
    std::size_t current_attempt = 0U;
    std::size_t current_index = 0U;
    bool iterator_valid = true;
    int reset_calls = 0;
    int live_cf_refs = 0;
    int live_io_refs = 0;
    bool matching_returns_null = false;
    kern_return_t matching_services_result = KERN_SUCCESS;
    std::vector<FakeServiceDesc> active_handles;

    void reset() {
        attempts.clear();
        invalidate_after_attempt.clear();
        current_attempt = 0U;
        current_index = 0U;
        iterator_valid = true;
        reset_calls = 0;
        live_cf_refs = 0;
        live_io_refs = 0;
        matching_returns_null = false;
        matching_services_result = KERN_SUCCESS;
        active_handles.clear();
    }
};

MockIoKitState g_io;

constexpr io_iterator_t kMockIteratorHandle = 1U;
constexpr io_object_t kFirstServiceHandle = 100U;

struct ScopedTempFile {
    std::string path;

    explicit ScopedTempFile(std::string p) : path(std::move(p)) {}
    ~ScopedTempFile() {
        if (!path.empty()) {
            const int rc_chmod = ::chmod(path.c_str(), 0600);
            (void)rc_chmod;
            const int rc_unlink = ::unlink(path.c_str());
            (void)rc_unlink;
        }
    }

    ScopedTempFile(const ScopedTempFile&) = delete;
    ScopedTempFile& operator=(const ScopedTempFile&) = delete;
};

std::string make_temp_path(std::string_view suffix) {
    static std::atomic<int> counter{0};
    const int seq = counter.fetch_add(1, std::memory_order_relaxed);
    return "/tmp/openport2_macos_stub_" + std::to_string(static_cast<long>(::getpid())) + "_" +
           std::to_string(seq) + "_" + std::string(suffix);
}

bool create_rw_file(const std::string& path) {
    const int fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0600);
    if (fd < 0) {
        return false;
    }
    const int rc = ::close(fd);
    return rc == 0;
}

} // namespace

extern "C" {

void CFRelease(CFTypeRef cf) {
    if (cf == nullptr) {
        return;
    }
    const auto* obj = static_cast<const FakeCfObject*>(cf);
    --g_io.live_cf_refs;
    delete obj;
}

CFTypeID CFGetTypeID(CFTypeRef cf) {
    if (cf == nullptr) {
        return 0UL;
    }
    return static_cast<const FakeCfObject*>(cf)->type_id;
}

CFTypeID CFStringGetTypeID() {
    return kCfStringTypeId;
}

CFTypeID CFNumberGetTypeID() {
    return kCfNumberTypeId;
}

CFIndex CFStringGetLength(CFStringRef the_string) {
    if (the_string == nullptr) {
        return 0;
    }
    const auto* obj = reinterpret_cast<const FakeCfObject*>(the_string);
    return static_cast<CFIndex>(obj->str_val.size());
}

CFIndex CFStringGetMaximumSizeForEncoding(CFIndex length, CFStringEncoding encoding) {
    (void)encoding;
    return length * 4;
}

Boolean CFStringGetCString(
    CFStringRef the_string,
    char* buffer,
    CFIndex buffer_size,
    CFStringEncoding encoding) {
    (void)encoding;
    if (the_string == nullptr || buffer == nullptr || buffer_size <= 0) {
        return FALSE;
    }
    const auto* obj = reinterpret_cast<const FakeCfObject*>(the_string);
    if (static_cast<CFIndex>(obj->str_val.size()) + 1 > buffer_size) {
        return FALSE;
    }
    std::memcpy(buffer, obj->str_val.c_str(), obj->str_val.size() + 1U);
    return TRUE;
}

CFStringRef CFStringCreateWithCString(
    CFAllocatorRef alloc,
    const char* c_str,
    CFStringEncoding encoding) {
    (void)alloc;
    (void)encoding;
    if (c_str == nullptr) {
        return nullptr;
    }
    auto* obj = new FakeCfObject{kCfStringTypeId, std::string(c_str), 0};
    ++g_io.live_cf_refs;
    return reinterpret_cast<CFStringRef>(obj);
}

Boolean CFNumberGetValue(CFNumberRef number, CFNumberType the_type, void* value_ptr) {
    if (number == nullptr || value_ptr == nullptr || the_type != kCFNumberSInt32Type) {
        return FALSE;
    }
    const auto* obj = reinterpret_cast<const FakeCfObject*>(number);
    *static_cast<std::int32_t*>(value_ptr) = obj->int_val;
    return TRUE;
}

kern_return_t IOObjectRelease(io_object_t object) {
    if (object != 0U) {
        --g_io.live_io_refs;
    }
    return KERN_SUCCESS;
}

CFMutableDictionaryRef IOServiceMatching(const char* name) {
    if (name == nullptr || g_io.matching_returns_null) {
        return nullptr;
    }
    auto* obj = new FakeCfObject{kCfDictTypeId, std::string(name), 0};
    ++g_io.live_cf_refs;
    return reinterpret_cast<CFMutableDictionaryRef>(obj);
}

kern_return_t IOServiceGetMatchingServices(
    mach_port_t main_port,
    CFDictionaryRef matching,
    io_iterator_t* existing) {
    (void)main_port;
    // IOServiceGetMatchingServices consumes one reference to matching.
    CFRelease(matching);
    if (existing == nullptr) {
        return -1;
    }
    if (g_io.matching_services_result != KERN_SUCCESS) {
        return g_io.matching_services_result;
    }
    g_io.current_attempt = 0U;
    g_io.current_index = 0U;
    g_io.iterator_valid = true;
    *existing = kMockIteratorHandle;
    ++g_io.live_io_refs;
    return KERN_SUCCESS;
}

io_object_t IOIteratorNext(io_iterator_t iterator) {
    if (iterator != kMockIteratorHandle || !g_io.iterator_valid) {
        return 0U;
    }
    if (g_io.current_attempt >= g_io.attempts.size()) {
        return 0U;
    }
    const auto& batch = g_io.attempts[g_io.current_attempt];
    if (g_io.current_index < batch.size()) {
        const FakeServiceDesc& desc = batch[g_io.current_index];
        ++g_io.current_index;
        g_io.active_handles.push_back(desc);
        ++g_io.live_io_refs;
        return static_cast<io_object_t>(kFirstServiceHandle + g_io.active_handles.size() - 1U);
    }

    const bool should_invalidate =
        g_io.current_attempt < g_io.invalidate_after_attempt.size() &&
        g_io.invalidate_after_attempt[g_io.current_attempt];
    if (should_invalidate) {
        g_io.iterator_valid = false;
    }
    return 0U;
}

boolean_t IOIteratorIsValid(io_iterator_t iterator) {
    if (iterator != kMockIteratorHandle) {
        return FALSE;
    }
    return g_io.iterator_valid ? TRUE : FALSE;
}

void IOIteratorReset(io_iterator_t iterator) {
    if (iterator != kMockIteratorHandle) {
        return;
    }
    ++g_io.reset_calls;
    if (g_io.current_attempt + 1U < g_io.attempts.size()) {
        ++g_io.current_attempt;
    }
    g_io.current_index = 0U;
    g_io.iterator_valid = true;
}

CFTypeRef IORegistryEntryCreateCFProperty(
    io_registry_entry_t entry,
    CFStringRef key,
    CFAllocatorRef allocator,
    IOOptionBits options) {
    (void)allocator;
    (void)options;
    if (entry < kFirstServiceHandle || key == nullptr) {
        return nullptr;
    }
    const std::size_t idx = static_cast<std::size_t>(entry - kFirstServiceHandle);
    if (idx >= g_io.active_handles.size()) {
        return nullptr;
    }
    const auto* key_obj = reinterpret_cast<const FakeCfObject*>(key);
    if (key_obj->str_val == kIOCalloutDeviceKey) {
        auto* val = new FakeCfObject{kCfStringTypeId, g_io.active_handles[idx].callout_path, 0};
        ++g_io.live_cf_refs;
        return static_cast<CFTypeRef>(val);
    }
    return nullptr;
}

CFTypeRef IORegistryEntrySearchCFProperty(
    io_registry_entry_t entry,
    const io_name_t plane,
    CFStringRef key,
    CFAllocatorRef allocator,
    IOOptionBits options) {
    (void)plane;
    (void)allocator;
    (void)options;
    if (entry < kFirstServiceHandle || key == nullptr) {
        return nullptr;
    }
    const std::size_t idx = static_cast<std::size_t>(entry - kFirstServiceHandle);
    if (idx >= g_io.active_handles.size()) {
        return nullptr;
    }
    const auto* key_obj = reinterpret_cast<const FakeCfObject*>(key);
    if (key_obj->str_val == "idVendor") {
        auto* val = new FakeCfObject{kCfNumberTypeId, {}, g_io.active_handles[idx].vid};
        ++g_io.live_cf_refs;
        return static_cast<CFTypeRef>(val);
    }
    if (key_obj->str_val == "idProduct") {
        auto* val = new FakeCfObject{kCfNumberTypeId, {}, g_io.active_handles[idx].pid};
        ++g_io.live_cf_refs;
        return static_cast<CFTypeRef>(val);
    }
    return nullptr;
}

} // extern "C"

namespace {

void test_u08_iterator_invalidation_at_start() {
    ScopedTempFile dev_file(make_temp_path("cu_u08_start"));
    CHECK(create_rw_file(dev_file.path));

    g_io.reset();
    // Attempt 0 yields nothing and invalidates immediately; Attempt 1 yields the device.
    g_io.attempts = {
        {},
        {{0x0403, 0xCC4D, dev_file.path}},
    };
    g_io.invalidate_after_attempt = {true, false};

    const openport2::ProbeResult res = openport2::detail::platform_probe();
    CHECK(g_io.reset_calls == 1);
    CHECK(res.summary == openport2::ProbeSummary::Ready);
    CHECK(res.endpoints.size() == 1U);
    if (res.endpoints.size() == 1U) {
        CHECK(res.endpoints[0].id == "macos-serial:" + dev_file.path);
        CHECK(res.endpoints[0].health == openport2::EndpointHealth::Ready);
    }
    CHECK(g_io.live_cf_refs == 0);
    CHECK(g_io.live_io_refs == 0);
}

void test_u08_iterator_invalidation_mid_enumeration_deduplicates() {
    ScopedTempFile dev_a(make_temp_path("cu_u08_mid_a"));
    ScopedTempFile dev_b(make_temp_path("cu_u08_mid_b"));
    CHECK(create_rw_file(dev_a.path));
    CHECK(create_rw_file(dev_b.path));

    g_io.reset();
    // Attempt 0 yields dev_a then invalidates; Attempt 1 yields dev_b and dev_a cleanly.
    g_io.attempts = {
        {{0x0403, 0xCC4D, dev_a.path}},
        {{0x0403, 0xCC4C, dev_b.path}, {0x0403, 0xCC4D, dev_a.path}},
    };
    g_io.invalidate_after_attempt = {true, false};

    const openport2::ProbeResult res = openport2::detail::platform_probe();
    CHECK(g_io.reset_calls == 1);
    CHECK(res.summary == openport2::ProbeSummary::Ready);
    CHECK(res.endpoints.size() == 2U);
    if (res.endpoints.size() == 2U) {
        CHECK(res.endpoints[0].id == "macos-serial:" + dev_a.path);
        CHECK(res.endpoints[1].id == "macos-serial:" + dev_b.path);
    }
    CHECK(g_io.live_cf_refs == 0);
    CHECK(g_io.live_io_refs == 0);
}

void test_u08_persistent_invalidation_is_bounded() {
    ScopedTempFile dev_file(make_temp_path("cu_u08_loop"));
    CHECK(create_rw_file(dev_file.path));

    g_io.reset();
    g_io.attempts = {
        {{0x0403, 0xCC4D, dev_file.path}},
    };
    g_io.invalidate_after_attempt = {true};

    const openport2::ProbeResult res = openport2::detail::platform_probe();
    CHECK(g_io.reset_calls == 4);
    CHECK(res.summary == openport2::ProbeSummary::NotFound);
    CHECK(res.endpoints.empty());
    CHECK(g_io.live_cf_refs == 0);
    CHECK(g_io.live_io_refs == 0);
}

void test_u11_vanished_enoent_node_is_skipped() {
    const std::string vanished_path = make_temp_path("cu_u11_vanished");
    const int rc_unlink = ::unlink(vanished_path.c_str());
    (void)rc_unlink;

    g_io.reset();
    g_io.attempts = {
        {{0x0403, 0xCC4D, vanished_path}},
    };
    g_io.invalidate_after_attempt = {false};

    const openport2::ProbeResult res = openport2::detail::platform_probe();
    CHECK(res.summary == openport2::ProbeSummary::NotFound);
    CHECK(res.endpoints.empty());
    CHECK(g_io.live_cf_refs == 0);
    CHECK(g_io.live_io_refs == 0);
}

void test_u11_mixed_vanished_ready_and_permission_denied() {
    const std::string vanished_path = make_temp_path("cu_u11_gone");
    const int rc_unlink = ::unlink(vanished_path.c_str());
    (void)rc_unlink;

    ScopedTempFile ready_file(make_temp_path("cu_u11_ready"));
    CHECK(create_rw_file(ready_file.path));

    ScopedTempFile denied_file(make_temp_path("cu_u11_denied"));
    CHECK(create_rw_file(denied_file.path));
    CHECK(::chmod(denied_file.path.c_str(), 0000) == 0);

    // Non-OpenPort device should also be ignored.
    g_io.reset();
    g_io.attempts = {{
        {0x1234, 0x5678, ready_file.path},
        {0x0403, 0xCC4D, vanished_path},
        {0x0403, 0xCC4D, ready_file.path},
    }};
    g_io.invalidate_after_attempt = {false};

    const openport2::ProbeResult res_ready = openport2::detail::platform_probe();
    CHECK(res_ready.summary == openport2::ProbeSummary::Ready);
    CHECK(res_ready.endpoints.size() == 1U);
    if (res_ready.endpoints.size() == 1U) {
        CHECK(res_ready.endpoints[0].id == "macos-serial:" + ready_file.path);
        CHECK(res_ready.endpoints[0].health == openport2::EndpointHealth::Ready);
    }
    CHECK(g_io.live_cf_refs == 0);
    CHECK(g_io.live_io_refs == 0);

    // Check PermissionDenied classification when not running as root.
    if (::geteuid() != 0) {
        g_io.reset();
        g_io.attempts = {{
            {0x0403, 0xCC4D, vanished_path},
            {0x0403, 0xCC4D, denied_file.path},
        }};
        g_io.invalidate_after_attempt = {false};

        const openport2::ProbeResult res_denied = openport2::detail::platform_probe();
        CHECK(res_denied.summary == openport2::ProbeSummary::PermissionDenied);
        CHECK(res_denied.endpoints.size() == 1U);
        if (res_denied.endpoints.size() == 1U) {
            CHECK(res_denied.endpoints[0].id == "macos-serial:" + denied_file.path);
            CHECK(res_denied.endpoints[0].health == openport2::EndpointHealth::PermissionDenied);
            CHECK(!res_denied.endpoints[0].guidance.empty());
        }
        CHECK(g_io.live_cf_refs == 0);
        CHECK(g_io.live_io_refs == 0);
    }
}

struct ScopedAccessHook {
    explicit ScopedAccessHook(openport2::detail::macos_test::AccessFn fn) noexcept {
        openport2::detail::macos_test::set_access_fn(fn);
    }
    ~ScopedAccessHook() { openport2::detail::macos_test::set_access_fn(nullptr); }

    ScopedAccessHook(const ScopedAccessHook&) = delete;
    ScopedAccessHook& operator=(const ScopedAccessHook&) = delete;
};

std::string g_eio_path;

int mock_access_eio_for_target(const char* path, int mode) noexcept {
    if (path != nullptr && g_eio_path == path) {
        errno = EIO;
        return -1;
    }
    return ::access(path, mode);
}

void test_issue28_access_eio_does_not_report_ready() {
    ScopedTempFile eio_file(make_temp_path("cu_i28_eio"));
    ScopedTempFile ready_file(make_temp_path("cu_i28_ready"));
    CHECK(create_rw_file(eio_file.path));
    CHECK(create_rw_file(ready_file.path));

    g_eio_path = eio_file.path;
    const ScopedAccessHook hook(&mock_access_eio_for_target);

    // Only an EIO endpoint present: must NOT report Ready (skipped).
    {
        g_io.reset();
        g_io.attempts = {{
            {0x0403, 0xCC4D, eio_file.path},
        }};
        g_io.invalidate_after_attempt = {false};

        const openport2::ProbeResult res = openport2::detail::platform_probe();
        CHECK(res.summary == openport2::ProbeSummary::NotFound);
        CHECK(res.endpoints.empty());
        CHECK(g_io.live_cf_refs == 0);
        CHECK(g_io.live_io_refs == 0);
    }

    // EIO endpoint alongside a healthy Ready endpoint: only Ready endpoint is reported.
    {
        g_io.reset();
        g_io.attempts = {{
            {0x0403, 0xCC4D, eio_file.path},
            {0x0403, 0xCC4D, ready_file.path},
        }};
        g_io.invalidate_after_attempt = {false};

        const openport2::ProbeResult res = openport2::detail::platform_probe();
        CHECK(res.summary == openport2::ProbeSummary::Ready);
        CHECK(res.endpoints.size() == 1U);
        if (res.endpoints.size() == 1U) {
            CHECK(res.endpoints[0].id == "macos-serial:" + ready_file.path);
            CHECK(res.endpoints[0].health == openport2::EndpointHealth::Ready);
        }
        CHECK(g_io.live_cf_refs == 0);
        CHECK(g_io.live_io_refs == 0);
    }
}

void test_issue29_iokit_failure_reports_io_error_and_guidance() {
    // Apple kIOReturnUnsupported (0xE00002C7) as signed 32-bit kern_return_t.
    constexpr kern_return_t kIoReturnUnsupported = -536870201;

    g_io.reset();
    g_io.matching_services_result = kIoReturnUnsupported;

    {
        std::unique_ptr<openport2::detail::BytePipe> pipe;
        std::string label;
        const openport2::Status st = openport2::detail::platform_open_pipe({}, pipe, label);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::IoError);
        CHECK(pipe == nullptr);
        CHECK(label.empty());
        CHECK(st.detail.find("-536870201") != std::string::npos);
        CHECK(g_io.live_cf_refs == 0);
        CHECK(g_io.live_io_refs == 0);
    }

    {
        std::unique_ptr<openport2::detail::BytePipe> pipe;
        std::string label;
        const openport2::Status st =
            openport2::detail::platform_open_pipe("macos-serial:/dev/cu.usbmodem1", pipe, label);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::IoError);
        CHECK(pipe == nullptr);
        CHECK(g_io.live_cf_refs == 0);
        CHECK(g_io.live_io_refs == 0);
    }

    {
        const openport2::ProbeResult res = openport2::detail::platform_probe();
        CHECK(res.summary == openport2::ProbeSummary::NotFound);
        CHECK(res.endpoints.empty());
        CHECK(!res.guidance.empty());
        CHECK(res.guidance != "Connect an OpenPort 2.0 cable over USB.");
        CHECK(res.guidance.find("IOKit") != std::string::npos);
        CHECK(res.guidance.find("-536870201") != std::string::npos);
        CHECK(g_io.live_cf_refs == 0);
        CHECK(g_io.live_io_refs == 0);
    }

    // IOServiceMatching returning nullptr also reports scan failure.
    {
        g_io.reset();
        g_io.matching_returns_null = true;

        std::unique_ptr<openport2::detail::BytePipe> pipe;
        std::string label;
        const openport2::Status st = openport2::detail::platform_open_pipe({}, pipe, label);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::IoError);
        CHECK(pipe == nullptr);

        const openport2::ProbeResult res = openport2::detail::platform_probe();
        CHECK(res.summary == openport2::ProbeSummary::NotFound);
        CHECK(res.endpoints.empty());
        CHECK(res.guidance != "Connect an OpenPort 2.0 cable over USB.");
        CHECK(res.guidance.find("IOKit") != std::string::npos);
        CHECK(g_io.live_cf_refs == 0);
        CHECK(g_io.live_io_refs == 0);
    }
}

} // namespace

int main() {
    test_u08_iterator_invalidation_at_start();
    test_u08_iterator_invalidation_mid_enumeration_deduplicates();
    test_u08_persistent_invalidation_is_bounded();
    test_u11_vanished_enoent_node_is_skipped();
    test_u11_mixed_vanished_ready_and_permission_denied();
    test_issue28_access_eio_does_not_report_ready();
    test_issue29_iokit_failure_reports_io_error_and_guidance();

    if (g_failures != 0) {
        std::cerr << "macos_pipe_stub_tests FAILED (" << g_failures << " failures)\n";
        return 1;
    }
    std::cout << "macos_pipe_stub_tests PASSED\n";
    return 0;
}
