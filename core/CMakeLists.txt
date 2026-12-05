# kx_core: the deterministic exchange state machine (no I/O, no clocks).
add_library(kx_core STATIC
    src/hash.cpp
    src/ladder.cpp
    src/timer_wheel.cpp
    src/ledger.cpp
    src/exchange.cpp
    src/matching.cpp
    src/snapshot.cpp)
add_library(kx::core ALIAS kx_core)
target_include_directories(kx_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(kx_core PUBLIC kx_options kx::platform kx::schema)
