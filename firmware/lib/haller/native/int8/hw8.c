/*
 * Haller-2 networks in int8, detector streamed by rows in two passes, reader in two int8 buffers. See hw8.h.
 * Integer arithmetic only, except the output layers (float product and sum, no contraction); no libm, no allocation.
 */
#include "hw8.h"

#include <string.h>

/* ---------- weights blob (HWB1) ---------- */

/* the entry `name` of the blob, of exactly `bytes` bytes, or NULL */
static const void *entry(const uint8_t *blob, size_t size, const char *name, size_t bytes)
{
    if (size < 8 || memcmp(blob, "HWB1", 4) != 0)
        return NULL;
    uint32_t n;
    memcpy(&n, blob + 4, 4);
    if ((size - 8) / 48 < n)
        return NULL;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *row = blob + 8 + 48 * (size_t)i;
        if (strncmp((const char *)row, name, 40) != 0)
            continue;
        uint32_t at, len;
        memcpy(&at, row + 40, 4);
        memcpy(&len, row + 44, 4);
        if (len != bytes || at > size || size - at < len || at % 4)
            return NULL;
        return blob + at;
    }
    return NULL;
}

static size_t length_of(const uint8_t *blob, size_t size, const char *name)
{
    if (size < 8 || memcmp(blob, "HWB1", 4) != 0)
        return 0;
    uint32_t n;
    memcpy(&n, blob + 4, 4);
    if ((size - 8) / 48 < n)
        return 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *row = blob + 8 + 48 * (size_t)i;
        if (strncmp((const char *)row, name, 40) == 0) {
            uint32_t len;
            memcpy(&len, row + 44, 4);
            return len;
        }
    }
    return 0;
}

/* placement of the hot kernels (on the RP2350: in SRAM, see pico/CMakeLists.txt) */
#ifndef HW8_HOT
#define HW8_HOT
#endif

#ifdef HALLER_LAYER_PROFILE
static hw8_profile_fn profile_fn;
static void *profile_ctx;

void hw8_set_profile(hw8_profile_fn fn, void *ctx)
{
    profile_fn = fn;
    profile_ctx = ctx;
}

#define PROFILE_MARK(pass, slot, begin) \
    do { if (profile_fn) profile_fn(profile_ctx, (pass), (slot), (begin)); } while (0)
#else
#define PROFILE_MARK(pass, slot, begin) ((void)0)
#endif

#define HEAD_PADDED 12   /* outputs of the widened output layer (11 maps and a zero one) */

/* widened weights: outputs by groups of HW8_GROUP (4 or 2) */
#ifndef HW8_GROUP
#define HW8_GROUP 4
#endif
#define HW8_STR_(x) #x
#define HW8_STR(x) HW8_STR_(x)
#define HW8_GROUP_STR HW8_STR(HW8_GROUP)
#define HW8_WIDE_MAX_C 256   /* channels of a layer input, at most, for the widened kernels (size of ZEROS) */

static int layer(const uint8_t *blob, size_t size, const char *prefix, const char *name, int O, int per_output,
                 int C, hw8_layer *l)
{
    char full[40];
    const size_t p = strlen(prefix), n = strlen(name);
    if (p + n + 8 >= sizeof full)
        return HW8_ERR_MODEL;
    memcpy(full, prefix, p);
    memcpy(full + p, name, n);
    strcpy(full + p + n, ".weight");
    l->w = entry(blob, size, full, (size_t)O * per_output);
    strcpy(full + p + n, ".bias");
    l->b = entry(blob, size, full, (size_t)O * 4);
    strcpy(full + p + n, ".mul");
    l->m = entry(blob, size, full, (size_t)O * 4);
    l->O = O;
    l->C = C;
    l->ww = NULL;
    l->wp = NULL;
    if (C == 1 && per_output == 9 && O % 2 == 0) {
        strcpy(full + p + n, ".pair");
        l->wp = entry(blob, size, full, (size_t)O * 9 * 4);
    }
    if (C % 4 == 0 && C <= HW8_WIDE_MAX_C && O % HW8_GROUP == 0) {
        strcpy(full + p + n, ".wide" HW8_GROUP_STR);
        l->ww = entry(blob, size, full, (size_t)O * per_output * 2);
    }
    return l->w && l->b && l->m ? HW8_OK : HW8_ERR_MODEL;
}

/* Layers of the detector, as the engine: input a (-1: the picture), input b upsampled by 2 and concatenated after a
 * (-1: none), 2x2 max pooling after the convolution. Encoder e1-e8, decoder d4-d1; the output layer reads d1. */
typedef struct { int8_t a, b, pool, dil; } layer_desc;   /* dil: dilation of the 3x3 kernel along the rows */
static const layer_desc LAYERS[HW8_DETECTOR_LAYERS] = {
    {-1, -1, 1, 1}, {0, -1, 1, 1}, {1, -1, 1, 1}, {2, -1, 1, 1}, {3, -1, 0, 1}, {4, -1, 0, 1},
    {5, -1, 1, 1}, {6, -1, 0, 1}, {5, 7, 0, 1}, {2, 8, 0, 1}, {1, 9, 0, 1}, {0, 10, 0, 1},
};

static const char *const DET_NAMES[HW8_DETECTOR_LAYERS] = {"e1", "e2", "e3", "e4", "e5", "e6", "e7", "e8",
                                                           "d4", "d3", "d2", "d1"};

int hw8_open(const void *blob_, size_t size, hw8_detector *det, hw8_reader *rdr)
{
    const uint8_t *blob = blob_;
    if (!blob || ((uintptr_t)blob & 3))
        return HW8_ERR_MODEL;
    if (det) {
        memset(det, 0, sizeof *det);
        for (int i = 0; i < HW8_DETECTOR_LAYERS; i++) {
            char name[24] = "D8.";
            strcat(name, DET_NAMES[i]);
            strcat(name, ".bias");
            const size_t len = length_of(blob, size, name);
            if (len == 0 || len % 16)   /* channels: multiples of 4 */
                return HW8_ERR_MODEL;
            det->channels[i] = (int)(len / 4);
        }
        for (int i = 0; i < HW8_DETECTOR_LAYERS; i++) {
            const int a = LAYERS[i].a, b = LAYERS[i].b;
            const int C = (a < 0 ? 1 : det->channels[a]) + (b < 0 ? 0 : det->channels[b]);
            if (layer(blob, size, "D8.", DET_NAMES[i], det->channels[i], 9 * C, C, &det->l[i]))
                return HW8_ERR_MODEL;
        }
        const int c = det->channels[HW8_DETECTOR_LAYERS - 1];
        det->wo = entry(blob, size, "D8.head.weight", (size_t)HW8_DETECTOR_OUTPUTS * 9 * c);
        det->so = entry(blob, size, "D8.head.scale", HW8_DETECTOR_OUTPUTS * 4);
        det->bo = entry(blob, size, "D8.head.bias", HW8_DETECTOR_OUTPUTS * 4);
        if (!det->wo || !det->so || !det->bo)
            return HW8_ERR_MODEL;
        det->wwo = c % 4 == 0 && c <= HW8_WIDE_MAX_C
            ? entry(blob, size, "D8.head.wide" HW8_GROUP_STR, (size_t)HEAD_PADDED * 9 * c * 2) : NULL;
    }
    if (rdr) {
        memset(rdr, 0, sizeof *rdr);
        const int c1 = (int)(length_of(blob, size, "R8.b1.bias") / 4), c2 = (int)(length_of(blob, size, "R8.b2.bias") / 4);
        const int c3 = (int)(length_of(blob, size, "R8.b3.bias") / 4);
        const int d = (int)(length_of(blob, size, "R8.t1.bias") / 4);
        if (c1 <= 0 || c2 <= 0 || c3 <= 0 || d <= 0)
            return HW8_ERR_MODEL;
        const size_t rows = length_of(blob, size, "R8.out.weight") / (size_t)d;
        if (rows == 0 || rows > 64)
            return HW8_ERR_MODEL;
        rdr->c1 = c1, rdr->c2 = c2, rdr->c3 = c3, rdr->hidden = d, rdr->classes = (int)rows;
        static const char *const names[HW8_READER_LAYERS] = {"b1", "b2", "b3", "b4", "t1", "t2"};
        const int shapes[HW8_READER_LAYERS][3] = {{c1, 9, 1}, {c2, 9, c1}, {c3, 9, c2}, {c3, 9, c3},
                                                  {d, 3, 2 * c3}, {d, 3, d}};
        for (int i = 0; i < HW8_READER_LAYERS; i++)
            if (layer(blob, size, "R8.", names[i], shapes[i][0], shapes[i][1] * shapes[i][2], shapes[i][2],
                      &rdr->l[i]))
                return HW8_ERR_MODEL;
        rdr->wo = entry(blob, size, "R8.out.weight", rows * (size_t)d);
        rdr->so = entry(blob, size, "R8.out.scale", rows * 4);
        rdr->bo = entry(blob, size, "R8.out.bias", rows * 4);
        if (!rdr->wo || !rdr->so || !rdr->bo)
            return HW8_ERR_MODEL;
    }
    return HW8_OK;
}

