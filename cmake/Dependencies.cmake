# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

include(FetchContent)

FetchContent_Declare(mbedtls
    URL https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2
    URL_HASH SHA256=bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
    EXCLUDE_FROM_ALL SYSTEM)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(DISABLE_PACKAGE_CONFIG_AND_INSTALL ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(mbedtls)

FetchContent_Declare(lz4
    URL https://github.com/lz4/lz4/releases/download/v1.10.0/lz4-1.10.0.tar.gz
    URL_HASH SHA256=537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b
    EXCLUDE_FROM_ALL SYSTEM)
FetchContent_MakeAvailable(lz4)
add_library(biwa_lz4 STATIC "${lz4_SOURCE_DIR}/lib/lz4.c")
target_include_directories(biwa_lz4 SYSTEM PUBLIC "${lz4_SOURCE_DIR}/lib")

FetchContent_Declare(nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
    URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
    EXCLUDE_FROM_ALL SYSTEM)
set(JSON_Install OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(nlohmann_json)

# Vulkan declarations are pinned for both the native and cross compilers. The loader is
# opened at runtime, so the host tools and headless programs can run without a GPU driver.
FetchContent_Declare(vulkan_headers
    URL https://codeload.github.com/KhronosGroup/Vulkan-Headers/tar.gz/19725e4d48082fe78e26622b15d3080ccd54112b
    URL_HASH SHA256=3ae8d4a2cc8f3a570f586f845184e0e681f9fa306eafeba6d23360f2ea97c39d
    EXCLUDE_FROM_ALL SYSTEM)
set(VULKAN_HEADERS_ENABLE_TESTS OFF)
set(VULKAN_HEADERS_ENABLE_INSTALL OFF)
FetchContent_MakeAvailable(vulkan_headers)

FetchContent_Declare(astcenc
    URL https://codeload.github.com/ARM-software/astc-encoder/tar.gz/refs/tags/5.3.0
    URL_HASH SHA256=6bd248f460b90576f90a5499c0f6b8d785b3af3837bcab82607d9a3b5bba77e2
    EXCLUDE_FROM_ALL SYSTEM)
set(ASTCENC_DECOMPRESSOR ON CACHE BOOL "" FORCE)
set(ASTCENC_ISA_NONE ON CACHE BOOL "" FORCE)
set(ASTCENC_CLI OFF CACHE BOOL "" FORCE)
set(ASTCENC_WERROR OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(astcenc)
