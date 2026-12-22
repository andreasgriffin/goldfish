// Rows of a JPEG picture decoded on demand: see jpeg_rows.h.
#include "jpeg_rows.h"
#include <string.h>

static size_t input(JDEC *jd, uint8_t *buf, size_t n) {
    jpeg_rows *j = (jpeg_rows *)jd->device;
    if (n > j->size - j->at) n = j->size - j->at;
    if (buf) memcpy(buf, j->jpeg + j->at, n);
    j->at += n;
    return n;
}

// the part of an MCU inside the band, copied to it
static int output(JDEC *jd, void *bitmap, JRECT *r) {
    jpeg_rows *j = (jpeg_rows *)jd->device;
    const uint8_t *s = (const uint8_t *)bitmap;
    const int bw = r->right - r->left + 1;
    for (int y = r->top; y <= r->bottom; y++)
        if (y >= j->y0 && y < j->y1) memcpy(j->out + (size_t)(y - j->y0) * j->width + r->left, s + (size_t)(y - r->top) * bw, bw);
    return 1;
}

int jpeg_rows_open(jpeg_rows *j, const uint8_t *jpeg, size_t size) {
    memset(j, 0, sizeof(*j));
    j->jpeg = jpeg;
    j->size = size;
    if (!jpeg || jd_prepare(&j->jd, input, j->work, sizeof(j->work), j) != JDR_OK) return -1;
    j->width = j->jd.width;
    j->height = j->jd.height;
    j->mcu_h = j->jd.msy * 8;
    j->mcu_rows = (j->height + j->mcu_h - 1) / j->mcu_h;
    if (j->mcu_rows > JPEG_ROWS_MAX_MCU_ROWS) return -1;
    // the entropy-coded data starts where TJpgDec stopped reading the headers: the restart markers after it give the
    // start of every row of MCUs when the restart interval is one row
    const int per_row = (j->width + j->jd.msx * 8 - 1) / (j->jd.msx * 8);
    if (j->jd.nrst == per_row) {
        size_t p = j->at - j->jd.dctr;
        int r = 0;
        j->start[r++] = (uint32_t)p;
        for (; p + 1 < size && r < j->mcu_rows; p++)
            if (jpeg[p] == 0xFF && (jpeg[p + 1] & 0xF8) == 0xD0) j->start[r++] = (uint32_t)(p + 2);
        j->indexed = r == j->mcu_rows;
    }
    return 0;
}

// MCU rows [r0, r1), each from its own start (the decoder's state as after a restart marker)
static int decode_indexed(jpeg_rows *j, int r0, int r1) {
    JDEC *jd = &j->jd;
    const int mx = jd->msx * 8;
    for (int r = r0; r < r1; r++) {
        j->at = j->start[r];
        jd->dctr = 0;
        jd->dptr = jd->inbuf;
        jd->dbit = 0;
#if JD_FASTDECODE >= 1
        jd->wreg = 0;
        jd->marker = 0;
#endif
        jd->dcv[0] = jd->dcv[1] = jd->dcv[2] = 0;
        for (int x = 0; x < j->width; x += mx) {
            if (jd_mcu_load(jd) != JDR_OK) return -1;
            if (jd_mcu_output(jd, output, x, r * j->mcu_h) != JDR_OK) return -1;
        }
        j->decoded_rows += j->mcu_h;
    }
    return 0;
}

// no index: the picture decoded from its top down to the band's last MCU row (output stops there)
static int stop_after(JDEC *jd, void *bitmap, JRECT *r) {
    jpeg_rows *j = (jpeg_rows *)jd->device;
    output(jd, bitmap, r);
    if (r->right + 1 >= j->width) j->decoded_rows += r->bottom - r->top + 1;
    return r->bottom + 1 < j->y1 || r->right + 1 < j->width;
}

int jpeg_rows_read(void *user, int y0, int y1, uint8_t *out) {
    jpeg_rows *j = (jpeg_rows *)user;
    if (y0 < 0 || y1 > j->height || y0 >= y1) return -1;
    j->out = out;
    j->y0 = y0;
    j->y1 = y1;
    if (j->indexed) return decode_indexed(j, y0 / j->mcu_h, (y1 + j->mcu_h - 1) / j->mcu_h);
    j->at = 0;
    if (jd_prepare(&j->jd, input, j->work, sizeof(j->work), j) != JDR_OK) return -1;
    const JRESULT rc = jd_decomp(&j->jd, stop_after, 0);
    return rc == JDR_OK || rc == JDR_INTR ? 0 : -1;
}
