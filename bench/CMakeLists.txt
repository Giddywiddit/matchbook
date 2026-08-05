add_executable(lob_bench bench_main.cpp)
target_link_libraries(lob_bench PRIVATE matchbook)
target_include_directories(lob_bench PRIVATE ${CMAKE_SOURCE_DIR}/tests/support)
