/*
 * hw_inject.c: what the fuzzing targets give the harness in place of the networks (fuzz/fuzz.c), built into the
 * fuzzing binaries only: the maps of a detection, the outputs of the reader on a crop.
 */
#include <string.h>

#include "hw_inject.h"

/* The detection of the photo of the context made from `maps` (HW_DETECTOR_OUTPUTS x 192 x 144, copied), as if the
 * network had computed them on the whole photo (kept in a store of the maps, hw_maps.c). Returns 0, or HW_FAIL. */
int hw_inject_maps(hw_ctx *ctx, const float *maps)
{
    hw_det *d = hw_take(&ctx->search, sizeof(hw_det));
    const int mh = HW_DETECTOR_HEIGHT / 2, mw = HW_DETECTOR_WIDTH / 2;
    hw_maps *store = d ? hw_maps_new(&ctx->search, ctx, mh, mw, HW_MAPS_CAPACITY(mh, mw)) : NULL;
    if (!d || !store || ctx->pw <= 0 || ctx->ph <= 0)
        return HW_FAIL;
    memset(d, 0, sizeof *d);
    const double sw = (double)HW_DETECTOR_WIDTH / ctx->pw, sh = (double)HW_DETECTOR_HEIGHT / ctx->ph;
    const double s = sw < sh ? sw : sh;
    long long w = hw_round_half_even(ctx->pw * s), h = hw_round_half_even(ctx->ph * s);
    if (w < 1)
        w = 1;
    if (h < 1)
        h = 1;
    const int ox = (HW_DETECTOR_WIDTH - (int)w) / 2, oy = (HW_DETECTOR_HEIGHT - (int)h) / 2;
    const double at[4] = {-oy / 2.0, (oy + h) / 2.0, -ox / 2.0, (ox + w) / 2.0};
    for (int k = 0; k < 4; k++) {
        d->frame_side[d->frames] = k;
        d->frame_at[d->frames++] = at[k];
    }
    d->mh = mh;
    d->mw = mw;
    for (int y = 0; y < mh; y++)
        for (int c = 0; c < HW_DETECTOR_OUTPUTS; c++)
            hw_maps_row(store, y, c, maps + ((size_t)c * mh + y) * mw);
    if (store->overflow)
        return HW_FAIL;
    d->maps = store;
    d->s = s;
    d->ox = ox;
    d->oy = oy;
    if (hw_det_decode(ctx, d))
        return HW_FAIL;
#ifdef HW_LINK_CODED
    if (hw_det_code_link(ctx, store))   /* as hw_detect on the board: the search reads the coded link map */
        return HW_FAIL;
#endif
    ctx->det = d;
    ctx->det_boxes = ctx->nboxes;   /* as hw_detections: the boxes of the detection, kept by every search */
    return 0;
}

/* The outputs of the reader on a crop (ink_width 0: no ink), as if the networks had read it. Returns 0, or -1 (crop
 * already known, memory exhausted). */
int hw_inject_line(hw_ctx *ctx, const uint8_t *pixels, int w, int h, int ink_width, int frames, const float *log_probs)
{
    if (w <= 0 || h <= 0 || ink_width < 0 || (ink_width && frames <= 0) || ctx->memos >= HW_LINE_MEMOS)
        return -1;
    const uint64_t hash = hw_crop_hash(pixels, w, h);
    if (hw_memo_find(ctx, pixels, w, h, hash))
        return -1;
    hw_line_memo m;
    memset(&m, 0, sizeof m);
    m.hash = hash;
    m.w = w;
    m.h = h;
    uint8_t *copy = hw_take(&ctx->arena, (size_t)w * (size_t)h);
    if (!copy)
        return -1;
    memcpy(copy, pixels, (size_t)w * (size_t)h);
    m.pixels = copy;
    if (ink_width) {
        const int classes = ctx->e->classes, height = ctx->e->word.input_height;
        m.ink_width = ink_width;
        m.frames = frames;
        m.ink = hw_take(&ctx->arena, (size_t)height * ink_width);
        m.log_probs = hw_take(&ctx->arena, (size_t)classes * frames * sizeof(float));
        if (!m.ink || !m.log_probs)
            return -1;
        memset(m.ink, 0, (size_t)height * ink_width);
        memcpy(m.log_probs, log_probs, (size_t)classes * frames * sizeof(float));
    }
    ctx->memo[ctx->memos++] = m;
    return 0;
}
