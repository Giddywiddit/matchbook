cmake_minimum_required(VERSION 3.25)

project(matchbook
    VERSION 0.1.0
    DESCRIPTION "Low-latency limit order book & matching engine, designed to be fault-injected"
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Warnings-as-errors everywhere.
add_compile_options(-Wall -Wextra -Wpedantic -Werror)

# -march=native only where the compiler supports it (not Apple clang on arm64).
include(CheckCXXCompilerFlag)
check_cxx_compiler_flag("-march=native" HAVE_MARCH_NATIVE)
if(HAVE_MARCH_NATIVE AND CMAKE_BUILD_TYPE STREQUAL "Release")
    add_compile_options(-march=native)
endif()

# Core engine: header-only.
add_library(matchbook INTERFACE)
target_include_directories(matchbook INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)

option(MATCHBOOK_BUILD_TESTS "Build tests" ON)
option(MATCHBOOK_BUILD_BENCH "Build benchmarks" ON)

if(MATCHBOOK_BUILD_TESTS AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt)
    enable_testing()
    add_subdirectory(tests)
endif()

if(MATCHBOOK_BUILD_BENCH AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/bench/CMakeLists.txt)
    add_subdirectory(bench)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/itch/CMakeLists.txt)
    add_subdirectory(itch)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/fault/CMakeLists.txt)
    add_subdirectory(fault)
endif()
