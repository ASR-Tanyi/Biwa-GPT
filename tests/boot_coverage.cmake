# SPDX-License-Identifier: GPL-3.0-or-later

file(MAKE_DIRECTORY "${WORK}")
set(coverage "${WORK}/coverage.json")
set(regenerated "${WORK}/covered.c")

execute_process(COMMAND ${EMULATOR} "${BOOT}" "${NSO}" "${coverage}"
    RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT status STREQUAL "0" OR NOT out STREQUAL "ExitProcess x0=42 interpreted=9")
    message(FATAL_ERROR "Initial boot failed (exit ${status}): ${out} ${err}")
endif()
file(READ "${coverage}" snapshot)
string(JSON count LENGTH "${snapshot}" entries)
string(JSON target GET "${snapshot}" entries 0)
if(NOT count EQUAL 1 OR NOT target STREQUAL "0xa0")
    message(FATAL_ERROR "Expected exactly one missed entry at main+0xa0")
endif()

execute_process(COMMAND ${EMULATOR} "${LIFTER}" lift-nso "${PORT}" boot-12 "${NSO}" "${regenerated}"
                        --coverage "${coverage}"
    RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT status STREQUAL "0" OR NOT out MATCHES "main: 3 functions")
    message(FATAL_ERROR "Coverage lift failed (exit ${status}): ${out} ${err}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${regenerated}" "${COVERED_SOURCE}"
    RESULT_VARIABLE different)
if(NOT different STREQUAL "0")
    message(FATAL_ERROR "The executable built with coverage must use the same C emitted from this run")
endif()

execute_process(COMMAND ${EMULATOR} "${COVERED_BOOT}" "${NSO}" "${WORK}/covered-coverage.json"
    RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT status STREQUAL "0" OR NOT out STREQUAL "ExitProcess x0=42 interpreted=0")
    message(FATAL_ERROR "Boot after coverage lift failed (exit ${status}): ${out} ${err}")
endif()
file(READ "${WORK}/covered-coverage.json" covered_snapshot)
string(JSON count LENGTH "${covered_snapshot}" entries)
if(NOT count EQUAL 0)
    message(FATAL_ERROR "The covered build should report no missed entries")
endif()

execute_process(COMMAND ${EMULATOR} "${LIFTER}" inspect-nso "${PEER}" --analyze
    RESULT_VARIABLE status OUTPUT_VARIABLE info ERROR_VARIABLE err)
if(NOT status STREQUAL "0" OR NOT info MATCHES "DT_INIT at 0x60" OR
   NOT info MATCHES "DT_INIT_ARRAY: 2 entries at 0x11f0")
    message(FATAL_ERROR "Expected the peer's dynamic initializer metadata (exit ${status}): ${info} ${err}")
endif()

execute_process(COMMAND ${EMULATOR} "${COVERED_BOOT}" "${NSO}" --peer "${PEER}"
    RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT status STREQUAL "0" OR NOT out STREQUAL "ExitProcess x0=42 interpreted=0")
    message(FATAL_ERROR "Expected two fully compiled NSOs to exit without fallback (exit ${status}): ${out} ${err}")
endif()

string(JSON stale SET "${snapshot}" sha256 "\"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff\"")
file(WRITE "${coverage}" "${stale}")
execute_process(COMMAND ${EMULATOR} "${LIFTER}" lift-nso "${PORT}" boot-12 "${NSO}" "${regenerated}"
                        --coverage "${coverage}"
    RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT status STREQUAL "1" OR NOT err MATCHES "different NSO revision")
    message(FATAL_ERROR "Stale coverage should be rejected (exit ${status}): ${err}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${regenerated}" "${COVERED_SOURCE}"
    RESULT_VARIABLE different)
if(NOT different STREQUAL "0")
    message(FATAL_ERROR "Stale coverage should leave the previous output intact")
endif()