/* ---------- kernels ---------- */

/* sum of a[i] * w[i], uint8 activations and int8 weights. With the DSP extension (Cortex-M33, ARMv6 and later):
 * four bytes at a time, widened to pairs of int16 (UXTB16, SXTB16) and summed by SMLAD. The sum is exact (at most
 * 9 x 255 x 127 x C, far below 2^31 for the channel counts of the networks): every order gives the same value. */
#if !defined(HW_GENERIC) && defined(__ARM_FEATURE_DSP)
static inline uint32_t uxtb16(uint32_t x) { uint32_t r; __asm__("uxtb16 %0, %1" : "=r"(r) : "r"(x)); return r; }
static inline uint32_t uxtb16_8(uint32_t x) { uint32_t r; __asm__("uxtb16 %0, %1, ror #8" : "=r"(r) : "r"(x)); return r; }
static inline uint32_t sxtb16(uint32_t x) { uint32_t r; __asm__("sxtb16 %0, %1" : "=r"(r) : "r"(x)); return r; }
static inline uint32_t sxtb16_8(uint32_t x) { uint32_t r; __asm__("sxtb16 %0, %1, ror #8" : "=r"(r) : "r"(x)); return r; }
static inline int32_t smlad(uint32_t a, uint32_t b, int32_t acc)
{
    int32_t r;
    __asm__("smlad %0, %1, %2, %3" : "=r"(r) : "r"(a), "r"(b), "r"(acc));
    return r;
}

static inline int32_t dot8(const uint8_t *a, const int8_t *w, int n)
{
    int32_t s = 0;
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t x, k;
        memcpy(&x, a + i, 4);
        memcpy(&k, w + i, 4);
        s = smlad(uxtb16(x), sxtb16(k), s);
        s = smlad(uxtb16_8(x), sxtb16_8(k), s);
    }
    for (; i < n; i++)
        s += (int32_t)a[i] * w[i];
    return s;
}
#else
static inline int32_t dot8(const uint8_t *a, const int8_t *w, int n)
{
    int32_t s = 0;
    for (int i = 0; i < n; i++)
        s += (int32_t)a[i] * w[i];
    return s;
}
#endif

/* four sums at once: the activations a[0..n) against the weights of four outputs (w + k * stride), added to s[k]; each
 * activation word is loaded and widened once for the four outputs */
#if !defined(HW_GENERIC) && defined(__ARM_FEATURE_DSP)
static inline void dot8x4(const uint8_t *a, const int8_t *w, size_t stride, int n, int32_t *s)
{
    int32_t s0 = s[0], s1 = s[1], s2 = s[2], s3 = s[3];
    const int8_t *w0 = w, *w1 = w + stride, *w2 = w + 2 * stride, *w3 = w + 3 * stride;
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t x, k;
        memcpy(&x, a + i, 4);
        const uint32_t xl = uxtb16(x), xh = uxtb16_8(x);
        memcpy(&k, w0 + i, 4);
        s0 = smlad(xh, sxtb16_8(k), smlad(xl, sxtb16(k), s0));
        memcpy(&k, w1 + i, 4);
        s1 = smlad(xh, sxtb16_8(k), smlad(xl, sxtb16(k), s1));
        memcpy(&k, w2 + i, 4);
        s2 = smlad(xh, sxtb16_8(k), smlad(xl, sxtb16(k), s2));
        memcpy(&k, w3 + i, 4);
        s3 = smlad(xh, sxtb16_8(k), smlad(xl, sxtb16(k), s3));
    }
    for (; i < n; i++) {
        s0 += (int32_t)a[i] * w0[i];
        s1 += (int32_t)a[i] * w1[i];
        s2 += (int32_t)a[i] * w2[i];
        s3 += (int32_t)a[i] * w3[i];
    }
    s[0] = s0, s[1] = s1, s[2] = s2, s[3] = s3;
}
#else
static inline void dot8x4(const uint8_t *a, const int8_t *w, size_t stride, int n, int32_t *s)
{
    for (int k = 0; k < 4; k++)
        s[k] += dot8(a, w + k * stride, n);
}
#endif

/* accumulator of the int16 engine: bias + 16 w8 x 8 a8 summed, modulo 2^32 */
static inline int32_t engine_acc(int32_t bias, int32_t sum)
{
    return (int32_t)((uint32_t)bias + ((uint32_t)sum << 7));
}

/* ReLU and requantization to uint8 (step 8 of the engine's 12-bit range) */
static inline uint8_t requant8(int32_t acc, int32_t mul)
{
    if (acc <= 0)
        return 0;
    const int64_t v = ((int64_t)acc * mul + ((int64_t)1 << 18)) >> 19;
    return (uint8_t)(v > 255 ? 255 : v < 0 ? 0 : v);
}

#define MAX_O 256   /* output channels of a layer, at most */

/* Output channels are computed by blocks whose weights take at most HW8_WEIGHT_BLOCK bytes: a block is used for every
 * pixel of a row (or every frame of a strip) before the next one, so that on a board where the weights are read in
 * place from flash, they stay in the flash cache (16 KB on the RP2350) instead of being read again for each pixel. The
 * outputs are independent of the order. */
#ifndef HW8_WEIGHT_BLOCK
#define HW8_WEIGHT_BLOCK 8192
#endif

static int block_of(int per_output, int O)
{
    int b = HW8_WEIGHT_BLOCK / per_output;
    b = b >= 4 ? b - b % 4 : b;   /* whole groups of four outputs (dot8x4) */
    return b < 1 ? 1 : b > O ? O : b;
}

/* ---------- widened kernels: 2 pixels x HW8_GROUP outputs ----------
 * The weights are read already widened to int16 pairs (hw8_layer.ww), the activations are widened in the loop (UXTB16):
 * per four channels, two activation words for the two pixels, 2 x HW8_GROUP weight words, 4 x HW8_GROUP SMLAD. The
 * 2 x HW8_GROUP sums stay in registers over all the taps of the kernel. The sums are exact (as dot8), so the results are
 * those of the int8 kernels, bit for bit. Taps outside the input read zeros (ZEROS) instead of being skipped. */
static const uint32_t ZEROS[HW8_WIDE_MAX_C / 4];

static inline uint32_t ld32(const uint8_t *p)
{
    uint32_t x;
    memcpy(&x, p, 4);
    return x;
}

#if !defined(HW_GENERIC) && defined(__ARM_FEATURE_DSP)
#define WIDE_LO(x) uxtb16(x)
#define WIDE_HI(x) uxtb16_8(x)
#define MAC2(acc, a, w) ((acc) = smlad((a), (w), (acc)))
#else
#define WIDE_LO(x) ((x) & 0x00ff00ffu)
#define WIDE_HI(x) (((x) >> 8) & 0x00ff00ffu)
/* SMLAD: sum of the products of the low and high signed halves, added modulo 2^32 */
#define MAC2(acc, a, w) ((acc) = (int32_t)((uint32_t)(acc) + (uint32_t)((int32_t)(int16_t)((a) & 0xffff) \
    * (int16_t)((w) & 0xffff) + (int32_t)(int16_t)((a) >> 16) * (int16_t)((w) >> 16))))
#endif

/* A segment: q quads of channels read from x (pixel A) and y (pixel B), against the next 4 x q x HW8_GROUP words of
 * weights. The weights of a widened layer follow the order in which the segments are built: for each kernel row, the
 * taps of input a (left to right), then those of input b; for an interior pixel pair without dilation, the three taps
 * of input a on a row are contiguous in the activations and form one segment. */
typedef struct {
    const uint8_t *x, *y;
    int q;
} seg;

