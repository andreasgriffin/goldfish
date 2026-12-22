/*
 * Handwritten word recognition: integer word network, dictionary decoding and
 * flood fill. See handwriting.h. This is the only implementation: any change
 * that alters its output requires new reference vectors (tests/haller_vectors/
 * *-vectors.json, written by haller.vectors of the Haller repository).
 */
#include "handwriting.h"
#include "hw_math.h"
#if defined(HW8_BENCH)
#include "int8/hw8_bench.h"   /* bench build only: the int8 networks in place of these (int8/hw8_bench.c) */
#endif

#include <math.h>
#include <string.h>

#define AMAX 2047       /* activations: 12-bit unsigned range */
#define SHIFT 16        /* fractional bits of the requantization multipliers */
#define H HW_INPUT_HEIGHT
#define NEG (-1e30f)


/* acc + a.lo * b.lo + a.hi * b.hi on pairs of int16, wrapping on overflow;
 * HW_GENERIC forces the portable C version (to compare both on ARM) */
#if !defined(HW_GENERIC) && (defined(__ARM_FEATURE_DSP) || (defined(__arm__) && defined(__ARM_ARCH) && __ARM_ARCH >= 6))
static inline int32_t smlad(uint32_t a, uint32_t b, int32_t acc)
{
    int32_t r;
    __asm__("smlad %0, %1, %2, %3" : "=r"(r) : "r"(a), "r"(b), "r"(acc));
    return r;
}
#else
static inline int32_t smlad(uint32_t a, uint32_t b, int32_t acc)
{
    int32_t lo = (int32_t)(int16_t)(a & 0xffff) * (int16_t)(b & 0xffff);
    int32_t hi = (int32_t)(int16_t)(a >> 16) * (int16_t)(b >> 16);
    return (int32_t)((uint32_t)acc + (uint32_t)lo + (uint32_t)hi);
}
#endif


/* two consecutive int16 as one 32-bit word */
static inline uint32_t pair(const int16_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}


/* x86 vector path (SSE2, and AVX2 when the compiler targets it): sums of
 * int16 products with _mm_madd_epi16, accumulated in int32 lanes. Every sum
 * is taken modulo 2^32, as smlad does, so the order of the additions does not
 * change any result: the outputs are those of the scalar code, bit for bit.
 * HW_GENERIC forces the scalar code. */
#if !defined(HW_GENERIC) && defined(__SSE2__) && !defined(__arm__)
#define HW_SIMD 1
#include <immintrin.h>

static inline int32_t hsum128(__m128i v)
{
    v = _mm_add_epi32(v, _mm_shuffle_epi32(v, 0x4e));
    v = _mm_add_epi32(v, _mm_shuffle_epi32(v, 0xb1));
    return _mm_cvtsi128_si32(v);
}

static inline __m128i madd128(const int16_t *a, const int16_t *b)
{
    return _mm_madd_epi16(_mm_loadu_si128((const __m128i *)a), _mm_loadu_si128((const __m128i *)b));
}

#if defined(__AVX2__)
static inline __m128i fold256(__m256i v)
{
    return _mm_add_epi32(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
}

static inline __m256i madd256(const int16_t *a, const int16_t *b)
{
    return _mm256_madd_epi16(_mm256_loadu_si256((const __m256i *)a), _mm256_loadu_si256((const __m256i *)b));
}
#endif

/* acc + sum of a[i] * b[i], i < n (n even), modulo 2^32 */
static inline int32_t dot_pairs(const int16_t *a, const int16_t *b, int n, int32_t acc)
{
    int c = 0;
    __m128i s = _mm_setzero_si128();
#if defined(__AVX2__)
    __m256i t = _mm256_setzero_si256();
    for (; c + 16 <= n; c += 16)
        t = _mm256_add_epi32(t, madd256(a + c, b + c));
    s = fold256(t);
#endif
    for (; c + 8 <= n; c += 8)
        s = _mm_add_epi32(s, madd128(a + c, b + c));
    acc = (int32_t)((uint32_t)acc + (uint32_t)hsum128(s));
    for (; c < n; c += 2)
        acc = smlad(pair(a + c), pair(b + c), acc);
    return acc;
}
#endif


/* ESP32-P4 vector path (PIE, chosen when the compiler targets it: __riscv_xespv): sums of int16 products with
 * esp.vmulas.s16.xacc, accumulated in the 40-bit XACC register, whose low 32 bits are read back. The products are at
 * most 2047 * 32768 and a sum has at most 9 * 256 terms, below 2^39: XACC holds the exact sum, and its low 32 bits
 * are that sum modulo 2^32, as smlad gives. The convolutions go pixel by pixel (every output channel of a pixel while
 * its neighbourhood is in the cache), fused with the pooling and the requantization; the detector keeps its
 * activations with the channels padded to a multiple of 8 with zeros, and reads a copy of its weights padded in the
 * same way (hw_detector_pack). HW_PARALLEL: the rows of a layer in two halves, one per core, through hw_parallel2,
 * given by the program. The same bits as the scalar code. HW_GENERIC forces the scalar code. */
#if !defined(HW_GENERIC) && !defined(HW_SIMD) && defined(__riscv_xespv)
#define HW_SIMD 1
#define HW_SIMD_PIE 1
/* unaligned 128-bit loads (bit 1 of the PIE configuration register, one per core, not saved with the context of a
 * task): set by every function that runs the vector code, on the core that runs it */
static inline void pie_setup(void)
{
    __asm__ volatile("esp.movx.r.cfg t5\n\tori t5, t5, 2\n\tesp.movx.w.cfg t5" : : : "t5");
}

/* XACC += sum of a[i] * b[i] over n8 groups of 8 int16 (n8 > 0) */
#define PIE_MACS(A, B, N8)                                                      \
    do {                                                                        \
        const int16_t *pa_ = (A), *pb_ = (B);                                   \
        int n_ = (N8);                                                          \
        __asm__ volatile(                                                       \
            "mv t3, %0\n\t"                                                    \
            "mv t4, %1\n\t"                                                    \
            "mv t5, %2\n\t"                                                    \
            "esp.lp.setup 0, t5, 2f\n\t"                                       \
            "esp.vld.128.ip q0, t3, 16\n\t"                                    \
            "esp.vld.128.ip q1, t4, 16\n\t"                                    \
            "2: esp.vmulas.s16.xacc q0, q1\n\t"                                \
            : : "r"(pa_), "r"(pb_), "r"(n_) : "t3", "t4", "t5", "memory");      \
    } while (0)

static inline void pie_zero(void) { __asm__ volatile("esp.zero.xacc"); }

static inline int32_t pie_low(void)
{
    int32_t r;
    __asm__ volatile("esp.movx.r.xacc.l t5\n\tmv %0, t5" : "=r"(r) : : "t5");
    return r;
}

/* Eight outputs at a time in QACC (eight lanes of 40 bits in the 16-bit mode): esp.vsmulas.s16.qacc adds to lane l the
 * product of the l-th int16 of a vector of weights with one int16 of the input. Q8_MACS: n8 groups of 8 input
 * channels; w holds, for each input channel, the weights of the 8 outputs (8 int16). The weights are loaded three
 * instructions before their use (four registers in turn) and the input of a group during the group before, so that no
 * instruction waits for a load: the weights are read 48 bytes past their end (the copies of the weights have room for
 * it), the input 16 bytes past it when n8 is even (inside the work memory). A lane holds the exact sum (below 2^39);
 * q8_read gives its low 32 bits, the sum modulo 2^32 as smlad. */
#define Q8_GROUP(QI, LOADNEXT)                                                  \
            "esp.vsmulas.s16.qacc.ld.incp q7, %1, q4, " QI ", 0\n\t"           \
            "esp.vsmulas.s16.qacc.ld.incp q4, %1, q5, " QI ", 1\n\t"           \
            "esp.vsmulas.s16.qacc.ld.incp q5, %1, q6, " QI ", 2\n\t"           \
            "esp.vsmulas.s16.qacc.ld.incp q6, %1, q7, " QI ", 3\n\t"           \
            LOADNEXT                                                            \
            "esp.vsmulas.s16.qacc.ld.incp q7, %1, q4, " QI ", 4\n\t"           \
            "esp.vsmulas.s16.qacc.ld.incp q4, %1, q5, " QI ", 5\n\t"           \
            "esp.vsmulas.s16.qacc.ld.incp q5, %1, q6, " QI ", 6\n\t"
#define Q8_MACS(IN, W, N8)                                                      \
    do {                                                                        \
        /* registers that the PIE instructions take as addresses */             \
        register const int16_t *pi_ __asm__("t3") = (IN);                      \
        register const int16_t *pw_ __asm__("t4") = (W);                       \
        register const int n_ __asm__("t5") = (N8);                            \
        register const int p_ __asm__("t6") = n_ >> 1;                         \
        __asm__ volatile(                                                       \
            "esp.vld.128.ip q0, %0, 16\n\t"                                    \
            "esp.vld.128.ip q4, %1, 16\n\t"                                    \
            "esp.vld.128.ip q5, %1, 16\n\t"                                    \
            "esp.vld.128.ip q6, %1, 16\n\t"                                    \
            : "+r"(pi_), "+r"(pw_) : : "memory");                               \
        if (p_)                                                                 \
            __asm__ volatile(                                                   \
                "esp.lp.setup 0, %2, 2f\n\t"                                   \
                Q8_GROUP("q0", "esp.vld.128.ip q1, %0, 16\n\t")                \
                "esp.vsmulas.s16.qacc.ld.incp q6, %1, q7, q0, 7\n\t"           \
                Q8_GROUP("q1", "esp.vld.128.ip q0, %0, 16\n\t")                \
                "2: esp.vsmulas.s16.qacc.ld.incp q6, %1, q7, q1, 7\n\t"        \
                : "+r"(pi_), "+r"(pw_) : "r"(p_) : "memory");                   \
        if (n_ & 1)                                                             \
            __asm__ volatile(                                                   \
                Q8_GROUP("q0", "")                                              \
                "esp.vsmulas.s16.qacc.ld.incp q6, %1, q7, q0, 7\n\t"           \
                : "+r"(pi_), "+r"(pw_) : : "memory");                           \
    } while (0)

static inline void q8_zero(void) { __asm__ volatile("esp.zero.qacc"); }

/* First layer (one input channel), 8 pixels of a row at once: lane l is the pixel x + l, the 3 x 3 taps read from the
 * rows r0, r1, r2 at x, x + 1 and x + 2 (unaligned loads), the 9 weights in k (16 int16, 7 zeros) */
static inline void q8_first(const int16_t *r0, const int16_t *r1, const int16_t *r2, const int16_t *k)
{
    __asm__ volatile(
        "li t4, 2\n\t"
        "mv t5, %3\n\t"
        "esp.vld.128.ip q4, t5, 16\n\t"
        "esp.vld.128.ip q5, t5, 0\n\t"
        "esp.zero.qacc\n\t"
        "mv t3, %0\n\t"
        "esp.vld.128.xp q0, t3, t4\n\t"
        "esp.vld.128.xp q1, t3, t4\n\t"
        "esp.vld.128.ip q2, t3, 0\n\t"
        "esp.vsmulas.s16.qacc q0, q4, 0\n\t"
        "esp.vsmulas.s16.qacc q1, q4, 1\n\t"
        "esp.vsmulas.s16.qacc q2, q4, 2\n\t"
        "mv t3, %1\n\t"
        "esp.vld.128.xp q0, t3, t4\n\t"
        "esp.vld.128.xp q1, t3, t4\n\t"
        "esp.vld.128.ip q2, t3, 0\n\t"
        "esp.vsmulas.s16.qacc q0, q4, 3\n\t"
        "esp.vsmulas.s16.qacc q1, q4, 4\n\t"
        "esp.vsmulas.s16.qacc q2, q4, 5\n\t"
        "mv t3, %2\n\t"
        "esp.vld.128.xp q0, t3, t4\n\t"
        "esp.vld.128.xp q1, t3, t4\n\t"
        "esp.vld.128.ip q2, t3, 0\n\t"
        "esp.vsmulas.s16.qacc q0, q4, 6\n\t"
        "esp.vsmulas.s16.qacc q1, q4, 7\n\t"
        "esp.vsmulas.s16.qacc q2, q5, 0\n\t"
        : : "r"(r0), "r"(r1), "r"(r2), "r"(k) : "t3", "t4", "t5", "memory");
}

/* the four esp.st.qacc.*.128.ip store the 8 lanes in order, each as 64 bits (its 40 bits sign-extended, low word
 * first): word 2 l holds the low 32 bits of lane l (checked on the board with sums above 2^32) */
static inline void q8_read(int32_t s[8])
{
    uint32_t b[16] __attribute__((aligned(16)));
    __asm__ volatile("mv t3, %0\n\t"
                     "esp.st.qacc.l.l.128.ip t3, 16\n\tesp.st.qacc.l.h.128.ip t3, 16\n\t"
                     "esp.st.qacc.h.l.128.ip t3, 16\n\tesp.st.qacc.h.h.128.ip t3, 16\n\t"
                     : : "r"(b) : "t3", "memory");
    for (int l = 0; l < 8; l++)
        s[l] = (int32_t)b[2 * l];
}

/* acc + sum of a[i] * b[i], i < n (n even), modulo 2^32 */
static inline int32_t dot_pairs(const int16_t *a, const int16_t *b, int n, int32_t acc)
{
    const int n8 = n >> 3;
    if (n8) {
        pie_zero();
        PIE_MACS(a, b, n8);
        acc = (int32_t)((uint32_t)acc + (uint32_t)pie_low());
    }
    for (int c = n8 * 8; c < n; c += 2)
        acc = smlad(pair(a + c), pair(b + c), acc);
    return acc;
}
#endif


/* ReLU and requantization of an accumulator to the 12-bit activation range */
static inline int16_t requant(int32_t acc, int32_t mul)
{
    if (acc <= 0)
        return 0;
    int64_t v = ((int64_t)acc * mul + (1 << (SHIFT - 1))) >> SHIFT;
    return (int16_t)(v > AMAX ? AMAX : v);
}


int hw_frames(int width)
{
    return width / 4 > 0 ? width / 4 : 1;
}


/* The ink map is padded on the right with 16 empty columns, the width being
 * rounded up to a multiple of 4, as in training. */
static int padded_width(int width)
{
    return (width + 16 + 3) / 4 * 4;
}


static size_t max_size(size_t a, size_t b)
{
    return a > b ? a : b;
}


/* sizes in elements of the three work arrays: int32 accumulators, two int16 */
static void work_layout(const hw_network *net, int width, size_t *acc, size_t *act)
{
    const size_t W = padded_width(width), W2 = W / 2, W4 = W / 4;
    *acc = max_size(max_size(H * W * net->c1, 16 * W2 * net->c2), 8 * W4 * net->c3);
    size_t a = (size_t)(H + 2) * (W + 2);
    a = max_size(a, 16 * W2 * net->c1);
    a = max_size(a, 8 * W4 * net->c2);
    a = max_size(a, 4 * W4 * net->c3);
    a = max_size(a, W4 * 2 * net->c3);
    a = max_size(a, W4 * net->hidden);
    *act = (a + 1) / 2 * 2;
}


size_t hw_network_work_size(const hw_network *net, int width)
{
    size_t acc, act;
    work_layout(net, width, &acc, &act);
    return acc * sizeof(int32_t) + 2 * act * sizeof(int16_t);
}


/* First convolution (1 input channel): input zero-padded ((Hc+2) x (W+2)),
 * accumulators Hc x W x O, weights [O][9] */
static void conv_first(const int16_t *in, int Hc, int W, const int16_t *w, const int32_t *bias, int O,
                       int32_t *acc)
{
    const int WB = W + 2;
    for (int o = 0; o < O; o++) {
        const int16_t *k = w + o * 9;
        const int32_t k0 = k[0], k1 = k[1], k2 = k[2], k3 = k[3], k4 = k[4],
                      k5 = k[5], k6 = k[6], k7 = k[7], k8 = k[8], b = bias[o];
        for (int y = 0; y < Hc; y++) {
            const int16_t *r0 = in + y * WB, *r1 = r0 + WB, *r2 = r1 + WB;
            int32_t *t = acc + (size_t)y * W * O + o;
            for (int x = 0; x < W; x++)
                t[(size_t)x * O] = b
                    + k0 * r0[x] + k1 * r0[x + 1] + k2 * r0[x + 2]
                    + k3 * r1[x] + k4 * r1[x + 1] + k5 * r1[x + 2]
                    + k6 * r2[x] + k7 * r2[x + 1] + k8 * r2[x + 2];
        }
    }
}


/* Channel loop of CONV3X3 for one tap: scalar, or vector accumulators
 * (CONV_START, CONV_END) on x86, or the dot products of PIE; CC is a multiple of 8. */
#if defined(HW_SIMD_PIE)
#define CONV_START
#define CONV_TAP(CC)                                                            \
        s0 = dot_pairs(p, w0 + kk, (CC), s0);                                   \
        s1 = dot_pairs(p, w1 + kk, (CC), s1);                                   \
        s2 = dot_pairs(p, w2 + kk, (CC), s2);                                   \
        s3 = dot_pairs(p, w3 + kk, (CC), s3);
#define CONV_END
#elif defined(HW_SIMD)
#if defined(__AVX2__)
#define CONV_START __m256i v0 = _mm256_setzero_si256(), v1 = v0, v2 = v0, v3 = v0; \
    __m128i u0 = _mm_setzero_si128(), u1 = u0, u2 = u0, u3 = u0;
#define CONV_TAP(CC) {                                                          \
        int c = 0;                                                              \
        for (; c + 16 <= (CC); c += 16) {                                       \
            const __m256i v = _mm256_loadu_si256((const __m256i *)(p + c));     \
            v0 = _mm256_add_epi32(v0, _mm256_madd_epi16(v, _mm256_loadu_si256((const __m256i *)(w0 + kk + c)))); \
            v1 = _mm256_add_epi32(v1, _mm256_madd_epi16(v, _mm256_loadu_si256((const __m256i *)(w1 + kk + c)))); \
            v2 = _mm256_add_epi32(v2, _mm256_madd_epi16(v, _mm256_loadu_si256((const __m256i *)(w2 + kk + c)))); \
            v3 = _mm256_add_epi32(v3, _mm256_madd_epi16(v, _mm256_loadu_si256((const __m256i *)(w3 + kk + c)))); \
        }                                                                       \
        for (; c + 8 <= (CC); c += 8) {                                         \
            const __m128i v = _mm_loadu_si128((const __m128i *)(p + c));        \
            u0 = _mm_add_epi32(u0, _mm_madd_epi16(v, _mm_loadu_si128((const __m128i *)(w0 + kk + c)))); \
            u1 = _mm_add_epi32(u1, _mm_madd_epi16(v, _mm_loadu_si128((const __m128i *)(w1 + kk + c)))); \
            u2 = _mm_add_epi32(u2, _mm_madd_epi16(v, _mm_loadu_si128((const __m128i *)(w2 + kk + c)))); \
            u3 = _mm_add_epi32(u3, _mm_madd_epi16(v, _mm_loadu_si128((const __m128i *)(w3 + kk + c)))); \
        }                                                                       \
    }
#define CONV_END                                                                \
    s0 = (int32_t)((uint32_t)s0 + (uint32_t)hsum128(_mm_add_epi32(u0, fold256(v0)))); \
    s1 = (int32_t)((uint32_t)s1 + (uint32_t)hsum128(_mm_add_epi32(u1, fold256(v1)))); \
    s2 = (int32_t)((uint32_t)s2 + (uint32_t)hsum128(_mm_add_epi32(u2, fold256(v2)))); \
    s3 = (int32_t)((uint32_t)s3 + (uint32_t)hsum128(_mm_add_epi32(u3, fold256(v3))));
