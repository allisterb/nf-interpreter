#
# Copyright (c) .NET Foundation and Contributors
# See LICENSE file in the project root for full license information.
#

cmake_minimum_required(VERSION 3.24)

project(nanoFramework_nanoCLR_posix VERSION 0.1.0 LANGUAGES C CXX)

if(NOT UNIX)
    message(FATAL_ERROR "targets/posix can only be built on POSIX platforms (macOS, Linux or QNX).")
endif()

# Architecture selection is only meaningful on macOS (Apple Silicon vs Intel).
# On Linux the build uses the host toolchain architecture by default.
if(APPLE)
    # Default to the host processor so a plain cmake configure works correctly on
    # both Apple Silicon (arm64) and Intel (x86_64) Macs without extra flags.
    # Pass -DNANO_POSIX_ARCH=arm64 explicitly when cross-building (e.g. on a CI
    # x86_64 runner producing an arm64 artifact).
    cmake_host_system_information(RESULT _host_processor QUERY OS_PLATFORM)
    if(NOT DEFINED NANO_POSIX_ARCH)
        if(_host_processor MATCHES "arm64|aarch64")
            set(_default_arch "arm64")
        else()
            set(_default_arch "x86_64")
        endif()
    endif()
    set(NANO_POSIX_ARCH "${_default_arch}" CACHE STRING "Target architecture for macOS host build (arm64 or x86_64)")
    set_property(CACHE NANO_POSIX_ARCH PROPERTY STRINGS arm64 x86_64)

    if(NOT NANO_POSIX_ARCH STREQUAL "arm64" AND NOT NANO_POSIX_ARCH STREQUAL "x86_64")
        message(FATAL_ERROR "Invalid NANO_POSIX_ARCH='${NANO_POSIX_ARCH}'. Valid values: arm64, x86_64.")
    endif()

    set(CMAKE_OSX_ARCHITECTURES "${NANO_POSIX_ARCH}" CACHE STRING "macOS architecture" FORCE)
endif()

option(NANO_POSIX_ENABLE_SMOKE "Build smoke behavior (banner/version output)." ON)

# Host-OS sockets, DNS and TLS are implemented for Linux and macOS only; other POSIX hosts (e.g. QNX)
# build without them by default.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR APPLE)
    set(_nano_posix_networking_default ON)
else()
    set(_nano_posix_networking_default OFF)
endif()
option(NANO_POSIX_ENABLE_NETWORKING "Build host-OS sockets, DNS and TLS (System.Net)." ${_nano_posix_networking_default})

if(NANO_POSIX_ENABLE_NETWORKING AND NOT (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR APPLE))
    message(FATAL_ERROR "NANO_POSIX_ENABLE_NETWORKING is only supported on Linux and macOS.")
endif()

option(NANO_POSIX_GC_TIMING "Print a [GCT] timing line for every GC and heap compaction (measurement builds)." OFF)
option(NANO_POSIX_GC_HOST_MARK_STACK "Take GC mark-stack overflow chunks from host memory instead of the managed heap." ON)
option(NANO_POSIX_GC_INCREMENTAL "Build the incremental-GC write barrier and heap bitmaps (experimental)." OFF)
option(NANO_POSIX_GC_NOGC_REGION "Build no-GC regions, GC statistics and the QClr.Device native assembly (GcPolicy)." ON)
option(NANO_POSIX_DEADLINE_QUANTUM "End a thread's quantum at the next timer or wait deadline, so sleepers wake on time." ON)
option(NANO_POSIX_ALLOC_FIT_HINTS "Keep per-cluster first-fit hints so allocation skips free blocks and clusters that are too small." ON)
option(NANO_POSIX_QNX_TIMER "On QNX, use kernel timers and pulses for the quantum, completion timer and idle wait." ON)
option(NANO_POSIX_QNX_IPC "On QNX, build QNX message passing, I2C and GPIO, and the QClr.Qnx native assembly (channels, pulses, Send, I2cDevice, GpioPin)." ON)
option(NANO_POSIX_ENABLE_DEBUGGER "Build the debugger and its wire protocol over a Unix-domain or TCP socket (--debug-listen)." OFF)

# Note: the standard embedded-target layout (nanoBooter/ + nanoCLR/ + common/) applies to
# board targets (ChibiOS, ThreadX, ESP32, etc.).  Host/virtual targets (targets/win32,
# targets/posix) intentionally omit nanoBooter/ and common/ — there is no bootloader
# stage on a POSIX host, and platform glue lives directly in the nanoCLR/ tree.
add_subdirectory(nanoCLR)