/* sums of one group of outputs for two pixels over n segments; w: the group's widened weights. Result: s[k] pixel A,
 * s[HW8_GROUP + k] pixel B. */
HW8_HOT static void wide_2xg(const seg *sg, int n, const uint32_t *w, int32_t *s)
{
    int32_t a0 = 0, b0 = 0, a1 = 0, b1 = 0;
#if HW8_GROUP == 4
    int32_t a2 = 0, b2 = 0, a3 = 0, b3 = 0;
#endif
    for (const seg *end = sg + n; sg < end; sg++) {
        const uint8_t *x = sg->x, *y = sg->y;
        const int q = sg->q;
#if HW8_GROUP == 2 && !defined(HW_GENERIC) && defined(__ARM_FEATURE_DSP) && defined(__thumb2__)
        /* per four channels: 2 activation loads, 2 weight pair loads, 4 widenings, 8 SMLAD, no spilled register */
        const uint32_t *wend = w + 4 * q;
        uint32_t xl, xh, l0, h0, l1, h1;
        __asm__ volatile(
            "1:\n\t"
            "ldr %[xh], [%[x]], #4\n\t"
            "ldrd %[l0], %[h0], [%[w]], #8\n\t"
            "uxtb16 %[xl], %[xh]\n\t"
            "uxtb16 %[xh], %[xh], ror #8\n\t"
            "ldrd %[l1], %[h1], [%[w]], #8\n\t"
            "smlad %[a0], %[xl], %[l0], %[a0]\n\t"
            "smlad %[a0], %[xh], %[h0], %[a0]\n\t"
            "smlad %[a1], %[xl], %[l1], %[a1]\n\t"
            "smlad %[a1], %[xh], %[h1], %[a1]\n\t"
            "ldr %[xh], [%[y]], #4\n\t"
            "uxtb16 %[xl], %[xh]\n\t"
            "uxtb16 %[xh], %[xh], ror #8\n\t"
            "smlad %[b0], %[xl], %[l0], %[b0]\n\t"
            "smlad %[b0], %[xh], %[h0], %[b0]\n\t"
            "smlad %[b1], %[xl], %[l1], %[b1]\n\t"
            "smlad %[b1], %[xh], %[h1], %[b1]\n\t"
            "cmp %[w], %[e]\n\t"
            "bne 1b\n\t"
            : [a0] "+r"(a0), [a1] "+r"(a1), [b0] "+r"(b0), [b1] "+r"(b1), [x] "+r"(x), [y] "+r"(y), [w] "+r"(w),
              [xl] "=&r"(xl), [xh] "=&r"(xh), [l0] "=&r"(l0), [h0] "=&r"(h0), [l1] "=&r"(l1), [h1] "=&r"(h1)
            : [e] "r"(wend)
            : "cc", "memory");
#else
        for (int i = 0; i < q; i++, x += 4, y += 4) {
            const uint32_t vx = ld32(x), vy = ld32(y);
            const uint32_t xl = WIDE_LO(vx), xh = WIDE_HI(vx), yl = WIDE_LO(vy), yh = WIDE_HI(vy);
            uint32_t l = w[0], h = w[1];
            MAC2(a0, xl, l), MAC2(a0, xh, h), MAC2(b0, yl, l), MAC2(b0, yh, h);
            l = w[2], h = w[3];
            MAC2(a1, xl, l), MAC2(a1, xh, h), MAC2(b1, yl, l), MAC2(b1, yh, h);
#if HW8_GROUP == 4
            l = w[4], h = w[5];
            MAC2(a2, xl, l), MAC2(a2, xh, h), MAC2(b2, yl, l), MAC2(b2, yh, h);
            l = w[6], h = w[7];
            MAC2(a3, xl, l), MAC2(a3, xh, h), MAC2(b3, yl, l), MAC2(b3, yh, h);
#endif
            w += 2 * HW8_GROUP;
        }
#endif
    }
    s[0] = a0, s[1] = a1, s[HW8_GROUP] = b0, s[HW8_GROUP + 1] = b1;
#if HW8_GROUP == 4
    s[2] = a2, s[3] = a3, s[6] = b2, s[7] = b3;
#endif
}

/* segments of a 3x3 kernel for the conv pixels c0, c1 of a row, input rows rowa[0..2] (ca channels, win columns) and
 * rowb[0..2] (cb channels at half resolution; cb = 0: none); NULL rows and columns outside read zeros. Returns n. */
HW8_HOT static int segments3x3(const uint8_t *const *rowa, const uint8_t *const *rowb, int ca, int cb, int win, int dil,
                       int c0, int c1, seg *sg)
{
    const uint8_t *z = (const uint8_t *)ZEROS;
    int n = 0;
    for (int ky = 0; ky < 3; ky++) {
        const uint8_t *ra = rowa[ky], *rb = cb ? rowb[ky] : NULL;
        if (ra && dil == 1 && c0 >= 1 && c1 + 1 < win) {
            sg[n++] = (seg){ra + (size_t)(c0 - 1) * ca, ra + (size_t)(c1 - 1) * ca, 3 * ca / 4};
        } else {
            for (int kx = 0; kx < 3; kx++) {
                const int x0 = c0 + (kx - 1) * dil, x1 = c1 + (kx - 1) * dil;
                sg[n++] = (seg){ra && x0 >= 0 && x0 < win ? ra + (size_t)x0 * ca : z,
                                ra && x1 >= 0 && x1 < win ? ra + (size_t)x1 * ca : z, ca / 4};
            }
        }
        if (cb)
            for (int kx = 0; kx < 3; kx++) {
                const int x0 = c0 + (kx - 1) * dil, x1 = c1 + (kx - 1) * dil;
                sg[n++] = (seg){rb && x0 >= 0 && x0 < win ? rb + (size_t)(x0 / 2) * cb : z,
                                rb && x1 >= 0 && x1 < win ? rb + (size_t)(x1 / 2) * cb : z, cb / 4};
            }
    }
    return n;
}

/* conv_pool_row with the widened weights (L->ww, ca and cb multiples of 4). Conv pixels are taken two by two: the two
 * columns of a 2 x 2 pooling window, or two neighbouring output pixels without pooling (pw = 1). best: 2 x L->O sums. */
HW8_HOT static void conv_pool_row_wide(const hw8_layer *L, int ca, int cb, int win, int ph, int pw, int dil,
                               const uint8_t *const *ra, const uint8_t *const *rb, uint8_t *out, int xb, int xe)
{
    const int O = L->O, C = ca + cb, wout = win / pw, G = HW8_GROUP;
    const size_t gw = (size_t)G * 9 * C / 2;   /* words of weights per group */
    int blk = HW8_WEIGHT_BLOCK / (9 * C * 2);
    blk = blk < G ? G : blk - blk % G;
    blk = blk > O ? O : blk;
    int32_t s[2 * HW8_GROUP];
    seg sg[2][18];
    int n[2];
    for (int o0 = 0; o0 < O; o0 += blk) {
        const int o1 = o0 + blk < O ? o0 + blk : O;
        for (int x = xb; x < xe; x += pw == 2 ? 1 : 2) {
            const int c0 = pw == 2 ? 2 * x : x, c1 = pw == 2 ? 2 * x + 1 : (x + 1 < win ? x + 1 : x);
            for (int dy = 0; dy < ph; dy++)
                n[dy] = segments3x3(ra + dy, cb ? rb + dy : NULL, ca, cb, win, dil, c0, c1, sg[dy]);
            uint8_t *q = out + (size_t)x * O;
            for (int o = o0; o < o1; o += G) {
                const uint32_t *w = L->ww + (size_t)(o / G) * gw;
                int32_t mA[HW8_GROUP], mB[HW8_GROUP];
                wide_2xg(sg[0], n[0], w, s);
                for (int k = 0; k < G; k++)
                    mA[k] = engine_acc(L->b[o + k], s[k]), mB[k] = engine_acc(L->b[o + k], s[G + k]);
                for (int dy = 1; dy < ph; dy++) {
                    wide_2xg(sg[dy], n[dy], w, s);
                    for (int k = 0; k < G; k++) {
                        const int32_t u = engine_acc(L->b[o + k], s[k]), v = engine_acc(L->b[o + k], s[G + k]);
                        mA[k] = u > mA[k] ? u : mA[k], mB[k] = v > mB[k] ? v : mB[k];
                    }
                }
                if (pw == 2) {
                    for (int k = 0; k < G; k++)
                        q[o + k] = requant8(mA[k] > mB[k] ? mA[k] : mB[k], L->m[o + k]);
                } else {
                    for (int k = 0; k < G; k++)
                        q[o + k] = requant8(mA[k], L->m[o + k]);
                    if (x + 1 < wout)
                        for (int k = 0; k < G; k++)
                            q[O + o + k] = requant8(mB[k], L->m[o + k]);
                }
            }
        }
    }
}

