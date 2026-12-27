# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.28)

if(CMAKE_HOST_WIN32)
    set(default_cc x86_64-w64-mingw32-clang)
    set(default_cxx x86_64-w64-mingw32-clang++)
else()
    set(default_cc clang)
    set(default_cxx clang++)
endif()
if(NOT DEFINED CMAKE_C_COMPILER AND "$ENV{CC}" STREQUAL "")
    set(CMAKE_C_COMPILER "${default_cc}")
endif()
if(NOT DEFINED CMAKE_CXX_COMPILER AND "$ENV{CXX}" STREQUAL "")
    set(CMAKE_CXX_COMPILER "${default_cxx}")
endif()
project(BiwaGame LANGUAGES C CXX)

string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" biwa_processor)
if(NOT CMAKE_C_COMPILER_ID STREQUAL "Clang" OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR
   NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR NOT biwa_processor MATCHES "^(amd64|x86_64)$")
    message(FATAL_ERROR "Use the Biwa kit's native x64 Clang toolchain.")
endif()

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

find_package(Threads REQUIRED)
# Archives are explicit link dependencies. Some linkers split paths with spaces in their depfiles.
set(CMAKE_LINK_DEPENDS_USE_LINKER FALSE)
include("${BIWA_GENERATED}/sources.cmake")
add_executable(biwa-game "${BIWA_GENERATED}/game.cpp" "${BIWA_PORT}/port.cpp")
target_compile_options(biwa-game PRIVATE $<$<COMPILE_LANGUAGE:C>:-fexceptions>)
foreach(source IN LISTS biwa_generated_sources)
    target_sources(biwa-game PRIVATE "${BIWA_GENERATED}/${source}")
endforeach()
target_include_directories(biwa-game PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")

foreach(library IN ITEMS biwa_game biwa_boot biwa_graphics astcdec-none-static biwa_module biwa_nx biwa_lz4
                         biwa_runtime biwa_a64 biwa_core mbedcrypto everest p256m)
    target_link_libraries(biwa-game PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/lib/${CMAKE_STATIC_LIBRARY_PREFIX}${library}${CMAKE_STATIC_LIBRARY_SUFFIX}")
endforeach()
target_link_libraries(biwa-game PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
if(WIN32)
    target_link_options(biwa-game PRIVATE -static)
    target_link_libraries(biwa-game PRIVATE user32 ws2_32 bcrypt ole32 uuid)
endif()
