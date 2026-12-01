# SPDX-License-Identifier: GPL-3.0-or-later

file(MAKE_DIRECTORY "${WORK}")
set(input "${WORK}/in.hex")
set(output "${WORK}/out.c")

file(WRITE "${input}" "b100041f\n320003e0\n4b000400\n9345fc00\nd65f03c0\n")
execute_process(COMMAND ${EMULATOR} "${LIFTER}" lift-words "${input}" "${output}"
    RESULT_VARIABLE status ERROR_VARIABLE err)
if(NOT status STREQUAL "0")
    message(FATAL_ERROR "Valid integer instruction rejected: ${err}")
endif()
file(READ "${output}" generated)

function(check_rejection words expected)
    file(WRITE "${input}" "${words}")
    execute_process(COMMAND ${EMULATOR} "${LIFTER}" lift-words "${input}" "${output}"
        RESULT_VARIABLE status ERROR_VARIABLE err)
    file(READ "${output}" preserved)
    if(NOT status STREQUAL "1" OR NOT err MATCHES "${expected}" OR NOT preserved STREQUAL generated)
        message(FATAL_ERROR "Invalid input handling: '${words}' (exit ${status}): ${err}")
    endif()
endfunction()

check_rejection("d2800280\n" "must end with RET X30")
check_rejection("d28002800\nd65f03c0\n" "expected eight hex digits")
check_rejection("14000000\nd65f03c0\n" "unsupported instruction 0x14000000 at offset 0x0")
check_rejection("d65f03c0\nd65f03c0\n" "unsupported instruction 0xd65f03c0 at offset 0x0")
check_rejection("52c00000\nd65f03c0\n" "invalid instruction encoding 0x52c00000 at offset 0x0")
check_rejection("324003e0\nd65f03c0\n" "invalid instruction encoding 0x324003e0 at offset 0x0")
check_rejection("f9400004\nd65f03c0\n" "unsupported instruction 0xf9400004 at offset 0x0")
check_rejection("d51bd060\nd65f03c0\n" "invalid instruction encoding 0xd51bd060")
