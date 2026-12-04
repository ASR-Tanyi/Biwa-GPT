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
set(update "${kit}/examples/first-frame/update.nsp")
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

# Preparation runs with the standalone CLI and a working directory that has no SDK.
file(COPY "${kit}/biwa${SUFFIX}" DESTINATION "${WORK}")
function(prepare expected output)
    execute_process(COMMAND "${WORK}/biwa${SUFFIX}" prepare --out "${output}" ${ARGN}
        WORKING_DIRECTORY "${WORK}" RESULT_VARIABLE status OUTPUT_VARIABLE log ERROR_VARIABLE err)
    if(expected STREQUAL "")
        if(NOT status STREQUAL "0")
            message(FATAL_ERROR "NSP preparation failed (exit ${status}): ${log} ${err}")
        endif()
    elseif(NOT status STREQUAL "1" OR NOT err MATCHES "${expected}")
        message(FATAL_ERROR "Expected '${expected}' (exit ${status}): ${log} ${err}")
    endif()
    set(prepare_log "${log}" PARENT_SCOPE)
endfunction()

build("header_key is not in the key files" "${rejected}" --nsp "${archive}")
build("provide a base application NSP" "${rejected}" --nsp "${update}" --keys "${keys}")
build("provide a patch NSP as the update" "${rejected}" --nsp "${archive}" --update "${archive}" --keys "${keys}")
build("update NSP is for application" "${rejected}" --nsp "${archive}"
    --update "${NSP_FIXTURES}/foreign.nsp" --keys "${keys}")
if(build_log MATCHES "Extracting NSP")
    message(FATAL_ERROR "The update's application must be checked before extraction")
endif()
build("usage: biwa build" "${rejected}" --workspace "${kit}/examples/first-frame" --update "${update}")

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
build("does not match its hash" "${rejected}" --nsp "${NSP_FIXTURES}/damaged.nsp" --update "${update}" --keys "${keys}")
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

set(updated_game "${WORK}/play update")
build("" "${updated_game}" --nsp "${archive}" --update "${update}" --keys "${keys}")
file(READ "${updated_game}/data/manifest.json" updated_manifest)
string(JSON revision GET "${updated_manifest}" revision)
if(NOT revision STREQUAL "frame-6-update")
    message(FATAL_ERROR "The effective ExeFS must select the update's pinned revision")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${updated_game}/data/exefs/main"
    "${NSP_FIXTURES}/update-main.expected" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${updated_game}/data/romfs.bin"
    "${NSP_FIXTURES}/update-romfs.expected" COMMAND_ERROR_IS_FATAL ANY)
build("" "${updated_game}" --nsp "${archive}" --update "${update}")
if(NOT build_log MATCHES "Reusing NSP extraction" OR NOT build_log MATCHES "ninja: no work to do" OR
   build_log MATCHES "Extracting NSP|Checking NSP|Verifying")
    message(FATAL_ERROR "An unchanged base and update must reuse the effective extraction: ${build_log}")
endif()

set(prepared "${WORK}/prepared title")
prepare("does not match its hash" "${prepared}/" --nsp "${NSP_FIXTURES}/damaged.nsp"
    --update "${update}" --keys "${keys}")
file(GLOB temporary_workspaces "${prepared}.biwa-tmp-*")
if(EXISTS "${prepared}" OR temporary_workspaces)
    message(FATAL_ERROR "A failed preparation left workspace files behind")
endif()
prepare("" "${prepared}/" --nsp "${archive}" --update "${update}" --keys "${keys}")
file(READ "${prepared}/manifest.json" prepared_manifest)
string(JSON title GET "${profile}" title_id)
string(JSON prepared_title GET "${prepared_manifest}" title_id)
string(JSON expected_pin GET "${profile}" revisions 1 modules main sha256)
string(JSON prepared_pin GET "${prepared_manifest}" modules main sha256)
if(NOT prepared_title STREQUAL title OR NOT prepared_pin STREQUAL expected_pin OR prepared_manifest MATCHES "\"revision\"")
    message(FATAL_ERROR "Preparation must record the effective title and pins independently of a port")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${prepared}/exefs/main" "${NSP_FIXTURES}/update-main.expected"
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${prepared}/romfs.bin" "${NSP_FIXTURES}/update-romfs.expected"
    COMMAND_ERROR_IS_FATAL ANY)
