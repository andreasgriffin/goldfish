/* Self test of the int8 Haller-2 networks: see selftest.h. */
#include "selftest.h"

#include <string.h>

static uint32_t state;
static uint32_t next(void)
{
    state = state * 1664525u + 1013904223u;
    return state >> 8;
}

static uint64_t hash;
static void mix(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++)
        hash = (hash ^ b[i]) * 1099511628211ull;
}

static int pic_w, pic_h;
static uint32_t row_state[HALLER_SELFTEST_MAX_HEIGHT];   /* generator state at the start of each row */

static void picture_row(int y, uint8_t *dst)
{
    const uint32_t saved = state;
    state = row_state[y];
    for (int x = 0; x < pic_w; x++)
        dst[x] = (uint8_t)(next() % 7 == 0 ? 120 + next() % 136 : 30 + next() % 30);
    state = saved;
}

static int rows(void *ctx, int pass, int y, int n, uint8_t *dst)
{
    (void)ctx;
    for (int k = 0; k < n; k++) {
        uint8_t *r = dst + (size_t)k * pic_w;
        picture_row(y + k, r);
        if (pass == 2)   /* second capture: moved by one pixel to the right, first column repeated */
            memmove(r + 1, r, (size_t)pic_w - 1);
    }
    return 0;
}

static void maps(void *ctx, int row, int channel, const float *v)
{
    (void)ctx, (void)row, (void)channel;
    mix(v, sizeof(float) * (size_t)(pic_w / 2));
}

int haller_selftest(const hw8_detector *det, const hw8_reader *rdr, int height, int width, void *work,
                    size_t work_size, int64_t (*now_us)(void), haller_selftest_result *res)
{
    if (height <= 0 || width <= 0 || height > HALLER_SELFTEST_MAX_HEIGHT || width > HALLER_SELFTEST_MAX_WIDTH)
        return HW8_ERR_SIZE;
    memset(res, 0, sizeof *res);
    hash = 1469598103934665603ull;
    pic_w = width, pic_h = height;
    /* the generator draws the whole picture in order, as hw8_selftest does; keep the state at each row */
    state = 12345;
    for (int y = 0; y < pic_h; y++) {
        row_state[y] = state;
        for (int x = 0; x < pic_w; x++)
            if (next() % 7 == 0)
                next();
            else
                next();
    }
    const uint32_t after_picture = state;
    hw8_det_sizes s;
    res->detector_work = hw8_detector_work_size(det, height, width, &s);
    if (res->detector_work > work_size)
        return -10;
    int64_t t0 = now_us ? now_us() : 0;
    int e = hw8_detector_run(det, height, width, rows, maps, NULL, work, work_size);
    if (e)
        return e;
    res->detector_us = now_us ? now_us() - t0 : 0;
    res->detector_hash = hash;
    state = after_picture;
    static uint8_t strip[HW8_STRIP_HEIGHT * 248];
    for (int k = 0; k < 20; k++) {
        const int w = 8 + (int)(next() % 240);
        for (int i = 0; i < HW8_STRIP_HEIGHT * w; i++)
            strip[i] = (uint8_t)(next() % 3 == 0 ? next() % 256 : next() % 40);
        /* logits after the reader's work, in the same area */
        const size_t rs = hw8_reader_work_size(rdr, w);
        const size_t out_bytes = sizeof(float) * (size_t)rdr->classes * (size_t)hw8_reader_frames(w);
        const size_t at = (rs + 15) / 16 * 16;
        if (at + out_bytes > work_size)
            return -10;
        float *out = (float *)((uint8_t *)work + at);
        t0 = now_us ? now_us() : 0;
        const int T = hw8_reader_logits(rdr, strip, w, work, rs, out);
        if (now_us)
            res->reader_us += now_us() - t0;
        if (T <= 0)
            return T ? T : HW8_ERR_SIZE;
        mix(out, sizeof(float) * (size_t)rdr->classes * (size_t)T);
    }
    res->hash = hash;
    return 0;
}