#else
#define CONV_START __m128i u0 = _mm_setzero_si128(), u1 = u0, u2 = u0, u3 = u0;
#define CONV_TAP(CC) {                                                          \
        for (int c = 0; c < (CC); c += 8) {                                     \
            const __m128i v = _mm_loadu_si128((const __m128i *)(p + c));        \
            u0 = _mm_add_epi32(u0, _mm_madd_epi16(v, _mm_loadu_si128((const __m128i *)(w0 + kk + c)))); \
            u1 = _mm_add_epi32(u1, _mm_madd_epi16(v, _mm_loadu_si128((const __m128i *)(w1 + kk + c)))); \
            u2 = _mm_add_epi32(u2, _mm_madd_epi16(v, _mm_loadu_si128((const __m128i *)(w2 + kk + c)))); \
            u3 = _mm_add_epi32(u3, _mm_madd_epi16(v, _mm_loadu_si128((const __m128i *)(w3 + kk + c)))); \
        }                                                                       \
    }
#define CONV_END                                                                \
    s0 = (int32_t)((uint32_t)s0 + (uint32_t)hsum128(u0));                      \
    s1 = (int32_t)((uint32_t)s1 + (uint32_t)hsum128(u1));                      \
    s2 = (int32_t)((uint32_t)s2 + (uint32_t)hsum128(u2));                      \
    s3 = (int32_t)((uint32_t)s3 + (uint32_t)hsum128(u3));
#endif
#else
#define CONV_START
#define CONV_TAP(CC)                                                            \
        for (int c = 0; c < (CC); c += 2) {                                     \
            const uint32_t v = pair(p + c);                                     \
            s0 = smlad(v, pair(w0 + kk + c), s0);                               \
            s1 = smlad(v, pair(w1 + kk + c), s1);                               \
            s2 = smlad(v, pair(w2 + kk + c), s2);                               \
            s3 = smlad(v, pair(w3 + kk + c), s3);                               \
        }
#define CONV_END
#endif


/* 3x3 convolution with zero padding, input Hc x W x CC int16, accumulators
 * Hc x W x O int32, weights [O][3][3][CC]; four outputs at a time. One copy
 * per channel count, so that the inner loop has a constant trip count. */
#define CONV3X3(NAME, CC)                                                                    \
static void NAME(const int16_t *in, int Hc, int W, const int16_t *w, const int32_t *b,      \
                 int O, int32_t *acc)                                                        \
{                                                                                            \
    const int K = 9 * (CC);                                                                  \
    for (int o = 0; o + 3 < O; o += 4) {                                                     \
        const int16_t *w0 = w + (size_t)o * K, *w1 = w0 + K, *w2 = w1 + K, *w3 = w2 + K;     \
        for (int y = 0; y < Hc; y++) {                                                       \
            const int ya = y > 0 ? -1 : 0, yb = y < Hc - 1 ? 1 : 0;                          \
            for (int x = 0; x < W; x++) {                                                    \
                const int xa = x > 0 ? -1 : 0, xb = x < W - 1 ? 1 : 0;                       \
                int32_t s0 = b[o], s1 = b[o + 1], s2 = b[o + 2], s3 = b[o + 3];              \
                CONV_START                                                                   \
                for (int dy = ya; dy <= yb; dy++)                                            \
                    for (int dx = xa; dx <= xb; dx++) {                                      \
                        const int16_t *p = in + ((size_t)(y + dy) * W + (x + dx)) * (CC);    \
                        const int kk = ((dy + 1) * 3 + dx + 1) * (CC);                       \
                        CONV_TAP(CC)                                                         \
                    }                                                                        \
                CONV_END                                                                     \
                int32_t *t = acc + ((size_t)y * W + x) * O + o;                              \
                t[0] = s0; t[1] = s1; t[2] = s2; t[3] = s3;                                  \
            }                                                                                \
        }                                                                                    \
    }                                                                                        \
}
CONV3X3(conv_8, 8)
CONV3X3(conv_16, 16)
CONV3X3(conv_24, 24)
CONV3X3(conv_32, 32)
CONV3X3(conv_48, 48)
CONV3X3(conv_64, 64)
CONV3X3(conv_96, 96)
CONV3X3(conv_128, 128)


static void conv_any(const int16_t *in, int Hc, int W, int C, const int16_t *w, const int32_t *b, int O,
                     int32_t *acc)
{
    for (int o = 0; o < O; o++) {
        const int16_t *wo = w + (size_t)o * 9 * C;
        for (int y = 0; y < Hc; y++)
            for (int x = 0; x < W; x++) {
                int32_t s = b[o];
                for (int dy = -1; dy <= 1; dy++) {
                    if (y + dy < 0 || y + dy >= Hc)
                        continue;
                    for (int dx = -1; dx <= 1; dx++) {
                        if (x + dx < 0 || x + dx >= W)
                            continue;
                        const int16_t *p = in + ((size_t)(y + dy) * W + (x + dx)) * C;
                        const int16_t *k = wo + ((dy + 1) * 3 + dx + 1) * C;
#if defined(HW_SIMD)
                        s = dot_pairs(p, k, C, s);
#else
                        for (int c = 0; c < C; c += 2)
                            s = smlad(pair(p + c), pair(k + c), s);
#endif
                    }
                }
                acc[((size_t)y * W + x) * O + o] = s;
            }
    }
}


static void conv(const int16_t *in, int Hc, int W, int C, const int16_t *w, const int32_t *b, int O,
                 int32_t *acc)
{
    if (O % 4)
        conv_any(in, Hc, W, C, w, b, O, acc);
    else if (C == 8)
        conv_8(in, Hc, W, w, b, O, acc);
    else if (C == 16)
        conv_16(in, Hc, W, w, b, O, acc);
    else if (C == 24)
        conv_24(in, Hc, W, w, b, O, acc);
    else if (C == 32)
        conv_32(in, Hc, W, w, b, O, acc);
    else if (C == 48)
        conv_48(in, Hc, W, w, b, O, acc);
    else if (C == 64)
        conv_64(in, Hc, W, w, b, O, acc);
    else if (C == 96)
        conv_96(in, Hc, W, w, b, O, acc);
    else if (C == 128)
        conv_128(in, Hc, W, w, b, O, acc);
    else
        conv_any(in, Hc, W, C, w, b, O, acc);
}


/* max pooling (ph x pw) of the accumulators (Hc x W x O), then requantization */
static void pool(const int32_t *acc, int Hc, int W, int O, int ph, int pw, const int32_t *mul, int16_t *out)
{
    const int H2 = Hc / ph, W2 = W / pw;
    for (int y = 0; y < H2; y++)
        for (int x = 0; x < W2; x++)
            for (int o = 0; o < O; o++) {
                int32_t m = INT32_MIN;
                for (int dy = 0; dy < ph; dy++)
                    for (int dx = 0; dx < pw; dx++) {
                        int32_t v = acc[(((size_t)y * ph + dy) * W + x * pw + dx) * O + o];
                        m = v > m ? v : m;
                    }
                out[((size_t)y * W2 + x) * O + o] = requant(m, mul[o]);
            }
}


#if defined(HW_SIMD_PIE)
/* PIE, fused layers: the accumulator of a pixel (bias + sum modulo 2^32, as conv) is used at once, without the int32
 * buffer: max over the ph x pw window and requantization (as pool), or accumulator * scale + bias for the output
 * layer of the detector. Same values, same order of operations. The input holds the rows [yoff, ...) of a layer of
 * Hc rows (a band of rows of a concatenation: the rows next to it are there), C channels per pixel (a multiple of
 * 8; first: one channel, zero-padded input of (Hc + 2) x (W + 2)). Weights [O][3][3][C]. The output holds Op channels
 * per pixel, the channels O..Op-1 set to 0. */
typedef struct {
    const int16_t *in; int Hc, W, C, yoff; const int16_t *w; const int32_t *b; int O, Op;
    int ph, pw; const int32_t *mul; int16_t *out;   /* pooling */
    const float *so, *bo; float *fout;              /* output layer (fout not NULL) */
    int first, Y0, Y1;                              /* rows [Y0, Y1) of the output */
    int blocked;                                    /* weights [O8 / 8][3][3][C][8] (the detector): 8 outputs at once */
} fused_job;

static inline int32_t pie_pixel(const fused_job *j, const int16_t *wk, int32_t bias, int y, int x)
{
    const int C = j->C, W = j->W, ya = y > 0 ? -1 : 0, yb = y < j->Hc - 1 ? 1 : 0;
    pie_zero();
    if (x > 0 && x < W - 1) {
        /* the three taps of a row are contiguous in the input and in the weights: one run of 3 C products */
        const int16_t *p = j->in + ((size_t)(y + ya - j->yoff) * W + (x - 1)) * C;
        const int16_t *k = wk + (ya + 1) * 3 * C;
        for (int dy = ya; dy <= yb; dy++, p += (size_t)W * C, k += 3 * C)
            PIE_MACS(p, k, 3 * C / 8);
    } else {
        const int xa = x > 0 ? -1 : 0, xb = x < W - 1 ? 1 : 0;
        for (int dy = ya; dy <= yb; dy++)
            for (int dx = xa; dx <= xb; dx++)
                PIE_MACS(j->in + ((size_t)(y + dy - j->yoff) * W + (x + dx)) * C, wk + ((dy + 1) * 3 + dx + 1) * C,
                         C / 8);
    }
    return (int32_t)((uint32_t)bias + (uint32_t)pie_low());
}

/* the 8 outputs of a block at pixel (y, x): weights wb [3][3][C][8] */
static inline void q8_pixel(const fused_job *j, const int16_t *wb, int y, int x, int32_t s[8])
{
    const int C = j->C, W = j->W, ya = y > 0 ? -1 : 0, yb = y < j->Hc - 1 ? 1 : 0;
    q8_zero();
    if (x > 0 && x < W - 1) {
        /* the three taps of a row are contiguous in the input and in the weights: one run of 3 C channels */
        const int16_t *p = j->in + ((size_t)(y + ya - j->yoff) * W + (x - 1)) * C;
        const int16_t *k = wb + (size_t)(ya + 1) * 3 * C * 8;
        for (int dy = ya; dy <= yb; dy++, p += (size_t)W * C, k += (size_t)3 * C * 8)
            Q8_MACS(p, k, 3 * C / 8);
    } else {
        const int xa = x > 0 ? -1 : 0, xb = x < W - 1 ? 1 : 0;
        for (int dy = ya; dy <= yb; dy++)
            for (int dx = xa; dx <= xb; dx++)
                Q8_MACS(j->in + ((size_t)(y + dy - j->yoff) * W + (x + dx)) * C,
                        wb + (size_t)((dy + 1) * 3 + dx + 1) * C * 8, C / 8);
    }
    q8_read(s);
}

/* Rows [Y0, Y1) of the output; layers 2-12: for each output row, block by block of 8 outputs (the weights of a block
 * stay in the cache over the row), every pixel of the row; the outputs of a block of 8 channels from O on are 0. */
static void conv_pool_rows(const fused_job *j, int Y0, int Y1)
{
    const int W2 = j->W / j->pw, O = j->O, WB = j->W + 2;
    if (j->first) {
        /* rows of the convolution of one output channel, 8 pixels at a time (q8_first), then the pooling */
        int32_t c[2][304];
        if (j->ph > 2 || j->W > 304)
            return;   /* not used by the networks of handwriting.h (first layers: 2 x 2 pooling, at most 288 columns) */
        const int W = j->W, W8 = W & ~7;
        int16_t k[16] __attribute__((aligned(16)));
        for (int Y = Y0; Y < Y1; Y++) {
            int16_t *q = j->out + (size_t)Y * W2 * j->Op;
            for (int o = 0; o < O; o++) {
                const int16_t *w = j->w + o * 9;
                memset(k, 0, sizeof k);
                memcpy(k, w, 9 * sizeof(int16_t));
                for (int dy = 0; dy < j->ph; dy++) {
                    const int y = Y * j->ph + dy;
                    const int16_t *r0 = j->in + (size_t)(y - j->yoff) * WB, *r1 = r0 + WB, *r2 = r1 + WB;
                    for (int x = 0; x < W8; x += 8) {
                        int32_t s8[8];
                        q8_first(r0 + x, r1 + x, r2 + x, k);
                        q8_read(s8);
                        for (int l = 0; l < 8; l++)
                            c[dy][x + l] = (int32_t)((uint32_t)j->b[o] + (uint32_t)s8[l]);
                    }
                    for (int x = W8; x < W; x++)
                        c[dy][x] = j->b[o]
                            + w[0] * r0[x] + w[1] * r0[x + 1] + w[2] * r0[x + 2]
                            + w[3] * r1[x] + w[4] * r1[x + 1] + w[5] * r1[x + 2]
                            + w[6] * r2[x] + w[7] * r2[x + 1] + w[8] * r2[x + 2];
                }
                for (int X = 0; X < W2; X++) {
                    int32_t m = INT32_MIN;
                    for (int dy = 0; dy < j->ph; dy++)
                        for (int dx = 0; dx < j->pw; dx++) {
                            const int32_t v = c[dy][X * j->pw + dx];
                            m = v > m ? v : m;
                        }
                    q[(size_t)X * j->Op + o] = requant(m, j->mul[o]);
                }
            }
            for (int X = 0; X < W2; X++)
                for (int o = O; o < j->Op; o++)
                    q[(size_t)X * j->Op + o] = 0;
        }
        return;
    }
    if (!j->blocked) {   /* weights [O][3][3][C]: one output at a time in XACC */
        const int K = 9 * j->C;
        int32_t m[256];
        for (int Y = Y0; Y < Y1; Y++)
            for (int X = 0; X < W2; X++) {
                for (int o = 0; o < O; o++)
                    m[o] = INT32_MIN;
                for (int dy = 0; dy < j->ph; dy++)
                    for (int dx = 0; dx < j->pw; dx++)
                        for (int o = 0; o < O; o++) {
                            const int32_t v = pie_pixel(j, j->w + (size_t)o * K, j->b[o], Y * j->ph + dy, X * j->pw + dx);
                            m[o] = v > m[o] ? v : m[o];
                        }
                int16_t *q = j->out + ((size_t)Y * W2 + X) * j->Op;
                for (int o = 0; o < O; o++)
                    q[o] = requant(m[o], j->mul[o]);
                for (int o = O; o < j->Op; o++)
                    q[o] = 0;
            }
        return;
    }
    const size_t KB = (size_t)9 * j->C * 8;
    for (int Y = Y0; Y < Y1; Y++)
        for (int o0 = 0; o0 < O; o0 += 8) {
            const int16_t *wb = j->w + (size_t)(o0 / 8) * KB;
            int32_t bias[8];
            for (int l = 0; l < 8; l++)
                bias[l] = o0 + l < O ? j->b[o0 + l] : 0;
            for (int X = 0; X < W2; X++) {
                int32_t m[8], s[8];
                for (int l = 0; l < 8; l++)
                    m[l] = INT32_MIN;
                for (int dy = 0; dy < j->ph; dy++)
                    for (int dx = 0; dx < j->pw; dx++) {
                        q8_pixel(j, wb, Y * j->ph + dy, X * j->pw + dx, s);
                        for (int l = 0; l < 8; l++) {
                            const int32_t v = (int32_t)((uint32_t)bias[l] + (uint32_t)s[l]);
                            m[l] = v > m[l] ? v : m[l];
                        }
                    }
                int16_t *q = j->out + ((size_t)Y * W2 + X) * j->Op + o0;
                for (int l = 0; l < 8; l++)
                    q[l] = o0 + l < O ? requant(m[l], j->mul[o0 + l]) : 0;
            }
        }
}

static void conv_head_rows(const fused_job *j, int y0, int y1)
{
    const size_t KB = (size_t)9 * j->C * 8;
    const int n = j->Hc * j->W;
    for (int y = y0; y < y1; y++)
        for (int o0 = 0; o0 < j->O; o0 += 8) {
            const int16_t *wb = j->w + (size_t)(o0 / 8) * KB;
            for (int x = 0; x < j->W; x++) {
                int32_t s[8];
                q8_pixel(j, wb, y, x, s);
                for (int l = 0; l < 8 && o0 + l < j->O; l++) {
                    const int o = o0 + l;
                    j->fout[(size_t)o * n + (size_t)y * j->W + x] = (float)s[l] * j->so[o] + j->bo[o];
                }
            }
        }
}

static void fused_part(void *ctx, int part)
{
    const fused_job *j = ctx;
    const int mid = j->Y0 + (j->Y1 - j->Y0) / 2, r0 = part ? mid : j->Y0, r1 = part ? j->Y1 : mid;
    pie_setup();
    if (j->fout)
        conv_head_rows(j, r0, r1);
    else
        conv_pool_rows(j, r0, r1);
}

static void fused_run(const fused_job *j)
{
    if (j->O > 256)
        return;   /* not used by the networks of handwriting.h (at most 128 channels) */
#if defined(HW_PARALLEL)
    if (j->Y1 - j->Y0 >= 2) {
        hw_parallel2(fused_part, (void *)j);
        return;
    }
#endif
    fused_part((void *)j, 0);
    fused_part((void *)j, 1);
}
#endif


/* 1D convolution, kernel 3, dilation dil, zero padding ("same"): input T x C,
 * output T x O requantized, weights [O][3][C] */
static void conv1d(const int16_t *in, int T, int C, const int16_t *w, const int32_t *b, const int32_t *mul,
                   int O, int dil, int16_t *out)
{
    const int K = 3 * C;
    int o = 0;
    for (; o + 3 < O; o += 4) {
        const int16_t *w0 = w + (size_t)o * K, *w1 = w0 + K, *w2 = w1 + K, *w3 = w2 + K;
        for (int t = 0; t < T; t++) {
            int32_t s0 = b[o], s1 = b[o + 1], s2 = b[o + 2], s3 = b[o + 3];
            for (int j = 0; j < 3; j++) {
                const int tt = t + (j - 1) * dil;
                if (tt < 0 || tt >= T)
                    continue;
                const int16_t *p = in + (size_t)tt * C;
                const int kk = j * C;
#if defined(HW_SIMD)
                s0 = dot_pairs(p, w0 + kk, C, s0);
                s1 = dot_pairs(p, w1 + kk, C, s1);
                s2 = dot_pairs(p, w2 + kk, C, s2);
                s3 = dot_pairs(p, w3 + kk, C, s3);
#else
                for (int c = 0; c < C; c += 2) {
                    const uint32_t v = pair(p + c);
                    s0 = smlad(v, pair(w0 + kk + c), s0);
                    s1 = smlad(v, pair(w1 + kk + c), s1);
                    s2 = smlad(v, pair(w2 + kk + c), s2);
                    s3 = smlad(v, pair(w3 + kk + c), s3);
                }
#endif
            }
            int16_t *q = out + (size_t)t * O + o;
            q[0] = requant(s0, mul[o]);
            q[1] = requant(s1, mul[o + 1]);
            q[2] = requant(s2, mul[o + 2]);
            q[3] = requant(s3, mul[o + 3]);
        }
    }
    for (; o < O; o++)
        for (int t = 0; t < T; t++) {
            int32_t s = b[o];
            for (int j = 0; j < 3; j++) {
                const int tt = t + (j - 1) * dil;
                if (tt < 0 || tt >= T)
                    continue;
                for (int c = 0; c < C; c += 2)
                    s = smlad(pair(in + (size_t)tt * C + c), pair(w + ((size_t)o * 3 + j) * C + c), s);
            }
            out[(size_t)t * O + o] = requant(s, mul[o]);
        }
}


#if defined(HW_SIMD_PIE)
/* PIE: the 1D convolutions and the output layer of the word network, the frames in two halves (one per core). An
 * output is bias + the sum of its three taps modulo 2^32, accumulated in XACC: the same values as conv1d. */
typedef struct {
    const int16_t *in; int T, C; const int16_t *w; const int32_t *b, *mul; int O, dil; int16_t *out;  /* conv1d */
    const hw_network *net; int classes; float *logits;                                              /* output */
    int blocked;   /* conv1d weights [O / 8][3][C][8] (hw_network_pack) */
} frames_job;

