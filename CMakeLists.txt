# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.28)
project(Biwa VERSION 0.1.0 LANGUAGES C CXX)

if(NOT CMAKE_C_COMPILER_ID STREQUAL "Clang" OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR "Use Clang with a C++23 standard library. See README.md for build commands.")
endif()

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

if(WIN32)
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" biwa_processor)
    if(NOT biwa_processor MATCHES "^(amd64|x86_64)$" OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
        message(FATAL_ERROR "Biwa targets Windows x64.")
    endif()
endif()

add_subdirectory(src/a64)

add_library(biwa_runtime STATIC src/runtime/src/flat.c)
target_include_directories(biwa_runtime PUBLIC src/runtime/include)
target_link_libraries(biwa_runtime PUBLIC biwa_a64_headers)

add_executable(biwa src/tools/main.cpp)
target_link_libraries(biwa PRIVATE biwa_a64)

set(BIWA_HOST_LIFTER "" CACHE FILEPATH "Path to a native biwa executable for cross builds")
if(CMAKE_CROSSCOMPILING)
    if(NOT IS_ABSOLUTE "${BIWA_HOST_LIFTER}" OR NOT EXISTS "${BIWA_HOST_LIFTER}")
        message(FATAL_ERROR "Set BIWA_HOST_LIFTER to the absolute path of a native biwa executable.")
    endif()
    set(biwa_lifter "${BIWA_HOST_LIFTER}")
    set(biwa_lifter_dependency "${BIWA_HOST_LIFTER}")
else()
    set(biwa_lifter "$<TARGET_FILE:biwa>")
    set(biwa_lifter_dependency biwa)
endif()

set(biwa_fixture "${CMAKE_CURRENT_SOURCE_DIR}/ports/synthetic/function.hex")
set(biwa_generated "${CMAKE_CURRENT_BINARY_DIR}/synthetic.c")
add_custom_command(OUTPUT "${biwa_generated}"
    COMMAND "${biwa_lifter}" lift-words "${biwa_fixture}" "${biwa_generated}"
    DEPENDS "${biwa_fixture}" ${biwa_lifter_dependency}
    VERBATIM)
add_library(biwa_synthetic OBJECT "${biwa_generated}")
target_link_libraries(biwa_synthetic PRIVATE biwa_runtime)

foreach(port IN ITEMS plain hook takeover)
    add_executable(biwa-demo-${port} ports/synthetic/launch.c ports/synthetic/${port}.c)
    target_link_libraries(biwa-demo-${port} PRIVATE biwa_synthetic biwa_runtime)
endforeach()

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
