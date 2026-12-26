# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(biwa_runtime_test flat_runtime.c)
target_link_libraries(biwa_runtime_test PRIVATE biwa_synthetic biwa_runtime)

add_executable(biwa_nso_runtime_test nso_runtime.cpp)
target_link_libraries(biwa_nso_runtime_test PRIVATE biwa_synthetic_nso biwa_runtime biwa_nx biwa_a64)

add_executable(biwa_lift_analysis_test lift_analysis.cpp)
target_link_libraries(biwa_lift_analysis_test PRIVATE biwa_lift)

set(vector_fixture "${CMAKE_CURRENT_BINARY_DIR}/vectors.nso")
set(vector_profile "${CMAKE_CURRENT_BINARY_DIR}/vectors.json")
set(vector_source "${CMAKE_CURRENT_BINARY_DIR}/vectors.c")
add_custom_command(OUTPUT "${vector_fixture}" "${vector_profile}"
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/make_vector_nso.py"
        "${vector_fixture}" "${vector_profile}"
    DEPENDS make_vector_nso.py "${PROJECT_SOURCE_DIR}/ports/synthetic/nso/make_nso.py"
    VERBATIM)
add_custom_command(OUTPUT "${vector_source}"
    COMMAND "${biwa_lifter}" lift-nso "${vector_profile}" vectors "${vector_fixture}" "${vector_source}"
    DEPENDS "${vector_fixture}" "${vector_profile}" "${biwa_lifter_dependency}"
    VERBATIM)
set_source_files_properties("${vector_source}" PROPERTIES COMPILE_OPTIONS "-O2")
add_executable(biwa_vector_test "${vector_source}" vector_runtime.cpp)
target_link_libraries(biwa_vector_test PRIVATE biwa_runtime biwa_nx biwa_a64)

add_executable(biwa_boot_runtime_test boot_runtime.cpp)
target_link_libraries(biwa_boot_runtime_test PRIVATE biwa_boot_fixture biwa_peer_fixture biwa_boot)

