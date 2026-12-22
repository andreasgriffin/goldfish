/*
 * Base library of the harness: work memory without allocation, arrays of variable length, stable sort, and the
 * operations whose rounding the results depend on, defined as numpy computes them (pairwise sums, mean, median,
 * percentile, logaddexp) and as Python's round (half to even). Header only (static functions), included by the
 * modules of the harness. To be compiled with -ffp-contract=off.
 */
#ifndef HW_BASE_H
#define HW_BASE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "handwriting.h"
#include "hw_math.h"

/* ---------- work memory: an arena cut from a buffer given by the caller ---------- */

typedef struct {
    uint8_t *next;
    size_t left;
    int failed;   /* set when a request did not fit: every later one fails too */
    uint8_t **high;   /* NULL, or the highest end of a request of this arena and of its copies (what the reading
                         wrote, for haller_wipe) */
} hw_arena;

/* Clears `size` bytes that held a secret: the barrier keeps the compiler from leaving out the stores to memory that
   is not read afterwards (GCC and Clang) */
static inline void hw_wipe(void *p, size_t size)
{
    memset(p, 0, size);
    __asm__ __volatile__("" : : "r"(p) : "memory");
}

static inline hw_arena hw_arena_of(void *buffer, size_t size)
{
    hw_arena a = {buffer, size, buffer == NULL, NULL};
    return a;
}

#ifdef HW_MEMORY_STATS
/* bench builds: every request of an arena that records its marks is noted with its call site (haller.c), so that the
   requests live at the peak of each part of the block can be printed */
void hw_stat_take(uint8_t **high, const uint8_t *start, size_t bytes, const char *file, int line);
void hw_stat_shrink(uint8_t **high, const uint8_t *start, size_t kept);
void hw_stat_box(void);
void hw_stat_rewind(uint8_t **high, const uint8_t *mark);
void hw_stat_fail(uint8_t **high, size_t bytes, size_t left, const char *file, int line);
#define HW_SITE_ARGS , const char *file, int line
#define HW_SITE_PASS , file, line
#define hw_take(a, bytes) hw_take_at((a), (bytes), __FILE__, __LINE__)
#define hw_vec_take(a, cap, elem) hw_vec_take_at((a), (cap), (elem), __FILE__, __LINE__)
#else
#define HW_SITE_ARGS
#define HW_SITE_PASS
#define hw_take hw_take_at
#define hw_vec_take hw_vec_take_at
#endif

/* `bytes` from the arena, aligned on 8 bytes; NULL (and failed set) if it does not fit */
static inline void *hw_take_at(hw_arena *a, size_t bytes HW_SITE_ARGS)
{
    bytes = (bytes + 7) & ~(size_t)7;
    if (a->failed || bytes > a->left) {
#ifdef HW_MEMORY_STATS
        if (!a->failed)   /* bench builds: the first request that did not fit, its size and the room left */
            hw_stat_fail(a->high, bytes, a->left, file, line);
#endif
        a->failed = 1;
        return NULL;
    }
    void *p = a->next;
    a->next += bytes;
    a->left -= bytes;
#ifdef HW_MEMORY_STATS
    if (a->high)
        hw_stat_take(a->high, p, bytes, file, line);
#endif
    if (a->high && a->next > *a->high)
        *a->high = a->next;
    return p;
}

/* gives back the last request of the arena (p, of `bytes` bytes, taken by the last hw_take); nothing otherwise */
static inline void hw_give_back(hw_arena *a, void *p, size_t bytes)
{
    bytes = (bytes + 7) & ~(size_t)7;
    if (p && !a->failed && (uint8_t *)p + bytes == a->next) {
        a->next = p;
        a->left += bytes;
#ifdef HW_MEMORY_STATS
        if (a->high)
            hw_stat_shrink(a->high, p, 0);   /* the record of the request removed */
#endif
    }
}

/* the last request of the arena (p, `bytes` bytes) made `kept` bytes long; nothing if it is not the last */
static inline void hw_shrink(hw_arena *a, void *p, size_t bytes, size_t kept)
{
    bytes = (bytes + 7) & ~(size_t)7;
    kept = (kept + 7) & ~(size_t)7;
    if (p && !a->failed && kept <= bytes && (uint8_t *)p + bytes == a->next) {
        a->next = (uint8_t *)p + kept;
        a->left += bytes - kept;
#ifdef HW_MEMORY_STATS
        if (a->high)
            hw_stat_shrink(a->high, p, kept);
#endif
    }
}