static void conv1d_pie_rows(const frames_job *j, int t0, int t1)
{
    const int C = j->C, K = 3 * C;
    if (j->blocked) {   /* weights [O / 8][3][C][8]: 8 outputs at once, block by block over the frames */
        for (int o0 = 0; o0 < j->O; o0 += 8) {
            const int16_t *wb = j->w + (size_t)(o0 / 8) * K * 8;
            for (int t = t0; t < t1; t++) {
                int32_t s[8];
                q8_zero();
                for (int k = 0; k < 3; k++) {
                    const int tt = t + (k - 1) * j->dil;
                    if (tt >= 0 && tt < j->T)
                        Q8_MACS(j->in + (size_t)tt * C, wb + (size_t)k * C * 8, C / 8);
                }
                q8_read(s);
                int16_t *q = j->out + (size_t)t * j->O + o0;
                for (int l = 0; l < 8; l++)
                    q[l] = requant((int32_t)((uint32_t)j->b[o0 + l] + (uint32_t)s[l]), j->mul[o0 + l]);
            }
        }
        return;
    }
    for (int t = t0; t < t1; t++) {
        int16_t *q = j->out + (size_t)t * j->O;
        for (int o = 0; o < j->O; o++) {
            const int16_t *wo = j->w + (size_t)o * K;
            pie_zero();
            for (int k = 0; k < 3; k++) {
                const int tt = t + (k - 1) * j->dil;
                if (tt >= 0 && tt < j->T)
                    PIE_MACS(j->in + (size_t)tt * C, wo + k * C, C / 8);
            }
            q[o] = requant((int32_t)((uint32_t)j->b[o] + (uint32_t)pie_low()), j->mul[o]);
        }
    }
}

static void output_rows(const frames_job *j, int t0, int t1)
{
    const hw_network *net = j->net;
    const int d = net->hidden, T = j->T;
    for (int t = t0; t < t1; t++) {
        const int16_t *p = j->in + (size_t)t * d;
        for (int k = 0; k < j->classes; k++) {
            const int32_t s = dot_pairs(p, net->wo + (size_t)k * d, d, 0);
            j->logits[(size_t)k * T + t] = (float)s * net->so[k] + net->bo[k];
        }
    }
}

static void frames_part(void *ctx, int part)
{
    const frames_job *j = ctx;
    const int mid = j->T / 2, t0 = part ? mid : 0, t1 = part ? j->T : mid;
    pie_setup();
    if (j->logits)
        output_rows(j, t0, t1);
    else
        conv1d_pie_rows(j, t0, t1);
}

static void frames_run(const frames_job *j)
{
#if defined(HW_PARALLEL)
    if (j->T >= 2) {
        hw_parallel2(frames_part, (void *)j);
        return;
    }
#endif
    frames_part((void *)j, 0);
    frames_part((void *)j, 1);
}
#endif


/* Layer i of the word network: output channels, input channels, taps. */
static void layer_shape(const hw_network *net, int i, int *O, int *C, int *taps)
{
    const int c1 = net->c1, c2 = net->c2, c3 = net->c3, d = net->hidden;
    static const int tap[6] = {9, 9, 9, 9, 3, 3};
    const int o[6] = {c1, c2, c3, c3, d, d}, c[6] = {1, c1, c2, c3, 2 * c3, d};
    *O = o[i];
    *C = c[i];
    *taps = tap[i];
}


/* HW_UNPACKED: no reordered copy of the weights (about 1.5 MB in the memory of the model), the weights read where
 * they are (the ESP32-P4: in the flash); the same sums, modulo 2^32, in another order of the pairs. */
static int packable(const hw_network *net, int i)
{
#if defined(HW_SIMD_PIE) && !defined(HW_UNPACKED)
    /* PIE: the layers 2-6 by blocks of 8 outputs (q8_pack_layer), for Q8_MACS */
    int O, C, taps;
    layer_shape(net, i, &O, &C, &taps);
    return i >= 1 && i <= 5 && O % 8 == 0 && C % 8 == 0 && O <= 256;
#elif defined(HW_SIMD) || defined(HW_UNPACKED)
    (void)net; (void)i;
    return 0;
#else
    int O, C, taps;
    layer_shape(net, i, &O, &C, &taps);
    return i >= 1 && O % 4 == 0 && C % 4 == 0;   /* C % 4: two pairs per iteration of the ARM loop */
#endif
}


/* Writes the weights [O][taps][C] of one layer as [O/4][tap][C/2][4] pairs
 * of int16 (out may be NULL); returns the number of 32-bit words. */
static size_t pack_layer(const int16_t *w, int O, int C, int taps, uint32_t *out)
{
    const int P = C / 2, K = taps * C;
    if (out)
        for (int o = 0; o < O; o += 4)
            for (int t = 0; t < taps; t++)
                for (int p = 0; p < P; p++)
                    for (int j = 0; j < 4; j++)
                        *out++ = pair(w + (size_t)(o + j) * K + t * C + 2 * p);
    return (size_t)O * taps * P;
}


#if defined(HW_SIMD_PIE)
/* PIE: the weights [O][taps][C] of one layer as [O / 8][taps][C][8] (the 8 outputs of a block for each input channel);
 * returns the number of 32-bit words */
static size_t q8_pack_layer(const int16_t *w, int O, int C, int taps, uint32_t *out)
{
    if (out) {
        int16_t *o16 = (int16_t *)out;
        for (int o = 0; o < O; o++)
            for (int t = 0; t < taps; t++)
                for (int c = 0; c < C; c++)
                    o16[(((size_t)(o / 8) * taps + t) * C + c) * 8 + o % 8] = w[((size_t)o * taps + t) * C + c];
    }
    return (size_t)O * taps * C / 2;
}
#define PACK_LAYER q8_pack_layer
#define PACK_ROOM 12   /* Q8_MACS reads 48 bytes past the weights of a layer */
#else
#define PACK_LAYER pack_layer
#define PACK_ROOM 0
#endif


size_t hw_network_pack_size(const hw_network *net)
{
    size_t n = 0;
    for (int i = 1; i < 6; i++)
        if (packable(net, i)) {
            int O, C, taps;
            layer_shape(net, i, &O, &C, &taps);
            n += PACK_LAYER(net->w[i], O, C, taps, NULL);
        }
    return n ? (n + PACK_ROOM) * sizeof(uint32_t) : 0;
}


void hw_network_pack(hw_network *net, void *buf)
{
    uint32_t *out = buf;
    for (int i = 0; i < 6; i++)
        net->wp[i] = NULL;
    for (int i = 1; i < 6; i++) {
        if (!packable(net, i))
            continue;
        int O, C, taps;
        layer_shape(net, i, &O, &C, &taps);
        net->wp[i] = out;
        out += PACK_LAYER(net->w[i], O, C, taps, out);
    }
    for (int k = 0; out != buf && k < PACK_ROOM; k++)
        *out++ = 0;
}


#if defined(HW_PIE_PACKS)
/* the copy of hw_network_pack already written in `buf`: the same pointers, nothing written; the plain weights of the
 * layers it covers set to NULL (not read by the vector path) */
void hw_network_pack_attach(hw_network *net, const void *buf)
{
    const uint32_t *in = buf;
    for (int i = 0; i < 6; i++)
        net->wp[i] = NULL;
    for (int i = 1; i < 6; i++) {
        if (!packable(net, i))
            continue;
        int O, C, taps;
        layer_shape(net, i, &O, &C, &taps);
        net->wp[i] = in;
        in += PACK_LAYER(NULL, O, C, taps, NULL);
        net->w[i] = NULL;
    }
}
#endif


#if !defined(HW_SIMD)
/* s0..s3 += sum over the n pairs of channels c of pair(p + 2c) * k[4c + j]
 * (smlad, modulo 2^32). ARM: LDM of the four weights of a pair, two pairs per
 * iteration (n even); gcc otherwise issues each smlad right after the load of
 * its weight (2 stall cycles on the ARM1176) and spills accumulators: 107 ->
 * 61 ms per word for the Haller-2 reader on a Pi Zero. HW_NO_ARM_DOT4 keeps
 * the C loop (comparison). */
#if !defined(HW_GENERIC) && !defined(HW_NO_ARM_DOT4) && defined(__arm__) && !defined(__thumb__) && defined(__ARM_ARCH) && __ARM_ARCH >= 6
#define HW_ARM_DOT4 1
#define DOT4(PTR, KPTR, NPAIRS) do {                                                                       \
        register uint32_t w0_ __asm__("r4"), w1_ __asm__("r5"), w2_ __asm__("r6"), w3_ __asm__("r7"); \
        const int16_t *p_ = (PTR);                                                                 \
        const uint32_t *k_ = (KPTR);                                                                \
        int n_ = (NPAIRS) / 2;                                                                        \
        uint32_t u_, v_;                                                                         \
        __asm__ volatile(                                                                        \
            "1:\n\t"                                                                             \
            "ldr %[u], [%[ip]], #4\n\t"                                                           \
            "ldmia %[kp]!, {%[w0], %[w1], %[w2], %[w3]}\n\t"                                      \
            "ldr %[v], [%[ip]], #4\n\t"                                                           \
            "subs %[cnt], %[cnt], #1\n\t"                                                            \
            "smlad %[s0], %[u], %[w0], %[s0]\n\t"                                                \
            "smlad %[s1], %[u], %[w1], %[s1]\n\t"                                                \
            "smlad %[s2], %[u], %[w2], %[s2]\n\t"                                                \
            "smlad %[s3], %[u], %[w3], %[s3]\n\t"                                                \
            "ldmia %[kp]!, {%[w0], %[w1], %[w2], %[w3]}\n\t"                                      \
            "smlad %[s0], %[v], %[w0], %[s0]\n\t"                                                \
            "smlad %[s1], %[v], %[w1], %[s1]\n\t"                                                \
            "smlad %[s2], %[v], %[w2], %[s2]\n\t"                                                \
            "smlad %[s3], %[v], %[w3], %[s3]\n\t"                                                \
            "bne 1b\n\t"                                                                         \
            : [s0] "+r"(s0), [s1] "+r"(s1), [s2] "+r"(s2), [s3] "+r"(s3), [ip] "+r"(p_),         \
              [kp] "+r"(k_), [cnt] "+r"(n_), [u] "=&r"(u_), [v] "=&r"(v_),                          \
              [w0] "=&r"(w0_), [w1] "=&r"(w1_), [w2] "=&r"(w2_), [w3] "=&r"(w3_)                 \
            :                                                                                    \
            : "cc", "memory");                                                                   \
    } while (0)
#else
#define DOT4(p, k, n) do {                                                                       \
        const int16_t *p_ = (p);                                                                 \
        const uint32_t *k_ = (k);                                                                \
        for (int c_ = 0; c_ < (n); c_++, k_ += 4) {                                              \
            const uint32_t u_ = pair(p_ + 2 * c_);                                               \
            s0 = smlad(u_, k_[0], s0);                                                           \
            s1 = smlad(u_, k_[1], s1);                                                           \
            s2 = smlad(u_, k_[2], s2);                                                           \
            s3 = smlad(u_, k_[3], s3);                                                           \
        }                                                                                        \
    } while (0)
#endif


/* conv with packed weights (hw_network_pack), same outputs as conv */
static void conv_packed(const int16_t *in, int Hc, int W, int C, const uint32_t *wp, const int32_t *b, int O,
                        int32_t *acc)
{
    const int P = C / 2;
    for (int o = 0; o < O; o += 4) {
        const uint32_t *wg = wp + (size_t)o * 9 * P;
        for (int y = 0; y < Hc; y++) {
            const int ya = y > 0 ? -1 : 0, yb = y < Hc - 1 ? 1 : 0;
            for (int x = 0; x < W; x++) {
                const int xa = x > 0 ? -1 : 0, xb = x < W - 1 ? 1 : 0;
                int32_t s0 = b[o], s1 = b[o + 1], s2 = b[o + 2], s3 = b[o + 3];
                for (int dy = ya; dy <= yb; dy++)
                    for (int dx = xa; dx <= xb; dx++)
                        DOT4(in + ((size_t)(y + dy) * W + (x + dx)) * C, wg + (size_t)((dy + 1) * 3 + dx + 1) * P * 4, P);
                int32_t *t = acc + ((size_t)y * W + x) * O + o;
                t[0] = s0; t[1] = s1; t[2] = s2; t[3] = s3;
            }
        }
    }
}


/* conv1d with packed weights (hw_network_pack), same outputs as conv1d */
static void conv1d_packed(const int16_t *in, int T, int C, const uint32_t *wp, const int32_t *b, const int32_t *mul,
                          int O, int dil, int16_t *out)
{
    const int P = C / 2;
    for (int o = 0; o < O; o += 4) {
        const uint32_t *wg = wp + (size_t)o * 3 * P;
        for (int t = 0; t < T; t++) {
            int32_t s0 = b[o], s1 = b[o + 1], s2 = b[o + 2], s3 = b[o + 3];
            for (int j = 0; j < 3; j++) {
                const int tt = t + (j - 1) * dil;
                if (tt < 0 || tt >= T)
                    continue;
                DOT4(in + (size_t)tt * C, wg + (size_t)j * P * 4, P);
            }
            int16_t *q = out + (size_t)t * O + o;
            q[0] = requant(s0, mul[o]);
            q[1] = requant(s1, mul[o + 1]);
            q[2] = requant(s2, mul[o + 2]);
            q[3] = requant(s3, mul[o + 3]);
        }
    }
}
#endif


int hw_network_classes(const hw_network *net)
{
    return net->classes == HW_MAX_CLASSES ? HW_MAX_CLASSES : HW_NUM_CLASSES;
}


int hw_network_logits(const hw_network *net, const uint8_t *img, int width, void *work, float *out)
{
#if defined(HW8_BENCH)
    {
        const int frames = hw8_bench_reader_logits(img, width, out, NULL, 0);
        if (frames > 0)
            return frames;
    }
#endif
    const int classes = hw_network_classes(net);
    const int W = padded_width(width), W2 = W / 2, W4 = W / 4, T = hw_frames(width);
    const int c1 = net->c1, c2 = net->c2, c3 = net->c3, d = net->hidden;
    size_t n_acc, n_act;
    work_layout(net, width, &n_acc, &n_act);
    int32_t *acc = work;
    int16_t *a = (int16_t *)(acc + n_acc), *b = a + n_act;

    /* input in b, zero-padded, 0-255 -> 0-2040 */
    memset(b, 0, sizeof(int16_t) * (H + 2) * (W + 2));
    for (int y = 0; y < H; y++)
        for (int x = 0; x < width; x++)
            b[(y + 1) * (W + 2) + x + 1] = (int16_t)(img[y * width + x] << 3);

#if defined(HW_SIMD_PIE)
    pie_setup();
    if (c1 % 8 == 0 && c2 % 8 == 0 && c3 % 8 == 0 && c1 <= 256 && c2 <= 256 && c3 <= 256) {
        /* the four 2D layers fused with their pooling (rows of their outputs: 16, 8, 4, 2) */
        const fused_job l0 = {b, H, W, 1, 0, net->w[0], net->b[0], c1, c1, 2, 2, net->m[0], a, 0, 0, 0, 1, 0, H / 2};
        fused_run(&l0);
        /* layers 2-4: by blocks of 8 outputs when their weights are packed (hw_network_pack) */
#define W_OR_PACKED(i) (net->wp[i] ? (const int16_t *)net->wp[i] : net->w[i]), net->b[i]
        const fused_job l1 = {a, 16, W2, c1, 0, W_OR_PACKED(1), c2, c2, 2, 2, net->m[1], b, 0, 0, 0, 0, 0, 8,
                              net->wp[1] != NULL};
        fused_run(&l1);
        const fused_job l2 = {b, 8, W4, c2, 0, W_OR_PACKED(2), c3, c3, 2, 1, net->m[2], a, 0, 0, 0, 0, 0, 4,
                              net->wp[2] != NULL};
        fused_run(&l2);
        const fused_job l3 = {a, 4, W4, c3, 0, W_OR_PACKED(3), c3, c3, 2, 1, net->m[3], b, 0, 0, 0, 0, 0, 2,
                              net->wp[3] != NULL};
        fused_run(&l3);
#undef W_OR_PACKED
    } else
#endif
    {
    conv_first(b, H, W, net->w[0], net->b[0], net->c1, acc);
    pool(acc, H, W, c1, 2, 2, net->m[0], a);
#if defined(HW_SIMD)
#define CONV_LAYER(i, in, Hc, W, C, O) conv(in, Hc, W, C, net->w[i], net->b[i], O, acc)
#else
#define CONV_LAYER(i, in, Hc, W, C, O) do {                                              \
        if (net->wp[i]) conv_packed(in, Hc, W, C, net->wp[i], net->b[i], O, acc);      \
        else conv(in, Hc, W, C, net->w[i], net->b[i], O, acc);                          \
    } while (0)
#endif
    CONV_LAYER(1, a, 16, W2, c1, c2);
    pool(acc, 16, W2, c2, 2, 2, net->m[1], b);
    CONV_LAYER(2, b, 8, W4, c2, c3);
    pool(acc, 8, W4, c3, 2, 1, net->m[2], a);
    CONV_LAYER(3, a, 4, W4, c3, c3);
    pool(acc, 4, W4, c3, 2, 1, net->m[3], b);
    }

    /* columns: a[t][h * c3 + c] = b[h][t][c] */
    for (int t = 0; t < W4; t++)
        for (int h = 0; h < 2; h++)
            memcpy(a + (size_t)t * 2 * c3 + h * c3, b + ((size_t)h * W4 + t) * c3, sizeof(int16_t) * c3);
#if defined(HW_SIMD_PIE)
    if ((2 * c3) % 8 == 0 && d % 8 == 0) {
        const frames_job j4 = {a, W4, 2 * c3, net->wp[4] ? (const int16_t *)net->wp[4] : net->w[4], net->b[4],
                               net->m[4], d, 1, b, NULL, 0, NULL, net->wp[4] != NULL};
        frames_run(&j4);
        const frames_job j5 = {b, W4, d, net->wp[5] ? (const int16_t *)net->wp[5] : net->w[5], net->b[5], net->m[5], d,
                               2, a, NULL, 0, NULL, net->wp[5] != NULL};
        frames_run(&j5);
        /* output layer: the frames t < T of a (T <= W4) */
        const frames_job jo = {a, T, d, NULL, NULL, NULL, 0, 0, NULL, net, classes, out};
        frames_run(&jo);
        return T;
    }
#endif
#if defined(HW_SIMD)
    conv1d(a, W4, 2 * c3, net->w[4], net->b[4], net->m[4], d, 1, b);
    conv1d(b, W4, d, net->w[5], net->b[5], net->m[5], d, 2, a);
#else
    if (net->wp[4]) conv1d_packed(a, W4, 2 * c3, net->wp[4], net->b[4], net->m[4], d, 1, b);
    else conv1d(a, W4, 2 * c3, net->w[4], net->b[4], net->m[4], d, 1, b);
    if (net->wp[5]) conv1d_packed(b, W4, d, net->wp[5], net->b[5], net->m[5], d, 2, a);
    else conv1d(b, W4, d, net->w[5], net->b[5], net->m[5], d, 2, a);
#endif

    for (int t = 0; t < T; t++) {
        const int16_t *p = a + (size_t)t * d;
        for (int k = 0; k < classes; k++) {
            const int16_t *wk = net->wo + (size_t)k * d;
#if defined(HW_SIMD)
            const int32_t s = dot_pairs(p, wk, d, 0);
#else
            int32_t s = 0;
            for (int j = 0; j < d; j += 2)
                s = smlad(pair(p + j), pair(wk + j), s);
#endif
            out[(size_t)k * T + t] = (float)s * net->so[k] + net->bo[k];
        }
    }
    return T;
}


/* hw_expf and hw_logf, not the C math library: its last bits differ from one platform to another (newlib on the
 * ESP32-P4), and the readings must be the same bits everywhere (hw_math.h). */
