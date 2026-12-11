#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <cstdint>

// Minimal Apple IOKit declarations for offline macOS backend tests on Linux.

using mach_port_t = std::uint32_t;
using io_object_t = mach_port_t;
using io_iterator_t = io_object_t;
using io_registry_entry_t = io_object_t;
using kern_return_t = int;
using IOOptionBits = std::uint32_t;
using boolean_t = unsigned int;
using io_name_t = char[128];

inline constexpr kern_return_t KERN_SUCCESS = 0;
inline constexpr mach_port_t MACH_PORT_NULL = 0U;
inline constexpr const char* kIOServicePlane = "IOService";
inline constexpr IOOptionBits kIORegistryIterateRecursively = 0x00000001U;
inline constexpr IOOptionBits kIORegistryIterateParents = 0x00000002U;

extern "C" {

kern_return_t IOObjectRelease(io_object_t object);
CFMutableDictionaryRef IOServiceMatching(const char* name);
kern_return_t IOServiceGetMatchingServices(
    mach_port_t main_port,
    CFDictionaryRef matching,
    io_iterator_t* existing);
io_object_t IOIteratorNext(io_iterator_t iterator);
boolean_t IOIteratorIsValid(io_iterator_t iterator);
void IOIteratorReset(io_iterator_t iterator);
CFTypeRef IORegistryEntryCreateCFProperty(
    io_registry_entry_t entry,
    CFStringRef key,
    CFAllocatorRef allocator,
    IOOptionBits options);
CFTypeRef IORegistryEntrySearchCFProperty(
    io_registry_entry_t entry,
    const io_name_t plane,
    CFStringRef key,
    CFAllocatorRef allocator,
    IOOptionBits options);

} // extern "C"