/* conv_pool_row for a one-channel input (e1, the reader's b1, the student's s1), kernel 3x3 without dilation, with the
 * weights in pairs (L->wp: per output and kernel row, the words (w0, w2), (w1, 0), (0, w1) of int16): two neighbouring
 * conv pixels x, x + 1 read the four pixels x - 1 .. x + 2 of a row as one word, widened to (x - 1, x + 1) and
 * (x, x + 2); pixel x is (x - 1, x + 1).(w0, w2) + (x, x + 2).(w1, 0), pixel x + 1 is (x - 1, x + 1).(0, w1) +
 * (x, x + 2).(w0, w2). Outputs two at a time. */
static inline uint32_t row_word(const uint8_t *row, int x, int win)
{
    if (x >= 1 && x + 2 < win)
        return ld32(row + x - 1);
    uint32_t v = 0;
    for (int k = 0; k < 4; k++) {
        const int xx = x - 1 + k;
        if (xx >= 0 && xx < win)
            v |= (uint32_t)row[xx] << (8 * k);
    }
    return v;
}

HW8_HOT static void conv_pool_row_c1(const hw8_layer *L, int win, int ph, int pw, const uint8_t *const *ra, uint8_t *out,
                             int xb, int xe)
{
    const int O = L->O, wout = win / pw;
    for (int x = xb; x < xe; x += pw == 2 ? 1 : 2) {
        const int c0 = pw == 2 ? 2 * x : x;
        uint32_t lo[4], hi[4];   /* input rows ra[0 .. ph + 1], zero when outside */
        for (int k = 0; k < ph + 2; k++) {
            const uint32_t v = ra[k] ? row_word(ra[k], c0, win) : 0;
            lo[k] = WIDE_LO(v), hi[k] = WIDE_HI(v);
        }
        uint8_t *q = out + (size_t)x * O;
        for (int o = 0; o < O; o += 2) {
            const uint32_t *p = L->wp + (size_t)o * 9, *r = p + 9;
            int32_t mA0 = INT32_MIN, mB0 = INT32_MIN, mA1 = INT32_MIN, mB1 = INT32_MIN;
            for (int dy = 0; dy < ph; dy++) {
                int32_t a0 = 0, a1 = 0, b0 = 0, b1 = 0;
                for (int ky = 0; ky < 3; ky++) {
                    const uint32_t l = lo[dy + ky], h = hi[dy + ky], *pk = p + 3 * ky, *rk = r + 3 * ky;
                    MAC2(a0, l, pk[0]), MAC2(a0, h, pk[1]), MAC2(b0, l, pk[2]), MAC2(b0, h, pk[0]);
                    MAC2(a1, l, rk[0]), MAC2(a1, h, rk[1]), MAC2(b1, l, rk[2]), MAC2(b1, h, rk[0]);
                }
                int32_t u = engine_acc(L->b[o], a0), v = engine_acc(L->b[o], b0);
                mA0 = u > mA0 ? u : mA0, mB0 = v > mB0 ? v : mB0;
                u = engine_acc(L->b[o + 1], a1), v = engine_acc(L->b[o + 1], b1);
                mA1 = u > mA1 ? u : mA1, mB1 = v > mB1 ? v : mB1;
            }
            if (pw == 2) {
                q[o] = requant8(mA0 > mB0 ? mA0 : mB0, L->m[o]);
                q[o + 1] = requant8(mA1 > mB1 ? mA1 : mB1, L->m[o + 1]);
            } else {
                q[o] = requant8(mA0, L->m[o]), q[o + 1] = requant8(mA1, L->m[o + 1]);
                if (x + 1 < wout)
                    q[O + o] = requant8(mB0, L->m[o]), q[O + o + 1] = requant8(mB1, L->m[o + 1]);
            }
        }
    }
}

/* ---------- second core ----------
 * The widened kernels can split a row between two cores by columns (both cores read the same weights block, which
 * stays in the shared flash cache). hw8_set_parallel gives the function that runs two jobs at once; each job writes
 * its own columns of the output row, so the results do not depend on the split. */
static hw8_par_fn par_fn;
static void *par_ctx;

void hw8_set_parallel(hw8_par_fn fn, void *ctx)
{
    par_fn = fn;
    par_ctx = ctx;
}

typedef struct {
    const hw8_layer *L;
    int ca, cb, win, ph, pw, dil;
    const uint8_t *const *ra, *const *rb;
    uint8_t *out;
    int xb, xe;
} row_job;

static void job_wide(void *p)
{
    const row_job *j = p;
    conv_pool_row_wide(j->L, j->ca, j->cb, j->win, j->ph, j->pw, j->dil, j->ra, j->rb, j->out, j->xb, j->xe);
}

static void job_c1(void *p)
{
    const row_job *j = p;
    conv_pool_row_c1(j->L, j->win, j->ph, j->pw, j->ra, j->out, j->xb, j->xe);
}

/* runs fn on columns [0, n) of j, split in two at a multiple of step when a second core is set */
static void split_run(void (*fn)(void *), row_job *j, int n, int step)
{
    if (!par_fn || n < 2 * step) {
        j->xb = 0, j->xe = n;
        fn(j);
        return;
    }
    row_job k = *j;
    const int mid = (n / 2 + step - 1) / step * step;
    j->xb = 0, j->xe = mid, k.xb = mid, k.xe = n;
    par_fn(par_ctx, fn, j, &k);
}

/* One output row of a 3x3 convolution (zero padding) followed by ph x pw max pooling and requantization.
 * Input: win columns, ca channels from rows ra[], and cb channels from rows rb[] at half the resolution (nearest
 * upsampling by 2, concatenated after the ca channels; cb = 0: none). ra[k] and rb[k] are the input rows
 * ph * r - 1 + k for k = 0 .. ph + 1 (NULL outside the input). dil: dilation of the kernel along the row (taps at
 * x - dil, x, x + dil). Output: win / pw pixels of L->O channels. */
static void conv_pool_row(const hw8_layer *L, int ca, int cb, int win, int ph, int pw, int dil,
                          const uint8_t *const *ra, const uint8_t *const *rb, uint8_t *out, int32_t *sum,
                          int32_t *best)
{
    if (L->wp && ca == 1 && cb == 0 && dil == 1 && ph <= 2 && pw <= 2 && (pw == 1 || win % 2 == 0)) {
        row_job j = {L, 1, 0, win, ph, pw, 1, ra, NULL, out, 0, 0};
        split_run(job_c1, &j, win / pw, pw == 2 ? 1 : 2);
        return;
    }
    if (L->ww && ca % 4 == 0 && cb % 4 == 0 && ph <= 2 && pw <= 2 && (pw == 1 || win % 2 == 0)) {
        row_job j = {L, ca, cb, win, ph, pw, dil, ra, rb, out, 0, 0};
        split_run(job_wide, &j, win / pw, pw == 2 ? 1 : 2);
        return;
    }
    const int O = L->O, C = ca + cb, wout = win / pw, blk = block_of(9 * C, O);
    for (int o0 = 0; o0 < O; o0 += blk) {
        const int o1 = o0 + blk < O ? o0 + blk : O;
        for (int x = 0; x < wout; x++) {
            for (int o = o0; o < o1; o++)
                best[o] = INT32_MIN;
            for (int dy = 0; dy < ph; dy++)
                for (int dx = 0; dx < pw; dx++) {
                    const int cx = x * pw + dx;
                    for (int o = o0; o < o1; o++)
                        sum[o] = 0;
                    for (int ky = 0; ky < 3; ky++) {
                        const uint8_t *rowa = ra[dy + ky];
                        if (!rowa)
                            continue;
                        const uint8_t *rowb = cb ? rb[dy + ky] : NULL;
                        for (int kx = 0; kx < 3; kx++) {
                            const int xx = cx + (kx - 1) * dil;
                            if (xx < 0 || xx >= win)
                                continue;
                            const uint8_t *pa = rowa + (size_t)xx * ca;
                            const uint8_t *pb = cb ? rowb + (size_t)(xx / 2) * cb : NULL;
                            const int8_t *wt = L->w + (size_t)(ky * 3 + kx) * C;
                            int o = o0;
                            for (; o + 4 <= o1; o += 4) {
                                const int8_t *wo = wt + (size_t)o * 9 * C;
                                dot8x4(pa, wo, (size_t)9 * C, ca, sum + o);
                                if (cb)
                                    dot8x4(pb, wo + ca, (size_t)9 * C, cb, sum + o);
                            }
                            for (; o < o1; o++) {
                                const int8_t *wo = wt + (size_t)o * 9 * C;
                                int32_t v = dot8(pa, wo, ca);
                                if (cb)
                                    v += dot8(pb, wo + ca, cb);
                                sum[o] += v;
                            }
                        }
                    }
                    for (int o = o0; o < o1; o++) {
                        const int32_t acc = engine_acc(L->b[o], sum[o]);
                        if (acc > best[o])
                            best[o] = acc;
                    }
                }
            uint8_t *q = out + (size_t)x * O;
            for (int o = o0; o < o1; o++)
                q[o] = requant8(best[o], L->m[o]);
        }
    }
}

