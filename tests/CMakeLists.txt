include(FetchContent)

FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.7.1
)
FetchContent_MakeAvailable(Catch2)

list(APPEND CMAKE_MODULE_PATH ${catch2_SOURCE_DIR}/extras)
include(Catch)

add_executable(unit_tests unit/test_engine.cpp unit/test_itch.cpp)
target_link_libraries(unit_tests PRIVATE matchbook Catch2::Catch2WithMain)
catch_discover_tests(unit_tests)

add_executable(differential_tests differential/test_differential.cpp)
target_link_libraries(differential_tests PRIVATE matchbook Catch2::Catch2WithMain)
target_include_directories(differential_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/support)
catch_discover_tests(differential_tests)

add_executable(property_tests property/test_invariants.cpp)
target_link_libraries(property_tests PRIVATE matchbook Catch2::Catch2WithMain)
target_include_directories(property_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/support)
catch_discover_tests(property_tests)

add_executable(replay_tests replay/test_replay.cpp)
target_link_libraries(replay_tests PRIVATE matchbook Catch2::Catch2WithMain)
target_include_directories(replay_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/support)
catch_discover_tests(replay_tests)

add_executable(fault_tests fault/test_fault.cpp)
target_link_libraries(fault_tests PRIVATE matchbook Catch2::Catch2WithMain)
target_include_directories(fault_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/support)
catch_discover_tests(fault_tests)
