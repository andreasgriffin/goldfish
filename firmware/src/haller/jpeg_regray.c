// The camera's JPEG re-encoded as a gray JPEG with restart markers: see jpeg_regray.h.
#include "jpeg_regray.h"
#include <string.h>

static size_t input(JDEC *jd, uint8_t *buf, size_t n) {
    jpeg_regray_state *s = (jpeg_regray_state *)jd->device;
    if (n > s->size - s->at) n = s->size - s->at;
    if (buf) memcpy(buf, s->src + s->at, n);
    s->at += n;
    return n;
}

// an MCU's luma into the band; the band encoded when the MCU row is complete (its last MCU)
static int output(JDEC *jd, void *bitmap, JRECT *r) {
    jpeg_regray_state *s = (jpeg_regray_state *)jd->device;
    const uint8_t *p = (const uint8_t *)bitmap;
    const int bw = r->right - r->left + 1, top = r->top;
    for (int y = r->top; y <= r->bottom; y++) memcpy(s->band + (size_t)(y - top) * s->width + r->left, p + (size_t)(y - top) * bw, bw);
    if (r->right + 1 >= s->width)
        for (int y = top; y <= r->bottom; y += 8)
            jpeg_gray_rows(&s->enc, s->band + (size_t)(y - top) * s->width, s->width, r->bottom + 1 - y < 8 ? r->bottom + 1 - y : 8);
    return 1;
}

static void wipe(void *p, size_t n) {
    volatile uint8_t *q = (volatile uint8_t *)p;
    while (n--) *q++ = 0;
}

size_t jpeg_regray_work_bytes(int width) {
    return (sizeof(jpeg_regray_state) + 7) / 8 * 8 + (size_t)JPEG_REGRAY_MCU_ROWS * width;
}

size_t jpeg_regray(const uint8_t *src, size_t size, int quality, uint8_t *out, size_t cap, void *work, size_t work_n,
                   jpeg_regray_use *use) {
    if (use) memset(use, 0, sizeof(*use));
    const size_t head = (sizeof(jpeg_regray_state) + 7) / 8 * 8;
    if (!work) return 0;
    if (!src || work_n < head) {
        wipe(work, work_n);
        return 0;
    }
    jpeg_regray_state *s = (jpeg_regray_state *)work;
    memset(s, 0, sizeof(*s));
    s->src = src;
    s->size = size;
    size_t n = 0;
    if (jd_prepare(&s->jd, input, s->pool, sizeof(s->pool), s) == JDR_OK) {
        s->width = s->jd.width;
        const size_t band = (size_t)s->jd.msy * 8 * s->width;
        if (s->jd.msy * 8 <= JPEG_REGRAY_MCU_ROWS && head + band <= work_n) {
            s->band = (uint8_t *)work + head;
            jpeg_gray_begin(&s->enc, s->jd.width, s->jd.height, quality, out, cap);
            if (jd_decomp(&s->jd, output, 0) == JDR_OK) n = jpeg_gray_end(&s->enc);
            if (use) {
                use->state = sizeof(*s);
                use->decoder = sizeof(s->pool) - s->jd.sz_pool;
                use->band = band;
                use->total = head + band;
            }
        }
    }
    wipe(work, work_n);
    return n;
}