/* ---------- detector, streamed in two passes ---------- */

/* tensors: 0 the picture, 1 + i the output of layer i, and E1S: in pass 2, a second copy of e1 computed from the same
 * picture rows for the skip connection into d1 (e1 itself feeds e2). d1 reads e1 rows far behind the rows e2 needs
 * (the decoder waits for the 1/8 scale); holding those picture rows (one channel at full resolution) instead of e1
 * rows (12 channels at half resolution) takes about a third of the memory, for about 2 % more multiply-accumulates. */
#define NT (2 + HW8_DETECTOR_LAYERS)
#define D4 (1 + 8)
#define D1 (1 + 11)
#define E1S (1 + HW8_DETECTOR_LAYERS)

typedef struct {
    int rows, cols, ch;
    int ring;        /* rows held (0: not computed in this pass) */
    uint8_t *buf;
    int hi;          /* last row computed, -1 none */
    int need;        /* plan: rows to hold */
} tensor;

typedef struct {
    const hw8_detector *det;
    const layer_desc *desc;   /* the layers of the network run (LAYERS, or those of a student) */
    const hw8_layer *lay;
    int student;              /* one pass, no copy of e1 */
    tensor t[NT];
    int pass, plan, failed;
    hw8_rows_fn rows;
    void *ctx;
    int32_t *sum, *best;
    int max_o;       /* output channels of the widest layer */
    long long macs;
} run;

static size_t row_bytes(const tensor *T)
{
    return (size_t)T->cols * T->ch;
}

/* row y of tensor T, held in its ring (the plan checks that it still is) */
static const uint8_t *ring_row(run *R, tensor *T, int y)
{
    if (R->plan) {
        if (T->hi - y + 1 > T->need)
            T->need = T->hi - y + 1;
        return NULL;
    }
    if (T->hi - y + 1 > T->ring || y > T->hi) {
        R->failed = HW8_ERR_SIZE;
        return NULL;
    }
    return T->buf + (size_t)(y % T->ring) * row_bytes(T);
}

static void produce(run *R, int ti, int upto);

/* computes row r of the output of layer i into tensor ti */
static void layer_row(run *R, int i, int r, int ti)
{
    const hw8_layer *L = &R->lay[i];
    const layer_desc *D = &R->desc[i];
    const int p = D->pool ? 2 : 1;
    int ai = D->a < 0 ? 0 : D->a + 1;
    const int bi = D->b < 0 ? -1 : D->b + 1;
    if (!R->student && R->pass == 2 && ai == 1 + 0 && ti == D1)
        ai = E1S;
    tensor *A = &R->t[ai], *B = bi >= 0 ? &R->t[bi] : NULL, *T = &R->t[ti];
    const int y0 = p * r - 1, y1 = p * r + p;   /* input rows read (before clamping) */
    const int hi = y1 < A->rows ? y1 : A->rows - 1;
    produce(R, ai, hi);
    if (B)
        produce(R, bi, hi / 2);
    const uint8_t *ra[4] = {NULL, NULL, NULL, NULL}, *rb[4] = {NULL, NULL, NULL, NULL};
    for (int k = 0; k < p + 2; k++) {
        const int y = y0 + k;
        if (y < 0 || y >= A->rows)
            continue;
        ra[k] = ring_row(R, A, y);
        if (B)
            rb[k] = ring_row(R, B, y / 2);
    }
    if (R->failed)
        return;
    const int C = A->ch + (B ? B->ch : 0);
    R->macs += (long long)p * A->cols * L->O * 9 * C;
    if (R->plan)
        return;
    uint8_t *out = T->buf + (size_t)(r % T->ring) * row_bytes(T);
#ifdef HALLER_LAYER_PROFILE
    const int profile_slot = ti == E1S ? HW8_PROFILE_E1_SKIP : i;
    PROFILE_MARK(R->pass, profile_slot, 1);
#endif
    conv_pool_row(L, A->ch, B ? B->ch : 0, A->cols, p, p, D->dil, ra, rb, out, R->sum, R->best);
#ifdef HALLER_LAYER_PROFILE
    PROFILE_MARK(R->pass, profile_slot, 0);
#endif
}

/* computes the rows of tensor ti up to `upto` (those it does not have yet) */
static void produce(run *R, int ti, int upto)
{
    tensor *T = &R->t[ti];
    if (upto > T->rows - 1)
        upto = T->rows - 1;
    while (!R->failed && T->hi < upto) {
        const int r = T->hi + 1;
        if (ti == 0) {
            if (!R->plan) {
                PROFILE_MARK(R->pass, HW8_PROFILE_ROWS, 1);
                const int failed = R->rows(R->ctx, R->pass, r, 1,
                                           T->buf + (size_t)(r % T->ring) * row_bytes(T));
                PROFILE_MARK(R->pass, HW8_PROFILE_ROWS, 0);
                if (failed)
                    R->failed = HW8_ERR_CAMERA;
            }
        } else {
            layer_row(R, !R->student && ti == E1S ? 0 : ti - 1, r, ti);
        }
        T->hi = r;
    }
}

/* columns [xb, xe) (xb even) of HW8_GROUP output maps from o, widened output layer, into values (HW8_GROUP rows) */
typedef struct {
    const hw8_detector *d;
    const uint8_t *const *ra;
    int C, W, o;
    float *values;
    int xb, xe;
} head_job;

HW8_HOT static void job_head(void *p)
{
    const head_job *j = p;
    const int G = HW8_GROUP, C = j->C, W = j->W, o = j->o;
    const hw8_detector *d = j->d;
    const size_t gw = (size_t)G * 9 * C / 2;
    seg sg[9];
    int32_t s[2 * HW8_GROUP];
    for (int x = j->xb; x < j->xe; x += 2) {
        const int n = segments3x3(j->ra, NULL, C, 0, W, 1, x, x + 1 < W ? x + 1 : x, sg);
        wide_2xg(sg, n, d->wwo + (size_t)(o / G) * gw, s);
        for (int k = 0; k < G && o + k < HW8_DETECTOR_OUTPUTS; k++) {
            float *v = j->values + (size_t)k * W;
            v[x] = (float)engine_acc(0, s[k]) * d->so[o + k] + d->bo[o + k];
            if (x + 1 < W)
                v[x + 1] = (float)engine_acc(0, s[G + k]) * d->so[o + k] + d->bo[o + k];
        }
    }
}

/* row r of the output maps (pass 2), from rows r - 1 .. r + 1 of d1, one channel at a time (given to the caller as
 * soon as it is computed) */
