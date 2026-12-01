# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(biwa_runtime_test flat_runtime.c)
target_link_libraries(biwa_runtime_test PRIVATE biwa_synthetic biwa_runtime)

if(CMAKE_CROSSCOMPILING AND NOT CMAKE_CROSSCOMPILING_EMULATOR)
    return()
endif()

add_test(NAME flat_runtime COMMAND biwa_runtime_test)

function(biwa_check_port port expected)
    add_test(NAME "port_${port}" COMMAND "${CMAKE_COMMAND}"
        "-DPROGRAM=$<TARGET_FILE:biwa-demo-${port}>"
        "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}"
        "-DEXPECTED=${expected}" -P "${CMAKE_CURRENT_SOURCE_DIR}/check_port.cmake")
endfunction()

biwa_check_port(plain 42)
biwa_check_port(hook 122)
biwa_check_port(takeover 7)

add_test(NAME lift_words_validation COMMAND "${CMAKE_COMMAND}"
    "-DLIFTER=$<TARGET_FILE:biwa>"
    "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}"
    "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/lift_words"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/lift_words.cmake")
