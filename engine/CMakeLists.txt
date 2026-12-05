# kx_engine_lib: everything but main(), so tests can run an engine in-process.
add_library(kx_engine_lib STATIC
    src/config.cpp
    src/scheduler.cpp
    src/engine.cpp
    src/replica.cpp)
target_include_directories(kx_engine_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(kx_engine_lib PUBLIC kx_options kx::core kx::ipc kx::journal psapi)

add_executable(kx-engine src/main.cpp)
target_link_libraries(kx-engine PRIVATE kx_engine_lib)
