cmake_minimum_required(VERSION 3.25)

project(KernelX
    VERSION 0.1.0
    DESCRIPTION "A limit order book built like an operating system"
    LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "KernelX targets Windows (Win32 API). Configure with the clang (llvm-mingw) presets.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

option(KX_WERROR   "Treat warnings as errors" ON)
option(KX_SANITIZE "Build with AddressSanitizer + UBSan (Debug only)" OFF)
option(KX_NATIVE   "Optimize for this machine's CPU (-march=native)" ON)

# ---------------------------------------------------------------------------
# kx_options: one interface target carries every project-wide compile/link flag
# ---------------------------------------------------------------------------
add_library(kx_options INTERFACE)
target_compile_definitions(kx_options INTERFACE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00          # Windows 10+ (WaitOnAddress, high-res timers, PSS)
    NTDDI_VERSION=0x0A00000C)
target_compile_options(kx_options INTERFACE
    -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion
    -Wnon-virtual-dtor -Wold-style-cast -Wimplicit-fallthrough
    -Wno-gnu-zero-variadic-macro-arguments
    $<$<BOOL:${KX_WERROR}>:-Werror>
    $<$<BOOL:${KX_NATIVE}>:-march=native>
    $<$<CONFIG:Release,RelWithDebInfo>:-O3>)
# Static link: the binaries run on any Windows 10+ machine without libc++/libunwind DLLs.
target_link_options(kx_options INTERFACE -static)

if(KX_SANITIZE)
    target_compile_options(kx_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(kx_options INTERFACE -fsanitize=address,undefined)
endif()

enable_testing()

add_subdirectory(schema)
add_subdirectory(platform)
add_subdirectory(core)
add_subdirectory(ipc)
add_subdirectory(journal)
add_subdirectory(engine)
add_subdirectory(market)
add_subdirectory(gateway)
add_subdirectory(tools)
add_subdirectory(tests)