void hw_log_softmax_classes(float *z, int classes, int frames)
{
    for (int t = 0; t < frames; t++) {
        float m = z[t], s = 0.0f;
        for (int k = 1; k < classes; k++)
            m = z[(size_t)k * frames + t] > m ? z[(size_t)k * frames + t] : m;
        for (int k = 0; k < classes; k++)
            s += hw_expf(z[(size_t)k * frames + t] - m);
        const float l = m + hw_logf(s);
        for (int k = 0; k < classes; k++)
            z[(size_t)k * frames + t] -= l;
    }
}


void hw_log_softmax(float *z, int frames)
{
    hw_log_softmax_classes(z, HW_NUM_CLASSES, frames);
}


/* ---------- dictionary decoding ---------- */

/* log(1 + exp(-d)) for d = i / 64, i = 0..LUT_SIZE: log-add by table. The
 * values are those of log1pf(expf(-i / 64.0f)) in glibc 2.41 on x86-64, written
 * out because libm implementations differ in the last bit on a few of them
 * (12 with glibc 2.36 on armhf): with a constant table the decoding gives the
 * same bits on every platform. */
#define LUT_SIZE 1024
static const float lut[LUT_SIZE + 1] = {
    0x1.62e43p-1f, 0x1.5ee83p-1f, 0x1.5af43p-1f, 0x1.57082ep-1f, 0x1.53242ep-1f, 0x1.4f482ap-1f,
    0x1.4b7422p-1f, 0x1.47a816p-1f, 0x1.43e406p-1f, 0x1.4027ecp-1f, 0x1.3c73c8p-1f, 0x1.38c798p-1f,
    0x1.352358p-1f, 0x1.318708p-1f, 0x1.2df2a2p-1f, 0x1.2a6622p-1f, 0x1.26e188p-1f, 0x1.2364cep-1f,
    0x1.1feffp-1f, 0x1.1c82eap-1f, 0x1.191db8p-1f, 0x1.15c054p-1f, 0x1.126abcp-1f, 0x1.0f1ce6p-1f,
    0x1.0bd6dp-1f, 0x1.089874p-1f, 0x1.0561ccp-1f, 0x1.0232d2p-1f, 0x1.fe16fcp-2f, 0x1.f7d796p-2f,
    0x1.f1a766p-2f, 0x1.eb866p-2f, 0x1.e5747p-2f, 0x1.df718ap-2f, 0x1.d97dap-2f, 0x1.d398a4p-2f,
    0x1.cdc282p-2f, 0x1.c7fb2ap-2f, 0x1.c24292p-2f, 0x1.bc98a4p-2f, 0x1.b6fd5p-2f, 0x1.b17086p-2f,
    0x1.abf23p-2f, 0x1.a6823ep-2f, 0x1.a120a2p-2f, 0x1.9bcd44p-2f, 0x1.968814p-2f, 0x1.9150fcp-2f,
    0x1.8c27eap-2f, 0x1.870ccap-2f, 0x1.81ff88p-2f, 0x1.7d000ep-2f, 0x1.780e4cp-2f, 0x1.732a28p-2f,
    0x1.6e538ep-2f, 0x1.698a6ap-2f, 0x1.64cea8p-2f, 0x1.60202ep-2f, 0x1.5b7eeap-2f, 0x1.56eac2p-2f,
    0x1.5263a2p-2f, 0x1.4de974p-2f, 0x1.497c2p-2f, 0x1.451b9p-2f, 0x1.40c7acp-2f, 0x1.3c805ep-2f,
    0x1.38458cp-2f, 0x1.341722p-2f, 0x1.2ff506p-2f, 0x1.2bdf24p-2f, 0x1.27d55ep-2f, 0x1.23d7ap-2f,
    0x1.1fe5d2p-2f, 0x1.1bffdcp-2f, 0x1.1825a4p-2f, 0x1.145714p-2f, 0x1.109412p-2f, 0x1.0cdc84p-2f,
    0x1.093058p-2f, 0x1.058f6ep-2f, 0x1.01f9b2p-2f, 0x1.fcde14p-3f, 0x1.f5debcp-3f, 0x1.eef528p-3f,
    0x1.e8212ap-3f, 0x1.e1628ep-3f, 0x1.dab928p-3f, 0x1.d424bep-3f, 0x1.cda526p-3f, 0x1.c73a2cp-3f,
    0x1.c0e39ep-3f, 0x1.baa14ep-3f, 0x1.b47308p-3f, 0x1.ae589ep-3f, 0x1.a851dcp-3f, 0x1.a25e92p-3f,
    0x1.9c7e92p-3f, 0x1.96b1a6p-3f, 0x1.90f7a2p-3f, 0x1.8b5056p-3f, 0x1.85bb8ep-3f, 0x1.80391ep-3f,
    0x1.7ac8d4p-3f, 0x1.756a8p-3f, 0x1.701df4p-3f, 0x1.6ae302p-3f, 0x1.65b976p-3f, 0x1.60a124p-3f,
    0x1.5b99ep-3f, 0x1.56a376p-3f, 0x1.51bdbap-3f, 0x1.4ce88p-3f, 0x1.48239ap-3f, 0x1.436ed8p-3f,
    0x1.3eca0cp-3f, 0x1.3a350cp-3f, 0x1.35afaap-3f, 0x1.3139b8p-3f, 0x1.2cd30cp-3f, 0x1.287b78p-3f,
    0x1.2432d2p-3f, 0x1.1ff8eep-3f, 0x1.1bcdap-3f, 0x1.17b0bep-3f, 0x1.13a21cp-3f, 0x1.0fa19p-3f,
    0x1.0baef2p-3f, 0x1.07ca18p-3f, 0x1.03f2d6p-3f, 0x1.002904p-3f, 0x1.f8d8f4p-4f, 0x1.f17a2p-4f,
    0x1.ea353ap-4f, 0x1.e309fp-4f, 0x1.dbf7f8p-4f, 0x1.d4ffp-4f, 0x1.ce1ebcp-4f, 0x1.c756dcp-4f,
    0x1.c0a71ap-4f, 0x1.ba0f22p-4f, 0x1.b38eaep-4f, 0x1.ad257p-4f, 0x1.a6d324p-4f, 0x1.a0977ep-4f,
    0x1.9a723p-4f, 0x1.9462fcp-4f, 0x1.8e6992p-4f, 0x1.8885b4p-4f, 0x1.82b714p-4f, 0x1.7cfd7p-4f,
    0x1.775886p-4f, 0x1.71c81p-4f, 0x1.6c4bcap-4f, 0x1.66e374p-4f, 0x1.618ec8p-4f, 0x1.5c4d8ap-4f,
    0x1.571f76p-4f, 0x1.52044cp-4f, 0x1.4cfbdp-4f, 0x1.4805c2p-4f, 0x1.4321e2p-4f, 0x1.3e4ff4p-4f,
    0x1.398fbep-4f, 0x1.34e1p-4f, 0x1.30438p-4f, 0x1.2bb706p-4f, 0x1.273b54p-4f, 0x1.22d034p-4f,
    0x1.1e756cp-4f, 0x1.1a2ac2p-4f, 0x1.15f004p-4f, 0x1.11c4f4p-4f, 0x1.0da96p-4f, 0x1.099d12p-4f,
    0x1.059fd4p-4f, 0x1.01b174p-4f, 0x1.fba372p-5f, 0x1.f400eep-5f, 0x1.ec7aeap-5f, 0x1.e5110cp-5f,
    0x1.ddc2eap-5f, 0x1.d69024p-5f, 0x1.cf785cp-5f, 0x1.c87b32p-5f, 0x1.c19846p-5f, 0x1.bacf3cp-5f,
    0x1.b41fb6p-5f, 0x1.ad896p-5f, 0x1.a70bd8p-5f, 0x1.a0a6cap-5f, 0x1.9a59dep-5f, 0x1.9424bap-5f,
    0x1.8e070ep-5f, 0x1.880084p-5f, 0x1.8210c8p-5f, 0x1.7c378ap-5f, 0x1.767474p-5f, 0x1.70c73ap-5f,
    0x1.6b2f8cp-5f, 0x1.65ad1cp-5f, 0x1.603f9cp-5f, 0x1.5ae6bep-5f, 0x1.55a23cp-5f, 0x1.5071cap-5f,
    0x1.4b551ap-5f, 0x1.464becp-5f, 0x1.4155f2p-5f, 0x1.3c72e8p-5f, 0x1.37a28ap-5f, 0x1.32e49p-5f,
    0x1.2e38bap-5f, 0x1.299ec2p-5f, 0x1.25166ap-5f, 0x1.209f6ep-5f, 0x1.1c398ep-5f, 0x1.17e48ap-5f,
    0x1.13a026p-5f, 0x1.0f6c22p-5f, 0x1.0b4844p-5f, 0x1.07344ep-5f, 0x1.033006p-5f, 0x1.fe7662p-6f,
    0x1.f6ab28p-6f, 0x1.eefdf2p-6f, 0x1.e76e4cp-6f, 0x1.dffbcap-6f, 0x1.d8a5fep-6f, 0x1.d16c7cp-6f,
    0x1.ca4ed8p-6f, 0x1.c34cbp-6f, 0x1.bc6598p-6f, 0x1.b5992ap-6f, 0x1.aee704p-6f, 0x1.a84ec2p-6f,
    0x1.a1dp-6f, 0x1.9b6a64p-6f, 0x1.951d88p-6f, 0x1.8ee916p-6f, 0x1.88ccacp-6f, 0x1.82c7fp-6f,
    0x1.7cda8cp-6f, 0x1.770424p-6f, 0x1.714462p-6f, 0x1.6b9aeep-6f, 0x1.660776p-6f, 0x1.6089a8p-6f,
    0x1.5b212ep-6f, 0x1.55cdbcp-6f, 0x1.508efap-6f, 0x1.4b649ep-6f, 0x1.464e5ep-6f, 0x1.414be6p-6f,
    0x1.3c5ceep-6f, 0x1.37812ep-6f, 0x1.32b858p-6f, 0x1.2e0226p-6f, 0x1.295e52p-6f, 0x1.24cc92p-6f,
    0x1.204ca4p-6f, 0x1.1bde42p-6f, 0x1.17812ap-6f, 0x1.13351ap-6f, 0x1.0ef9dp-6f, 0x1.0acf0ap-6f,
    0x1.06b48cp-6f, 0x1.02aa14p-6f, 0x1.fd5eccp-7f, 0x1.f5888cp-7f, 0x1.edd0ecp-7f, 0x1.e6377cp-7f,
    0x1.debbc2p-7f, 0x1.d75d4ep-7f, 0x1.d01bb2p-7f, 0x1.c8f676p-7f, 0x1.c1ed38p-7f, 0x1.baff84p-7f,
    0x1.b42cf2p-7f, 0x1.ad7518p-7f, 0x1.a6d792p-7f, 0x1.a053f4p-7f, 0x1.99e9e2p-7f, 0x1.9398f2p-7f,
    0x1.8d60c6p-7f, 0x1.8741p-7f, 0x1.81393ep-7f, 0x1.7b4922p-7f, 0x1.757054p-7f, 0x1.6fae78p-7f,
    0x1.6a0334p-7f, 0x1.646e32p-7f, 0x1.5eef18p-7f, 0x1.598596p-7f, 0x1.543156p-7f, 0x1.4ef204p-7f,
    0x1.49c75p-7f, 0x1.44b0eap-7f, 0x1.3fae82p-7f, 0x1.3abfccp-7f, 0x1.35e47ap-7f, 0x1.311c4p-7f,
    0x1.2c66d2p-7f, 0x1.27c3ecp-7f, 0x1.23334p-7f, 0x1.1eb48cp-7f, 0x1.1a4788p-7f, 0x1.15ebecp-7f,
    0x1.11a178p-7f, 0x1.0d67e8p-7f, 0x1.093ef8p-7f, 0x1.05266cp-7f, 0x1.011dfep-7f, 0x1.fa4ae6p-8f,
    0x1.f27916p-8f, 0x1.eac616p-8f, 0x1.e33168p-8f, 0x1.dbba98p-8f, 0x1.d46134p-8f, 0x1.cd24c6p-8f,
    0x1.c604dap-8f, 0x1.bf0108p-8f, 0x1.b818dap-8f, 0x1.b14be8p-8f, 0x1.aa99c6p-8f, 0x1.a4020cp-8f,
    0x1.9d8452p-8f, 0x1.972032p-8f, 0x1.90d548p-8f, 0x1.8aa33p-8f, 0x1.84898cp-8f, 0x1.7e87f6p-8f,
    0x1.789e16p-8f, 0x1.72cb8cp-8f, 0x1.6d0ffap-8f, 0x1.676b0ep-8f, 0x1.61dc64p-8f, 0x1.5c63acp-8f,
    0x1.57009p-8f, 0x1.51b2b8p-8f, 0x1.4c79d2p-8f, 0x1.47558ap-8f, 0x1.424592p-8f, 0x1.3d4998p-8f,
    0x1.38614ep-8f, 0x1.338c64p-8f, 0x1.2eca94p-8f, 0x1.2a1b8ep-8f, 0x1.257f0ap-8f, 0x1.20f4bep-8f,
    0x1.1c7c64p-8f, 0x1.1815b2p-8f, 0x1.13c068p-8f, 0x1.0f7c3ap-8f, 0x1.0b48ecp-8f, 0x1.072638p-8f,
    0x1.0313dep-8f, 0x1.fe2338p-9f, 0x1.f63e66p-9f, 0x1.ee78ccp-9f, 0x1.e6d1eap-9f, 0x1.df494ep-9f,
    0x1.d7de7ap-9f, 0x1.d090fap-9f, 0x1.c9605ep-9f, 0x1.c24c34p-9f, 0x1.bb5408p-9f, 0x1.b4776ep-9f,
    0x1.adb5f6p-9f, 0x1.a70f3ap-9f, 0x1.a082cep-9f, 0x1.9a104cp-9f, 0x1.93b74cp-9f, 0x1.8d7768p-9f,
    0x1.87504p-9f, 0x1.81417p-9f, 0x1.7b4a9ap-9f, 0x1.756b6p-9f, 0x1.6fa36p-9f, 0x1.69f244p-9f,
    0x1.6457bp-9f, 0x1.5ed348p-9f, 0x1.5964bap-9f, 0x1.540baap-9f, 0x1.4ec7c6p-9f, 0x1.4998bap-9f,
    0x1.447e36p-9f, 0x1.3f77e4p-9f, 0x1.3a857ap-9f, 0x1.35a6a2p-9f, 0x1.30db16p-9f, 0x1.2c2286p-9f,
    0x1.277caap-9f, 0x1.22e934p-9f, 0x1.1e67dcp-9f, 0x1.19f85cp-9f, 0x1.159a6ep-9f, 0x1.114dccp-9f,
    0x1.0d123p-9f, 0x1.08e758p-9f, 0x1.04cd04p-9f, 0x1.00c2eep-9f, 0x1.f991b4p-10f, 0x1.f1bd0ap-10f,
    0x1.ea076ap-10f, 0x1.e2705p-10f, 0x1.daf74ap-10f, 0x1.d39bep-10f, 0x1.cc5d9ap-10f, 0x1.c53c08p-10f,
    0x1.be36b8p-10f, 0x1.b74d38p-10f, 0x1.b07f1ap-10f, 0x1.a9cbf4p-10f, 0x1.a3335ap-10f, 0x1.9cb4e4p-10f,
    0x1.96502cp-10f, 0x1.9004c6p-10f, 0x1.89d254p-10f, 0x1.83b87p-10f, 0x1.7db6bcp-10f, 0x1.77ccd4p-10f,
    0x1.71fa5ep-10f, 0x1.6c3efap-10f, 0x1.669a4cp-10f, 0x1.610bfep-10f, 0x1.5b93b6p-10f, 0x1.56311cp-10f,
    0x1.50e3dcp-10f, 0x1.4bab9cp-10f, 0x1.46880ep-10f, 0x1.4178ep-10f, 0x1.3c7dc2p-10f, 0x1.37966p-10f,
    0x1.32c26ep-10f, 0x1.2e01a2p-10f, 0x1.2953aep-10f, 0x1.24b846p-10f, 0x1.202f2p-10f, 0x1.1bb7f8p-10f,
    0x1.175284p-10f, 0x1.12fe7ep-10f, 0x1.0ebbap-10f, 0x1.0a89a8p-10f, 0x1.066854p-10f, 0x1.02575cp-10f,
    0x1.fcad0ep-11f, 0x1.f4cb22p-11f, 0x1.ed0876p-11f, 0x1.e5649p-11f, 0x1.dddef6p-11f, 0x1.d6772ep-11f,
    0x1.cf2cc4p-11f, 0x1.c7ff44p-11f, 0x1.c0ee3ap-11f, 0x1.b9f936p-11f, 0x1.b31fcap-11f, 0x1.ac6186p-11f,
    0x1.a5bep-11f, 0x1.9f34cep-11f, 0x1.98c588p-11f, 0x1.926fc6p-11f, 0x1.8c3324p-11f, 0x1.860f3ep-11f,
    0x1.8003b4p-11f, 0x1.7a102p-11f, 0x1.74342ap-11f, 0x1.6e6f7p-11f, 0x1.68c196p-11f, 0x1.632a42p-11f,
    0x1.5da91cp-11f, 0x1.583dccp-11f, 0x1.52e7fap-11f, 0x1.4da75p-11f, 0x1.487b7cp-11f, 0x1.43642cp-11f,
    0x1.3e610cp-11f, 0x1.3971cep-11f, 0x1.349624p-11f, 0x1.2fcdbep-11f, 0x1.2b185p-11f, 0x1.267592p-11f,
    0x1.21e534p-11f, 0x1.1d66f4p-11f, 0x1.18fa84p-11f, 0x1.149fa2p-11f, 0x1.105606p-11f, 0x1.0c1d6cp-11f,
    0x1.07f59p-11f, 0x1.03de3p-11f, 0x1.ffae1ap-12f, 0x1.f7bfc6p-12f, 0x1.eff0eap-12f, 0x1.e84108p-12f,
    0x1.e0afa2p-12f, 0x1.d93c42p-12f, 0x1.d1e674p-12f, 0x1.caadbcp-12f, 0x1.c391acp-12f, 0x1.bc91dp-12f,
    0x1.b5adbap-12f, 0x1.aee4fap-12f, 0x1.a83724p-12f, 0x1.a1a3ccp-12f, 0x1.9b2a8cp-12f, 0x1.94cafap-12f,
    0x1.8e84b4p-12f, 0x1.88575p-12f, 0x1.82427p-12f, 0x1.7c45aep-12f, 0x1.7660bp-12f, 0x1.709312p-12f,
    0x1.6adc7cp-12f, 0x1.653c92p-12f, 0x1.5fb2f6p-12f, 0x1.5a3f56p-12f, 0x1.54e154p-12f, 0x1.4f989ep-12f,
    0x1.4a64ep-12f, 0x1.4545c8p-12f, 0x1.403bp-12f, 0x1.3b4438p-12f, 0x1.366124p-12f, 0x1.319174p-12f,
    0x1.2cd4dap-12f, 0x1.282b0cp-12f, 0x1.2393bep-12f, 0x1.1f0ea8p-12f, 0x1.1a9b82p-12f, 0x1.163a02p-12f,
    0x1.11e9e8p-12f, 0x1.0daae8p-12f, 0x1.097ccp-12f, 0x1.055f2ep-12f, 0x1.0151f2p-12f, 0x1.faa996p-13f,
    0x1.f2ceeep-13f, 0x1.eb136ep-13f, 0x1.e3769ep-13f, 0x1.dbf804p-13f, 0x1.d49724p-13f, 0x1.cd538ep-13f,
    0x1.c62ccap-13f, 0x1.bf2268p-13f, 0x1.b833f4p-13f, 0x1.b16102p-13f, 0x1.aaa924p-13f, 0x1.a40becp-13f,
    0x1.9d88f8p-13f, 0x1.971fd6p-13f, 0x1.90d028p-13f, 0x1.8a9982p-13f, 0x1.847b86p-13f, 0x1.7e75dp-13f,
    0x1.7887fep-13f, 0x1.72b1b6p-13f, 0x1.6cf296p-13f, 0x1.674a42p-13f, 0x1.61b864p-13f, 0x1.5c3ca2p-13f,
    0x1.56d69ep-13f, 0x1.518608p-13f, 0x1.4c4a88p-13f, 0x1.4723cep-13f, 0x1.421184p-13f, 0x1.3d135ap-13f,
    0x1.3829p-13f, 0x1.335228p-13f, 0x1.2e8e84p-13f, 0x1.29ddc8p-13f, 0x1.253fa8p-13f, 0x1.20b3dcp-13f,
    0x1.1c3a1ap-13f, 0x1.17d21ap-13f, 0x1.137b98p-13f, 0x1.0f364ap-13f, 0x1.0b01f2p-13f, 0x1.06de48p-13f,
    0x1.02cb0cp-13f, 0x1.fd8ff8p-14f, 0x1.f5a9aep-14f, 0x1.ede2bcp-14f, 0x1.e63aa8p-14f, 0x1.deb0f8p-14f,
    0x1.d7453p-14f, 0x1.cff6dep-14f, 0x1.c8c588p-14f, 0x1.c1b0bep-14f, 0x1.bab80ep-14f, 0x1.b3db0ap-14f,
    0x1.ad194p-14f, 0x1.a67248p-14f, 0x1.9fe5b6p-14f, 0x1.997322p-14f, 0x1.931a24p-14f, 0x1.8cda58p-14f,
    0x1.86b358p-14f, 0x1.80a4c2p-14f, 0x1.7aae36p-14f, 0x1.74cf52p-14f, 0x1.6f07bep-14f, 0x1.695718p-14f,
    0x1.63bd06p-14f, 0x1.5e393p-14f, 0x1.58cb3ep-14f, 0x1.5372d8p-14f, 0x1.4e2fa8p-14f, 0x1.490158p-14f,
    0x1.43e79ap-14f, 0x1.3ee21cp-14f, 0x1.39f088p-14f, 0x1.351294p-14f, 0x1.3047fp-14f, 0x1.2b9052p-14f,
    0x1.26eb6cp-14f, 0x1.2258f4p-14f, 0x1.1dd8ap-14f, 0x1.196a2cp-14f, 0x1.150d4ap-14f, 0x1.10c1bcp-14f,
    0x1.0c8738p-14f, 0x1.085d7ep-14f, 0x1.044446p-14f, 0x1.003b56p-14f, 0x1.f884dp-15f, 0x1.f0b27ap-15f,
    0x1.e8ff3p-15f, 0x1.e16a74p-15f, 0x1.d9f3dp-15f, 0x1.d29accp-15f, 0x1.cb5eeep-15f, 0x1.c43fc8p-15f,
    0x1.bd3ce4p-15f, 0x1.b655d4p-15f, 0x1.af8a26p-15f, 0x1.a8d974p-15f, 0x1.a2434ep-15f, 0x1.9bc74cp-15f,
    0x1.956506p-15f, 0x1.8f1c16p-15f, 0x1.88ec18p-15f, 0x1.82d4a8p-15f, 0x1.7cd566p-15f, 0x1.76edeep-15f,
    0x1.711de8p-15f, 0x1.6b64f2p-15f, 0x1.65c2b2p-15f, 0x1.6036cep-15f, 0x1.5ac0ecp-15f, 0x1.5560b8p-15f,
    0x1.5015d8p-15f, 0x1.4adffap-15f, 0x1.45beccp-15f, 0x1.40b1f6p-15f, 0x1.3bb92cp-15f, 0x1.36d41ep-15f,
    0x1.32027ep-15f, 0x1.2d43fep-15f, 0x1.28985p-15f, 0x1.23ff2cp-15f, 0x1.1f784ap-15f, 0x1.1b035ep-15f,
    0x1.16a02p-15f, 0x1.124e4ep-15f, 0x1.0e0dap-15f, 0x1.09ddd4p-15f, 0x1.05bea4p-15f, 0x1.01afdp-15f,
    0x1.fb623p-16f, 0x1.f38474p-16f, 0x1.ebc5f2p-16f, 0x1.e4262ap-16f, 0x1.dca4a6p-16f, 0x1.d540ecp-16f,
    0x1.cdfa86p-16f, 0x1.c6d0fep-16f, 0x1.bfc3e4p-16f, 0x1.b8d2c6p-16f, 0x1.b1fd34p-16f, 0x1.ab42c4p-16f,
    0x1.a4a306p-16f, 0x1.9e1d94p-16f, 0x1.97b202p-16f, 0x1.915fecp-16f, 0x1.8b26ecp-16f, 0x1.85069cp-16f,
    0x1.7efeap-16f, 0x1.790e9p-16f, 0x1.733612p-16f, 0x1.6d74cap-16f, 0x1.67ca58p-16f, 0x1.62366p-16f,
    0x1.5cb88ep-16f, 0x1.575086p-16f, 0x1.51fdf4p-16f, 0x1.4cc082p-16f, 0x1.4797dcp-16f, 0x1.4283aep-16f,
    0x1.3d83aap-16f, 0x1.38977ep-16f, 0x1.33bedap-16f, 0x1.2ef972p-16f, 0x1.2a46fap-16f, 0x1.25a728p-16f,
    0x1.2119aep-16f, 0x1.1c9e46p-16f, 0x1.1834a8p-16f, 0x1.13dc9p-16f, 0x1.0f95b2p-16f, 0x1.0b5fcep-16f,
    0x1.073aa2p-16f, 0x1.0325e8p-16f, 0x1.fe42c2p-17f, 0x1.f65998p-17f, 0x1.ee8fd4p-17f, 0x1.e6e4f6p-17f,
    0x1.df588ap-17f, 0x1.d7ea12p-17f, 0x1.d0991ap-17f, 0x1.c9652ap-17f, 0x1.c24ddp-17f, 0x1.bb529cp-17f,
    0x1.b4731cp-17f, 0x1.adaee4p-17f, 0x1.a70588p-17f, 0x1.a0769ap-17f, 0x1.9a01b4p-17f, 0x1.93a66ep-17f,
    0x1.8d6464p-17f, 0x1.873b3p-17f, 0x1.812a7p-17f, 0x1.7b31c2p-17f, 0x1.7550c6p-17f, 0x1.6f872p-17f,
    0x1.69d472p-17f, 0x1.643862p-17f, 0x1.5eb296p-17f, 0x1.5942b4p-17f, 0x1.53e868p-17f, 0x1.4ea358p-17f,
    0x1.497334p-17f, 0x1.4457a6p-17f, 0x1.3f505ep-17f, 0x1.3a5d0cp-17f, 0x1.357d5ep-17f, 0x1.30b10ap-17f,
    0x1.2bf7cp-17f, 0x1.275134p-17f, 0x1.22bd2p-17f, 0x1.1e3b36p-17f, 0x1.19cb3p-17f, 0x1.156cc8p-17f,
    0x1.111fb8p-17f, 0x1.0ce3b6p-17f, 0x1.08b884p-17f, 0x1.049ddep-17f, 0x1.009382p-17f, 0x1.f9325ep-18f,
    0x1.f15d4cp-18f, 0x1.e9a74cp-18f, 0x1.e20feap-18f, 0x1.da96aap-18f, 0x1.d33b12p-18f, 0x1.cbfcacp-18f,
    0x1.c4db0ap-18f, 0x1.bdd5b2p-18f, 0x1.b6ec3ap-18f, 0x1.b01e2ep-18f, 0x1.a96b26p-18f, 0x1.a2d2b4p-18f,
    0x1.9c547p-18f, 0x1.95eff2p-18f, 0x1.8fa4d2p-18f, 0x1.8972acp-18f, 0x1.83591ep-18f, 0x1.7d57c4p-18f,
    0x1.776e44p-18f, 0x1.719c36p-18f, 0x1.6be144p-18f, 0x1.663d1p-18f, 0x1.60af4p-18f, 0x1.5b377cp-18f,
    0x1.55d568p-18f, 0x1.5088b4p-18f, 0x1.4b5108p-18f, 0x1.462e12p-18f, 0x1.411f7ep-18f, 0x1.3c24fep-18f,
    0x1.373e3ep-18f, 0x1.326af2p-18f, 0x1.2daacep-18f, 0x1.28fd84p-18f, 0x1.2462cap-18f, 0x1.1fda58p-18f,
    0x1.1b63ep-18f, 0x1.16ff22p-18f, 0x1.12abd2p-18f, 0x1.0e69acp-18f, 0x1.0a387p-18f, 0x1.0617d4p-18f,
    0x1.02079cp-18f, 0x1.fc0f06p-19f, 0x1.f42e96p-19f, 0x1.ec6d6ap-19f, 0x1.e4cb04p-19f, 0x1.dd46ecp-19f,
    0x1.d5e0a6p-19f, 0x1.ce97cp-19f, 0x1.c76bc4p-19f, 0x1.c05c3ep-19f, 0x1.b968bep-19f, 0x1.b290d6p-19f,
    0x1.abd416p-19f, 0x1.a53212p-19f, 0x1.9eaa62p-19f, 0x1.983c9ep-19f, 0x1.91e85cp-19f, 0x1.8bad3ap-19f,
    0x1.858ad2p-19f, 0x1.7f80c4p-19f, 0x1.798ebp-19f, 0x1.73b43p-19f, 0x1.6df0fp-19f, 0x1.68448cp-19f,
    0x1.62aeaep-19f, 0x1.5d2efap-19f, 0x1.57c51ap-19f, 0x1.5270b6p-19f, 0x1.4d3178p-19f, 0x1.48070ep-19f,
    0x1.42f124p-19f, 0x1.3def6cp-19f, 0x1.39019p-19f, 0x1.342744p-19f, 0x1.2f603ep-19f, 0x1.2aac2ap-19f,
    0x1.260ac2p-19f, 0x1.217bbep-19f, 0x1.1cfecep-19f, 0x1.1893aep-19f, 0x1.143a1ap-19f, 0x1.0ff1c8p-19f,
    0x1.0bba76p-19f, 0x1.0793ep-19f, 0x1.037dc2p-19f, 0x1.feefb8p-20f, 0x1.f703dcp-20f, 0x1.ef377p-20f,
    0x1.e789f6p-20f, 0x1.dffaf8p-20f, 0x1.d889f8p-20f, 0x1.d13682p-20f, 0x1.ca001ep-20f, 0x1.c2e65cp-20f,
    0x1.bbe8c6p-20f, 0x1.b506fp-20f, 0x1.ae406cp-20f, 0x1.a794cap-20f, 0x1.a103a2p-20f, 0x1.9a8c8cp-20f,
    0x1.942f1cp-20f, 0x1.8deafp-20f, 0x1.87bfa6p-20f, 0x1.81acd4p-20f, 0x1.7bb21ep-20f, 0x1.75cf24p-20f,
    0x1.700388p-20f, 0x1.6a4eeap-20f, 0x1.64b0f2p-20f, 0x1.5f2944p-20f, 0x1.59b78cp-20f, 0x1.545b6cp-20f,
    0x1.4f1494p-20f, 0x1.49e2acp-20f, 0x1.44c564p-20f, 0x1.3fbc66p-20f, 0x1.3ac766p-20f, 0x1.35e612p-20f,
    0x1.31181ap-20f, 0x1.2c5d36p-20f, 0x1.27b51ap-20f, 0x1.231f76p-20f, 0x1.1e9c06p-20f, 0x1.1a2a7ep-20f,
    0x1.15ca9ap-20f, 0x1.117c12p-20f, 0x1.0d3ea4p-20f, 0x1.091208p-20f, 0x1.04f5fep-20f, 0x1.00ea42p-20f,
    0x1.f9dd2cp-21f, 0x1.f2057p-21f, 0x1.ea4cd8p-21f, 0x1.e2b2e2p-21f, 0x1.db3718p-21f, 0x1.d3d902p-21f,
    0x1.cc982ap-21f, 0x1.c5741cp-21f, 0x1.be6c64p-21f, 0x1.b78092p-21f, 0x1.b0b03ap-21f, 0x1.a9faecp-21f,
    0x1.a3604p-21f, 0x1.9cdfcap-21f, 0x1.96792p-21f, 0x1.902bdep-21f, 0x1.89f7ap-21f, 0x1.83dcp-21f,
    0x1.7dd8ap-21f, 0x1.77ed1ep-21f, 0x1.721918p-21f, 0x1.6c5c36p-21f, 0x1.66b618p-21f, 0x1.612666p-21f,
    0x1.5bacc8p-21f, 0x1.5648e2p-21f, 0x1.50fa66p-21f, 0x1.4bc0f6p-21f, 0x1.469c42p-21f, 0x1.418bf8p-21f,
    0x1.3c8fc8p-21f, 0x1.37a76p-21f, 0x1.32d272p-21f, 0x1.2e10b2p-21f, 0x1.2961d2p-21f, 0x1.24c58ap-21f,
    0x1.203b8ep-21f, 0x1.1bc398p-21f, 0x1.175d5cp-21f, 0x1.130896p-21f, 0x1.0ec5p-21f, 0x1.0a9256p-21f,
    0x1.067056p-21f, 0x1.025ebep-21f, 0x1.fcba96p-22f, 0x1.f4d77cp-22f, 0x1.ed13bp-22f, 0x1.e56eb6p-22f,
    0x1.dde814p-22f, 0x1.d67f5p-22f, 0x1.cf33f2p-22f, 0x1.c80588p-22f, 0x1.c0f3ap-22f, 0x1.b9fdc6p-22f,
    0x1.b3238cp-22f, 0x1.ac6486p-22f, 0x1.a5c044p-22f, 0x1.9f366p-22f, 0x1.98c66ep-22f, 0x1.92700cp-22f,
    0x1.8c32cep-22f, 0x1.860e54p-22f, 0x1.80023cp-22f, 0x1.7a0e22p-22f, 0x1.7431aap-22f, 0x1.6e6c76p-22f,
    0x1.68be28p-22f, 0x1.632666p-22f, 0x1.5da4d8p-22f, 0x1.583922p-22f, 0x1.52e2f2p-22f, 0x1.4da1eep-22f,
    0x1.4875c6p-22f, 0x1.435e26p-22f, 0x1.3e5abap-22f, 0x1.396b36p-22f, 0x1.348f48p-22f, 0x1.2fc6a2p-22f,
    0x1.2b10fap-22f, 0x1.266e02p-22f, 0x1.21dd7p-22f, 0x1.1d5efep-22f, 0x1.18f262p-22f, 0x1.149754p-22f,
    0x1.104d9p-22f, 0x1.0c14dp-22f, 0x1.07ecd2p-22f, 0x1.03d554p-22f, 0x1.ff9c24p-23f, 0x1.f7ad9cp-23f,
    0x1.efde8ep-23f, 0x1.e82e7ep-23f, 0x1.e09cfp-23f, 0x1.d9296ep-23f, 0x1.d1d37ep-23f, 0x1.ca9aaap-23f,
    0x1.c37e82p-23f, 0x1.bc7e92p-23f, 0x1.b59a6ap-23f, 0x1.aed19cp-23f, 0x1.a823bap-23f, 0x1.a1905ap-23f,
    0x1.9b1714p-23f, 0x1.94b78p-23f, 0x1.8e7136p-23f, 0x1.8843d4p-23f, 0x1.822ef6p-23f, 0x1.7c323cp-23f,
    0x1.764d46p-23f, 0x1.707fb2p-23f, 0x1.6ac928p-23f, 0x1.65294cp-23f, 0x1.5f9fcp-23f, 0x1.5a2c3p-23f,
    0x1.54ce42p-23f, 0x1.4f85a2p-23f, 0x1.4a51fap-23f, 0x1.4532f6p-23f, 0x1.402846p-23f, 0x1.3b319ap-23f,
    0x1.364eap-23f, 0x1.317f0ap-23f, 0x1.2cc28ep-23f, 0x1.2818dcp-23f, 0x1.2381aep-23f, 0x1.1efcb6p-23f,
    0x1.1a89bp-23f, 0x1.162852p-23f, 0x1.11d856p-23f, 0x1.0d9978p-23f, 0x1.096b74p-23f, 0x1.054e06p-23f,
    0x1.0140eep-23f, 0x1.fa87d4p-24f, 0x1.f2ad74p-24f, 0x1.eaf24p-24f, 0x1.e355bap-24f,
};