add_executable(biwa_boot_ipc_test boot_ipc.cpp)
target_include_directories(biwa_boot_ipc_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/src/runtime/src")
target_link_libraries(biwa_boot_ipc_test PRIVATE biwa_boot_fixture biwa_boot biwa_nx)

add_executable(biwa_save_data_test save_data.cpp)
target_include_directories(biwa_save_data_test PRIVATE "${PROJECT_SOURCE_DIR}/src/runtime/src")
target_link_libraries(biwa_save_data_test PRIVATE biwa_boot biwa_nx)

add_executable(biwa_audio_renderer_test audio_renderer.cpp)
target_include_directories(biwa_audio_renderer_test PRIVATE "${PROJECT_SOURCE_DIR}/src/runtime/src")
target_link_libraries(biwa_audio_renderer_test PRIVATE biwa_boot)

add_executable(biwa_fastmem_test fastmem.cpp)
target_compile_options(biwa_fastmem_test PRIVATE -O2)
target_link_libraries(biwa_fastmem_test PRIVATE biwa_boot biwa_a64)

add_executable(biwa_thread_test thread_runtime.cpp)
target_compile_options(biwa_thread_test PRIVATE -O2)
target_link_libraries(biwa_thread_test PRIVATE biwa_boot_fixture biwa_boot)

add_executable(biwa_guest_thunks_test guest_thunks.c)
target_link_libraries(biwa_guest_thunks_test PRIVATE biwa_runtime)

add_executable(biwa_nvn_calls_test nvn_calls.cpp)
target_link_libraries(biwa_nvn_calls_test PRIVATE biwa_boot biwa_graphics)

set(maxwell_nso "${CMAKE_CURRENT_BINARY_DIR}/maxwell-main.nso")
set(maxwell_profile "${CMAKE_CURRENT_BINARY_DIR}/maxwell-port.json")
set(maxwell_vertex "${CMAKE_CURRENT_BINARY_DIR}/maxwell.vert.sph")
set(maxwell_fragment "${CMAKE_CURRENT_BINARY_DIR}/maxwell.frag.sph")
set(maxwell_source "${CMAKE_CURRENT_BINARY_DIR}/maxwell.c")
add_custom_command(OUTPUT "${maxwell_nso}" "${maxwell_profile}" "${maxwell_vertex}" "${maxwell_fragment}"
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/make_maxwell_nso.py"
        "${maxwell_nso}" "${maxwell_profile}" "${maxwell_vertex}" "${maxwell_fragment}"
    DEPENDS make_maxwell_nso.py "${PROJECT_SOURCE_DIR}/ports/synthetic/nso/make_nso.py"
    VERBATIM)
add_custom_command(OUTPUT "${maxwell_source}"
    COMMAND "${biwa_lifter}" lift-nso "${maxwell_profile}" maxwell-probe "${maxwell_nso}" "${maxwell_source}"
    DEPENDS "${maxwell_nso}" "${maxwell_profile}" "${biwa_lifter_dependency}"
    VERBATIM)
add_executable(biwa_maxwell_frame_test "${maxwell_source}"
    "${biwa_frame_port_dir}/launch.cpp" "${biwa_frame_port_dir}/port.cpp")
target_include_directories(biwa_maxwell_frame_test PRIVATE "${PROJECT_SOURCE_DIR}/src/game/include")
target_link_libraries(biwa_maxwell_frame_test PRIVATE biwa_boot biwa_graphics)
add_executable(biwa_maxwell_test maxwell.cpp)
target_link_libraries(biwa_maxwell_test PRIVATE biwa_graphics)
add_dependencies(biwa_maxwell_test biwa_maxwell_frame_test)

if(CMAKE_CROSSCOMPILING AND NOT CMAKE_CROSSCOMPILING_EMULATOR)
    return()
endif()

if(WIN32)
    add_executable(biwa_win32_window_test win32_window.cpp)
    target_link_libraries(biwa_win32_window_test PRIVATE biwa_core user32)
    add_test(NAME win32_window COMMAND biwa_win32_window_test)
    set_tests_properties(win32_window PROPERTIES TIMEOUT 15)
endif()

add_test(NAME flat_runtime COMMAND biwa_runtime_test)
add_test(NAME lift_analysis COMMAND biwa_lift_analysis_test)

function(biwa_check_port port expected)
    add_test(NAME "port_${port}" COMMAND "${CMAKE_COMMAND}"
        "-DPROGRAM=$<TARGET_FILE:biwa-demo-${port}>"
        "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}"
        "-DEXPECTED=${expected}" -P "${CMAKE_CURRENT_SOURCE_DIR}/check_port.cmake")
endfunction()

biwa_check_port(plain 42)
biwa_check_port(hook 122)
biwa_check_port(takeover 7)
biwa_check_port(nso 23)

add_test(NAME nso_interpreter_comparison COMMAND biwa_nso_runtime_test "${biwa_nso_fixture}")
add_test(NAME vector_interpreter_comparison COMMAND biwa_vector_test "${vector_fixture}")
add_test(NAME lift_nso_validation COMMAND "${CMAKE_COMMAND}"
    "-DLIFTER=$<TARGET_FILE:biwa>"
    "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}"
    "-DPORT=${biwa_nso_profile}"
    "-DNSO=${biwa_nso_fixture}"
    "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/lift_nso"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/lift_nso.cmake")

add_test(NAME lift_words_validation COMMAND "${CMAKE_COMMAND}"
    "-DLIFTER=$<TARGET_FILE:biwa>"
    "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}"
    "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/lift_words"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/lift_words.cmake")

add_test(NAME boot_runtime COMMAND biwa_boot_runtime_test "${biwa_boot_fixture}" "${biwa_peer_fixture}"
    "${CMAKE_CURRENT_BINARY_DIR}/boot-invalid-fallback.nso")
add_test(NAME boot_ipc COMMAND biwa_boot_ipc_test "${biwa_boot_fixture}" "${CMAKE_CURRENT_BINARY_DIR}/romfs-stream.bin")
set(restart_save "${CMAKE_CURRENT_BINARY_DIR}/save-restart-fixture")
add_test(NAME save_commit COMMAND biwa_save_data_test --save-dir "${restart_save}" commit)
add_test(NAME save_reload COMMAND biwa_save_data_test --save-dir "${restart_save}" reload)
add_test(NAME save_cleanup COMMAND "${CMAKE_COMMAND}" -E rm -rf "${restart_save}")
set_tests_properties(save_commit PROPERTIES FIXTURES_SETUP restart)
set_tests_properties(save_reload PROPERTIES FIXTURES_REQUIRED restart)
set_tests_properties(save_cleanup PROPERTIES FIXTURES_CLEANUP restart)
add_test(NAME save_data COMMAND biwa_save_data_test "${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME audio_renderer COMMAND biwa_audio_renderer_test)
add_test(NAME fastmem COMMAND biwa_fastmem_test)
add_test(NAME threads_checked COMMAND biwa_thread_test "${biwa_boot_fixture}" checked)
add_test(NAME threads_fastmem COMMAND biwa_thread_test "${biwa_boot_fixture}" fastmem)
set_tests_properties(threads_checked threads_fastmem PROPERTIES TIMEOUT 20)
add_test(NAME boot_coverage_round_trip COMMAND "${CMAKE_COMMAND}"
    "-DBOOT=$<TARGET_FILE:biwa-demo-boot>"
    "-DCOVERED_BOOT=$<TARGET_FILE:biwa-demo-boot-covered>"
    "-DLIFTER=$<TARGET_FILE:biwa>"
    "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}"
    "-DNSO=${biwa_boot_fixture}"
    "-DPORT=${biwa_boot_profile}"
    "-DCOVERED_SOURCE=${PROJECT_BINARY_DIR}/boot-covered.c"
    "-DPEER=${biwa_peer_fixture}"
    "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/boot_coverage"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/boot_coverage.cmake")

add_test(NAME guest_thunks COMMAND biwa_guest_thunks_test)
add_test(NAME nvn_calls COMMAND biwa_nvn_calls_test "${CMAKE_CURRENT_BINARY_DIR}/frame-dump")
add_test(NAME nvdec_vp9 COMMAND biwa_nvn_calls_test --vp9-only)

add_test(NAME frame_readback COMMAND "${CMAKE_COMMAND}"
    "-DFRAME=$<TARGET_FILE:biwa-demo-frame>"
    "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}"
    "-DNSO=${biwa_frame_fixture}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/frame_readback.cmake")
set_tests_properties(frame_readback PROPERTIES SKIP_REGULAR_EXPRESSION "Biwa Vulkan test skipped:")

add_test(NAME maxwell_translation COMMAND biwa_maxwell_test "${maxwell_vertex}" "${maxwell_fragment}")
# The second triangle at (-1,+1) covers the presented top-left pixel.
# Base instance 1 uses red 0.25 and alpha 0.5 before the uniform changes.
add_test(NAME maxwell_frame COMMAND "${CMAKE_COMMAND}"
    "-DFRAME=$<TARGET_FILE:biwa_maxwell_frame_test>"
    "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}"
    "-DNSO=${maxwell_nso}"
    "-DEXPECTED=ExitProcess frames=1 center=0,128,191,255 corner=64,128,191,128"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/frame_readback.cmake")
set_tests_properties(maxwell_frame PROPERTIES SKIP_REGULAR_EXPRESSION "Biwa Vulkan test skipped:")

if(NOT CMAKE_CROSSCOMPILING)
    add_executable(biwa_nsp_fixture nsp_fixture.cpp)
    target_include_directories(biwa_nsp_fixture PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(biwa_nsp_fixture PRIVATE biwa_nx)
    find_program(biwa_ninja ninja)
    if(biwa_ninja)
        add_test(NAME nsp_build COMMAND "${CMAKE_COMMAND}"
            "-DBUILD=${PROJECT_BINARY_DIR}"
            "-DCONFIG=$<CONFIG>"
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/nsp build"
            "-DCC=${CMAKE_C_COMPILER}"
            "-DCXX=${CMAKE_CXX_COMPILER}"
            "-DCXX_FLAGS=${CMAKE_CXX_FLAGS}"
            "-DSUFFIX=${CMAKE_EXECUTABLE_SUFFIX}"
            "-DNSP_FIXTURES=${biwa_frame_nsp_dir}"
            "-DFRAME_NSO=${biwa_frame_fixture}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/nsp_build.cmake")
        add_test(NAME workspace_build COMMAND "${CMAKE_COMMAND}"
            "-DBUILD=${PROJECT_BINARY_DIR}"
            "-DCONFIG=$<CONFIG>"
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/workspace build"
            "-DCC=${CMAKE_C_COMPILER}"
            "-DCXX=${CMAKE_CXX_COMPILER}"
            "-DCXX_FLAGS=${CMAKE_CXX_FLAGS}"
            "-DSUFFIX=${CMAKE_EXECUTABLE_SUFFIX}"
            "-DBOOT=${biwa_boot_fixture}"
            "-DPEER=${biwa_peer_fixture}"
            "-DBOOT_PROFILE=${biwa_boot_profile}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/workspace_build.cmake")
    endif()
endif()

add_executable(biwa_echoes_movie_test echoes_movie.cpp)
target_link_libraries(biwa_echoes_movie_test PRIVATE biwa_lift biwa_a64)
add_test(NAME echoes_movie_retry COMMAND biwa_echoes_movie_test
    "${PROJECT_SOURCE_DIR}/ports/retail/echoes-of-wisdom/port.json")
