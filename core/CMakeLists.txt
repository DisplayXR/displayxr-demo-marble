cmake_minimum_required(VERSION 3.16)
project(marble_core LANGUAGES CXX)

# Static library: pure C++17, standard library only. Usable via add_subdirectory(core)
# from the Android NDK build, or built standalone on a host for the tests.
add_library(marble_core STATIC
    src/geom.cpp
    src/json.cpp
    src/level.cpp
    src/sim.cpp
)
target_include_directories(marble_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(marble_core PUBLIC cxx_std_17)
set_target_properties(marble_core PROPERTIES
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON)

option(MARBLE_CORE_WARNINGS "Build marble_core with -Wall -Wextra -Werror" OFF)
if(MARBLE_CORE_WARNINGS AND NOT MSVC)
    target_compile_options(marble_core PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

# Host tests: on by default only when core/ is the top-level project.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(_marble_tests_default ON)
else()
    set(_marble_tests_default OFF)
endif()
option(MARBLE_CORE_TESTS "Build marble_core host tests" ${_marble_tests_default})

if(MARBLE_CORE_TESTS)
    enable_testing()
    add_executable(marble_core_tests tests/test_main.cpp)
    target_link_libraries(marble_core_tests PRIVATE marble_core)
    if(MARBLE_CORE_WARNINGS AND NOT MSVC)
        target_compile_options(marble_core_tests PRIVATE -Wall -Wextra -Werror)
    endif()
    # The detent tests load the shipped levels (owned by the asset agent); they skip if absent.
    target_compile_definitions(marble_core_tests PRIVATE MARBLE_LEVELS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../levels")
    add_test(NAME marble_core_tests COMMAND marble_core_tests)
endif()