static inline float logadd(float a, float b)
{
    float m = a > b ? a : b, d = a > b ? a - b : b - a;
    if (!(d < 16.0f))   /* (also NaN: both -inf, the sum is -inf) */
        return m;
    float f = d * 64.0f;
    int i = (int)f;
    return m + lut[i] + (f - i) * (lut[i + 1] - lut[i]);
}


/* blank or digit at frame t, or space as well with HW_MAX_CLASSES classes (HW_SPACE_CLASS follows the digits) */
static float prefix_logprob(const float *lp, int classes, int frames, int t)
{
    float p = lp[t];
    for (int c = HW_FIRST_DIGIT; c < classes; c++)
        p = logadd(p, lp[(size_t)c * frames + t]);
    return p;
}


size_t hw_decoder_work_size(const hw_trie *trie)
{
    return 2 * (size_t)trie->nodes * sizeof(float);
}


/*
 * Every node n carries two CTC states: L (its letter) and B (a blank after its
 * letter); the root carries the prefix state P (blank or digit, looping).
 * L_n is entered from L_n, B_parent, L_parent if its letter differs, and P if
 * the parent is the root. The score of a word ending at node n is
 * logadd(L_n, B_n) at the last frame.
 */
void hw_word_scores(const hw_trie *trie, const float *lp, int frames, float beam, void *work, float *out)
{
    hw_word_scores_classes(trie, lp, HW_NUM_CLASSES, frames, beam, work, out);
}


/* Levels of the trie (nodes of one length, in increasing order, a parent before its children, the prefixes sorted
 * within a level: the parents of a level never decrease). The nodes are split in two parts by their first letter: a
 * level's nodes whose first letter comes before the cut letter are the run [start, cut) of the level. A part reads
 * and writes only its own nodes (and the root's state P, read only), so the states are updated in place, each part
 * from its last node down: a node reads its own state and its parent's, which comes before it and is written later. */
#define HW_TRIE_LEVELS 32

typedef struct {
    int levels, start[HW_TRIE_LEVELS + 1], cut[HW_TRIE_LEVELS];
} trie_split;

/* the levels and the cut that best balances the two parts; 0, or -1 if the trie is not ordered as above */
static int trie_halves(const hw_trie *trie, trie_split *s)
{
    const int N = trie->nodes;
    const int32_t *parent = trie->parent;
    int lv = 0;
    s->start[0] = 1;
    for (int n = 1; n < N; n++) {
        /* a node whose parent lies in the current level starts the next level */
        if (parent[n] >= s->start[lv]) {
            if (++lv >= HW_TRIE_LEVELS)
                return -1;
            s->start[lv] = n;
        }
        const int prev = lv > 0 ? s->start[lv - 1] : 0;
        if (parent[n] < prev || (n > s->start[lv] && parent[n] < parent[n - 1]))
            return -1;
    }
    s->levels = N > 1 ? lv + 1 : 0;
    s->start[s->levels] = N;
    if (s->levels == 0)
        return 0;
    /* first-level node r (1 + r) as the cut: nodes of part 0 = the first letters before it; best balance */
    const int roots = s->start[1] - 1;
    int best_r = roots / 2, best_d = N;
    for (int r = 0; r <= roots; r++) {
        int c = 1 + r, size = r;
        for (int k = 1; k < s->levels; k++) {
            int m = s->start[k];
            while (m < s->start[k + 1] && parent[m] < c)
                m++;
            size += m - s->start[k];
            c = m;
        }
        const int d = 2 * size - (N - 1) < 0 ? (N - 1) - 2 * size : 2 * size - (N - 1);
        if (d < best_d)
            best_d = d, best_r = r;
    }
    int c = 1 + best_r;
    s->cut[0] = c;
    for (int k = 1; k < s->levels; k++) {
        int m = s->start[k];
        while (m < s->start[k + 1] && parent[m] < c)
            m++;
        s->cut[k] = c = m;
    }
    return 0;
}


