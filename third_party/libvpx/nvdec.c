// SPDX-License-Identifier: GPL-3.0-or-later
// Only this adapter depends on the pinned decoder's private VP9 layout.
// Never cast a guest buffer to a libvpx structure.
#include "nvdec.h"
#include "vpx/internal/vpx_codec_internal.h"
#include "vpx/vp8dx.h"
#include "vp9/vp9_dx_iface.h"
#include "vp9/vp9_iface_common.h"
#include <string.h>

static VP9_COMMON* common(vpx_codec_ctx_t* ctx) {
    vpx_codec_alg_priv_t* priv = (vpx_codec_alg_priv_t*)ctx->priv;
    return priv && priv->pbi ? &priv->pbi->common : NULL;
}

// The SDK has already selected/reset a context and applied forward updates.
// Install that exact snapshot as the base of a no-update compressed header.
// Interleaved NVDEC rows are padded to multiples of 32 bytes.
int biwa_vp9_load(vpx_codec_ctx_t* ctx, const uint8_t* p, int use_previous) {
    VP9_COMMON* cm = common(ctx);
    if (!cm) return 0;
    cm->last_show_frame = use_previous;
    FRAME_CONTEXT* f = &cm->frame_contexts[0];
#define LOAD(field, offset) memcpy(&f->field, p + (offset), sizeof(f->field))
    for (int i = 0; i < 7; ++i) LOAD(inter_mode_probs[i], 1024 + 4 * i);
    LOAD(intra_inter_prob, 1052);
    for (int i = 0; i < 10; ++i) {
        memcpy(f->uv_mode_prob[i], p + 1056 + 8 * i, 8);
        f->uv_mode_prob[i][8] = p[1312 + i];
    }
    LOAD(tx_probs.p8x8, 1136);
    LOAD(tx_probs.p16x16, 1138);
    LOAD(tx_probs.p32x32, 1142);
    for (int i = 0; i < 4; ++i) {
        memcpy(f->y_mode_prob[i], p + 1152 + 8 * i, 8);
        f->y_mode_prob[i][8] = p[1148 + i];
    }
    for (int i = 0; i < 16; ++i) LOAD(partition_prob[i], 1248 + 4 * i);
    LOAD(switchable_interp_prob, 1322);
    LOAD(comp_inter_prob, 1330);
    LOAD(skip_probs, 1335);
    LOAD(nmvc.joints, 1339);
    for (int i = 0; i < 2; ++i) {
        LOAD(nmvc.comps[i].sign, 1342 + i);
        LOAD(nmvc.comps[i].class0, 1344 + i);
        LOAD(nmvc.comps[i].fp, 1346 + 3 * i);
        LOAD(nmvc.comps[i].class0_hp, 1352 + i);
        LOAD(nmvc.comps[i].hp, 1354 + i);
        LOAD(nmvc.comps[i].classes, 1356 + 10 * i);
        LOAD(nmvc.comps[i].class0_fp, 1376 + 6 * i);
        LOAD(nmvc.comps[i].bits, 1388 + 10 * i);
    }
    LOAD(single_ref_prob, 1408);
    LOAD(comp_ref_prob, 1418);
    for (int i = 0; i < 576; ++i)
        memcpy((uint8_t*)&f->coef_probs + 3 * i, p + 1440 + 4 * i, 3);
#undef LOAD
    return 1;
}

void biwa_vp9_counts(vpx_codec_ctx_t* ctx, uint32_t* output) {
    const VP9_COMMON* cm = common(ctx);
    if (!cm || cm->show_existing_frame || cm->frame_parallel_decoding_mode) {
        memset(output, 0, BIWA_VP9_COUNTS * sizeof(*output));
        return;
    }
    const FRAME_COUNTS* c = &cm->counts;
    // NVDEC wants branch counts for the inter-mode tree, not leaf counts.
    for (int i = 0; i < 7; ++i) {
        const unsigned* n = c->inter_mode[i];
        *output++ = n[2]; // zero
        *output++ = n[0] + n[1] + n[3];
        *output++ = n[0]; // nearest
        *output++ = n[1] + n[3];
        *output++ = n[1]; // near
        *output++ = n[3]; // new
    }
#define SAVE(field) do { memcpy(output, &c->field, sizeof(c->field)); output += sizeof(c->field) / sizeof(uint32_t); } while (0)
    SAVE(y_mode);
    SAVE(uv_mode);
    SAVE(partition);
    SAVE(switchable_interp);
    SAVE(intra_inter);
    SAVE(comp_inter);
    SAVE(single_ref);
    SAVE(comp_ref);
    SAVE(tx.p32x32);
    SAVE(tx.p16x16);
    SAVE(tx.p8x8);
    SAVE(skip);
    SAVE(mv.joints);
#define SAVE_PAIR(field) do { SAVE(mv.comps[0].field); SAVE(mv.comps[1].field); } while (0)
    SAVE_PAIR(sign);
    SAVE_PAIR(classes);
    SAVE_PAIR(class0);
    SAVE_PAIR(bits);
    SAVE_PAIR(class0_fp);
    SAVE_PAIR(fp);
    SAVE_PAIR(class0_hp);
    SAVE_PAIR(hp);
    SAVE(coef);
    SAVE(eob_branch);
#undef SAVE_PAIR
#undef SAVE
}

// NVDEC must write even non-displayed pictures. The image is borrowed until
// the next decode, and must never be queued for presentation by this adapter.
int biwa_vp9_surface(vpx_codec_ctx_t* ctx, vpx_image_t* image) {
    VP9_COMMON* cm = common(ctx);
    if (!cm || !cm->frame_to_show || cm->frame_to_show->corrupted) return 0;
    yuvconfig2image(image, cm->frame_to_show, NULL);
    return 1;
}