static void head_row(run *R, int r, float *values, hw8_maps_fn maps, void *ctx)
{
    tensor *A = &R->t[D1];
    produce(R, D1, r + 1);
    const uint8_t *ra[3] = {NULL, NULL, NULL};
    for (int k = 0; k < 3; k++) {
        const int y = r - 1 + k;
        if (y >= 0 && y < A->rows)
            ra[k] = ring_row(R, A, y);
    }
    if (R->failed)
        return;
    const int C = A->ch, W = A->cols;
    R->macs += (long long)W * HW8_DETECTOR_OUTPUTS * 9 * C;
    if (R->plan)
        return;
    const hw8_detector *d = R->det;
    PROFILE_MARK(R->pass, HW8_PROFILE_HEAD, 1);
    if (d->wwo) {   /* widened: HW8_GROUP maps at a time, pixels two by two; values holds HW8_GROUP rows */
        const int G = HW8_GROUP;
        for (int o = 0; o < HEAD_PADDED; o += G) {
            head_job j = {d, ra, C, W, o, values, 0, W};
            if (!par_fn || W < 4) {
                job_head(&j);
            } else {
                head_job k = j;
                j.xe = k.xb = (W / 2 + 1) / 2 * 2;
                par_fn(par_ctx, job_head, &j, &k);
            }
            for (int k = 0; k < G && o + k < HW8_DETECTOR_OUTPUTS; k++)
                maps(ctx, r, o + k, values + (size_t)k * W);
        }
        PROFILE_MARK(R->pass, HW8_PROFILE_HEAD, 0);
        return;
    }
    for (int o = 0; o < HW8_DETECTOR_OUTPUTS; o++) {
        for (int x = 0; x < W; x++) {
            int32_t s = 0;
            for (int ky = 0; ky < 3; ky++) {
                if (!ra[ky])
                    continue;
                for (int kx = 0; kx < 3; kx++) {
                    const int xx = x + kx - 1;
                    if (xx >= 0 && xx < W)
                        s += dot8(ra[ky] + (size_t)xx * C, d->wo + ((size_t)o * 9 + ky * 3 + kx) * C, C);
                }
            }
            values[x] = (float)engine_acc(0, s) * d->so[o] + d->bo[o];
        }
        maps(ctx, r, o, values);
    }
    PROFILE_MARK(R->pass, HW8_PROFILE_HEAD, 0);
}

static int setup(run *R, const hw8_detector *det, int height, int width)
{
    if (height <= 0 || width <= 0 || height % 32 || width % 32)
        return HW8_ERR_SIZE;
    memset(R, 0, sizeof *R);
    R->det = det;
    R->desc = LAYERS;
    R->lay = det->l;
    R->t[0].rows = height, R->t[0].cols = width, R->t[0].ch = 1;
    for (int i = 0; i < HW8_DETECTOR_LAYERS; i++) {
        const tensor *A = &R->t[LAYERS[i].a < 0 ? 0 : LAYERS[i].a + 1];
        const int p = LAYERS[i].pool ? 2 : 1;
        if (det->channels[i] > MAX_O)
            return HW8_ERR_MODEL;
        R->t[1 + i].rows = A->rows / p;
        R->t[1 + i].cols = A->cols / p;
        R->t[1 + i].ch = det->channels[i];
        if (det->channels[i] > R->max_o)
            R->max_o = det->channels[i];
    }
    R->t[E1S] = R->t[1];
    return HW8_OK;
}

static void start_pass(run *R, int pass)
{
    R->pass = pass;
    for (int t = 0; t < NT; t++) {
        if (pass == 2 && t == D4)
            continue;   /* kept from pass 1 */
        R->t[t].hi = -1;
        R->t[t].need = 0;
    }
}

static void pass1(run *R)
{
    start_pass(R, 1);
    produce(R, D4, R->t[D4].rows - 1);
}

static void pass2(run *R, hw8_maps_fn maps, void *ctx, float *values)
{
    start_pass(R, 2);
    R->t[D4].hi = R->t[D4].rows - 1;
    for (int r = 0; r < R->t[D1].rows && !R->failed; r++)
        head_row(R, r, values, maps, ctx);
}

static size_t align4(size_t n)
{
    return (n + 3) & ~(size_t)3;
}

/* the plan: rows held per tensor in each pass, then the layout of the work area */
static int plan(run *R, const hw8_detector *det, int height, int width, hw8_det_sizes *s)
{
    int e = setup(R, det, height, width);
    if (e)
        return e;
    memset(s, 0, sizeof *s);
    R->plan = 1;
    R->macs = 0;
    pass1(R);
    s->macs[0] = R->macs;
    for (int t = 0; t < NT; t++)
        s->rows[0][t] = t == D4 ? R->t[t].rows : R->t[t].need;
    R->macs = 0;
    pass2(R, NULL, NULL, NULL);
    s->macs[1] = R->macs;
    for (int t = 0; t < NT; t++)
        s->rows[1][t] = t == D4 ? R->t[t].rows : R->t[t].need;
    R->plan = 0;
    if (R->failed)
        return R->failed;
    s->kept = align4((size_t)R->t[D4].rows * row_bytes(&R->t[D4]));
    for (int p = 0; p < 2; p++) {
        size_t n = 0;
        for (int t = 0; t < NT; t++)
            if (t != D4)
                n += align4((size_t)s->rows[p][t] * row_bytes(&R->t[t]));
        if (p == 0)
            s->pass1 = n;
        else
            s->pass2 = n;
    }
    s->maps_row = (size_t)R->t[D1].cols * sizeof(float) * (det->wwo ? HW8_GROUP : 1);
    s->temp = 2 * (size_t)R->max_o * sizeof(int32_t);
    s->total = s->kept + s->temp + s->maps_row + (s->pass1 > s->pass2 ? s->pass1 : s->pass2);
    return HW8_OK;
}

size_t hw8_detector_work_size(const hw8_detector *det, int height, int width, hw8_det_sizes *sizes)
{
    run R;
    hw8_det_sizes s;
    if (plan(&R, det, height, width, &s))
        return 0;
    if (sizes)
        *sizes = s;
    return s.total;
}

/* rings of pass p (0 or 1) in the shared area */
static void place_rings(run *R, const hw8_det_sizes *s, int p, uint8_t *area)
{
    for (int t = 0; t < NT; t++) {
        if (t == D4)
            continue;
        R->t[t].ring = s->rows[p][t];
        R->t[t].buf = R->t[t].ring ? area : NULL;
        area += align4((size_t)R->t[t].ring * row_bytes(&R->t[t]));
    }
}

int hw8_detector_run(const hw8_detector *det, int height, int width, hw8_rows_fn rows, hw8_maps_fn maps, void *ctx,
                     void *work, size_t work_size)
{
    run R;
    hw8_det_sizes s;
    int e = plan(&R, det, height, width, &s);
    if (e)
        return e;
    if (!work || ((uintptr_t)work & 3) || work_size < s.total || !rows || !maps)
        return HW8_ERR_SIZE;
    uint8_t *w = work;
    R.t[D4].buf = w;
    R.t[D4].ring = R.t[D4].rows;
    w += s.kept;
    R.sum = (int32_t *)w;
    R.best = R.sum + R.max_o;
    w += s.temp;
    float *row = (float *)w;
    w += s.maps_row;
    R.rows = rows;
    R.ctx = ctx;
    place_rings(&R, &s, 0, w);
    pass1(&R);
    if (R.failed)
        return R.failed;
    place_rings(&R, &s, 1, w);
    pass2(&R, maps, ctx, row);
    return R.failed ? R.failed : HW8_OK;
}

/* ---------- student detector (one pass) ---------- */

int hw8_open_student(const void *blob_, size_t size, hw8_student *st)
{
    const uint8_t *blob = blob_;
    if (!blob || ((uintptr_t)blob & 3) || !st)
        return HW8_ERR_MODEL;
    memset(st, 0, sizeof *st);
    const size_t len = length_of(blob, size, "S8.layout");
    if (len == 0 || len % 16 || len / 16 > HW8_STUDENT_MAX_LAYERS)
        return HW8_ERR_MODEL;
    const int n = (int)(len / 16);
    const int32_t *layout = entry(blob, size, "S8.layout", len);
    if (!layout)
        return HW8_ERR_MODEL;
    st->layers = n;
    int ch[HW8_STUDENT_MAX_LAYERS];
    for (int i = 0; i < n; i++) {
        const int a = layout[4 * i], b = layout[4 * i + 1];
        if (a < -1 || a >= i || b < -1 || b >= i || layout[4 * i + 3] < 1 || layout[4 * i + 3] > 64)
            return HW8_ERR_MODEL;
        st->a[i] = (int8_t)a, st->b[i] = (int8_t)b;
        st->pool[i] = (int8_t)(layout[4 * i + 2] != 0), st->dil[i] = (int8_t)layout[4 * i + 3];
        char name[24];
        name[0] = 'S', name[1] = '8', name[2] = '.', name[3] = 'l';
        int k = 4;
        if (i >= 10)
            name[k++] = (char)('0' + i / 10);
        name[k++] = (char)('0' + i % 10);
        name[k] = 0;
        char bias[32];
        memcpy(bias, name, (size_t)k);
        strcpy(bias + k, ".bias");
        const size_t bl = length_of(blob, size, bias);
        if (bl == 0 || bl % 4 || bl / 4 > MAX_O)
            return HW8_ERR_MODEL;
        ch[i] = (int)(bl / 4);
        const int C = (a < 0 ? 1 : ch[a]) + (b < 0 ? 0 : ch[b]);
        if (layer(blob, size, "", name, ch[i], 9 * C, C, &st->l[i]))
            return HW8_ERR_MODEL;
    }
    const int c = ch[n - 1];
    st->wo = entry(blob, size, "S8.head.weight", (size_t)HW8_DETECTOR_OUTPUTS * c);
    st->so = entry(blob, size, "S8.head.scale", HW8_DETECTOR_OUTPUTS * 4);
    st->bo = entry(blob, size, "S8.head.bias", HW8_DETECTOR_OUTPUTS * 4);
    return st->wo && st->so && st->bo ? HW8_OK : HW8_ERR_MODEL;
}