prepare("" "${prepared}" --nsp "${archive}" --update "${update}" --keys "${WORK}/missing.keys")
if(NOT prepare_log MATCHES "Reusing NSP extraction" OR prepare_log MATCHES "Extracting NSP|Checking NSP|Verifying")
    message(FATAL_ERROR "Preparation must reuse unchanged archives and workspace files: ${prepare_log}")
endif()

set(raw_exefs "${WORK}/input ExeFS")
set(raw_workspace "${WORK}/prepared ExeFS")
set(raw_romfs "${NSP_FIXTURES}/update-romfs.expected")
file(MAKE_DIRECTORY "${raw_exefs}")
file(COPY_FILE "${NSP_FIXTURES}/update-main.expected" "${raw_exefs}/main")
file(WRITE "${raw_exefs}/main.npdm" "META")
prepare("truncated META" "${raw_workspace}" --exefs "${raw_exefs}")
if(EXISTS "${raw_workspace}")
    message(FATAL_ERROR "An invalid NPDM left a prepared workspace behind")
endif()
file(COPY_FILE "${NSP_FIXTURES}/main.npdm" "${raw_exefs}/main.npdm")
prepare("" "${raw_workspace}" --exefs "${raw_exefs}" --romfs "${raw_romfs}")
foreach(relative manifest.json exefs/main romfs.bin)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${prepared}/${relative}"
        "${raw_workspace}/${relative}" COMMAND_ERROR_IS_FATAL ANY)
endforeach()
prepare("" "${raw_workspace}" --exefs "${raw_exefs}" --romfs "${raw_romfs}")
if(NOT prepare_log MATCHES "Reusing prepared ExeFS" OR prepare_log MATCHES "Copying|Checking")
    message(FATAL_ERROR "Unchanged ExeFS inputs must reuse the prepared data: ${prepare_log}")
endif()

build("" "${updated_game}" --workspace "${prepared}")
if(NOT build_log MATCHES "ninja: no work to do" OR build_log MATCHES "Copying|Extracting NSP")
    message(FATAL_ERROR "The prepared workspace must match and reuse the existing play data: ${build_log}")
endif()
file(APPEND "${prepared}/romfs.bin" "modified")
prepare("romfs.bin size does not match" "${prepared}" --nsp "${archive}" --update "${update}")
file(COPY_FILE "${NSP_FIXTURES}/update-romfs.expected" "${prepared}/romfs.bin")

# Change the update at the same path. The new package supplies code and leaves the base RomFS in place.
file(COPY_FILE "${NSP_FIXTURES}/code-only.nsp" "${update}")
prepare("different prepared data" "${prepared}" --nsp "${archive}" --update "${update}" --keys "${keys}")
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${prepared}/romfs.bin" "${NSP_FIXTURES}/update-romfs.expected"
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${kit}/biwa${SUFFIX}" build --port "${port}" --out "${updated_game}"
    --nsp "${archive}" --update "${update}" --keys "${keys}" WORKING_DIRECTORY "${WORK}"
    RESULT_VARIABLE status OUTPUT_VARIABLE log ERROR_VARIABLE err)
if(NOT status STREQUAL "1" OR NOT err MATCHES "different prepared data" OR log MATCHES "Reusing NSP extraction")
    message(FATAL_ERROR "Changing the update must invalidate the cache and preserve the existing play folder: ${log} ${err}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${updated_game}/data/romfs.bin"
    "${NSP_FIXTURES}/update-romfs.expected" COMMAND_ERROR_IS_FATAL ANY)

set(code_game "${WORK}/play code update")
build("" "${code_game}" --nsp "${archive}" --update "${update}" --keys "${keys}")
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${code_game}/data/exefs/main"
    "${NSP_FIXTURES}/update-main.expected" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${code_game}/data/romfs.bin"
    "${NSP_FIXTURES}/romfs.expected" COMMAND_ERROR_IS_FATAL ANY)

set(FRAME "${updated_game}/frame${SUFFIX}")
include("${CMAKE_CURRENT_LIST_DIR}/frame_readback.cmake")