/* gives back everything taken from `mark` on (mark: a value of a->next taken before); nothing after a failure */
static inline void hw_rewind(hw_arena *a, uint8_t *mark)
{
    if (mark && !a->failed && mark <= a->next) {
        a->left += (size_t)(a->next - mark);
        a->next = mark;
#ifdef HW_MEMORY_STATS
        if (a->high)
            hw_stat_rewind(a->high, mark);   /* the records of the requests given back removed */
#endif
    }
}

/* ---------- arrays of variable length, of a capacity fixed when taken from the arena ---------- */

typedef struct {
    uint8_t *data;
    size_t len, cap, elem;
    int overflow;   /* set when a push did not fit */
} hw_vec;

static inline hw_vec hw_vec_take_at(hw_arena *a, size_t cap, size_t elem HW_SITE_ARGS)
{
    hw_vec v = {hw_take_at(a, cap * elem HW_SITE_PASS), 0, cap, elem, 0};
    if (!v.data)
        v.cap = 0, v.overflow = 1;
    return v;
}

static inline void *hw_vec_push(hw_vec *v, const void *x)
{
    if (v->len >= v->cap) {
        v->overflow = 1;
        return NULL;
    }
    void *slot = v->data + v->len * v->elem;
    memcpy(slot, x, v->elem);
    v->len++;
    return slot;
}

static inline void *hw_vec_at(const hw_vec *v, size_t i)
{
    return v->data + i * v->elem;
}

/* ---------- stable sort (merge sort): equal elements keep their order ---------- */

typedef int (*hw_compare)(const void *a, const void *b, const void *context);

/* sorts n elements of `size` bytes; tmp: n * size bytes */
static inline void hw_stable_sort(void *base, size_t n, size_t size, hw_compare cmp, const void *context, void *tmp)
{
    uint8_t *a = base, *b = tmp;
    for (size_t width = 1; width < n; width *= 2) {
        for (size_t lo = 0; lo < n; lo += 2 * width) {
            size_t mid = lo + width < n ? lo + width : n, hi = lo + 2 * width < n ? lo + 2 * width : n;
            size_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                if (cmp(a + j * size, a + i * size, context) < 0)   /* right strictly before left */
                    memcpy(b + k++ * size, a + j++ * size, size);
                else
                    memcpy(b + k++ * size, a + i++ * size, size);
            }
            memcpy(b + k * size, a + i * size, (mid - i) * size);
            k += mid - i;
            memcpy(b + k * size, a + j * size, (hi - j) * size);
        }
        uint8_t *t = a;
        a = b;
        b = t;
    }
    if (a != base)
        memcpy(base, a, n * size);
}

/* ---------- rounding half to even (Python's round) ---------- */

/* a non-negative double rounded to the nearest integer, half to even, without the C math library */
static inline long long hw_round_half_even(double v)
{
    long long i = (long long)v;
    const double frac = v - (double)i;
    if (frac > 0.5 || (frac == 0.5 && (i & 1)))
        i++;
    return i;
}

/* the same for a double of any sign */
static inline long long hw_round_np(double v)
{
    return v < 0 ? -hw_round_half_even(-v) : hw_round_half_even(v);
}

static inline int hw_is_finite(double x)
{
    return x == x && x - x == 0.0;
}

/* ---------- sums and means of numpy ---------- */

/* numpy's pairwise sum of n contiguous doubles (DOUBLE_pairwise_sum: 8 partial sums up to 128 values, halves
   beyond) */
static inline double hw_pairwise(const double *a, size_t n)
{
    if (n < 8) {
        double res = 0.0;
        for (size_t i = 0; i < n; i++)
            res += a[i];
        return res;
    }
    if (n <= 128) {
        double r[8];
        size_t i;
        for (int j = 0; j < 8; j++)
            r[j] = a[j];
        for (i = 8; i < n - (n % 8); i += 8)
            for (int j = 0; j < 8; j++)
                r[j] += a[i + j];
        double res = ((r[0] + r[1]) + (r[2] + r[3])) + ((r[4] + r[5]) + (r[6] + r[7]));
        for (; i < n; i++)
            res += a[i];
        return res;
    }
    size_t n2 = n / 2;
    n2 -= n2 % 8;
    return hw_pairwise(a, n2) + hw_pairwise(a + n2, n - n2);
}

/* the same in float32 (FLOAT_pairwise_sum: float accumulators) */
static inline float hw_pairwise_f(const float *a, size_t n)
{
    if (n < 8) {
        float res = 0.0f;
        for (size_t i = 0; i < n; i++)
            res += a[i];
        return res;
    }
    if (n <= 128) {
        float r[8];
        size_t i;
        for (int j = 0; j < 8; j++)
            r[j] = a[j];
        for (i = 8; i < n - (n % 8); i += 8)
            for (int j = 0; j < 8; j++)
                r[j] += a[i + j];
        float res = ((r[0] + r[1]) + (r[2] + r[3])) + ((r[4] + r[5]) + (r[6] + r[7]));
        for (; i < n; i++)
            res += a[i];
        return res;
    }
    size_t n2 = n / 2;
    n2 -= n2 % 8;
    return hw_pairwise_f(a, n2) + hw_pairwise_f(a + n2, n - n2);
}