static int student_setup(run *R, const hw8_student *st, layer_desc *desc, int height, int width)
{
    if (height <= 0 || width <= 0 || height % 8 || width % 8 || st->layers < 1 || st->layers + 1 > NT)
        return HW8_ERR_SIZE;
    memset(R, 0, sizeof *R);
    for (int i = 0; i < st->layers; i++)
        desc[i] = (layer_desc){st->a[i], st->b[i], st->pool[i], st->dil[i]};
    R->desc = desc;
    R->lay = st->l;
    R->student = 1;
    R->t[0].rows = height, R->t[0].cols = width, R->t[0].ch = 1;
    for (int i = 0; i < st->layers; i++) {
        const tensor *A = &R->t[desc[i].a < 0 ? 0 : desc[i].a + 1];
        const int p = desc[i].pool ? 2 : 1;
        R->t[1 + i].rows = A->rows / p;
        R->t[1 + i].cols = A->cols / p;
        R->t[1 + i].ch = st->l[i].O;
        if (desc[i].b >= 0 && R->t[1 + desc[i].b].cols * 2 != A->cols)
            return HW8_ERR_MODEL;
        if (st->l[i].O > R->max_o)
            R->max_o = st->l[i].O;
    }
    R->pass = 1;
    for (int t = 0; t < NT; t++)
        R->t[t].hi = -1;
    return HW8_OK;
}

/* row r of the output maps (1/4) from row r of the last layer: 1x1 output layer, one channel at a time */
static void student_head_row(run *R, const hw8_student *st, int r, float *values, hw8_maps_fn maps, void *ctx)
{
    const int last = 1 + st->layers - 1;
    tensor *A = &R->t[last];
    produce(R, last, r);
    const uint8_t *row = ring_row(R, A, r);
    if (R->failed)
        return;
    const int C = A->ch, W = A->cols;
    R->macs += (long long)W * HW8_DETECTOR_OUTPUTS * C;
    if (R->plan)
        return;
    for (int o = 0; o < HW8_DETECTOR_OUTPUTS; o++) {
        for (int x = 0; x < W; x++)
            values[x] = (float)engine_acc(0, dot8(row + (size_t)x * C, st->wo + (size_t)o * C, C)) * st->so[o]
                + st->bo[o];
        maps(ctx, r, o, values);
    }
}

static int student_plan(run *R, layer_desc *desc, const hw8_student *st, int height, int width, hw8_det_sizes *s)
{
    int e = student_setup(R, st, desc, height, width);
    if (e)
        return e;
    memset(s, 0, sizeof *s);
    R->plan = 1;
    const int last = st->layers;
    for (int r = 0; r < R->t[last].rows && !R->failed; r++)
        student_head_row(R, st, r, NULL, NULL, NULL);
    R->plan = 0;
    if (R->failed)
        return R->failed;
    s->macs[0] = R->macs;
    for (int t = 0; t <= last; t++) {
        s->rows[0][t] = R->t[t].need;
        s->pass1 += align4((size_t)R->t[t].need * row_bytes(&R->t[t]));
    }
    s->maps_row = (size_t)R->t[last].cols * sizeof(float);
    s->temp = 2 * (size_t)R->max_o * sizeof(int32_t);
    s->total = s->pass1 + s->maps_row + s->temp;
    return HW8_OK;
}

size_t hw8_student_work_size(const hw8_student *st, int height, int width, hw8_det_sizes *sizes)
{
    run R;
    layer_desc desc[HW8_STUDENT_MAX_LAYERS];
    hw8_det_sizes s;
    if (student_plan(&R, desc, st, height, width, &s))
        return 0;
    if (sizes)
        *sizes = s;
    return s.total;
}

int hw8_student_run(const hw8_student *st, int height, int width, hw8_rows_fn rows, hw8_maps_fn maps, void *ctx,
                    void *work, size_t work_size)
{
    run R;
    layer_desc desc[HW8_STUDENT_MAX_LAYERS];
    hw8_det_sizes s;
    int e = student_plan(&R, desc, st, height, width, &s);
    if (e)
        return e;
    if (!work || ((uintptr_t)work & 3) || work_size < s.total || !rows || !maps)
        return HW8_ERR_SIZE;
    e = student_setup(&R, st, desc, height, width);
    if (e)
        return e;
    uint8_t *w = work;
    R.sum = (int32_t *)w;
    R.best = R.sum + R.max_o;
    w += s.temp;
    float *values = (float *)w;
    w += s.maps_row;
    for (int t = 0; t <= st->layers; t++) {
        R.t[t].ring = s.rows[0][t];
        R.t[t].buf = R.t[t].ring ? w : NULL;
        w += align4((size_t)R.t[t].ring * row_bytes(&R.t[t]));
    }
    R.rows = rows;
    R.ctx = ctx;
    for (int r = 0; r < R.t[st->layers].rows && !R.failed; r++)
        student_head_row(&R, st, r, values, maps, ctx);
    return R.failed ? R.failed : HW8_OK;
}

void hw8_upsample2(const float *in, int h, int w, float *out)
{
    for (int Y = 0; Y < 2 * h; Y++) {
        const int y = Y / 2, yn = Y % 2 ? (y < h - 1 ? y + 1 : y) : (y > 0 ? y - 1 : 0);
        const float *ra = in + (size_t)y * w, *rb = in + (size_t)yn * w;
        float *o = out + (size_t)Y * 2 * w;
        for (int X = 0; X < 2 * w; X++) {
            const int x = X / 2, xn = X % 2 ? (x < w - 1 ? x + 1 : x) : (x > 0 ? x - 1 : 0);
            const float ca = 0.75f * ra[x] + 0.25f * ra[xn], cb = 0.75f * rb[x] + 0.25f * rb[xn];
            o[X] = 0.75f * ca + 0.25f * cb;
        }
    }
}

/* ---------- reader ---------- */

int hw8_reader_padded_width(int width)
{
    return (width + 16 + 3) / 4 * 4;
}

int hw8_reader_frames(int width)
{
    return width / 4 > 0 ? width / 4 : 1;
}

static size_t max_size(size_t a, size_t b)
{
    return a > b ? a : b;
}

/* sizes in bytes of the input, of the ring of b1 rows and of the two activation buffers: b1 is computed four rows at a
 * time as b2 needs them (b2 row r reads b1 rows 2r - 1 .. 2r + 2), then each layer is held whole */
static void reader_layout(const hw8_reader *r, int width, size_t *in, size_t *ring, size_t *a, size_t *b)
{
    const size_t W = (size_t)hw8_reader_padded_width(width), W2 = W / 2, W4 = W / 4;
    *in = align4((size_t)HW8_STRIP_HEIGHT * W);
    *ring = align4(4 * W2 * r->c1);
    *a = align4(max_size(4 * W4 * r->c3, max_size(W4 * 2 * r->c3, W4 * r->hidden)));
    *b = align4(max_size(max_size(8 * W4 * r->c2, 2 * W4 * r->c3), W4 * r->hidden));
}

