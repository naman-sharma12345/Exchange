# Shared harness: kx_test.hpp + a main() that runs every registered KX_TEST.
add_library(kx_test_harness STATIC harness/kx_test_main.cpp)
target_include_directories(kx_test_harness PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/harness)
target_link_libraries(kx_test_harness PUBLIC kx_options kx::platform)

function(kx_add_test_binary name)
    add_executable(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE kx_test_harness)
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 120)
endfunction()

kx_add_test_binary(test_platform
    platform/test_basics.cpp
    platform/test_ipc.cpp
    platform/test_process_job.cpp
    platform/test_memory_time.cpp)
target_link_libraries(test_platform PRIVATE shell32)

kx_add_test_binary(test_schema schema/test_schema.cpp)
target_link_libraries(test_schema PRIVATE kx::schema)

kx_add_test_binary(test_core
    core/test_structures.cpp
    core/test_exchange.cpp
    core/test_fuzz.cpp)
target_link_libraries(test_core PRIVATE kx::core)
target_include_directories(test_core PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/core)

kx_add_test_binary(test_ipc ipc/test_ipc_rings.cpp)
target_link_libraries(test_ipc PRIVATE kx::ipc)

kx_add_test_binary(test_journal journal/test_journal.cpp)
target_link_libraries(test_journal PRIVATE kx::journal)

kx_add_test_binary(test_engine engine/test_engine.cpp)
target_link_libraries(test_engine PRIVATE kx::ipc)
add_dependencies(test_engine kx-engine)
set_tests_properties(test_engine PROPERTIES TIMEOUT 300)

kx_add_test_binary(test_market market/test_market.cpp)
target_link_libraries(test_market PRIVATE kx::market)
target_include_directories(test_market PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/harness)

kx_add_test_binary(test_gateway gateway/test_gateway.cpp)
target_link_libraries(test_gateway PRIVATE kx_gateway_lib)
