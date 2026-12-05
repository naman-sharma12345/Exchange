add_executable(kxctl kxctl/main.cpp)
target_link_libraries(kxctl PRIVATE kx::platform kx::schema kx::ipc kx::journal kx::market)
target_compile_definitions(kxctl PRIVATE KX_VERSION="${PROJECT_VERSION}")

add_executable(kx-supervisor supervisor/main.cpp)
target_link_libraries(kx-supervisor PRIVATE kx::platform kx::ipc psapi)

add_executable(kx-agent agent/main.cpp)
target_link_libraries(kx-agent PRIVATE kx::platform kx::ipc)

add_executable(kx-candles candles/main.cpp)
target_link_libraries(kx-candles PRIVATE kx::platform kx::ipc kx::market)

add_executable(kx-replay replay/main.cpp)
target_link_libraries(kx-replay PRIVATE kx::platform kx::ipc kx::market)

add_executable(kx-feed feed/main.cpp)
target_link_libraries(kx-feed PRIVATE kx::platform kx::ipc kx_gateway_lib winhttp)
