cmake_minimum_required(VERSION 3.25)

cmake_policy(SET CMP0091 NEW)

project(op2wire VERSION 0.1.0 LANGUAGES CXX)

option(OP2WIRE_BUILD_TESTS "Build op2wire unit tests" ${PROJECT_IS_TOP_LEVEL})
option(OP2WIRE_BUILD_TOOLS "Build op2wire CLI tools" ${PROJECT_IS_TOP_LEVEL})
option(OP2WIRE_ENABLE_ASAN "Build with AddressSanitizer" OFF)

if(PROJECT_IS_TOP_LEVEL)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)

    if(MSVC)
        if(OP2WIRE_ENABLE_ASAN)
            set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
        else()
            set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
        endif()
    endif()
endif()

add_library(op2wire_strict_options INTERFACE)
if(MSVC)
    target_compile_options(op2wire_strict_options INTERFACE
        /std:c++20
        /W4
        /WX
        /we4834
        /we4062
        /utf-8
        /permissive-
        /Zc:__cplusplus
        /external:anglebrackets
        /external:W0
    )
    if(OP2WIRE_ENABLE_ASAN)
        target_compile_options(op2wire_strict_options INTERFACE /fsanitize=address /Zi)
        target_link_options(op2wire_strict_options INTERFACE /INCREMENTAL:NO)
    elseif(PROJECT_IS_TOP_LEVEL)
        target_compile_options(op2wire_strict_options INTERFACE "/d1trimfile:${CMAKE_CURRENT_SOURCE_DIR}/")
        target_link_options(op2wire_strict_options INTERFACE /DEBUG:NONE /INCREMENTAL:NO)
    endif()
else()
    target_compile_options(op2wire_strict_options INTERFACE
        -Wall
        -Wextra
        -Werror
        -Wswitch-enum
        -Werror=unused-result
    )
    if(OP2WIRE_ENABLE_ASAN)
        target_compile_options(op2wire_strict_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
        target_link_options(op2wire_strict_options INTERFACE -fsanitize=address,undefined)
    endif()
endif()

set(OP2WIRE_PLATFORM_SOURCES)
if(WIN32)
    list(APPEND OP2WIRE_PLATFORM_SOURCES
        src/pipe_win32.cpp
        src/pipe_win32_overlapped.cpp
        src/pipe_win32_winusb.cpp
    )
elseif(APPLE)
    list(APPEND OP2WIRE_PLATFORM_SOURCES src/pipe_macos.cpp src/posix_serial.cpp)
elseif(UNIX)
    list(APPEND OP2WIRE_PLATFORM_SOURCES src/pipe_linux.cpp src/posix_serial.cpp)
else()
    message(FATAL_ERROR "Unsupported platform for op2wire")
endif()

add_library(op2wire STATIC
    src/openport_wire.cpp
    src/device.cpp
    ${OP2WIRE_PLATFORM_SOURCES}
)
add_library(op2wire::op2wire ALIAS op2wire)

target_compile_features(op2wire PUBLIC cxx_std_20)
set_target_properties(op2wire PROPERTIES CXX_EXTENSIONS OFF)

target_include_directories(op2wire
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(op2wire PRIVATE op2wire_strict_options)

if(WIN32)
    target_link_libraries(op2wire PRIVATE setupapi cfgmgr32 advapi32)
elseif(APPLE)
    find_library(OP2WIRE_IOKIT_FRAMEWORK IOKit REQUIRED)
    find_library(OP2WIRE_COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
    target_link_libraries(op2wire PRIVATE
        "${OP2WIRE_IOKIT_FRAMEWORK}"
        "${OP2WIRE_COREFOUNDATION_FRAMEWORK}"
    )
elseif(UNIX)
    find_package(Threads REQUIRED)
    target_link_libraries(op2wire PRIVATE Threads::Threads)
endif()

if(OP2WIRE_BUILD_TOOLS)
    add_executable(op2wire_probe tools/op2wire_probe.cpp)
    target_link_libraries(op2wire_probe PRIVATE op2wire op2wire_strict_options)
endif()

if(OP2WIRE_BUILD_TESTS)
    include(CTest)

    add_executable(op2wire_wire_tests tests/wire_tests.cpp)
    target_include_directories(op2wire_wire_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(op2wire_wire_tests PRIVATE op2wire op2wire_strict_options)
    add_test(NAME op2wire_wire_tests COMMAND op2wire_wire_tests)

    add_executable(op2wire_device_tests tests/device_tests.cpp)
    target_include_directories(op2wire_device_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    )
    target_link_libraries(op2wire_device_tests PRIVATE op2wire op2wire_strict_options)
    add_test(NAME op2wire_device_tests COMMAND op2wire_device_tests)

    if(WIN32)
        add_executable(op2wire_win32_pipe_tests tests/win32_pipe_tests.cpp)
        target_include_directories(op2wire_win32_pipe_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(op2wire_win32_pipe_tests PRIVATE op2wire op2wire_strict_options)
        add_test(NAME op2wire_win32_pipe_tests COMMAND op2wire_win32_pipe_tests)
    elseif(UNIX)
        add_executable(op2wire_posix_serial_tests tests/posix_serial_tests.cpp)
        target_include_directories(op2wire_posix_serial_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(op2wire_posix_serial_tests PRIVATE op2wire op2wire_strict_options)
        if(NOT APPLE)
            target_link_libraries(op2wire_posix_serial_tests PRIVATE util)
        endif()
        add_test(NAME op2wire_posix_serial_tests COMMAND op2wire_posix_serial_tests)

        if(NOT APPLE)
            add_executable(op2wire_macos_pipe_stub_tests
                tests/macos_pipe_stub_tests.cpp
                src/pipe_macos.cpp
                src/posix_serial.cpp
            )
            target_include_directories(op2wire_macos_pipe_stub_tests PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/include"
                "${CMAKE_CURRENT_SOURCE_DIR}/src"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/macos_stubs"
            )
            target_link_libraries(op2wire_macos_pipe_stub_tests PRIVATE
                op2wire_strict_options
                Threads::Threads
            )
            add_test(NAME op2wire_macos_pipe_stub_tests COMMAND op2wire_macos_pipe_stub_tests)
        endif()
    endif()

    if(OP2WIRE_BUILD_TOOLS)
        add_test(NAME op2wire_probe_smoke COMMAND op2wire_probe probe)
        add_test(
            NAME op2wire_probe_cli_tests
            COMMAND "${CMAKE_COMMAND}"
                    "-DPROBE_EXE=$<TARGET_FILE:op2wire_probe>"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/probe_cli_test.cmake"
        )
    endif()
endif()
