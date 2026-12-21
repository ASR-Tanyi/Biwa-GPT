# SPDX-License-Identifier: GPL-3.0-or-later
# Generic VP9 decoder for both Clang targets. The checked-in dispatch and
# configuration headers avoid requiring make, sh, Perl or an assembler to
# build the kit on Windows. To regenerate, configure in an empty directory
# using the flags in config/vpx_config.c, then run
# make vpx_scale_rtcd.h vp9_rtcd.h vpx_dsp_rtcd.h
# Copy the five headers and vpx_config.c. Check the C sources against the
# generated *.c.d list, update the default tables and license files too.
include(FetchContent)
FetchContent_Declare(libvpx
    URL https://codeload.github.com/webmproject/libvpx/tar.gz/refs/tags/v1.17.0
    URL_HASH SHA256=1020f184046187baa2985dbde38e0691f49c44088bca7a1842b0236c6081dc0a
    EXCLUDE_FROM_ALL SYSTEM)
FetchContent_MakeAvailable(libvpx)

set(sources
    vp9/common/vp9_alloccommon.c
    vp9/common/vp9_blockd.c
    vp9/common/vp9_common_data.c
    vp9/common/vp9_entropy.c
    vp9/common/vp9_entropymode.c
    vp9/common/vp9_entropymv.c
    vp9/common/vp9_filter.c
    vp9/common/vp9_frame_buffers.c
    vp9/common/vp9_idct.c
    vp9/common/vp9_loopfilter.c
    vp9/common/vp9_mvref_common.c
    vp9/common/vp9_pred_common.c
    vp9/common/vp9_quant_common.c
    vp9/common/vp9_reconinter.c
    vp9/common/vp9_reconintra.c
    vp9/common/vp9_rtcd.c
    vp9/common/vp9_scale.c
    vp9/common/vp9_scan.c
    vp9/common/vp9_seg_common.c
    vp9/common/vp9_thread_common.c
    vp9/common/vp9_tile_common.c
    vp9/decoder/vp9_decodeframe.c
    vp9/decoder/vp9_decodemv.c
    vp9/decoder/vp9_decoder.c
    vp9/decoder/vp9_detokenize.c
    vp9/decoder/vp9_dsubexp.c
    vp9/decoder/vp9_job_queue.c
    vp9/vp9_dx_iface.c
    vp9/vp9_iface_common.c
    vpx/src/vpx_codec.c
    vpx/src/vpx_decoder.c
    vpx/src/vpx_encoder.c
    vpx/src/vpx_image.c
    vpx_dsp/bitreader.c
    vpx_dsp/bitreader_buffer.c
    vpx_dsp/intrapred.c
    vpx_dsp/inv_txfm.c
    vpx_dsp/loopfilter.c
    vpx_dsp/prob.c
    vpx_dsp/skin_detection.c
    vpx_dsp/vpx_convolve.c
    vpx_dsp/vpx_dsp_rtcd.c
    vpx_mem/vpx_mem.c
    vpx_scale/generic/gen_scalers.c
    vpx_scale/generic/vpx_scale.c
    vpx_scale/generic/yv12config.c
    vpx_scale/generic/yv12extend.c
    vpx_scale/vpx_scale_rtcd.c
    vpx_util/vpx_thread.c
    vpx_util/vpx_write_yuv_frame.c
)
list(TRANSFORM sources PREPEND "${libvpx_SOURCE_DIR}/")
add_library(biwa_vp9_decoder OBJECT nvdec.c config/vpx_config.c ${sources})
target_include_directories(biwa_vp9_decoder SYSTEM PUBLIC config "${libvpx_SOURCE_DIR}")
if(NOT WIN32)
    target_compile_definitions(biwa_vp9_decoder PRIVATE _POSIX_C_SOURCE=200809L)
endif()
