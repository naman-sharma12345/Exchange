# kx_journal: hash-chained write-ahead log, checkpoints, recovery, replica ring.
add_library(kx_journal STATIC
    src/journal.cpp
    src/pipeline.cpp)
add_library(kx::journal ALIAS kx_journal)
target_include_directories(kx_journal PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(kx_journal PUBLIC kx_options kx::platform kx::schema kx::core kx::ipc)