/* one frame of hw_word_scores_classes for the nodes of one part (hw_halves), in place, last node first; the largest
 * value of each part, from -infinity */
typedef struct {
    const int32_t *parent; const int16_t *letter; const float *lp; const trie_split *s; int frames, t;
    float blank, P, floor; float *L, *B; float best[2];
} decode_job;

static void decode_part(void *ctx, int part)
{
    decode_job *j = ctx;
    const int32_t *parent = j->parent;
    const int16_t *letter = j->letter;
    const float P = j->P, floor = j->floor, blank = j->blank;
    float *L = j->L, *B = j->B, best = -INFINITY;
    for (int k = j->s->levels - 1; k >= 0; k--) {
        const int n0 = part ? j->s->cut[k] : j->s->start[k], n1 = part ? j->s->start[k + 1] : j->s->cut[k];
        for (int n = n1 - 1; n >= n0; n--) {
            const int p = parent[n], l = letter[n];
            const float Ln = L[n], Bn = B[n];
            if (Ln < floor && Bn < floor && (p == 0 ? P < floor : (L[p] < floor && B[p] < floor))) {
                L[n] = B[n] = NEG;
                continue;
            }
            float v = Ln;
            if (p == 0)
                v = logadd(v, P);
            else {
                v = logadd(v, B[p]);
                if (letter[p] != l)
                    v = logadd(v, L[p]);
            }
            const float l2 = v + j->lp[(size_t)l * j->frames + j->t], b2 = logadd(Bn, Ln) + blank;
            L[n] = l2, B[n] = b2;
            best = l2 > best ? l2 : best;
            best = b2 > best ? b2 : best;
        }
    }
    j->best[part] = best;
}

void hw_word_scores_classes(const hw_trie *trie, const float *lp, int classes, int frames, float beam, void *work,
                            float *out)
{
    const int N = trie->nodes;
    const int32_t *parent = trie->parent;
    const int16_t *letter = trie->letter;
    float *L = work, *B = L + N;
    trie_split s;
    if (trie_halves(trie, &s) != 0) {
        for (int m = 0; m < trie->words; m++)
            out[m] = NAN;
        return;
    }

    float P = prefix_logprob(lp, classes, frames, 0);
    L[0] = B[0] = NEG;
    float best = P;
    for (int n = 1; n < N; n++) {
        L[n] = parent[n] == 0 ? lp[(size_t)letter[n] * frames] : NEG;
        B[n] = NEG;
        best = L[n] > best ? L[n] : best;
    }
    decode_job j = {parent, letter, lp, &s, frames, 0, 0, 0, 0, L, B, {0, 0}};
    for (int t = 1; t < frames; t++) {
        const float blank = lp[t], pref = prefix_logprob(lp, classes, frames, t);
        /* the nodes in two parts; the largest value as by one loop from P + pref: the maximum of the values that
           are not NaN (only best - beam is used, the same for +0 and -0) */
        j.t = t, j.blank = blank, j.P = P, j.floor = beam > 0.0f ? best - beam : NEG;
        hw_halves(decode_part, &j);
        float next_best = P + pref;
        for (int h = 0; h < 2; h++)
            next_best = j.best[h] > next_best ? j.best[h] : next_best;
        best = next_best;
        P += pref;
    }
    for (int m = 0; m < trie->words; m++) {
        const int n = trie->word_end[m];
        out[m] = logadd(L[n], B[n]);
    }
}


/* ---------- word detector ---------- */

/* Layers of the detector: input a (-1: the image), input b upsampled by 2 and
 * concatenated after a (-1: none), 2x2 max pooling after the convolution.
 * Encoder e1-e8, decoder d4-d1; the output layer reads d1. */
static const struct { int8_t a, b, pool; } DET_LAYERS[HW_DETECTOR_LAYERS] = {
    {-1, -1, 1}, {0, -1, 1}, {1, -1, 1}, {2, -1, 1}, {3, -1, 0}, {4, -1, 0},
    {5, -1, 1}, {6, -1, 0}, {5, 7, 0}, {2, 8, 0}, {1, 9, 0}, {0, 10, 0},
};


/* Rows of a layer computed at once: the convolution of a band of rows sees the row above and the row below it (computed
 * with it, then left out), so that every output is the one of the whole layer, bit for bit; the accumulators and the
 * concatenation only hold a band. 0: each layer at once. A build with little memory (the ESP32-P4) sets a band: the
 * work of the Haller-2 detector goes from 10.1 MB to 3.7 MB with 32 rows, for about 6 % more convolutions. Even (2x2
 * pooling). */
#ifndef HW_DETECTOR_BAND_ROWS
#define HW_DETECTOR_BAND_ROWS 0
#endif

/* the rows [y0, y1) of a band of a layer of h rows, and the rows [ya, yb) given to its convolution */
static int band_rows(int h)
{
    return HW_DETECTOR_BAND_ROWS > 0 && HW_DETECTOR_BAND_ROWS < h ? HW_DETECTOR_BAND_ROWS : h;
}

/* rows given to the convolution of a band: one more above and below inside the layer (the zero padding of its
   borders is the one of the layer) */
static int band_rows_in(int h)
{
    const int b = band_rows(h);
    return b < h ? (b + 2 < h ? b + 2 : h) : h;
}

/* sizes (rows, columns) of the layer outputs; offsets in elements of the work
 * arrays: int32 accumulators (one band), padded input, layer outputs, concatenation (one band) */
typedef struct {
    int h[HW_DETECTOR_LAYERS], w[HW_DETECTOR_LAYERS];
    size_t out[HW_DETECTOR_LAYERS], acc, input, cat, act;
} det_layout;


/* channels of an activation of the detector: padded to a multiple of 8 with zeros on the PIE path */
#if defined(HW_SIMD_PIE)
#define DET_PAD(c) (((c) + 7) & ~7)
#else
#define DET_PAD(c) (c)
#endif

static void detector_layout(const hw_detector *net, det_layout *l)
{
    size_t acc = (size_t)band_rows(HW_DETECTOR_HEIGHT) * HW_DETECTOR_WIDTH * net->channels[0], act = 0, cat = 0;
    for (int i = 0; i < HW_DETECTOR_LAYERS; i++) {
        const int a = DET_LAYERS[i].a, b = DET_LAYERS[i].b;
        const int hi = a < 0 ? HW_DETECTOR_HEIGHT : l->h[a], wi = a < 0 ? HW_DETECTOR_WIDTH : l->w[a];
        const int p = DET_LAYERS[i].pool ? 2 : 1;
        l->h[i] = hi / p;
        l->w[i] = wi / p;
        const int rows = a < 0 ? band_rows(hi) : band_rows_in(hi);
        acc = max_size(acc, (size_t)rows * wi * net->channels[i]);
        if (b >= 0)
            cat = max_size(cat, (size_t)rows * wi * (DET_PAD(net->channels[a]) + DET_PAD(net->channels[b])));
        l->out[i] = act;
        act += ((size_t)l->h[i] * l->w[i] * DET_PAD(net->channels[i]) + 1) / 2 * 2;
    }
    const int last = HW_DETECTOR_LAYERS - 1;
    l->acc = max_size(acc, (size_t)band_rows_in(l->h[last]) * l->w[last] * HW_DETECTOR_OUTPUTS);
#if defined(HW_SIMD_PIE)
    l->acc = 0;   /* every layer fused with its pooling: no accumulators */
#endif
    l->input = (size_t)(HW_DETECTOR_HEIGHT + 2) * (HW_DETECTOR_WIDTH + 2);
    l->cat = (cat + 1) / 2 * 2;
    l->act = act;
}


size_t hw_detector_work_size(const hw_detector *net)
{
    det_layout l;
    detector_layout(net, &l);
    return l.acc * sizeof(int32_t) + (l.input + l.act + l.cat) * sizeof(int16_t);
}


/* Copies rows [y0, y1) of tensor t (h/up x w/up x c, nearest upsampling by up = 1 or 2) into
 * channels [offset, offset + c) of out ((y1 - y0) x w x C) */
static void gather(const int16_t *t, int c, int up, int y0, int y1, int w, int C, int offset, int16_t *out)
{
    const int wt = w / up;
    for (int y = y0; y < y1; y++)
        for (int x = 0; x < w; x++)
            memcpy(out + ((size_t)(y - y0) * w + x) * C + offset, t + ((size_t)(y / up) * wt + x / up) * c,
                   (size_t)c * sizeof(int16_t));
}


#if defined(HW_SIMD_PIE)
/* PIE: the weights of layers 1-11 and of the output layer by blocks of 8 outputs, input channels padded with zeros as
 * the activations: [O8 / 8][3][3][Cp][8] (O8: O rounded up to a multiple of 8, the weights of the outputs from O on
 * are 0; Cp = DET_PAD(ca) + DET_PAD(cb) for a concatenation of ca and cb channels), so that 8 outputs are computed at
 * once (Q8_MACS); wp[i] points to those of layer i (int16), the output layer follows layer 11, and 24 int16 of room
 * follow it (Q8_MACS reads 48 bytes past the weights). Returns the number of int16. */
static size_t pad_layer(const int16_t *w, int O, int ca, int cb, int16_t *out)
{
    const int C = ca + cb, pa = DET_PAD(ca), Cp = pa + DET_PAD(cb), O8 = DET_PAD(O);
    if (out) {
        memset(out, 0, (size_t)O8 * 9 * Cp * sizeof(int16_t));
        for (int o = 0; o < O; o++)
            for (int t = 0; t < 9; t++) {
                const int16_t *src = w + ((size_t)o * 9 + t) * C;
                int16_t *dst = out + (((size_t)(o / 8) * 9 + t) * Cp) * 8 + o % 8;
                for (int c = 0; c < ca; c++)
                    dst[(size_t)c * 8] = src[c];
                for (int c = 0; c < cb; c++)
                    dst[(size_t)(pa + c) * 8] = src[ca + c];
            }
    }
    return (size_t)O8 * 9 * Cp;
}

/* input channels of layer i (before the concatenation) */
static void layer_inputs(const hw_detector *net, int i, int *ca, int *cb)
{
    const int a = DET_LAYERS[i].a, b = DET_LAYERS[i].b;
    *ca = a < 0 ? 1 : net->channels[a];
    *cb = b < 0 ? 0 : net->channels[b];
}

static size_t detector_pad(hw_detector *net, int16_t *out)
{
    size_t n = 0;
    for (int i = 1; i < HW_DETECTOR_LAYERS; i++) {
        int ca, cb;
        layer_inputs(net, i, &ca, &cb);
        if (out)
            net->wp[i] = (const uint32_t *)(out + n);
        n += pad_layer(net->w[i], net->channels[i], ca, cb, out ? out + n : NULL);
    }
    n += pad_layer(net->wo, HW_DETECTOR_OUTPUTS, net->channels[HW_DETECTOR_LAYERS - 1], 0, out ? out + n : NULL);
    if (out)
        memset(out + n, 0, 24 * sizeof(int16_t));
    return n + 24;
}

size_t hw_detector_pack_size(const hw_detector *net)
{
    return detector_pad((hw_detector *)net, NULL) * sizeof(int16_t);
}


void hw_detector_pack(hw_detector *net, void *buf)
{
    net->wp[0] = NULL;
    detector_pad(net, buf);
}


#if defined(HW_PIE_PACKS)
/* the copy of hw_detector_pack already written in `buf` (see hw_network_pack_attach): every layer but the first, then
 * the output layer, whose plain weights are set to NULL */
void hw_detector_pack_attach(hw_detector *net, const void *buf)
{
    const int16_t *in = buf;
    size_t n = 0;
    net->wp[0] = NULL;
    for (int i = 1; i < HW_DETECTOR_LAYERS; i++) {
        int ca, cb;
        layer_inputs(net, i, &ca, &cb);
        net->wp[i] = (const uint32_t *)(in + n);
        n += pad_layer(NULL, net->channels[i], ca, cb, NULL);
        net->w[i] = NULL;
    }
    net->wo = NULL;
}
#endif


/* the copy of a band of a concatenation, rows in two halves (hw_halves): rows [ya, yb) of a (ca channels) and of b
 * (cb channels, upsampled by 2) into cat */
typedef struct { const int16_t *a, *b; int ca, cb, ya, yb, w; int16_t *cat; } gather_job;

static void gather_part(void *ctx, int part)
{
    const gather_job *g = ctx;
    const int mid = g->ya + (g->yb - g->ya) / 2, y0 = part ? mid : g->ya, y1 = part ? g->yb : mid;
    int16_t *out = g->cat + (size_t)(y0 - g->ya) * g->w * (g->ca + g->cb);
    gather(g->a, g->ca, 1, y0, y1, g->w, g->ca + g->cb, 0, out);
    gather(g->b, g->cb, 2, y0, y1, g->w, g->ca + g->cb, g->ca, out);
}

/* the detector on the PIE path: every layer fused with its pooling; a concatenation by bands of rows (its copy holds a
 * band and the row above and below it, only the rows of the band are computed) */
static void detector_maps_pie(const hw_detector *net, const det_layout *l, const int16_t *input, int16_t *act,
                              int16_t *cat, float *out)
{
    const int HI = HW_DETECTOR_HEIGHT, WI = HW_DETECTOR_WIDTH;
    pie_setup();
    for (int i = 0; i < HW_DETECTOR_LAYERS; i++) {
        const int a = DET_LAYERS[i].a, b = DET_LAYERS[i].b, p = DET_LAYERS[i].pool ? 2 : 1;
        const int O = net->channels[i], Op = DET_PAD(O);
        int16_t *o = act + l->out[i];
        if (a < 0) {
            const fused_job j = {input, HI, WI, 1, 0, net->w[i], net->b[i], O, Op, p, p, net->m[i], o, NULL, NULL,
                                 NULL, 1, 0, HI / p};
            fused_run(&j);
            continue;
        }
        const int16_t *w16 = (const int16_t *)net->wp[i];
        const int h = l->h[a], w = l->w[a], ca = DET_PAD(net->channels[a]);
        if (b < 0) {
            const fused_job j = {act + l->out[a], h, w, ca, 0, w16, net->b[i], O, Op, p, p, net->m[i], o, NULL, NULL,
                                 NULL, 0, 0, h / p, 1};
            fused_run(&j);
            continue;
        }
        const int cb = DET_PAD(net->channels[b]);
        for (int y0 = 0, n = band_rows(h); y0 < h; y0 += n) {
            const int y1 = y0 + n < h ? y0 + n : h;
            const int ya = y0 > 0 ? y0 - 1 : 0, yb = y1 < h ? y1 + 1 : h;
            gather_job g = {act + l->out[a], act + l->out[b], ca, cb, ya, yb, w, cat};
            hw_halves(gather_part, &g);
            const fused_job j = {cat, h, w, ca + cb, ya, w16, net->b[i], O, Op, p, p, net->m[i], o, NULL, NULL, NULL,
                                 0, y0 / p, y1 / p, 1};
            fused_run(&j);
        }
    }
    /* output layer: accumulator * scale + bias, maps channel-major */
    const int last = HW_DETECTOR_LAYERS - 1, h = l->h[last], w = l->w[last];
    int ca, cb;
    layer_inputs(net, last, &ca, &cb);
    const int16_t *wo = (const int16_t *)net->wp[last] + (size_t)DET_PAD(net->channels[last]) * 9 * (DET_PAD(ca) + DET_PAD(cb));
    static const int32_t zero[HW_DETECTOR_OUTPUTS];
    const fused_job j = {act + l->out[last], h, w, DET_PAD(net->channels[last]), 0, wo, zero, HW_DETECTOR_OUTPUTS,
                         HW_DETECTOR_OUTPUTS, 1, 1, NULL, NULL, net->so, net->bo, out, 0, 0, h, 1};
    fused_run(&j);
}
#else
/* Input channels of layer i of the detector (0 for the first layer); 0 also
 * when the layer is not packed (x86 vector path, or sizes that do not fit). */
static int detector_packable_inputs(const hw_detector *net, int i)
{
#if defined(HW_SIMD) || defined(HW_UNPACKED)
    (void)net; (void)i;
    return 0;
#else
    const int a = DET_LAYERS[i].a, b = DET_LAYERS[i].b;
    if (a < 0)
        return 0;
    const int C = net->channels[a] + (b >= 0 ? net->channels[b] : 0);
    return net->channels[i] % 4 == 0 && C % 4 == 0 ? C : 0;
#endif
}


size_t hw_detector_pack_size(const hw_detector *net)
{
    size_t n = 0;
    for (int i = 0; i < HW_DETECTOR_LAYERS; i++) {
        const int C = detector_packable_inputs(net, i);
        if (C)
            n += pack_layer(net->w[i], net->channels[i], C, 9, NULL);
    }
    return n * sizeof(uint32_t);
}


void hw_detector_pack(hw_detector *net, void *buf)
{
    uint32_t *out = buf;
    for (int i = 0; i < HW_DETECTOR_LAYERS; i++) {
        const int C = detector_packable_inputs(net, i);
        net->wp[i] = C ? out : NULL;
        if (C)
            out += pack_layer(net->w[i], net->channels[i], C, 9, out);
    }
}


#endif


void hw_detector_maps(const hw_detector *net, const uint8_t *img, void *work, float *out)
{
#if defined(HW8_BENCH)
    if (hw8_bench_detector_maps(img, HW_DETECTOR_HEIGHT, HW_DETECTOR_WIDTH, out))
        return;
#endif
    det_layout l;
    detector_layout(net, &l);
    int32_t *acc = work;
    int16_t *input = (int16_t *)(acc + l.acc), *act = input + l.input, *cat = act + l.act;
    const int HI = HW_DETECTOR_HEIGHT, WI = HW_DETECTOR_WIDTH;

    /* input zero-padded, 0-255 -> 0-2040 */
    memset(input, 0, sizeof(int16_t) * l.input);
    for (int y = 0; y < HI; y++)
        for (int x = 0; x < WI; x++)
            input[(y + 1) * (WI + 2) + x + 1] = (int16_t)(img[y * WI + x] << 3);

#if defined(HW_SIMD_PIE)
    detector_maps_pie(net, &l, input, act, cat, out);
    (void)acc;
    return;
#endif
    for (int i = 0; i < HW_DETECTOR_LAYERS; i++) {
        const int a = DET_LAYERS[i].a, b = DET_LAYERS[i].b, p = DET_LAYERS[i].pool ? 2 : 1;
        const int O = net->channels[i];
        if (a < 0) {
            /* the input is padded: a band of rows reads its neighbours there */
            for (int y0 = 0, n = band_rows(HI); y0 < HI; y0 += n) {
                const int y1 = y0 + n < HI ? y0 + n : HI;
                conv_first(input + (size_t)y0 * (WI + 2), y1 - y0, WI, net->w[i], net->b[i], O, acc);
                pool(acc, y1 - y0, WI, O, p, p, net->m[i], act + l.out[i] + (size_t)(y0 / p) * (WI / p) * O);
            }
            continue;
        }
        const int h = l.h[a], w = l.w[a];
        for (int y0 = 0, n = band_rows(h); y0 < h; y0 += n) {
            const int y1 = y0 + n < h ? y0 + n : h;
            const int ya = y0 > 0 ? y0 - 1 : 0, yb = y1 < h ? y1 + 1 : h;   /* rows given to the convolution */
            int C = net->channels[a];
            const int16_t *in = act + l.out[a] + (size_t)ya * w * C;
            if (b >= 0) {
                gather(act + l.out[a], net->channels[a], 1, ya, yb, w, C + net->channels[b], 0, cat);
                gather(act + l.out[b], net->channels[b], 2, ya, yb, w, C + net->channels[b], C, cat);
                C += net->channels[b];
                in = cat;
            }
#if defined(HW_SIMD)
            conv(in, yb - ya, w, C, net->w[i], net->b[i], O, acc);
#else
            if (net->wp[i])
                conv_packed(in, yb - ya, w, C, net->wp[i], net->b[i], O, acc);
            else
                conv(in, yb - ya, w, C, net->w[i], net->b[i], O, acc);
#endif
            pool(acc + (size_t)(y0 - ya) * w * O, y1 - y0, w, O, p, p, net->m[i],
                 act + l.out[i] + (size_t)(y0 / p) * (w / p) * O);
        }
    }

    /* output layer: accumulator * scale + bias, maps channel-major */
    const int last = HW_DETECTOR_LAYERS - 1, h = l.h[last], w = l.w[last];
    static const int32_t zero[HW_DETECTOR_OUTPUTS];
    for (int y0 = 0, n = band_rows(h); y0 < h; y0 += n) {
        const int y1 = y0 + n < h ? y0 + n : h;
        const int ya = y0 > 0 ? y0 - 1 : 0, yb = y1 < h ? y1 + 1 : h;
        const int C = net->channels[last];
        conv(act + l.out[last] + (size_t)ya * w * C, yb - ya, w, C, net->wo, zero, HW_DETECTOR_OUTPUTS, acc);
        const int32_t *band = acc + (size_t)(y0 - ya) * w * HW_DETECTOR_OUTPUTS;
        for (int o = 0; o < HW_DETECTOR_OUTPUTS; o++)
            for (int i = 0; i < (y1 - y0) * w; i++)
                out[(size_t)o * h * w + (size_t)y0 * w + i] =
                    (float)band[(size_t)i * HW_DETECTOR_OUTPUTS + o] * net->so[o] + net->bo[o];
    }
}


