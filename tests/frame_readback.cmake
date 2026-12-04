# SPDX-License-Identifier: GPL-3.0-or-later

set(arguments --offscreen)
if(DEFINED NSO)
    list(PREPEND arguments "${NSO}")
endif()
execute_process(COMMAND ${EMULATOR} "${FRAME}" ${arguments}
    RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err OUTPUT_STRIP_TRAILING_WHITESPACE)
if(status STREQUAL "77" AND NOT REQUIRE_FRAME AND "$ENV{VK_DRIVER_FILES}" STREQUAL "")
    message("Biwa Vulkan test skipped: ${err}")
    return()
endif()
if(NOT DEFINED EXPECTED)
    set(EXPECTED "ExitProcess frames=1 center=224,48,16,255 corner=32,128,192,255")
endif()
if(NOT status STREQUAL "0" OR NOT out STREQUAL EXPECTED)
    message(FATAL_ERROR "Unexpected Vulkan frame (exit ${status}): ${out} ${err}")
endif()
