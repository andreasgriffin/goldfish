/*
 * Unsigned 128-bit integers emulated with two 64-bit halves, for the CORE-MATH functions of the handwriting library
 * (unsigned __int128 is absent on 32-bit ARM). Exact: the same results as unsigned __int128.
 */
#ifndef HW_U128_H
#define HW_U128_H

#include <stdint.h>

typedef struct {
    uint64_t l, h;
} hw_u128;

static inline hw_u128 hw_u128_make(uint64_t h, uint64_t l) { hw_u128 r = {l, h}; return r; }

static inline int hw_u128_is_zero(hw_u128 x) { return !(x.l | x.h); }

/* (u128)x * y */
static inline hw_u128 hw_u128_mul(uint64_t x, uint64_t y)
{
    const uint64_t x0 = (uint32_t)x, x1 = x >> 32, y0 = (uint32_t)y, y1 = y >> 32;
    const uint64_t p0 = x0 * y0, p1 = x0 * y1, p2 = x1 * y0, p3 = x1 * y1;
    const uint64_t mid = (p0 >> 32) + (uint32_t)p1 + (uint32_t)p2;
    return hw_u128_make(p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32), (mid << 32) | (uint32_t)p0);
}

/* x + y, modulo 2^128 */
static inline hw_u128 hw_u128_add(hw_u128 x, hw_u128 y)
{
    const uint64_t l = x.l + y.l;
    return hw_u128_make(x.h + y.h + (l < x.l), l);
}

/* x - y, modulo 2^128 */
static inline hw_u128 hw_u128_sub(hw_u128 x, hw_u128 y)
{
    return hw_u128_make(x.h - y.h - (x.l < y.l), x.l - y.l);
}

/* x >> s, 0 for s >= 128 */
static inline hw_u128 hw_u128_shr(hw_u128 x, unsigned s)
{
    if (s == 0) return x;
    if (s < 64) return hw_u128_make(x.h >> s, (x.l >> s) | (x.h << (64 - s)));
    if (s < 128) return hw_u128_make(0, x.h >> (s - 64));
    return hw_u128_make(0, 0);
}

/* x << s, 0 for s >= 128 */
static inline hw_u128 hw_u128_shl(hw_u128 x, unsigned s)
{
    if (s == 0) return x;
    if (s < 64) return hw_u128_make((x.h << s) | (x.l >> (64 - s)), x.l << s);
    if (s < 128) return hw_u128_make(x.l << (s - 64), 0);
    return hw_u128_make(0, 0);
}

/* x * y modulo 2^128 */
static inline hw_u128 hw_u128_mul128(hw_u128 x, hw_u128 y)
{
    hw_u128 r = hw_u128_mul(x.l, y.l);
    r.h += x.l * y.h + x.h * y.l;
    return r;
}

/* (x * y) >> 128, the high half of the 256-bit product */
static inline hw_u128 hw_u128_mulhi(hw_u128 x, hw_u128 y)
{
    const hw_u128 ll = hw_u128_mul(x.l, y.l), lh = hw_u128_mul(x.l, y.h), hl = hw_u128_mul(x.h, y.l),
                  hh = hw_u128_mul(x.h, y.h);
    /* middle 128 bits: (ll >> 64) + lh + hl, with its carry into hh */
    hw_u128 mid = hw_u128_add(hw_u128_make(0, ll.h), lh);
    const int c1 = mid.h < lh.h || (mid.h == lh.h && mid.l < lh.l);
    const hw_u128 mid2 = hw_u128_add(mid, hl);
    const int c2 = mid2.h < hl.h || (mid2.h == hl.h && mid2.l < hl.l);
    hw_u128 r = hw_u128_add(hh, hw_u128_make(0, mid2.h));
    r.h += (uint64_t)(c1 + c2);
    return r;
}

static inline int hw_u128_cmp(hw_u128 a, hw_u128 b)
{
    if (a.h != b.h) return a.h > b.h ? 1 : -1;
    if (a.l != b.l) return a.l > b.l ? 1 : -1;
    return 0;
}

#endif
