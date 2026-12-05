add_library(kx_platform STATIC
    src/error.cpp
    src/clock.cpp
    src/names.cpp
    src/shared_section.cpp
    src/sync.cpp
    src/job.cpp
    src/process.cpp
    src/iocp.cpp
    src/timer.cpp
    src/thread.cpp
    src/virtual_memory.cpp
    src/shutdown.cpp
    src/sysinfo.cpp
    src/crash.cpp)
add_library(kx::platform ALIAS kx_platform)

target_include_directories(kx_platform PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(kx_platform
    PUBLIC kx_options
    PRIVATE synchronization avrt dbghelp)
