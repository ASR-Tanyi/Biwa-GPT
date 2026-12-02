# SPDX-License-Identifier: GPL-3.0-or-later

file(REMOVE_RECURSE "${WORK}")
set(kit "${WORK}/Biwa kit")
execute_process(COMMAND "${CMAKE_COMMAND}" --install "${BUILD}" --prefix "${kit}" --config "${CONFIG}"
    COMMAND_ERROR_IS_FATAL ANY OUTPUT_QUIET)
set(ENV{CC} "\"${CC}\"")
set(ENV{CXX} "\"${CXX}\"")
set(ENV{CXXFLAGS} "${CXX_FLAGS}")
set(port "${kit}/ports/synthetic/frame")
set(archive "${kit}/examples/first-frame/base.nsp")
set(keys "${kit}/examples/first-frame/synthetic.keys")
set(game "${WORK}/play frame")
set(rejected "${WORK}/rejected frame")

function(build expected output)
    execute_process(COMMAND "${kit}/biwa${SUFFIX}" build --port "${port}" --out "${output}" ${ARGN}
        WORKING_DIRECTORY "${WORK}" RESULT_VARIABLE status OUTPUT_VARIABLE log ERROR_VARIABLE err)
    if(expected STREQUAL "")
        if(NOT status STREQUAL "0")
            message(FATAL_ERROR "NSP build failed (exit ${status}): ${log} ${err}")
        endif()
    elseif(NOT status STREQUAL "1" OR NOT err MATCHES "${expected}" OR EXISTS "${output}")
        message(FATAL_ERROR "Expected '${expected}' with no play folder (exit ${status}): ${log} ${err}")
    endif()
    set(build_log "${log}" PARENT_SCOPE)
endfunction()

build("header_key is not in the key files" "${rejected}" --nsp "${archive}")
build("provide a base application NSP" "${rejected}" --nsp "${NSP_FIXTURES}/update.nsp" --keys "${keys}")

file(READ "${port}/port.json" profile)
string(JSON wrong_title SET "${profile}" title_id "\"0000000000000001\"")
file(WRITE "${port}/port.json" "${wrong_title}")
build("NSP title .* does not match the port title" "${rejected}" --nsp "${archive}" --keys "${keys}")
if(build_log MATCHES "Extracting NSP")
    message(FATAL_ERROR "Title verification must occur before extraction")
endif()

string(REPEAT "0" 64 wrong_hash)
string(JSON wrong_revision SET "${profile}" revisions 0 modules main sha256 "\"${wrong_hash}\"")
file(WRITE "${port}/port.json" "${wrong_revision}")
build("modules do not match a supported revision" "${rejected}" --nsp "${archive}" --keys "${keys}")
if(build_log MATCHES "Extracting NSP romfs.bin")
    message(FATAL_ERROR "Revision verification must occur before copying RomFS")
endif()
file(WRITE "${port}/port.json" "${profile}")

build("does not match its hash" "${rejected}" --nsp "${NSP_FIXTURES}/damaged.nsp" --keys "${keys}")
if(EXISTS "${rejected}.biwa-build/game/data/manifest.json")
    message(FATAL_ERROR "An import with a damaged RomFS must leave the staged manifest unpublished")
endif()

set(conflict "${rejected}.biwa-build/game/input.nsp")
file(COPY_FILE "${archive}" "${conflict}")
build("staged play folder contains a build input" "${rejected}" --nsp "${conflict}" --keys "${keys}")
if(NOT EXISTS "${conflict}")
    message(FATAL_ERROR "The importer removed its input NSP")
endif()

build("" "${game}" --nsp "${archive}" --keys "${keys}")
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${game}/data/exefs/main" "${FRAME_NSO}"
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${game}/data/romfs.bin" "${NSP_FIXTURES}/romfs.expected"
    COMMAND_ERROR_IS_FATAL ANY)
if(EXISTS "${game}/data/exefs/main.npdm" OR EXISTS "${game}/data/synthetic.keys" OR
   EXISTS "${game}.biwa-build/game/data")
    message(FATAL_ERROR "The play folder must carry only its prepared data and the staged data must move into place")
endif()
file(READ "${game}.biwa-build/receipts.json" initial_receipts)
build("" "${game}" --nsp "${archive}")
if(NOT build_log MATCHES "Reusing NSP extraction" OR NOT build_log MATCHES "ninja: no work to do" OR
   build_log MATCHES "Extracting NSP|Checking NSP|Verifying")
    message(FATAL_ERROR "The unchanged NSP must reuse the extraction without keys or compilation: ${build_log}")
endif()
file(READ "${game}.biwa-build/receipts.json" later_receipts)
if(NOT later_receipts STREQUAL initial_receipts)
    message(FATAL_ERROR "An unchanged NSP build rewrote its files")
endif()

file(COPY_FILE "${archive}" "${WORK}/copied base.nsp")
build("" "${game}" --nsp "${WORK}/copied base.nsp" --keys "${keys}")
if(NOT build_log MATCHES "Checking NSP romfs.bin" OR build_log MATCHES "Extracting NSP" OR
   NOT build_log MATCHES "ninja: no work to do")
    message(FATAL_ERROR "A byte-identical NSP copy must reuse the existing play data: ${build_log}")
endif()

set(FRAME "${game}/frame${SUFFIX}")
include("${CMAKE_CURRENT_LIST_DIR}/frame_readback.cmake")