/* a.sum() of a contiguous float64 array (the reduction adds the pairwise sum to 0) */
static inline double hw_sum_np(const double *a, size_t n)
{
    return 0.0 + hw_pairwise(a, n);
}

static inline double hw_mean_np(const double *a, size_t n)
{
    return hw_sum_np(a, n) / (double)n;
}

/* a.sum() of a contiguous float32 array (float accumulator) */
static inline float hw_sum_f_np(const float *a, size_t n)
{
    return 0.0f + hw_pairwise_f(a, n);
}

/* ---------- order statistics of numpy ---------- */

/*
 * np.percentile(x, q) ("linear") of n float32 values: the two order statistics, interpolated in float32 (the type of
 * x); the value is kept exactly in *out. work: n floats. Returns 1 if x holds a NaN.
 */
static inline int hw_percentile_np(const float *x, size_t n, double q, float *work, double *out)
{
    const double virtual = (double)(n - 1) * (q / 100.0);
    int k;
    double t;
    if (virtual >= (double)(n - 1)) {
        k = (int)n - 1;
        t = virtual + 1.0;
    } else {
        k = (int)virtual;   /* floor of a non-negative value */
        t = virtual - (double)k;
    }
    double pair[2];
    if (hw_order_pair(x, 0, (int)n, k, pair, work))
        return 1;
    const float lo = (float)pair[0], hi = (float)pair[1], diff = hi - lo;
    *out = t >= 0.5 ? (double)(hi - diff * (float)(1.0 - t)) : (double)(lo + diff * (float)t);
    return 0;
}

/*
 * np.median of n float64 values: the middle value, or the mean of the two middle ones ((a + b) / 2). work: n
 * doubles. Returns 1 if x holds a NaN (numpy gives NaN).
 */
static inline int hw_median_np(const double *x, size_t n, double *work, double *out)
{
    double pair[2];
    const int k = (int)((n - 1) / 2);
    if (hw_order_pair(x, 1, (int)n, k, pair, work))
        return 1;
    *out = n % 2 ? pair[0] : (pair[0] + pair[1]) / 2.0;
    return 0;
}

/* np.median of n float32 values: the same, the mean of the two middle ones in float32 (their sum rounded to float32,
   then halved) */
static inline int hw_median_f_np(const float *x, size_t n, float *work, float *out)
{
    double pair[2];
    const int k = (int)((n - 1) / 2);
    if (hw_order_pair(x, 0, (int)n, k, pair, work))
        return 1;
    *out = n % 2 ? (float)pair[0] : ((float)pair[0] + (float)pair[1]) / 2.0f;
    return 0;
}

/* ---------- logaddexp of numpy (npy_logaddexp, npy_logaddexpf), with the functions of hw_math.h ---------- */

static inline float hw_logaddexpf_np(float x, float y)
{
    if (x == y)
        return x + 0.693147180559945309417232121458176568f;   /* NPY_LOGE2f */
    const float tmp = x - y;
    if (tmp > 0)
        return x + hw_log1pf(hw_expf(-tmp));
    else if (tmp <= 0)
        return y + hw_log1pf(hw_expf(tmp));
    return tmp;   /* NaN */
}

static inline double hw_logaddexp_np(double x, double y)
{
    if (x == y)
        return x + 0.693147180559945309417232121458176568;     /* NPY_LOGE2 */
    const double tmp = x - y;
    if (tmp > 0)
        return x + hw_log1p(hw_exp(-tmp));
    else if (tmp <= 0)
        return y + hw_log1p(hw_exp(tmp));
    return tmp;
}

/* ---------- boxes of the detector ---------- */

typedef struct {
    double ux, uy;      /* direction of the text */
    double a0, a1;      /* extent along the text, output pixels */
    double c;           /* center across the text */
    double h;           /* height */
    double score;       /* mean probability of its kernel */
    int pixels;         /* pixels of its kernel */
    double ink;         /* length of the writing found in an anchored slot, NaN if none */
} hw_box;

static inline double hw_box_middle(const hw_box *b)
{
    return (b->a0 + b->a1) / 2;
}

/* output pixel at a along the text and `across` across it */
static inline void hw_box_point(const hw_box *b, double a, double across, double *x, double *y)
{
    *x = a * b->ux - across * b->uy;
    *y = a * b->uy + across * b->ux;
}

#endif
