#pragma once

#include <cstdint>

// Minimal Apple CoreFoundation type/function declarations for offline macOS backend tests on Linux.

using CFTypeRef = const void*;
using CFAllocatorRef = const struct __CFAllocator*;
using CFStringRef = const struct __CFString*;
using CFNumberRef = const struct __CFNumber*;
using CFDictionaryRef = const struct __CFDictionary*;
using CFMutableDictionaryRef = struct __CFDictionary*;
using CFTypeID = unsigned long;
using CFIndex = signed long;
using CFStringEncoding = std::uint32_t;
using CFNumberType = signed long;
using Boolean = unsigned char;

inline constexpr Boolean FALSE = 0U;
inline constexpr Boolean TRUE = 1U;

inline constexpr CFAllocatorRef kCFAllocatorDefault = nullptr;
inline constexpr CFStringEncoding kCFStringEncodingUTF8 = 0x08000100U;
inline constexpr CFNumberType kCFNumberSInt32Type = 3;

extern "C" {

void CFRelease(CFTypeRef cf);
CFTypeID CFGetTypeID(CFTypeRef cf);
CFTypeID CFStringGetTypeID();
CFTypeID CFNumberGetTypeID();
CFIndex CFStringGetLength(CFStringRef the_string);
CFIndex CFStringGetMaximumSizeForEncoding(CFIndex length, CFStringEncoding encoding);
Boolean CFStringGetCString(
    CFStringRef the_string,
    char* buffer,
    CFIndex buffer_size,
    CFStringEncoding encoding);
CFStringRef CFStringCreateWithCString(
    CFAllocatorRef alloc,
    const char* c_str,
    CFStringEncoding encoding);
Boolean CFNumberGetValue(CFNumberRef number, CFNumberType the_type, void* value_ptr);

} // extern "C"
