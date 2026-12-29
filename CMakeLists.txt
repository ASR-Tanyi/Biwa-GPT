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

include(cmake/Dependencies.cmake)
add_compile_options($<$<COMPILE_LANGUAGE:C>:-fexceptions>)
find_package(Threads REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_subdirectory(src/a64)

add_library(biwa_core STATIC
    src/core/src/coverage.cpp src/core/src/error.cpp src/core/src/executable.cpp src/core/src/file.cpp
    src/core/src/hex.cpp src/core/src/json.cpp src/core/src/sha256.cpp src/core/src/workspace.cpp)
target_include_directories(biwa_core PUBLIC src/core/include)
target_link_libraries(biwa_core PUBLIC nlohmann_json::nlohmann_json PRIVATE MbedTLS::mbedcrypto)

add_library(biwa_nx STATIC
    src/nx/src/bucket_tree.cpp src/nx/src/cnmt.cpp src/nx/src/compressed.cpp src/nx/src/content.cpp
    src/nx/src/crypto.cpp src/nx/src/hash.cpp src/nx/src/keys.cpp src/nx/src/nca.cpp src/nx/src/nso.cpp
    src/nx/src/nsp.cpp src/nx/src/patch.cpp src/nx/src/pfs0.cpp src/nx/src/romfs_capture.cpp
    src/nx/src/section.cpp src/nx/src/storage.cpp src/nx/src/ticket.cpp)
target_include_directories(biwa_nx PUBLIC src/nx/include)
target_link_libraries(biwa_nx PUBLIC biwa_core PRIVATE biwa_lz4 MbedTLS::mbedcrypto Threads::Threads)

add_library(biwa_module STATIC src/lift/src/module.cpp)
target_include_directories(biwa_module PUBLIC src/lift/include)
target_link_libraries(biwa_module PUBLIC biwa_nx biwa_a64_headers)

add_library(biwa_runtime STATIC src/runtime/src/flat.c src/runtime/src/module.c src/runtime/src/checked_memory.cpp)
target_include_directories(biwa_runtime PUBLIC src/runtime/include)
target_link_libraries(biwa_runtime PUBLIC biwa_a64_headers PRIVATE biwa_a64)

add_library(biwa_boot STATIC src/runtime/src/audio_effect.cpp src/runtime/src/audio_mixer.cpp src/runtime/src/audio_renderer.cpp src/runtime/src/boot.cpp src/runtime/src/ipc.cpp src/runtime/src/memory.cpp
    src/runtime/src/save_data.cpp
    src/runtime/src/shared_fonts.cpp src/runtime/src/threads.cpp src/runtime/src/trace.cpp)
set_source_files_properties(src/runtime/src/memory.cpp PROPERTIES COMPILE_OPTIONS "-mcx16")
set_source_files_properties(src/runtime/src/shared_fonts.cpp PROPERTIES OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/shared_fonts/BiwaSharedSans.ttf;${CMAKE_CURRENT_SOURCE_DIR}/third_party/shared_fonts/NotoSansSymbols2-Regular.ttf")
target_link_libraries(biwa_boot PUBLIC biwa_runtime biwa_core PRIVATE biwa_module biwa_a64 biwa_nx Threads::Threads)

if(WIN32)
    target_link_libraries(biwa_boot PRIVATE ole32 uuid)
endif()

add_library(biwa_lift STATIC
    src/lift/src/emitter.cpp src/lift/src/entries.cpp src/lift/src/functions.cpp
    src/lift/src/integer.cpp src/lift/src/profile.cpp)
target_link_libraries(biwa_lift PUBLIC biwa_module biwa_a64 PRIVATE biwa_runtime)

add_subdirectory(third_party/libvpx)
add_library(biwa_graphics STATIC src/graphics/src/maxwell.cpp src/graphics/src/nvn.cpp
    src/graphics/src/vulkan_frame.cpp src/graphics/src/disk_cache.cpp src/graphics/src/nvmap.cpp
    src/graphics/src/vp9.cpp)
set(cache_version "biwa-${PROJECT_VERSION}-v1")
foreach(input IN ITEMS src/maxwell.cpp src/maxwell_flow.h include/biwa/graphics/maxwell.h src/disk_cache.cpp src/disk_cache.h
                       include/biwa/graphics/frame.h include/biwa/graphics/nvn.h
                       src/nvn.cpp src/block_linear.h src/vulkan_frame.cpp src/blit_spirv.h src/position_color_spirv.h)
    set(path "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/${input}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
    file(SHA256 "${path}" digest)
    string(APPEND cache_version "-${digest}")
endforeach()
string(SHA256 cache_id "${cache_version}")
set_source_files_properties(src/graphics/src/disk_cache.cpp PROPERTIES COMPILE_DEFINITIONS "BIWA_CACHE_VERSION=\"${cache_id}\"")
target_include_directories(biwa_graphics PUBLIC src/graphics/include)
target_link_libraries(biwa_graphics PUBLIC biwa_core biwa_runtime PRIVATE biwa_vp9_decoder Vulkan::Headers astcdec-none-static ${CMAKE_DL_LIBS})
if(WIN32)
    target_link_libraries(biwa_graphics PRIVATE user32)
endif()

add_library(biwa_game STATIC src/game/src/main.cpp)
target_include_directories(biwa_game PUBLIC src/game/include)
target_link_libraries(biwa_game PRIVATE biwa_boot biwa_graphics biwa_nx)

add_executable(biwa src/tools/main.cpp src/tools/build.cpp)
target_link_libraries(biwa PRIVATE biwa_lift)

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

set(biwa_nso_port_dir "${CMAKE_CURRENT_SOURCE_DIR}/ports/synthetic/nso")
set(biwa_nso_profile "${biwa_nso_port_dir}/port.json")
set(biwa_nso_fixture "${CMAKE_CURRENT_BINARY_DIR}/synthetic-main.nso")
set(biwa_nso_generated "${CMAKE_CURRENT_BINARY_DIR}/synthetic-module.c")

add_custom_command(OUTPUT "${biwa_nso_fixture}"
    COMMAND "${Python3_EXECUTABLE}" "${biwa_nso_port_dir}/make_nso.py" "${biwa_nso_fixture}"
    DEPENDS "${biwa_nso_port_dir}/make_nso.py"
    VERBATIM)
add_custom_command(OUTPUT "${biwa_nso_generated}"
    COMMAND "${biwa_lifter}" lift-nso "${biwa_nso_profile}" fixture-1 "${biwa_nso_fixture}" "${biwa_nso_generated}"
    DEPENDS "${biwa_nso_profile}" "${biwa_nso_fixture}" ${biwa_lifter_dependency}
    VERBATIM)
add_library(biwa_synthetic_nso OBJECT "${biwa_nso_generated}")
target_link_libraries(biwa_synthetic_nso PRIVATE biwa_runtime)

add_executable(biwa-demo-nso "${biwa_nso_port_dir}/launch.c" "${biwa_nso_port_dir}/hooks.c")
target_link_libraries(biwa-demo-nso PRIVATE biwa_synthetic_nso biwa_runtime)

set(biwa_boot_port_dir "${CMAKE_CURRENT_SOURCE_DIR}/ports/synthetic/boot")
set(biwa_boot_profile "${biwa_boot_port_dir}/port.json")
set(biwa_boot_coverage "${biwa_boot_port_dir}/coverage.json")
set(biwa_boot_fixture "${CMAKE_CURRENT_BINARY_DIR}/boot-main.nso")

add_custom_command(OUTPUT "${biwa_boot_fixture}"
    COMMAND "${Python3_EXECUTABLE}" "${biwa_nso_port_dir}/make_nso.py" --boot "${biwa_boot_fixture}"
    DEPENDS "${biwa_nso_port_dir}/make_nso.py"
    VERBATIM)
add_custom_target(biwa_boot_input DEPENDS "${biwa_boot_fixture}")

set(biwa_peer_fixture "${CMAKE_CURRENT_BINARY_DIR}/boot-peer.nso")
set(biwa_peer_source "${CMAKE_CURRENT_BINARY_DIR}/boot-peer.c")
add_custom_command(OUTPUT "${biwa_peer_fixture}"
    COMMAND "${Python3_EXECUTABLE}" "${biwa_nso_port_dir}/make_nso.py" --peer "${biwa_peer_fixture}"
    DEPENDS "${biwa_nso_port_dir}/make_nso.py"
    VERBATIM)
add_custom_command(OUTPUT "${biwa_peer_source}"
    COMMAND "${biwa_lifter}" lift-nso "${biwa_boot_profile}" boot-12 "${biwa_peer_fixture}" "${biwa_peer_source}" --module peer
    DEPENDS "${biwa_boot_profile}" "${biwa_peer_fixture}" ${biwa_lifter_dependency}
    VERBATIM)
add_library(biwa_peer_fixture OBJECT "${biwa_peer_source}")
target_link_libraries(biwa_peer_fixture PRIVATE biwa_runtime)

function(biwa_add_boot suffix)
    set(generated "${CMAKE_CURRENT_BINARY_DIR}/boot${suffix}.c")
    set(coverage_args)
    if(ARGC GREATER 1)
        set(coverage_args --coverage "${ARGV1}")
    endif()
    add_custom_command(OUTPUT "${generated}"
        COMMAND "${biwa_lifter}" lift-nso "${biwa_boot_profile}" boot-12 "${biwa_boot_fixture}"
            "${generated}" ${coverage_args}
        DEPENDS "${biwa_boot_profile}" "${biwa_boot_fixture}" ${biwa_lifter_dependency} ${ARGN}
        VERBATIM)
    add_library(biwa_boot_fixture${suffix} OBJECT "${generated}")
    add_dependencies(biwa_boot_fixture${suffix} biwa_boot_input)
    target_link_libraries(biwa_boot_fixture${suffix} PRIVATE biwa_runtime)
    add_executable(biwa-demo-boot${suffix} "${biwa_boot_port_dir}/launch.cpp")
    target_link_libraries(biwa-demo-boot${suffix} PRIVATE biwa_boot_fixture${suffix} biwa_peer_fixture biwa_boot)
endfunction()

biwa_add_boot("")
biwa_add_boot("-covered" "${biwa_boot_coverage}")

set(biwa_frame_port_dir "${CMAKE_CURRENT_SOURCE_DIR}/ports/synthetic/frame")
set(biwa_frame_profile "${biwa_frame_port_dir}/port.json")
set(biwa_frame_fixture "${CMAKE_CURRENT_BINARY_DIR}/frame-main.nso")
set(biwa_frame_source "${CMAKE_CURRENT_BINARY_DIR}/frame.c")
add_custom_command(OUTPUT "${biwa_frame_fixture}"
    COMMAND "${Python3_EXECUTABLE}" "${biwa_nso_port_dir}/make_nso.py" --frame "${biwa_frame_fixture}"
    DEPENDS "${biwa_nso_port_dir}/make_nso.py"
    VERBATIM)
add_custom_command(OUTPUT "${biwa_frame_source}"
    COMMAND "${biwa_lifter}" lift-nso "${biwa_frame_profile}" frame-6 "${biwa_frame_fixture}" "${biwa_frame_source}"
    DEPENDS "${biwa_frame_profile}" "${biwa_frame_fixture}" ${biwa_lifter_dependency}
    VERBATIM)
add_executable(biwa-demo-frame "${biwa_frame_source}" "${biwa_frame_port_dir}/launch.cpp" "${biwa_frame_port_dir}/port.cpp")
target_include_directories(biwa-demo-frame PRIVATE src/game/include)
target_link_libraries(biwa-demo-frame PRIVATE biwa_boot biwa_graphics)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${biwa_frame_profile}")
file(READ "${biwa_frame_profile}" frame_profile)
string(JSON frame_title GET "${frame_profile}" title_id)
string(JSON frame_modules GET "${frame_profile}" revisions 0 modules)
set(biwa_frame_manifest "${CMAKE_CURRENT_BINARY_DIR}/frame-workspace.json")
set(biwa_frame_nsp_dir "${CMAKE_CURRENT_BINARY_DIR}/frame-nsp")
file(GENERATE OUTPUT "${biwa_frame_manifest}" CONTENT
    "{\n  \"schema_version\": 1,\n  \"title_id\": \"${frame_title}\",\n  \"modules\": ${frame_modules}\n}\n")

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()

if(TARGET biwa_nsp_fixture)
    set(biwa_base_nsp "${biwa_frame_nsp_dir}/base.nsp")
    set(biwa_update_nsp "${biwa_frame_nsp_dir}/update.nsp")
    set(biwa_synthetic_keys "${biwa_frame_nsp_dir}/synthetic.keys")
    add_custom_command(OUTPUT "${biwa_base_nsp}" "${biwa_update_nsp}" "${biwa_synthetic_keys}"
        BYPRODUCTS "${biwa_frame_nsp_dir}/damaged.nsp" "${biwa_frame_nsp_dir}/romfs.expected"
                   "${biwa_frame_nsp_dir}/code-only.nsp" "${biwa_frame_nsp_dir}/foreign.nsp"
                   "${biwa_frame_nsp_dir}/main.npdm"
                   "${biwa_frame_nsp_dir}/update-romfs.expected" "${biwa_frame_nsp_dir}/update-main.expected"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${biwa_frame_nsp_dir}"
        COMMAND biwa_nsp_fixture "${biwa_frame_fixture}" "${biwa_frame_nsp_dir}"
        DEPENDS biwa_nsp_fixture "${biwa_frame_fixture}"
        VERBATIM)
    add_custom_target(biwa_frame_nsp ALL DEPENDS "${biwa_base_nsp}" "${biwa_update_nsp}" "${biwa_synthetic_keys}")
    install(FILES "${biwa_base_nsp}" "${biwa_update_nsp}" "${biwa_synthetic_keys}" DESTINATION examples/first-frame)
endif()

install(TARGETS biwa RUNTIME DESTINATION .)
install(TARGETS biwa-demo-frame RUNTIME DESTINATION examples/first-frame)
install(FILES LICENSE README.md DESTINATION .)
install(FILES docs/architecture.md docs/libnx-probe.md docs/player-workflow.md DESTINATION docs)
install(DIRECTORY ports/synthetic DESTINATION ports FILES_MATCHING PATTERN "*.json" PATTERN "*.hex")
install(FILES ports/homebrew/libnx-probe/main.c ports/homebrew/libnx-probe/port.cpp ports/homebrew/libnx-probe/prepare.py
    ports/homebrew/libnx-probe/unwind.cpp ports/homebrew/libnx-probe/unwind_port.cpp
    ports/homebrew/libnx-probe/threads.c ports/homebrew/libnx-probe/window.c
    DESTINATION ports/homebrew/libnx-probe)
install(FILES "${biwa_frame_port_dir}/port.cpp" DESTINATION ports/synthetic/frame)
install(FILES ports/retail/echoes-of-wisdom/port.json ports/retail/echoes-of-wisdom/port.cpp
    ports/retail/echoes-of-wisdom/reload.txt ports/retail/echoes-of-wisdom/ruins.txt
    ports/retail/echoes-of-wisdom/ruins-guards.txt ports/retail/echoes-of-wisdom/ruins-boss.txt
    DESTINATION ports/retail/echoes-of-wisdom)
install(FILES "${biwa_frame_manifest}" DESTINATION examples/first-frame RENAME manifest.json)
install(FILES "${biwa_frame_fixture}" DESTINATION examples/first-frame/exefs RENAME main)

install(TARGETS biwa_game biwa_boot biwa_graphics biwa_module biwa_nx biwa_lz4 biwa_runtime
    biwa_a64 biwa_core astcdec-none-static mbedcrypto everest p256m ARCHIVE DESTINATION sdk/lib)
install(DIRECTORY src/a64/include/ src/core/include/ src/game/include/ src/graphics/include/ src/nx/include/
    src/runtime/include/ "${CMAKE_CURRENT_BINARY_DIR}/src/a64/generated/" "${nlohmann_json_SOURCE_DIR}/include/"
    DESTINATION sdk/include)
install(FILES cmake/game/CMakeLists.txt DESTINATION sdk)
install(FILES third_party/libvpx/LICENSE third_party/libvpx/PATENTS DESTINATION licenses/libvpx)
install(FILES third_party/dynarmic/LICENSE.txt DESTINATION licenses RENAME Dynarmic.txt)
install(FILES third_party/shared_fonts/DroidSans-NOTICE.txt third_party/shared_fonts/Noto-OFL.txt
    third_party/shared_fonts/README.md DESTINATION licenses/shared-fonts)
install(FILES "${lz4_SOURCE_DIR}/lib/LICENSE" DESTINATION licenses RENAME LZ4.txt)
install(FILES "${astcenc_SOURCE_DIR}/LICENSE.txt" DESTINATION licenses RENAME Astcenc.txt)
install(FILES "${mbedtls_SOURCE_DIR}/LICENSE" DESTINATION licenses RENAME Mbed-TLS.txt)
install(FILES "${nlohmann_json_SOURCE_DIR}/LICENSE.MIT" DESTINATION licenses RENAME nlohmann-json.txt)
install(FILES "${vulkan_headers_SOURCE_DIR}/LICENSES/Apache-2.0.txt" "${vulkan_headers_SOURCE_DIR}/LICENSES/MIT.txt"
    DESTINATION licenses/Vulkan-Headers)
set(BIWA_TOOLCHAIN_LICENSE "" CACHE FILEPATH "License for toolchain runtime libraries included in packaged executables")
if(BIWA_TOOLCHAIN_LICENSE)
    install(FILES "${BIWA_TOOLCHAIN_LICENSE}" DESTINATION licenses RENAME llvm-mingw.txt)
endif()

set(CPACK_GENERATOR TZST)
set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY OFF)
include(CPack)
