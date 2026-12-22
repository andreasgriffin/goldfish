// Baseline gray JPEG encoder: see jpeg_gray.h.
#include "jpeg_gray.h"
#include <math.h>
#include <string.h>

static const uint8_t ZIGZAG[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
                                   12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
                                   35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
                                   58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
// the luminance table of the JPEG standard (Annex K.1), natural order
static const uint8_t LUMA[64] = {16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,
                                 14, 13, 16, 24, 40,  57,  69,  56,  14, 17, 22, 29, 51,  87,  80,  62,
                                 18, 22, 37, 56, 68,  109, 103, 77,  24, 35, 55, 64, 81,  104, 113, 92,
                                 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
// the chrominance table of the JPEG standard (Annex K.1), natural order
static const uint8_t CHROMA[64] = {17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99,
                                   24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
                                   99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
                                   99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};
// the luminance Huffman tables of the JPEG standard (Annex K.3)
static const uint8_t DC_BITS[16] = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
static const uint8_t DC_VALS[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t AC_BITS[16] = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
static const uint8_t AC_VALS[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14,
    0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09,
    0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a,
    0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65,
    0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88,
    0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9,
    0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca,
    0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea,
    0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa};

// the chrominance Huffman tables of the JPEG standard (Annex K.3)
static const uint8_t CDC_BITS[16] = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
static const uint8_t CAC_BITS[16] = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
static const uint8_t CAC_VALS[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32,
    0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16,
    0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39,
    0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64,
    0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86,
    0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8,
    0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9,
    0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa};

// the DCT basis: (u ? sqrt(1/4) : sqrt(1/8)) * cos((2x + 1) u pi / 16), rounded to float
static const float CS[8][8] = {
    {0.353553385f, 0.353553385f, 0.353553385f, 0.353553385f, 0.353553385f, 0.353553385f, 0.353553385f, 0.353553385f},
    {0.490392625f, 0.415734798f, 0.277785122f, 0.0975451618f, -0.0975451618f, -0.277785122f, -0.415734798f, -0.490392625f},
    {0.461939752f, 0.191341713f, -0.191341713f, -0.461939752f, -0.461939752f, -0.191341713f, 0.191341713f, 0.461939752f},
    {0.415734798f, -0.0975451618f, -0.490392625f, -0.277785122f, 0.277785122f, 0.490392625f, 0.0975451618f, -0.415734798f},
    {0.353553385f, -0.353553385f, -0.353553385f, 0.353553385f, 0.353553385f, -0.353553385f, -0.353553385f, 0.353553385f},
    {0.277785122f, -0.490392625f, 0.0975451618f, 0.415734798f, -0.415734798f, -0.0975451618f, 0.490392625f, -0.277785122f},
    {0.191341713f, -0.461939752f, 0.461939752f, -0.191341713f, -0.191341713f, 0.461939752f, -0.461939752f, 0.191341713f},
    {0.0975451618f, -0.277785122f, 0.415734798f, -0.490392625f, 0.490392625f, -0.415734798f, 0.277785122f, -0.0975451618f},
};

static void byte(jpeg_sink *s, uint8_t b) {
    if (s->n < s->cap) s->out[s->n++] = b;
    else s->full = 1;
}
static void word(jpeg_sink *s, int v) { byte(s, (uint8_t)(v >> 8)); byte(s, (uint8_t)v); }

static void put(jpeg_sink *s, uint32_t code, int len) {
    s->acc = (s->acc << len) | (code & ((1u << len) - 1));
    s->bits += len;
    while (s->bits >= 8) {
        const uint8_t b = (uint8_t)(s->acc >> (s->bits - 8));
        byte(s, b);
        if (b == 0xFF) byte(s, 0);   // byte stuffing
        s->bits -= 8;
    }
}
// the last byte filled with 1 bits (before a restart marker or the end)
static void flush(jpeg_sink *s) {
    if (s->bits) put(s, 0x7F, 8 - s->bits);
    s->acc = 0;
}

// canonical codes from the table's code counts by length
static void codes(const uint8_t bits[16], const uint8_t *vals, uint16_t *code, uint8_t *len) {
    int k = 0;
    uint16_t c = 0;
    for (int l = 1; l <= 16; l++, c <<= 1)
        for (int i = 0; i < bits[l - 1]; i++, k++) code[vals[k]] = c++, len[vals[k]] = (uint8_t)l;
}
static void huff_tables(jpeg_huff *h, const uint8_t dc[16], const uint8_t ac[16], const uint8_t *ac_vals) {
    codes(dc, DC_VALS, h->dc_code, h->dc_len);
    codes(ac, ac_vals, h->ac_code, h->ac_len);
}

static void dht(jpeg_sink *s, int cls, const uint8_t bits[16], const uint8_t *vals, int nvals) {
    word(s, 0xFFC4);
    word(s, 2 + 1 + 16 + nvals);
    byte(s, (uint8_t)cls);
    for (int i = 0; i < 16; i++) byte(s, bits[i]);
    for (int i = 0; i < nvals; i++) byte(s, vals[i]);
}

static void dqt(jpeg_sink *s, int id, const uint8_t q[64]) {
    word(s, 0xFFDB), word(s, 67), byte(s, (uint8_t)id);   // 8-bit table
    for (int k = 0; k < 64; k++) byte(s, q[ZIGZAG[k]]);
}

// a standard table scaled by quality, as libjpeg does
static void quant(const uint8_t base[64], int quality, uint8_t q[64]) {
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    const int scale = quality < 50 ? 5000 / quality : 200 - 2 * quality;
    for (int i = 0; i < 64; i++) {
        const int v = (base[i] * scale + 50) / 100;
        q[i] = (uint8_t)(v < 1 ? 1 : v > 255 ? 255 : v);
    }
}

// size category of v and its bits (negative values as v - 1 in that many bits)
static int category(int v) {
    int a = v < 0 ? -v : v, c = 0;
    while (a) c++, a >>= 1;
    return c;
}

static void block(jpeg_sink *s, const jpeg_huff *h, const float f[64], const uint8_t q[64], int *dc) {
    float t[64];
    for (int y = 0; y < 8; y++)   // rows, then columns
        for (int u = 0; u < 8; u++) {
            float a = 0;
            for (int x = 0; x < 8; x++) a += CS[u][x] * f[y * 8 + x];
            t[y * 8 + u] = a;
        }
    int z[64];
    for (int v = 0; v < 8; v++)
        for (int u = 0; u < 8; u++) {
            float a = 0;
            for (int y = 0; y < 8; y++) a += CS[v][y] * t[y * 8 + u];
            z[v * 8 + u] = (int)lroundf(a / q[v * 8 + u]);
        }
    const int diff = z[0] - *dc, c = category(diff);
    *dc = z[0];
    put(s, h->dc_code[c], h->dc_len[c]);
    if (c) put(s, (uint32_t)(diff < 0 ? diff - 1 : diff), c);
    int run = 0;
    for (int k = 1; k < 64; k++) {
        const int v = z[ZIGZAG[k]];
        if (!v) { run++; continue; }
        while (run > 15) put(s, h->ac_code[0xF0], h->ac_len[0xF0]), run -= 16;
        const int n = category(v), sym = (run << 4) | n;
        put(s, h->ac_code[sym], h->ac_len[sym]);
        put(s, (uint32_t)(v < 0 ? v - 1 : v), n);
        run = 0;
    }
    if (run) put(s, h->ac_code[0], h->ac_len[0]);   // end of block
}

void jpeg_gray_begin(jpeg_gray_enc *e, int w, int h, int quality, uint8_t *out, size_t cap) {
    memset(e, 0, sizeof(*e));
    e->s.out = out;
    e->s.cap = cap;
    e->w = w, e->h = h, e->block_rows = (h + 7) / 8;
    huff_tables(&e->huff, DC_BITS, AC_BITS, AC_VALS);
    quant(LUMA, quality, e->q);
    jpeg_sink *s = &e->s;
    word(s, 0xFFD8);                                   // SOI
    dqt(s, 0, e->q);
    word(s, 0xFFC0), word(s, 11), byte(s, 8);          // SOF0: 8 bits, one component
    word(s, h), word(s, w), byte(s, 1);
    byte(s, 1), byte(s, 0x11), byte(s, 0);             // component 1, 1x1, table 0
    dht(s, 0x00, DC_BITS, DC_VALS, 12);
    dht(s, 0x10, AC_BITS, AC_VALS, 162);
    word(s, 0xFFDD), word(s, 4), word(s, (w + 7) / 8);  // DRI: a restart interval of one row of blocks
    word(s, 0xFFDA), word(s, 8), byte(s, 1);           // SOS
    byte(s, 1), byte(s, 0x00), byte(s, 0), byte(s, 63), byte(s, 0);
}

void jpeg_gray_rows(jpeg_gray_enc *e, const uint8_t *px, int stride, int rows) {
    if (e->row >= e->block_rows || rows < 1) return;
    const int bw = (e->w + 7) / 8;
    int dc = 0;
    for (int bx = 0; bx < bw; bx++) {
        float f[64];
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++) {   // edge pixels repeated past the picture's sides
                const int sy = y < rows ? y : rows - 1, sx = bx * 8 + x < e->w ? bx * 8 + x : e->w - 1;
                f[y * 8 + x] = (float)px[(size_t)sy * stride + sx] - 128.0f;
            }
        block(&e->s, &e->huff, f, e->q, &dc);
    }
    flush(&e->s);
    if (++e->row < e->block_rows) word(&e->s, 0xFFD0 + ((e->row - 1) & 7));   // RSTn
}

size_t jpeg_gray_end(jpeg_gray_enc *e) {
    word(&e->s, 0xFFD9);   // EOI
    return e->s.full || e->row != e->block_rows ? 0 : e->s.n;
}

size_t jpeg_gray_encode(const uint8_t *px, int w, int h, int stride, int quality, uint8_t *out, size_t cap) {
    jpeg_gray_enc e;
    jpeg_gray_begin(&e, w, h, quality, out, cap);
    for (int y = 0; y < h; y += 8) jpeg_gray_rows(&e, px + (size_t)y * stride, stride, h - y < 8 ? h - y : 8);
    return jpeg_gray_end(&e);
}

size_t jpeg_camera_encode(const uint8_t *px, int w, int h, int stride, int quality, uint8_t *out, size_t cap) {
    jpeg_sink s;
    memset(&s, 0, sizeof(s));
    s.out = out;
    s.cap = cap;
    jpeg_huff hy, hc;
    huff_tables(&hy, DC_BITS, AC_BITS, AC_VALS);
    huff_tables(&hc, CDC_BITS, CAC_BITS, CAC_VALS);
    uint8_t qy[64], qc[64];
    quant(LUMA, quality, qy);
    quant(CHROMA, quality, qc);
    word(&s, 0xFFD8);
    dqt(&s, 0, qy);
    dqt(&s, 1, qc);
    word(&s, 0xFFC0), word(&s, 17), byte(&s, 8);       // SOF0: 8 bits, three components
    word(&s, h), word(&s, w), byte(&s, 3);
    byte(&s, 1), byte(&s, 0x21), byte(&s, 0);          // Y 2x1 (4:2:2), table 0
    byte(&s, 2), byte(&s, 0x11), byte(&s, 1);          // Cb, Cr 1x1, table 1
    byte(&s, 3), byte(&s, 0x11), byte(&s, 1);
    dht(&s, 0x00, DC_BITS, DC_VALS, 12);
    dht(&s, 0x10, AC_BITS, AC_VALS, 162);
    dht(&s, 0x01, CDC_BITS, DC_VALS, 12);
    dht(&s, 0x11, CAC_BITS, CAC_VALS, 162);
    word(&s, 0xFFDA), word(&s, 12), byte(&s, 3);       // SOS
    byte(&s, 1), byte(&s, 0x00), byte(&s, 2), byte(&s, 0x11), byte(&s, 3), byte(&s, 0x11);
    byte(&s, 0), byte(&s, 63), byte(&s, 0);
    int dc[3] = {0, 0, 0};
    static const float zero[64];   // neutral chroma: 128 - 128
    for (int my = 0; my < h; my += 8)
        for (int mx = 0; mx < w; mx += 16) {
            for (int k = 0; k < 2; k++) {
                float f[64];
                for (int y = 0; y < 8; y++)
                    for (int x = 0; x < 8; x++) {
                        const int sy = my + y < h ? my + y : h - 1, sx = mx + 8 * k + x < w ? mx + 8 * k + x : w - 1;
                        f[y * 8 + x] = (float)px[(size_t)sy * stride + sx] - 128.0f;
                    }
                block(&s, &hy, f, qy, &dc[0]);
            }
            block(&s, &hc, zero, qc, &dc[1]);
            block(&s, &hc, zero, qc, &dc[2]);
        }
    flush(&s);
    word(&s, 0xFFD9);
    return s.full ? 0 : s.n;
}