int hw_components(const uint8_t *mask, int h, int w, int32_t *labels, int32_t *work)
{
    int n = 0;
    memset(labels, 0, (size_t)h * w * sizeof(int32_t));
    for (int i = 0; i < h * w; i++) {
        if (!mask[i] || labels[i])
            continue;
        int top = 0;
        labels[i] = ++n;
        work[top++] = i;
        while (top > 0) {
            const int j = work[--top], y = j / w, x = j % w;
            for (int dy = -1; dy <= 1; dy++) {
                if (y + dy < 0 || y + dy >= h)
                    continue;
                for (int dx = -1; dx <= 1; dx++) {
                    const int k = j + dy * w + dx;
                    if (x + dx >= 0 && x + dx < w && mask[k] && !labels[k]) {
                        labels[k] = n;
                        work[top++] = k;
                    }
                }
            }
        }
    }
    return n;
}


/* ---------- CTC lattice of a fingerprint line ---------- */

/* numpy's pairwise sum of 16 contiguous floats (8 partial sums, then a tree) */
static float sum16(const float *a)
{
    float r[8];
    for (int i = 0; i < 8; i++)
        r[i] = a[i];
    for (int i = 0; i < 8; i++)
        r[i] += a[8 + i];
    return ((r[0] + r[1]) + (r[2] + r[3])) + ((r[4] + r[5]) + (r[6] + r[7]));
}


typedef struct {
    const float *mask, *digits, *first; int count, batch, length, pass; float *enter, *sums, *h_on, *h_off;
    float scale, largest[2];
} lattice_job;

static void lattice_part(void *ctx, int part)
{
    lattice_job *J = ctx;
    const int batch = J->batch, length = J->length, pairs = J->count * batch;
    /* the cells s = q * length + j (pair q, position j) in two halves of equal size, whatever the number of pairs */
    const size_t cells = (size_t)pairs * length, half = cells / 2, s0 = part ? half : 0, s1 = part ? cells : half;
    float *h_on = J->h_on, *h_off = J->h_off, *sums = J->sums, *enter = J->enter;
    const float *digits = J->digits;
    int q = (int)(s0 / (size_t)length), j = (int)(s0 % (size_t)length);
    if (J->pass == 0) {
        for (size_t s = s0; s < s1; s++) {
            if (j < length - 1)
                sums[s] = sum16(h_on + s * 16) + sum16(h_off + s * 16);
            if (++j == length)
                j = 0, q++;
        }
    } else if (J->pass == 1) {
        int k = q / batch, b = q % batch;
        for (size_t s = s0; s < s1; s++) {
            const float *m = J->mask + ((size_t)b * length + j) * 16;
            for (int c = 0; c < 16; c++) {
                const float e = j == 0 ? digits[c] * m[c] * J->first[k * 16 + c]
                                        : digits[c] * m[c] * hw_lattice_floor(sums[s - 1] - h_on[(s - 1) * 16 + c]);
                enter[s * 16 + c] = e;
            }
            if (++j == length) {
                j = 0;
                if (++b == batch)
                    b = 0, k++;
            }
        }
    } else if (J->pass == 2) {
        const float blank = J->scale;   /* (the blank probability of the frame, given in scale for this pass) */
        float largest = -INFINITY;
        int b = q % batch;
        for (size_t s = s0; s < s1; s++) {
            const float *m = J->mask + ((size_t)b * length + j) * 16;
            for (int c = 0; c < 16; c++) {
                const float on = h_on[s * 16 + c], off = h_off[s * 16 + c];
                h_on[s * 16 + c] = enter[s * 16 + c] + digits[c] * m[c] * on;
                h_off[s * 16 + c] = blank * (on + off);
            }
            if (++j == length) {
                j = 0;
                if (++b == batch)
                    b = 0;
            }
        }
        for (size_t x = s0 * 16; x < s1 * 16; x++) {
            largest = h_on[x] > largest ? h_on[x] : largest;
            largest = h_off[x] > largest ? h_off[x] : largest;
        }
        /* NaN left out, as by the comparisons of the scale; the largest positive value of the two halves (the scale
           is used when it is positive only) does not depend on where the halves part */
        J->largest[part] = largest;
    } else {
        for (size_t x = s0 * 16; x < s1 * 16; x++) {
            h_on[x] = hw_lattice_floor(h_on[x] / J->scale);
            h_off[x] = hw_lattice_floor(h_off[x] / J->scale);
        }
    }
}

void hw_fp_lattice(const float *p, int classes, int frames, const float *mask, int batch, int length,
                   int count, int longest, const int32_t *labels, const float *valid, const float *differs,
                   const int32_t *last, const uint8_t *same_as_last, const int32_t *hex_classes,
                   float *start, float *q_on, float *q_off, float *h_on, float *h_off, double *log_scale,
                   float *entering, double *scales, float *work)
{
    const int cell = batch * length * 16;           /* digit states of one prefix */
    float *enter = work;                           /* count x batch x length x 16 */
    float *first = enter + (size_t)count * cell;   /* count x 16 */
    float *sums = first + count * 16;              /* count x batch x length */
    float *qn = sums + (size_t)count * batch * length;   /* count x longest */
    float digits[16];
    lattice_job J = {mask, digits, first, count, batch, length, 0, enter, sums, h_on, h_off, 0, {0, 0}};
    (void)classes;
    for (int t = 0; t < frames; t++) {
        const float blank = p[t];
        for (int c = 0; c < 16; c++)
            digits[c] = p[(size_t)hex_classes[c] * frames + t];
        for (int k = 0; k < count; k++) {
            const int l = last[k] < 0 ? 0 : last[k];
            for (int c = 0; c < 16; c++)
                first[k * 16 + c] = last[k] < 0 ? start[k]
                    : q_off[k * longest + l] + (same_as_last[k * 16 + c] ? (float)0 : q_on[k * longest + l]);
        }
        J.pass = 0;
        hw_halves(lattice_part, &J);
        J.pass = 1;
        hw_halves(lattice_part, &J);
        J.pass = 2;
        J.scale = blank;
        hw_halves(lattice_part, &J);
        for (int k = 0; k < count; k++)
            for (int i = 0; i < longest; i++) {
                const float before = i == 0 ? start[k] : q_off[k * longest + i - 1];
                const float previous = (i == 0 ? (float)0 : q_on[k * longest + i - 1]) * differs[k * longest + i];
                qn[k * longest + i] = p[(size_t)labels[k * longest + i] * frames + t]
                    * (q_on[k * longest + i] + before + previous) * valid[k * longest + i];
            }
        for (int k = 0; k < count; k++)
            for (int i = 0; i < longest; i++) {
                q_off[k * longest + i] = blank * (q_on[k * longest + i] + q_off[k * longest + i]);
                q_on[k * longest + i] = qn[k * longest + i];
            }
        for (int k = 0; k < count; k++)
            start[k] = start[k] * blank;
        if (entering) {
            float *out = entering + (size_t)t * cell;
            for (int x = 0; x < cell; x++) {
                float v = enter[x];
                for (int k = 1; k < count; k++)
                    v += enter[(size_t)k * cell + x];
                out[x] = hw_lattice_floor(v);
            }
        }
        float scale = start[0];
        for (int k = 1; k < count; k++)
            scale = start[k] > scale ? start[k] : scale;
        for (int x = 0; x < count * longest; x++) {
            scale = q_on[x] > scale ? q_on[x] : scale;
            scale = q_off[x] > scale ? q_off[x] : scale;
        }
        for (int h = 0; h < 2; h++)
            scale = J.largest[h] > scale ? J.largest[h] : scale;
        const double previous_scale = *log_scale;
        if (scale <= 0) {
            *log_scale = -INFINITY;
            if (scales)
                scales[t] = -INFINITY;
            continue;
        }
        for (int k = 0; k < count; k++)
            start[k] = hw_lattice_floor(start[k] / scale);
        for (int x = 0; x < count * longest; x++) {
            q_on[x] = hw_lattice_floor(q_on[x] / scale);
            q_off[x] = hw_lattice_floor(q_off[x] / scale);
        }
        J.pass = 3;
        J.scale = scale;
        hw_halves(lattice_part, &J);
        *log_scale += hw_log((double)scale);   /* correctly rounded, as the log of glibc 2.28 on the Pi */
        if (scales)
            scales[t] = previous_scale;
    }
}


/* ---------- seed analysis ---------- */

/* SHA-256 (FIPS 180-4) of a short message, first byte of the digest only */
static const uint32_t SHA_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static inline uint32_t rotr(uint32_t x, int n)
{
    return (x >> n) | (x << (32 - n));
}

static void sha256_block(uint32_t *s, const uint8_t *b)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)b[4 * i] << 24 | (uint32_t)b[4 * i + 1] << 16 | (uint32_t)b[4 * i + 2] << 8 | b[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s[0], bb = s[1], c = s[2], d = s[3], e = s[4], f = s[5], g = s[6], h = s[7];
    for (int i = 0; i < 64; i++) {
        const uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + SHA_K[i] + w[i];
        const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & bb) ^ (a & c) ^ (bb & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = bb; bb = a; a = t1 + t2;
    }
    s[0] += a; s[1] += bb; s[2] += c; s[3] += d; s[4] += e; s[5] += f; s[6] += g; s[7] += h;
}

/* first byte of SHA-256 of len bytes (len <= 55: one block) */
static uint8_t sha256_first_byte(const uint8_t *m, int len)
{
    uint32_t s[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t b[64];
    memset(b, 0, sizeof b);
    memcpy(b, m, (size_t)len);
    b[len] = 0x80;
    const uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++)
        b[63 - i] = (uint8_t)(bits >> (8 * i));
    sha256_block(s, b);
    return (uint8_t)(s[0] >> 24);
}

/* BIP39 checksum of n word indices (n = 12, 15, 18, 21 or 24) */
static int checksum_ok(const int32_t *index, int n)
{
    uint8_t bytes[33];
    memset(bytes, 0, sizeof bytes);
    for (int i = 0; i < n; i++)
        for (int j = 0; j < 11; j++)
            if (index[i] >> (10 - j) & 1) {
                const int bit = i * 11 + j;
                bytes[bit / 8] |= (uint8_t)(0x80 >> (bit % 8));
            }
    const int cs = n / 3, entropy = n * 4 / 3;   /* checksum bits, entropy bytes */
    const int written = (bytes[entropy] >> (8 - cs)) & ((1 << cs) - 1);
    return written == sha256_first_byte(bytes, entropy) >> (8 - cs);
}

/* BIP39 checksum of n word indices (below 2048), n = 3 to 24 by 3: 1 if valid, 0 if not, -1 for another n */
int hw_bip39_checksum_ok(const int32_t *index, int n)
{
    if (n < 3 || n > 24 || n % 3)
        return -1;
    return checksum_ok(index, n);
}

typedef struct {
    double logp;
    int32_t parent, option;
} beam_entry;

/* a beam entry once its level is kept: its parent in the previous level and its reading, the log-probability of
   the last two levels only (the sums of a level are read by the next one alone, those of the last one at the end) */
typedef struct {
    int16_t parent, option;   /* width and stride at most 32,767 (hw_analysis_run) */
} beam_link;

size_t hw_seed_beam_work_size(int positions, int stride, int width)
{
    /* candidates and merge buffer (width x stride entries each), log-probabilities of two levels (2 x width),
       links of every level (positions x width), words of one seed; the doubles come before the 4-byte links so
       that they stay 8-byte aligned whatever positions x width is */
    return 2 * (size_t)width * stride * sizeof(beam_entry) + 2 * (size_t)width * sizeof(double)
        + (size_t)positions * width * sizeof(beam_link) + (size_t)positions * sizeof(int32_t);
}

/* stable sort by decreasing logp (bottom-up merge sort, tmp of n entries) */
static void sort_desc(beam_entry *a, beam_entry *tmp, int n)
{
    for (int run = 1; run < n; run *= 2) {
        for (int lo = 0; lo < n; lo += 2 * run) {
            const int mid = lo + run < n ? lo + run : n, hi = lo + 2 * run < n ? lo + 2 * run : n;
            int i = lo, j = mid, k = lo;
            while (i < mid && j < hi)
                tmp[k++] = a[j].logp > a[i].logp ? a[j++] : a[i++];
            while (i < mid)
                tmp[k++] = a[i++];
            while (j < hi)
                tmp[k++] = a[j++];
        }
        memcpy(a, tmp, (size_t)n * sizeof *a);
    }
}

int hw_seed_beam(int positions, int stride, const int32_t *counts, const int32_t *words, const double *logq,
                 int width, double max_log_ratio, int checksum, double *out_logp, double *out_p, int32_t *out_options,
                 uint8_t *out_valid, double *valid_sums, double *beam_sums, void *work)
{
    beam_entry *cand = work, *tmp = cand + (size_t)width * stride;
    double *sums = (double *)(tmp + (size_t)width * stride);   /* two levels: sums[0..width), [width..2 width) */
    beam_link *levels = (beam_link *)(sums + 2 * (size_t)width);   /* after the doubles: no padding needed */
    int32_t *seed = (int32_t *)(levels + (size_t)positions * width);
    double first = 0.0;
    const double *beam = &first;   /* log-probabilities of the previous level */
    int size = 1;
    for (int k = 0; k < positions; k++) {
        const double *v = logq + (size_t)k * stride;
        const double floor = beam[0] + v[0] - max_log_ratio;
        int m = 0;
        for (int i = 0; i < size; i++)
            for (int j = 0; j < counts[k]; j++) {
                const double s = beam[i] + v[j];
                if (s >= floor) {
                    cand[m].logp = s;
                    cand[m].parent = i;
                    cand[m].option = j;
                    m++;
                }
            }
        sort_desc(cand, tmp, m);
        size = m < width ? m : width;
        beam_link *level = levels + (size_t)k * width;
        double *level_sums = sums + (size_t)(k & 1) * width;   /* not the previous level's half, read above */
        for (int i = 0; i < size; i++) {
            level[i].parent = (int16_t)cand[i].parent;
            level[i].option = (int16_t)cand[i].option;
            level_sums[i] = cand[i].logp;
        }
        beam = level_sums;
    }
    memset(valid_sums, 0, (size_t)positions * stride * sizeof(double));
    memset(beam_sums, 0, (size_t)positions * stride * sizeof(double));
    for (int i = 0; i < size; i++) {
        int at = i;
        for (int k = positions - 1; k >= 0; k--) {
            const beam_link *e = levels + (size_t)k * width + at;
            out_options[(size_t)i * positions + k] = e->option;
            seed[k] = words[(size_t)k * stride + e->option];
            at = e->parent;
        }
        const double p = hw_exp(beam[i]);   /* correctly rounded, independent of the C library */
        out_logp[i] = beam[i];
        out_p[i] = p;
        out_valid[i] = (uint8_t)(checksum ? checksum_ok(seed, positions) : 1);
        for (int k = 0; k < positions; k++) {
            const int o = k * stride + out_options[(size_t)i * positions + k];
            beam_sums[o] += p;
            if (out_valid[i])
                valid_sums[o] += p;
        }
    }
    return size;
}


/* ---------- word image normalization ---------- */

/* hw_box_mean in four phases, each in two halves (hw_halves): padding and output by rows, cumulative sums along axis 0
 * by columns, along axis 1 by rows; every element computed as by one loop */
typedef struct { const float *a; int h, w, r, phase; double *s; float *out; } box_job;

static void box_part(void *ctx, int part)
{
    const box_job *j = ctx;
    const int h = j->h, w = j->w, k = 2 * j->r + 1, ph = h + 2 * j->r + 2, pw = w + 2 * j->r + 2, pad = j->r + 1;
    double *s = j->s;
    const int n = j->phase == 1 ? pw : j->phase == 3 ? h : ph, m = n / 2, i0 = part ? m : 0, i1 = part ? n : m;
    if (j->phase == 0)        /* padding (edge values), as doubles */
        for (int y = i0; y < i1; y++) {
            const int sy = y < pad ? 0 : y - pad >= h ? h - 1 : y - pad;
            for (int x = 0; x < pw; x++) {
                const int sx = x < pad ? 0 : x - pad >= w ? w - 1 : x - pad;
                s[(size_t)y * pw + x] = (double)j->a[(size_t)sy * w + sx];
            }
        }
    else if (j->phase == 1)   /* cumulative sums along the rows (axis 0), by columns */
        for (int y = 1; y < ph; y++)
            for (int x = i0; x < i1; x++)
                s[(size_t)y * pw + x] += s[(size_t)(y - 1) * pw + x];
    else if (j->phase == 2)   /* along the columns (axis 1), by rows */
        for (int y = i0; y < i1; y++)
            for (int x = 1; x < pw; x++)
                s[(size_t)y * pw + x] += s[(size_t)y * pw + x - 1];
    else {
        const double area = (double)k * k;
        for (int y = i0; y < i1; y++)
            for (int x = 0; x < w; x++) {
                const double total = s[(size_t)(y + k) * pw + x + k] - s[(size_t)y * pw + x + k]
                    - s[(size_t)(y + k) * pw + x] + s[(size_t)y * pw + x];
                j->out[(size_t)y * w + x] = (float)(total / area);
            }
    }
}

#ifdef HW_FLOAT_BOX
/* HW_FLOAT_BOX: the same box means without double. Every caller gives integer values from 0 to 255 (pixels, masks),
 * so the integral image is exact in uint32_t: sums taken modulo 2^32, a box total below 2^32 comes out exact. The mean
 * total / area is then that of the double path bit for bit: float division of two integers below 2^24 is correctly
 * rounded, as the double division followed by the rounding to float (53 >= 2 * 24 + 2). Larger totals: double. */
typedef struct { const float *a; int h, w, r, phase; uint32_t *s; float *out; } box_int_job;

