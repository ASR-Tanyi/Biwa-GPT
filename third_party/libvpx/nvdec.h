// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <vpx/vpx_decoder.h>

#ifdef __cplusplus
extern "C" {
#endif

// Byte and word counts in NVIDIA's nvdec_vp9Entropy{Probs,Counts}_t.
enum { BIWA_VP9_PROBS = 3744, BIWA_VP9_COUNTS = 3316 };

int biwa_vp9_load(vpx_codec_ctx_t* ctx, const uint8_t* probs, int use_previous);
void biwa_vp9_counts(vpx_codec_ctx_t* ctx, uint32_t* output);
int biwa_vp9_surface(vpx_codec_ctx_t* ctx, vpx_image_t* image);

#ifdef __cplusplus
}
#endif
