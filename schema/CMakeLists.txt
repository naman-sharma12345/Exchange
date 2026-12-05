add_library(kx_schema INTERFACE)
add_library(kx::schema ALIAS kx_schema)
target_include_directories(kx_schema INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(kx_schema INTERFACE kx_options)

find_program(KX_NODE node)
if(KX_NODE)
    # Regenerate the TypeScript types: cmake --build <dir> --target schema_ts
    add_custom_target(schema_ts
        COMMAND ${KX_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/gen_ts.mjs
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Generating web/src/generated/schema.ts from schema/messages.def"
        VERBATIM)
    # CI guard: fails if someone edits messages.def without regenerating.
    add_test(NAME schema_ts_up_to_date
        COMMAND ${KX_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/gen_ts.mjs --check
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
else()
    message(STATUS "node not found: TypeScript schema generation disabled")
endif()
