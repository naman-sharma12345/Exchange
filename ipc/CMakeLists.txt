# kx_ipc: shared-memory transport (rings, registry, seqlock pages, broadcast).
add_library(kx_ipc STATIC
    src/spsc_ring.cpp
    src/broadcast.cpp
    src/client.cpp)
add_library(kx::ipc ALIAS kx_ipc)
target_include_directories(kx_ipc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(kx_ipc PUBLIC kx_options kx::platform kx::schema)
