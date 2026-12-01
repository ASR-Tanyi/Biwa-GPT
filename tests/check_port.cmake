# SPDX-License-Identifier: GPL-3.0-or-later

execute_process(COMMAND ${EMULATOR} "${PROGRAM}"
    RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT status STREQUAL "0" OR NOT out STREQUAL "x0=${EXPECTED}")
    message(FATAL_ERROR "Expected x0=${EXPECTED}, got '${out}' (exit ${status}): ${err}")
endif()
