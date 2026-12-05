# kx-gateway: IOCP HTTP/WebSocket server. The protocol pieces (http, json) are a library so the
# tests can exercise them without sockets.
add_library(kx_gateway_lib STATIC
    src/http.cpp
    src/json.cpp
    src/net.cpp)
target_include_directories(kx_gateway_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(kx_gateway_lib PUBLIC kx_options kx::platform ws2_32 mswsock bcrypt)

add_executable(kx-gateway src/main.cpp)
target_link_libraries(kx-gateway PRIVATE kx_gateway_lib kx::ipc kx::market kx::journal)