size_t hw8_reader_work_size(const hw8_reader *r, int width)
{
    size_t in, ring, a, b;
    reader_layout(r, width, &in, &ring, &a, &b);
    int o = r->c1 > r->c2 ? r->c1 : r->c2;
    o = o > r->c3 ? o : r->c3;
    return in + ring + a + b + 2 * (size_t)o * sizeof(int32_t);
}

/* rows [0, h) of a layer of h rows (w columns, c channels, in buf) for output row r of a ph x pw pooled layer */
static void rows_of(const uint8_t *buf, int h, int w, int c, int ph, int r, const uint8_t **rows)
{
    for (int k = 0; k < ph + 2; k++) {
        const int y = ph * r - 1 + k;
        rows[k] = y >= 0 && y < h ? buf + (size_t)y * w * c : NULL;
    }
}

static void conv_layer(const hw8_layer *L, const uint8_t *in, int h, int w, int c, int ph, int pw, uint8_t *out,
                       int32_t *sum, int32_t *best)
{
    const uint8_t *ra[4];
    for (int r = 0; r < h / ph; r++) {
        rows_of(in, h, w, c, ph, r, ra);
        conv_pool_row(L, c, 0, w, ph, pw, 1, ra, NULL, out + (size_t)r * (w / pw) * L->O, sum, best);
    }
}

/* kernel 3 along the frames, dilation dil, zero padding; weights [O][3][C] */
/* conv1d with the widened weights, frames [tb, te) (tb even), two at a time */
HW8_HOT static void conv1d_wide(const hw8_layer *L, const uint8_t *in, int T, int C, int dil, uint8_t *out, int tb, int te)
{
    const int O = L->O, G = HW8_GROUP;
    const size_t gw = (size_t)G * 3 * C / 2;
    int blk = HW8_WEIGHT_BLOCK / (3 * C * 2);
    blk = blk < G ? G : blk - blk % G;
    blk = blk > O ? O : blk;
    seg sg[3];
    int32_t s[2 * HW8_GROUP];
    for (int o0 = 0; o0 < O; o0 += blk) {
        const int o1 = o0 + blk < O ? o0 + blk : O;
        for (int t = tb; t < te; t += 2) {
            const int t1 = t + 1 < T ? t + 1 : t;
            int n = 0;
            if (dil == 1 && t >= 1 && t1 + 1 < T) {
                sg[n++] = (seg){in + (size_t)(t - 1) * C, in + (size_t)(t1 - 1) * C, 3 * C / 4};
            } else {
                for (int j = 0; j < 3; j++) {
                    const int u0 = t + (j - 1) * dil, u1 = t1 + (j - 1) * dil;
                    sg[n++] = (seg){u0 >= 0 && u0 < T ? in + (size_t)u0 * C : (const uint8_t *)ZEROS,
                                    u1 >= 0 && u1 < T ? in + (size_t)u1 * C : (const uint8_t *)ZEROS, C / 4};
                }
            }
            for (int o = o0; o < o1; o += G) {
                wide_2xg(sg, n, L->ww + (size_t)(o / G) * gw, s);
                for (int k = 0; k < G; k++) {
                    out[(size_t)t * O + o + k] = requant8(engine_acc(L->b[o + k], s[k]), L->m[o + k]);
                    if (t + 1 < T)
                        out[(size_t)(t + 1) * O + o + k] = requant8(engine_acc(L->b[o + k], s[G + k]), L->m[o + k]);
                }
            }
        }
    }
}

typedef struct {
    const hw8_layer *L;
    const uint8_t *in;
    int T, C, dil;
    uint8_t *out;
    int xb, xe;
} frame_job;

static void job_conv1d(void *p)
{
    const frame_job *j = p;
    conv1d_wide(j->L, j->in, j->T, j->C, j->dil, j->out, j->xb, j->xe);
}

static void conv1d(const hw8_layer *L, const uint8_t *in, int T, int C, int dil, uint8_t *out)
{
    if (L->ww && C % 4 == 0) {   /* widened kernel, frames two by two, split between the cores */
        frame_job j = {L, in, T, C, dil, out, 0, T};
        if (!par_fn || T < 4) {
            job_conv1d(&j);
        } else {
            frame_job k = j;
            j.xe = k.xb = (T / 2 + 1) / 2 * 2;
            par_fn(par_ctx, job_conv1d, &j, &k);
        }
        return;
    }
    const int O = L->O, blk = block_of(3 * C, O);
    for (int o0 = 0; o0 < O; o0 += blk) {
        const int o1 = o0 + blk < O ? o0 + blk : O;
        for (int t = 0; t < T; t++)
            for (int o = o0; o < o1; o++) {
                int32_t s = 0;
                for (int j = 0; j < 3; j++) {
                    const int tt = t + (j - 1) * dil;
                    if (tt >= 0 && tt < T)
                        s += dot8(in + (size_t)tt * C, L->w + ((size_t)o * 3 + j) * C, C);
                }
                out[(size_t)t * O + o] = requant8(engine_acc(L->b[o], s), L->m[o]);
            }
    }
}

int hw8_reader_logits(const hw8_reader *r, const uint8_t *strip, int width, void *work, size_t work_size, float *out)
{
    if (!r || !strip || !out || width < 1 || !work || ((uintptr_t)work & 3) || r->c1 > MAX_O || r->c2 > MAX_O
        || r->c3 > MAX_O || r->hidden > MAX_O)
        return HW8_ERR_SIZE;
    size_t n_in, n_ring, n_a, n_b;
    reader_layout(r, width, &n_in, &n_ring, &n_a, &n_b);
    if (work_size < hw8_reader_work_size(r, width))
        return HW8_ERR_SIZE;
    const int W = hw8_reader_padded_width(width), W2 = W / 2, W4 = W / 4, T = hw8_reader_frames(width);
    const int H = HW8_STRIP_HEIGHT, c1 = r->c1, c2 = r->c2, c3 = r->c3, d = r->hidden;
    uint8_t *in = work, *ring = in + n_in, *a = ring + n_ring, *b = a + n_a;
    int o = c1 > c2 ? c1 : c2;
    o = o > c3 ? o : c3;
    int32_t *sum = (int32_t *)(b + n_b), *best = sum + o;

    for (int y = 0; y < H; y++) {
        memcpy(in + (size_t)y * W, strip + (size_t)y * width, (size_t)width);
        memset(in + (size_t)y * W + width, 0, (size_t)(W - width));
    }
    /* b1 (16 x W2 x c1) four rows at a time in the ring, b2 (8 x W4 x c2) into b */
    int done = -1;
    for (int y2 = 0; y2 < 8; y2++) {
        const int need = 2 * y2 + 2 < 15 ? 2 * y2 + 2 : 15;
        for (; done < need; done++) {
            const uint8_t *ra[4];
            rows_of(in, H, W, 1, 2, done + 1, ra);
            conv_pool_row(&r->l[0], 1, 0, W, 2, 2, 1, ra, NULL, ring + (size_t)((done + 1) % 4) * W2 * c1, sum,
                          best);
        }
        const uint8_t *rb1[4];
        for (int k = 0; k < 4; k++) {
            const int y = 2 * y2 - 1 + k;
            rb1[k] = y >= 0 && y < 16 ? ring + (size_t)(y % 4) * W2 * c1 : NULL;
        }
        conv_pool_row(&r->l[1], c1, 0, W2, 2, 2, 1, rb1, NULL, b + (size_t)y2 * W4 * c2, sum, best);
    }
    conv_layer(&r->l[2], b, 8, W4, c2, 2, 1, a, sum, best);       /* 4 x W4 x c3 */
    conv_layer(&r->l[3], a, 4, W4, c3, 2, 1, b, sum, best);       /* 2 x W4 x c3 */
    /* frames: a[t][h * c3 + c] = b[h][t][c] */
    for (int t = 0; t < W4; t++)
        for (int h = 0; h < 2; h++)
            memcpy(a + (size_t)t * 2 * c3 + (size_t)h * c3, b + ((size_t)h * W4 + t) * c3, (size_t)c3);
    conv1d(&r->l[4], a, W4, 2 * c3, 1, b);
    conv1d(&r->l[5], b, W4, d, 2, a);
    for (int t = 0; t < T; t++)
        for (int k = 0; k < r->classes; k++)
            out[(size_t)k * T + t] =
                (float)engine_acc(0, dot8(a + (size_t)t * d, r->wo + (size_t)k * d, d)) * r->so[k] + r->bo[k];
    return T;
}
