# SPDX-License-Identifier: GPL-3.0-or-later

file(MAKE_DIRECTORY "${WORK}")
set(output "${WORK}/main.c")
set(profile "${WORK}/port.json")
file(READ "${PORT}" original)

execute_process(COMMAND ${EMULATOR} "${LIFTER}" lift-nso "${PORT}" fixture-1 "${NSO}" "${output}"
    RESULT_VARIABLE status OUTPUT_VARIABLE info ERROR_VARIABLE err)
if(NOT status STREQUAL "0" OR NOT info MATCHES "main: 4 functions")
    message(FATAL_ERROR "Expected four discovered functions, got '${info}' (exit ${status}): ${err}")
endif()
file(READ "${output}" generated)

function(check_rejection json revision image expected)
    file(WRITE "${profile}" "${json}")
    execute_process(COMMAND ${EMULATOR} "${LIFTER}" lift-nso "${profile}" "${revision}" "${image}" "${output}"
        RESULT_VARIABLE status ERROR_VARIABLE err)
    file(READ "${output}" preserved)
    if(NOT status STREQUAL "1" OR NOT err MATCHES "${expected}" OR NOT preserved STREQUAL generated)
        message(FATAL_ERROR "Expected '${expected}' with the previous output preserved, got exit ${status}: ${err}")
    endif()
endfunction()

check_rejection("${original}" unknown "${NSO}" "unknown revision")
string(JSON changed SET "${original}" schema_version 2)
check_rejection("${changed}" fixture-1 "${NSO}" "schema_version must be 1")
string(REGEX REPLACE "\"schema_version\":" "\"schema_version\": 1, \"schema_version\":" duplicate "${original}")
check_rejection("${duplicate}" fixture-1 "${NSO}" "duplicate object key")
string(JSON changed SET "${original}" revisions 0 modules main build_id
    "\"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff\"")
check_rejection("${changed}" fixture-1 "${NSO}" "main NSO build ID mismatch")

set(changed_image "${WORK}/changed.nso")
configure_file("${NSO}" "${changed_image}" COPYONLY)
file(APPEND "${changed_image}" "changed")
check_rejection("${original}" fixture-1 "${changed_image}" "main NSO SHA-256 mismatch")

string(JSON changed SET "${original}" revisions 0 entries 0 offset "\"0x92\"")
check_rejection("${changed}" fixture-1 "${NSO}" "aligned 64-bit hexadecimal")
string(JSON changed SET "${original}" revisions 0 entries 0 offset "\"0x200\"")
check_rejection("${changed}" fixture-1 "${NSO}" "outside .text")
string(JSON changed SET "${original}" revisions 0 hooks 0 offset "\"0x34\"")
check_rejection("${changed}" fixture-1 "${NSO}" "outside discovered code")
string(JSON changed SET "${original}" revisions 0 takeovers 0 offset "\"0x84\"")
check_rejection("${changed}" fixture-1 "${NSO}" "not a discovered function entry")

set(malformed_image "${WORK}/malformed.nso")
file(WRITE "${malformed_image}" "NSO0")
file(SHA256 "${malformed_image}" malformed_sha)
string(JSON changed SET "${original}" revisions 0 modules main sha256 "\"${malformed_sha}\"")
check_rejection("${changed}" fixture-1 "${malformed_image}" "not an NSO: too small")

string(JSON changed SET "${original}" revisions 0 hooks 0 with_context 1)
check_rejection("${changed}" fixture-1 "${NSO}" "with_context' must be a boolean")
string(JSON changed SET "${original}" revisions 0 hooks 0 callback "\"biwa_port_replace_function\"")
string(JSON changed SET "${changed}" revisions 0 hooks 0 with_context true)
check_rejection("${changed}" fixture-1 "${NSO}" "conflicting signatures")

execute_process(COMMAND ${EMULATOR} "${LIFTER}" inspect-nso "${NSO}" --analyze
    RESULT_VARIABLE status OUTPUT_VARIABLE info ERROR_VARIABLE err)
if(NOT status STREQUAL "0" OR NOT info MATCHES "MOD0:" OR NOT info MATCHES "main: 2 functions" OR
   NOT info MATCHES "first discovered entry at 0x0")
    message(FATAL_ERROR "Unexpected NSO analysis (exit ${status}): ${info} ${err}")
endif()

string(JSON changed SET "${original}" revisions 0 hooks 0 module [["peer"]])
check_rejection("${changed}" fixture-1 "${NSO}" "binding names unknown module 'peer'")
execute_process(COMMAND ${EMULATOR} "${LIFTER}" lift-nso "${PORT}" fixture-1 "${NSO}" "${output}" --module peer
    RESULT_VARIABLE status ERROR_VARIABLE err)
file(READ "${output}" reused)
if(NOT status STREQUAL "1" OR NOT err MATCHES "unknown module 'peer'" OR NOT reused STREQUAL generated)
    message(FATAL_ERROR "Unknown module selection should preserve generated output (exit ${status}): ${err}")
endif()

string(JSON changed SET "${original}" revisions 0 modules main entry "\"0x200\"")
check_rejection("${changed}" fixture-1 "${NSO}" "outside .text")
string(JSON changed SET "${original}" revisions 0 modules main entry "\"0x4\"")
check_rejection("${changed}" fixture-1 "${NSO}" "does not decode")
string(JSON changed SET "${original}" revisions 0 modules main lift "\"none\"")
check_rejection("${changed}" fixture-1 "${NSO}" "module lift must be")
string(JSON changed SET "${original}" revisions 0 modules main entry "\"0x90\"")
file(WRITE "${profile}" "${changed}")
execute_process(COMMAND ${EMULATOR} "${LIFTER}" lift-nso "${profile}" fixture-1 "${NSO}" "${output}"
    RESULT_VARIABLE status ERROR_VARIABLE err)
file(READ "${output}" overridden)
if(NOT status STREQUAL "0" OR NOT overridden MATCHES [[\.entry = UINT64_C\(0x90\)]])
    message(FATAL_ERROR "Expected main entry override to reach the program descriptor (exit ${status}): ${err}")
endif()

string(JSON selected SET "${original}" revisions 0 modules main lift "\"selected\"")
string(JSON selected REMOVE "${selected}" revisions 0 hooks)
string(JSON selected REMOVE "${selected}" revisions 0 entries 1)
file(WRITE "${profile}" "${selected}")
execute_process(COMMAND ${EMULATOR} "${LIFTER}" lift-nso "${profile}" fixture-1 "${NSO}" "${output}"
    RESULT_VARIABLE status OUTPUT_VARIABLE info ERROR_VARIABLE err)
file(READ "${output}" selected_source)
if(NOT status STREQUAL "0" OR NOT info MATCHES "main: 3 functions" OR selected_source MATCHES "block_80:"
   OR NOT selected_source MATCHES "block_90:" OR NOT selected_source MATCHES "block_a0:")
    message(FATAL_ERROR "Expected the module entry, explicit entry, and takeover only (exit ${status}): ${info} ${err}")
endif()