static void box_int_part(void *ctx, int part)
{
    const box_int_job *j = ctx;
    const int h = j->h, w = j->w, k = 2 * j->r + 1, ph = h + 2 * j->r + 2, pw = w + 2 * j->r + 2, pad = j->r + 1;
    uint32_t *s = j->s;
    const int n = j->phase == 1 ? pw : j->phase == 3 ? h : ph, m = n / 2, i0 = part ? m : 0, i1 = part ? n : m;
    if (j->phase == 0)
        for (int y = i0; y < i1; y++) {
            const int sy = y < pad ? 0 : y - pad >= h ? h - 1 : y - pad;
            for (int x = 0; x < pw; x++) {
                const int sx = x < pad ? 0 : x - pad >= w ? w - 1 : x - pad;
                s[(size_t)y * pw + x] = (uint32_t)j->a[(size_t)sy * w + sx];
            }
        }
    else if (j->phase == 1)
        for (int y = 1; y < ph; y++)
            for (int x = i0; x < i1; x++)
                s[(size_t)y * pw + x] += s[(size_t)(y - 1) * pw + x];
    else if (j->phase == 2)
        for (int y = i0; y < i1; y++)
            for (int x = 1; x < pw; x++)
                s[(size_t)y * pw + x] += s[(size_t)y * pw + x - 1];
    else {
        const uint32_t area = (uint32_t)k * (uint32_t)k;
        const float farea = (float)area;
        const int exact = area < (1u << 24) && 255u * area < (1u << 24);
        for (int y = i0; y < i1; y++)
            for (int x = 0; x < w; x++) {
                const uint32_t total = s[(size_t)(y + k) * pw + x + k] - s[(size_t)y * pw + x + k]
                    - s[(size_t)(y + k) * pw + x] + s[(size_t)y * pw + x];
                j->out[(size_t)y * w + x] = exact ? (float)total / farea : (float)((double)total / (double)area);
            }
    }
}
#endif

void hw_box_mean(const float *a, int h, int w, int r, double *work, float *out)
{
#ifdef HW_FLOAT_BOX
    box_int_job j = {a, h, w, r, 0, (uint32_t *)work, out};
    for (j.phase = 0; j.phase < 4; j.phase++)
        hw_halves(box_int_part, &j);
#else
    box_job j = {a, h, w, r, 0, work, out};
    for (j.phase = 0; j.phase < 4; j.phase++)
        hw_halves(box_part, &j);
#endif
}


void hw_remove_long_runs(const uint8_t *mask, int h, int w, int min_length, uint8_t *out)
{
    for (int y = 0; y < h; y++) {
        const uint8_t *m = mask + (size_t)y * w;
        uint8_t *o = out + (size_t)y * w;
        int x = 0;
        while (x < w) {
            if (!m[x]) {
                o[x++] = 0;
                continue;
            }
            int e = x;
            while (e < w && m[e])
                e++;
            const uint8_t keep = e - x >= min_length ? 0 : 1;
            for (; x < e; x++)
                o[x] = keep;
        }
    }
}


/* ---------- order statistics ---------- */

/* k-th smallest of v[0..n) (moved in place, quickselect with median of three), then the smallest above it */
#define ORDER_PAIR(NAME, T)                                                     \
static void NAME(T *v, int n, int k, double *out)                              \
{                                                                               \
    int lo = 0, hi = n - 1;                                                     \
    while (hi > lo) {                                                           \
        const int mid = lo + (hi - lo) / 2;                                     \
        T a = v[lo], b = v[mid], c = v[hi];                                     \
        const T pivot = a < b ? (b < c ? b : (a < c ? c : a)) : (a < c ? a : (b < c ? c : b)); \
        int i = lo, j = hi;                                                     \
        while (i <= j) {                                                        \
            while (v[i] < pivot) i++;                                           \
            while (v[j] > pivot) j--;                                           \
            if (i <= j) { const T x = v[i]; v[i] = v[j]; v[j] = x; i++; j--; } \
        }                                                                       \
        if (k <= j) hi = j;                                                     \
        else if (k >= i) lo = i;                                                \
        else break;                                                             \
    }                                                                           \
    out[0] = (double)v[k];                                                      \
    if (k + 1 >= n) {                                                           \
        out[1] = out[0];                                                        \
        return;                                                                 \
    }                                                                           \
    T m = v[k + 1];                                                             \
    for (int i = k + 2; i < n; i++)                                             \
        m = v[i] < m ? v[i] : m;                                                \
    out[1] = (double)m;                                                         \
}
ORDER_PAIR(order_pair_f, float)
ORDER_PAIR(order_pair_d, double)

int hw_order_pair(const void *a, int is_double, int n, int k, double *out, void *work)
{
    if (is_double) {
        const double *x = a;
        for (int i = 0; i < n; i++)
            if (x[i] != x[i])
                return 1;
        memcpy(work, a, (size_t)n * sizeof(double));
        order_pair_d(work, n, k, out);
    } else {
        const float *x = a;
        for (int i = 0; i < n; i++)
            if (x[i] != x[i])
                return 1;
        memcpy(work, a, (size_t)n * sizeof(float));
        order_pair_f(work, n, k, out);
    }
    return 0;
}


/* ---- Resize of a grayscale image: copy of Pillow 12.2 (Resample.c, 8 bpc) ---- */

#define RS_PRECISION_BITS (32 - 8 - 2)

static double rs_box(double x)
{
    return x > -0.5 && x <= 0.5 ? 1.0 : 0.0;
}

static double rs_bilinear(double x)
{
    if (x < 0.0)
        x = -x;
    return x < 1.0 ? 1.0 - x : 0.0;
}

static int rs_ksize(int in_size, int out_size, int filter)
{
    double filterscale = (double)((float)in_size - 0.0f) / out_size;
    if (filterscale < 1.0)
        filterscale = 1.0;
    return (int)ceil((filter ? 1.0 : 0.5) * filterscale) * 2 + 1;
}

/* precompute_coeffs then normalize_coeffs_8bpc of Pillow 12.2, box = (0, in_size) */
static void rs_coeffs(int in_size, int out_size, int filter, int ksize, double *kk, int32_t *ik, int *bounds)
{
    const float in0 = 0.0f, in1 = (float)in_size;
    double (*f)(double) = filter ? rs_bilinear : rs_box;
    double scale, filterscale, support;
    filterscale = scale = (double)(in1 - in0) / out_size;
    if (filterscale < 1.0)
        filterscale = 1.0;
    support = (filter ? 1.0 : 0.5) * filterscale;
    for (int xx = 0; xx < out_size; xx++) {
        const double center = in0 + (xx + 0.5) * scale;
        double ww = 0.0;
        const double ss = 1.0 / filterscale;
        int xmin = (int)(center - support + 0.5), xmax, x;
        if (xmin < 0)
            xmin = 0;
        xmax = (int)(center + support + 0.5);
        if (xmax > in_size)
            xmax = in_size;
        xmax -= xmin;
        double *k = &kk[(size_t)xx * ksize];
        for (x = 0; x < xmax; x++) {
            const double w = f((x + xmin - center + 0.5) * ss);
            k[x] = w;
            ww += w;
        }
        for (x = 0; x < xmax; x++)
            if (ww != 0.0)
                k[x] /= ww;
        for (; x < ksize; x++)
            k[x] = 0;
        bounds[xx * 2] = xmin;
        bounds[xx * 2 + 1] = xmax;
    }
    for (size_t x = 0; x < (size_t)out_size * ksize; x++)
        ik[x] = kk[x] < 0 ? (int32_t)(-0.5 + kk[x] * (1 << RS_PRECISION_BITS))
                          : (int32_t)(0.5 + kk[x] * (1 << RS_PRECISION_BITS));
}

static inline uint8_t rs_clip8(int32_t v)
{
    v >>= RS_PRECISION_BITS;
    return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
}

size_t hw_resample_work_size(int w, int h, int ow, int oh, int filter)
{
    const size_t kh = (size_t)rs_ksize(w, ow, filter), kv = (size_t)rs_ksize(h, oh, filter);
#ifdef HW_LEAN_RESAMPLE
    /* the rows of the horizontal pass in a ring of kv rows */
    (void)h;
    return (kh * ow + kv * oh) * (sizeof(double) + sizeof(int32_t)) + 2 * (size_t)(ow + oh) * sizeof(int)
           + (size_t)ow * kv + 16;
#else
    return (kh * ow + kv * oh) * (sizeof(double) + sizeof(int32_t)) + 2 * (size_t)(ow + oh) * sizeof(int)
           + (size_t)ow * h + 16;
#endif
}

/* one row of the horizontal pass */
static void rs_hrow(const uint8_t *row, int ow, int kh, const int *bh, const int32_t *ikh, uint8_t *out)
{
    for (int xx = 0; xx < ow; xx++) {
        const int xmin = bh[xx * 2], xmax = bh[xx * 2 + 1];
        const int32_t *k = &ikh[(size_t)xx * kh];
        int32_t s = 1 << (RS_PRECISION_BITS - 1);
        for (int x = 0; x < xmax; x++)
            s += row[x + xmin] * k[x];
        out[xx] = rs_clip8(s);
    }
}

#ifdef HW_LEAN_RESAMPLE
size_t hw_resample_stream_size(int w, int h, int ow, int oh, int filter)
{
    const size_t kh = (size_t)rs_ksize(w, ow, filter), kv = (size_t)rs_ksize(h, oh, filter);
    return (kh * ow + kv * oh) * sizeof(int32_t) + 2 * (size_t)(ow + oh) * sizeof(int) + (size_t)ow * kv + 16;
}

size_t hw_resample_stream_temp_size(int w, int h, int ow, int oh, int filter)
{
    const size_t kh = (size_t)rs_ksize(w, ow, filter), kv = (size_t)rs_ksize(h, oh, filter);
    return (kh * ow + kv * oh) * sizeof(double);
}

int hw_resample_stream_init(hw_resample_stream *st, const uint8_t *in, int w, int h, int stride, int ow, int oh,
                            int filter, void *work, void *temp)
{
    if (w < 1 || h < 1 || ow < 1 || oh < 1 || stride < w || (filter != 0 && filter != 1) || !work || !temp)
        return -1;
    const int kh = rs_ksize(w, ow, filter), kv = rs_ksize(h, oh, filter);
    /* the integer coefficients, bounds and ring in work; the double coefficients they are rounded from in temp,
       not read after this call */
    double *kkh = temp, *kkv = kkh + (size_t)kh * ow;
    int32_t *ikh = work, *ikv = ikh + (size_t)kh * ow;
    int *bh = (int *)(ikv + (size_t)kv * oh), *bv = bh + 2 * ow;
    rs_coeffs(w, ow, filter, kh, kkh, ikh, bh);
    rs_coeffs(h, oh, filter, kv, kkv, ikv, bv);
    st->in = in;
#ifdef HW_ROW_SOURCE
    st->src = NULL;
    st->x0 = st->y0 = 0;
#endif
    st->w = w, st->h = h, st->stride = stride, st->ow = ow, st->oh = oh, st->kh = kh, st->kv = kv;
    st->ikh = ikh, st->ikv = ikv, st->bh = bh, st->bv = bv;
    st->ring = (uint8_t *)(bv + 2 * oh);
    st->next = st->done = 0;
    return 0;
}

/* A pass of the same size is an identity in Pillow's arithmetic (one tap of weight 1 << RS_PRECISION_BITS, rounded
   off by the shift): both passes always run, with the bytes of hw_resample_l in every case. */
int hw_resample_stream_row(hw_resample_stream *st, int yy, uint8_t *out)
{
    if (yy < 0 || yy >= st->oh)
        return -1;
    if (yy < st->next)
        st->next = st->done = 0;
    const int kv = st->kv, ow = st->ow;
    for (; st->next <= yy; st->next++) {
        const int y0 = st->bv[st->next * 2], n = st->bv[st->next * 2 + 1];
        if (n > kv || y0 < st->done - kv)
            return -1;
        for (; st->done < y0 + n; st->done++) {
#ifdef HW_ROW_SOURCE
            const uint8_t *row = st->src ? hw_rowsrc_row(st->src, st->y0 + st->done) + st->x0
                                         : st->in + (size_t)st->done * st->stride;
#else
            const uint8_t *row = st->in + (size_t)st->done * st->stride;
#endif
            rs_hrow(row, ow, st->kh, st->bh, st->ikh, st->ring + (size_t)(st->done % kv) * ow);
        }
    }
    const int ymin = st->bv[yy * 2], ymax = st->bv[yy * 2 + 1];
    const int32_t *k = &st->ikv[(size_t)yy * kv];
    for (int xx = 0; xx < ow; xx++) {
        int32_t s = 1 << (RS_PRECISION_BITS - 1);
        for (int y = 0; y < ymax; y++)
            s += st->ring[(size_t)((y + ymin) % kv) * ow + xx] * k[y];
        out[xx] = rs_clip8(s);
    }
    return 0;
}
#endif

int hw_resample_l(const uint8_t *in, int w, int h, int ow, int oh, int filter, void *work, uint8_t *out)
{
    if (w < 1 || h < 1 || ow < 1 || oh < 1 || (filter != 0 && filter != 1))
        return -1;
    if (ow == w && oh == h) {
        memcpy(out, in, (size_t)w * h);
        return 0;
    }
    const int kh = rs_ksize(w, ow, filter), kv = rs_ksize(h, oh, filter);
    double *kkh = work, *kkv = kkh + (size_t)kh * ow;
    int32_t *ikh = (int32_t *)(kkv + (size_t)kv * oh), *ikv = ikh + (size_t)kh * ow;
    int *bh = (int *)(ikv + (size_t)kv * oh), *bv = bh + 2 * ow;
    uint8_t *tmp = (uint8_t *)(bv + 2 * oh);
    rs_coeffs(w, ow, filter, kh, kkh, ikh, bh);
    rs_coeffs(h, oh, filter, kv, kkv, ikv, bv);
    const uint8_t *src = in;
    int sw = w;
#ifdef HW_LEAN_RESAMPLE
    if (ow != w && oh != h) {
        /* HW_LEAN_RESAMPLE: the same passes, the rows of the horizontal one computed when the vertical one first needs
           them and kept in a ring of kv rows (the windows of the output rows move down: a row older than the ring is
           never read again) */
        int done = 0;
        for (int yy = 0; yy < oh; yy++) {
            const int ymin = bv[yy * 2], ymax = bv[yy * 2 + 1];
            if (ymax > kv || ymin < done - kv)
                return -1;
            for (; done < ymin + ymax; done++)
                rs_hrow(in + (size_t)done * w, ow, kh, bh, ikh, tmp + (size_t)(done % kv) * ow);
            const int32_t *k = &ikv[(size_t)yy * kv];
            for (int xx = 0; xx < ow; xx++) {
                int32_t s = 1 << (RS_PRECISION_BITS - 1);
                for (int y = 0; y < ymax; y++)
                    s += tmp[(size_t)((y + ymin) % kv) * ow + xx] * k[y];
                out[(size_t)yy * ow + xx] = rs_clip8(s);
            }
        }
        return 0;
    }
    if (ow != w) {   /* horizontal pass only, row by row */
        for (int y = 0; y < oh; y++)
            rs_hrow(in + (size_t)y * w, ow, kh, bh, ikh, out + (size_t)y * ow);
        return 0;
    }
#endif
    if (ow != w) {   /* horizontal pass over the rows used by the vertical one */
        const int first = bv[0], last = bv[oh * 2 - 2] + bv[oh * 2 - 1];
        for (int i = 0; i < oh; i++)
            bv[i * 2] -= first;
        for (int y = 0; y < last - first; y++) {
            const uint8_t *row = in + (size_t)(y + first) * w;
            for (int xx = 0; xx < ow; xx++) {
                const int xmin = bh[xx * 2], xmax = bh[xx * 2 + 1];
                const int32_t *k = &ikh[(size_t)xx * kh];
                int32_t s = 1 << (RS_PRECISION_BITS - 1);
                for (int x = 0; x < xmax; x++)
                    s += row[x + xmin] * k[x];
                tmp[(size_t)y * ow + xx] = rs_clip8(s);
            }
        }
        src = tmp;
        sw = ow;
        if (oh == h) {
            memcpy(out, tmp, (size_t)ow * oh);
            return 0;
        }
    }
    for (int yy = 0; yy < oh; yy++) {   /* vertical pass */
        const int ymin = bv[yy * 2], ymax = bv[yy * 2 + 1];
        const int32_t *k = &ikv[(size_t)yy * kv];
        for (int xx = 0; xx < sw; xx++) {
            int32_t s = 1 << (RS_PRECISION_BITS - 1);
            for (int y = 0; y < ymax; y++)
                s += src[(size_t)(y + ymin) * sw + xx] * k[y];
            out[(size_t)yy * sw + xx] = rs_clip8(s);
        }
    }
    return 0;
}

#ifdef HW_ROW_SOURCE
/* ---------- row source of the photo ---------- */

int hw_rowsrc_init(hw_rowsrc *s, int (*fn)(void *, int, int, uint8_t *), void *user, int w, int h, uint8_t *band,
                   size_t band_size)
{
    memset(s, 0, sizeof *s);
    if (!fn || !band || w < 1 || h < 1)
        return -1;
    const size_t rows = band_size / (size_t)w / HW_ROW_ALIGN * HW_ROW_ALIGN;
    if (rows < HW_ROW_ALIGN)
        return -1;
    s->fn = fn;
    s->user = user;
    s->band = band;
    s->w = w;
    s->h = h;
    s->rows = rows > (size_t)h + HW_ROW_ALIGN ? h + HW_ROW_ALIGN : (int)rows;
    return 0;
}

/* the band filled from row `start` (a multiple of HW_ROW_ALIGN); the rows it holds already are moved, not asked again */
static void rowsrc_fetch(hw_rowsrc *s, int start)
{
    const int end = start + s->rows < s->h ? start + s->rows : s->h;
    int y0 = start, y1 = end, at = 0;
    if (s->b0 < s->b1 && start > s->b0 && start < s->b1) {
        /* down the photo: the rows [start, b1) kept at the top of the band, the rows after them asked */
        memmove(s->band, s->band + (size_t)(start - s->b0) * s->w, (size_t)(s->b1 - start) * s->w);
        y0 = s->b1;
        at = s->b1 - start;
    } else if (s->b0 < s->b1 && start < s->b0 && end > s->b0) {
        /* up the photo: the rows [b0, end) kept at the bottom of the band (end <= b1: the band held `rows` rows, or
           the photo's last ones), the rows before them asked */
        memmove(s->band + (size_t)(s->b0 - start) * s->w, s->band, (size_t)(end - s->b0) * s->w);
        y1 = s->b0;
    }
    s->b0 = s->b1 = 0;
    if (y0 < y1) {
        s->calls++;
        s->fetched += y1 - y0;
        if (s->fn(s->user, y0, y1, s->band + (size_t)at * s->w)) {
            s->failed = 1;
            memset(s->band, 0, (size_t)s->w);
            return;
        }
    }
    s->b0 = start;
    s->b1 = end;
}

const uint8_t *hw_rowsrc_miss(hw_rowsrc *s, int y)
{
    if (s->failed || y < 0 || y >= s->h) {
        if (!s->failed) {
            s->failed = 1;
            s->b0 = s->b1 = 0;
            memset(s->band, 0, (size_t)s->w);
        }
        return s->band;
    }
    int start;
    if (y == s->b1) {
        start = y - y % HW_ROW_ALIGN;   /* read in order: the rows that follow */
    } else {
        /* read out of order (a crop): the row in the middle of the band */
        start = y - s->rows / 2;
        if (start > s->h - s->rows)
            start = s->h - s->rows;
        if (start < 0)
            start = 0;
        start -= start % HW_ROW_ALIGN;
        if (y >= start + s->rows)
            start = y - y % HW_ROW_ALIGN;
    }
    rowsrc_fetch(s, start);
    if (s->failed)
        return s->band;
    return s->band + (size_t)(y - s->b0) * s->w;
}

void hw_rowsrc_want(hw_rowsrc *s, int y0, int y1)
{
    if (s->failed)
        return;
    if (y0 < 0)
        y0 = 0;
    if (y1 > s->h - 1)
        y1 = s->h - 1;
    if (y0 > y1 || (y0 >= s->b0 && y1 < s->b1))
        return;
    const int start = y0 - y0 % HW_ROW_ALIGN;
    if (y1 - start + 1 > s->rows)
        return;
    rowsrc_fetch(s, start);
}
#endif
