/*
 * Harness of the handwriting reader: image operations, decoding of the reader
 * outputs, layout of the boxes, choice of the seed (see harness.h). Where the
 * rounding matters, the comments give the numpy or Pillow operation whose
 * arithmetic the code follows. To be compiled with -ffp-contract=off (no fused
 * multiply-add: every operation is rounded on its own).
 */
#include <string.h>

#include "handwriting.h"
#include "harness.h"
#include "hw_base.h"


/* ---------- reduction by a square factor, as Image.reduce of Pillow (Reduce.c, 8-bit images) ---------- */

/* division_UINT32 of Pillow: 2^32 / (256 * divider), in float */
static uint32_t reduce_multiplier(int divider)
{
    const uint32_t max_dividend = (uint32_t)(1 << 8) * (uint32_t)divider;
    const float max_int = 4294967296.0f;
    return (uint32_t)(max_int / (float)max_dividend);
}

void hw_reduce_l(const uint8_t *in, int w, int h, int factor, uint8_t *out)
{
    const int n = factor, ow = (w - 1) / n + 1, nx = w / n, ny = h / n;
    if (n == 1) {
        memcpy(out, in, (size_t)w * h);
        return;
    }
    /* full blocks: ImagingReduce2x2 and 4x4 round by a shift, 3x3, 5x5 and NxN by a multiplier */
    const uint32_t amend = (uint32_t)(n * n / 2), multiplier = reduce_multiplier(n * n);
    for (int y = 0; y < ny; y++)
        for (int x = 0; x < nx; x++) {
            uint32_t ss = 0;
            for (int yy = y * n; yy < y * n + n; yy++)
                for (int xx = x * n; xx < x * n + n; xx++)
                    ss += in[(size_t)yy * w + xx];
            uint32_t v;
            if (n == 2)
                v = (ss + amend) >> 2;
            else if (n == 4)
                v = (ss + amend) >> 4;
            else
                v = ((ss + amend) * multiplier) >> 24;
            out[(size_t)y * ow + x] = (uint8_t)v;
        }
    /* ImagingReduceCorners: the partial last column, the partial last row, then their corner */
    if (w % n) {
        const int scale = (w % n) * n;
        const uint32_t m = reduce_multiplier(scale), a = (uint32_t)(scale / 2);
        for (int y = 0; y < ny; y++) {
            uint32_t ss = a;
            for (int yy = y * n; yy < y * n + n; yy++)
                for (int xx = nx * n; xx < w; xx++)
                    ss += in[(size_t)yy * w + xx];
            out[(size_t)y * ow + nx] = (uint8_t)((ss * m) >> 24);
        }
    }
    if (h % n) {
        const int scale = n * (h % n);
        const uint32_t m = reduce_multiplier(scale), a = (uint32_t)(scale / 2);
        for (int x = 0; x < nx; x++) {
            uint32_t ss = a;
            for (int yy = ny * n; yy < h; yy++)
                for (int xx = x * n; xx < x * n + n; xx++)
                    ss += in[(size_t)yy * w + xx];
            out[(size_t)ny * ow + x] = (uint8_t)((ss * m) >> 24);
        }
    }
    if (w % n && h % n) {
        const int scale = (w % n) * (h % n);
        const uint32_t m = reduce_multiplier(scale), a = (uint32_t)(scale / 2);
        uint32_t ss = a;
        for (int yy = ny * n; yy < h; yy++)
            for (int xx = nx * n; xx < w; xx++)
                ss += in[(size_t)yy * w + xx];
        out[(size_t)ny * ow + nx] = (uint8_t)((ss * m) >> 24);
    }
}

/* ---------- word crop: location of the word and input of the reader ---------- */


/* the line reduced to at most working_height rows */
typedef struct {
    int factor, w, h, n;
    const uint8_t *pixels;
} hw_line;

static void reduced_size(int w, int h, const hw_word_settings *s, int *factor, int *rw, int *rh)
{
    *factor = h > s->working_height ? (h + s->working_height - 1) / s->working_height : 1;
    *rw = (w - 1) / *factor + 1;
    *rh = (h - 1) / *factor + 1;
}

/* upper bound of hw_resample_work_size for a word of at most rw x rh pixels resized to input_height rows */
static size_t resample_bound(int rw, int rh, const hw_word_settings *s)
{
    const size_t ow = (size_t)s->max_input_width, oh = (size_t)s->input_height;
    /* ksize * out <= 2 * in + 3 * out for each pass (filterscale = max(in / out, 1), support 1) */
    const size_t taps = 2 * (size_t)rw + 3 * ow + 2 * (size_t)rh + 3 * oh;
    return taps * (sizeof(double) + sizeof(int32_t)) + 2 * (ow + oh) * sizeof(int) + ow * (size_t)rh + 64;
}

#ifdef HW_LEAN_WORD
/*
 * HW_LEAN_WORD (board builds): the same word location with about 1.2 bytes of work per pixel of the reduced line
 * (plus the reduced line itself when the crop is reduced) instead of about 33, and the same results bit for bit:
 * - the background is a box mean by rows (a running window over integer column sums of the bytes): the box totals are
 *   the integers of the integral image, the mean total / area is rounded as in the HW_FLOAT_BOX path; no float copy of
 *   the pixels, no integral image, no background plane;
 * - no ink plane: the ink is computed again row by row (the same operations) at each pass that reads it: the passes of
 *   the 99.5th percentile (a radix selection on the bits of the floats: the same two order statistics), the masks and
 *   the word box;
 * - the masks as bits: the mask of the text without the long runs of faint ink (and the row above and below them)
 *   kept as one bit per pixel, the long runs of a row as bits in a ring of three rows; the row profile computed with
 *   the mask;
 * - the resampling work overlays the planes of the location, dead once the word is cut.
 */
#define LEAN_ROUND(x) (((size_t)(x) + 7) & ~(size_t)7)

static size_t lean_location_size(int f, int rw, int rh)
{
    const size_t n = (size_t)rw * rh, stride = ((size_t)rw + 7) / 8;
    return (f > 1 ? LEAN_ROUND(n) : 0) + LEAN_ROUND(stride * rh) + 3 * LEAN_ROUND(stride)
           + LEAN_ROUND((size_t)(rh + 2) * sizeof(int32_t)) + LEAN_ROUND((size_t)(rw + 1) * sizeof(int32_t))
           + LEAN_ROUND((size_t)rw * sizeof(uint32_t)) + 2 * LEAN_ROUND((size_t)rw * sizeof(float));
}

/* the ink of a line, row after row: background (box mean of radius r, edges repeated) and ink of each row */
typedef struct {
    const uint8_t *p;
    int w, h, r, y;
    uint32_t *col;
    float *bg;
} lean_ink;

/* back to row 0: column sums of the rows -r..r around it */
static void lean_ink_start(lean_ink *it)
{
    const uint8_t *p = it->p;
    const int rw = it->w, rh = it->h, r = it->r;
    for (int x = 0; x < rw; x++) {
        uint32_t c = 0;
        for (int i = -r; i <= r; i++)
            c += p[(size_t)(i < 0 ? 0 : i >= rh ? rh - 1 : i) * rw + x];
        it->col[x] = c;
    }
    it->y = 0;
}

/* the background row y: mean of the bytes of the box of radius r around each pixel (edges repeated) */
static void lean_background_row(int w, int r, const uint32_t *col, float *out)
{
    const int k = 2 * r + 1;
    const uint32_t area = (uint32_t)k * (uint32_t)k;
    const float farea = (float)area;
    const int exact = area < (1u << 24) && 255u * area < (1u << 24);
    uint32_t total = 0;
    for (int j = -r; j <= r; j++)
        total += col[j < 0 ? 0 : j >= w ? w - 1 : j];
    for (int x = 0; x < w; x++) {
        out[x] = exact ? (float)total / farea : (float)((double)total / (double)area);
        const int in = x + r + 1, outc = x - r;
        total += col[in >= w ? w - 1 : in];
        total -= col[outc < 0 ? 0 : outc];
    }
}

/* the ink of the next row: (background - a) / max(0.5 * background, 1), clipped to [0, 1], float32 throughout */
static void lean_ink_row(lean_ink *it, float *ink)
{
    const int rw = it->w, rh = it->h, r = it->r, y = it->y;
    const uint8_t *p = it->p, *row = p + (size_t)y * rw;
    float *bg = it->bg;
    lean_background_row(rw, r, it->col, bg);
    for (int x = 0; x < rw; x++) {
        const float a = (float)row[x];
        const float half = 0.5f * bg[x];
        const float d = (bg[x] - a) / (half > 1.0f ? half : 1.0f);
        ink[x] = d < 0.0f ? 0.0f : d > 1.0f ? 1.0f : d;
    }
    if (y + 1 < rh) {
        const int in = y + r + 1, out = y - r;
        const uint8_t *pin = p + (size_t)(in >= rh ? rh - 1 : in) * rw;
        const uint8_t *pout = p + (size_t)(out < 0 ? 0 : out) * rw;
        for (int x = 0; x < rw; x++)
            it->col[x] += (uint32_t)pin[x] - (uint32_t)pout[x];
    }
    it->y = y + 1;
}

/* key of a float whose unsigned order is the order of the floats */
static inline uint32_t lean_key(float v)
{
    uint32_t u;
    memcpy(&u, &v, sizeof u);
    return u & 0x80000000u ? ~u : u | 0x80000000u;
}

static inline float lean_value(uint32_t key)
{
    const uint32_t u = key & 0x80000000u ? key & 0x7fffffffu : ~key;
    float v;
    memcpy(&v, &u, sizeof v);
    return v;
}

/* the k-th smallest ink value of the line and the one after it in sorted order (hw_order_pair), by radix selection
   over passes of the ink rows (row: room for one row); 1 on a NaN */
static int lean_order_pair(lean_ink *it, float *row, int k, double *out)
{
    const int n = it->w * it->h;
    uint32_t prefix = 0, mask = 0;
    int rank = k;
    for (int shift = 24; shift >= 0; shift -= 8) {
        uint32_t hist[256];
        memset(hist, 0, sizeof hist);
        lean_ink_start(it);
        for (int y = 0; y < it->h; y++) {
            lean_ink_row(it, row);
            for (int x = 0; x < it->w; x++) {
                if (shift == 24 && row[x] != row[x])
                    return 1;
                const uint32_t key = lean_key(row[x]);
                if ((key & mask) == prefix)
                    hist[(key >> shift) & 255u]++;
            }
        }
        uint32_t b = 0;
        while ((uint32_t)rank >= hist[b]) {
            rank -= (int)hist[b];
            b++;
        }
        prefix |= b << shift;
        mask |= 255u << shift;
        if (shift == 0) {
            out[0] = (double)lean_value(prefix);
            if (k + 1 >= n)
                out[1] = out[0];
            else if ((uint32_t)rank + 1 < hist[b])
                out[1] = out[0];
            else {
                uint32_t next = 0xffffffffu;
                lean_ink_start(it);
                for (int y = 0; y < it->h; y++) {
                    lean_ink_row(it, row);
                    for (int x = 0; x < it->w; x++) {
                        const uint32_t key = lean_key(row[x]);
                        if (key > prefix && key <= next)
                            next = key;
                    }
                }
                out[1] = (double)lean_value(next);
            }
        }
    }
    return 0;
}

/* hw_percentile_np with lean_order_pair */
static int lean_percentile(lean_ink *it, float *row, double q, double *out)
{
    const size_t n = (size_t)it->w * it->h;
    const double virtual = (double)(n - 1) * (q / 100.0);
    int k;
    double t;
    if (virtual >= (double)(n - 1)) {
        k = (int)n - 1;
        t = virtual + 1.0;
    } else {
        k = (int)virtual;
        t = virtual - (double)k;
    }
    double pair[2];
    if (lean_order_pair(it, row, k, pair))
        return 1;
    const float lo = (float)pair[0], hi = (float)pair[1], diff = hi - lo;
    *out = t >= 0.5 ? (double)(hi - diff * (float)(1.0 - t)) : (double)(lo + diff * (float)t);
    return 0;
}
#endif

size_t hw_word_work_size(int w, int h, const hw_word_settings *s)
{
    if (w < 1 || h < 1)
        return 0;
    int f, rw, rh;
    reduced_size(w, h, s, &f, &rw, &rh);
#ifdef HW_LEAN_WORD
    {
        const size_t loc = lean_location_size(f, rw, rh), rs = LEAN_ROUND(resample_bound(rw, rh, s));
        return 8 + LEAN_ROUND((size_t)rw * rh) + (loc > rs ? loc : rs);
    }
#endif
    const size_t n = (size_t)rw * rh;
    const int r = rh / 4 > 4 ? rh / 4 : 4;
    const size_t box = (size_t)(rh + 2 * r + 2) * (rw + 2 * r + 2);
    return 16 * 8 + n                            /* reduced line */
           + 3 * n * sizeof(float)               /* a, background (then the scratch of the percentile), ink */
           + box * sizeof(double)                /* integral image of hw_box_mean */
           + 4 * n                               /* masks */
           + (size_t)(rh + 2) * sizeof(int32_t) + (size_t)(rw + 1) * sizeof(int32_t)
           + n                                   /* word */
           + resample_bound(rw, rh, s);
}

typedef struct {
    hw_line line;
    float *a, *bg, *ink, *scratch;
    double *box;
    uint8_t *m0, *m1, *m2, *m3, *word;
    int32_t *profile, *columns;
    void *resample;
    size_t resample_size;
    /* strongest: a float32 value, kept exactly in a double */
    double strongest;
} hw_word_state;

#ifndef HW_LEAN_WORD
/*
 * The line reduced (hw_reduce_l), its ink relative to the local paper
 * brightness and the 99.5th percentile of the ink (hw_percentile_np).
 */
static int word_start(const uint8_t *gray, int w, int h, const hw_word_settings *s, void *work, size_t work_size,
                      hw_word_state *st)
{
    if (w < 1 || h < 1 || !gray || !work)
        return -1;
    int f, rw, rh;
    reduced_size(w, h, s, &f, &rw, &rh);
    const size_t n = (size_t)rw * rh;
    const int r = rh / 4 > 4 ? rh / 4 : 4;
    hw_arena ar = hw_arena_of(work, work_size);
    uint8_t *red = f > 1 ? hw_take(&ar, n) : NULL;
    st->a = hw_take(&ar, n * sizeof(float));
    st->bg = hw_take(&ar, n * sizeof(float));
    st->ink = hw_take(&ar, n * sizeof(float));
    st->box = hw_take(&ar, (size_t)(rh + 2 * r + 2) * (rw + 2 * r + 2) * sizeof(double));
    st->m0 = hw_take(&ar, n);
    st->m1 = hw_take(&ar, n);
    st->m2 = hw_take(&ar, n);
    st->m3 = hw_take(&ar, n);
    st->profile = hw_take(&ar, (size_t)(rh + 2) * sizeof(int32_t));
    st->columns = hw_take(&ar, (size_t)(rw + 1) * sizeof(int32_t));
    st->word = hw_take(&ar, n);
    st->resample_size = resample_bound(rw, rh, s);
    st->resample = hw_take(&ar, st->resample_size);
    if (ar.failed)
        return -1;
    if (f > 1)
        hw_reduce_l(gray, w, h, f, red);
    st->line = (hw_line){f, rw, rh, (int)n, f > 1 ? red : gray};
    for (size_t i = 0; i < n; i++)
        st->a[i] = (float)st->line.pixels[i];
    /* background: box mean of a with a radius of max(4, rows / 4) */
    hw_box_mean(st->a, rh, rw, r, st->box, st->bg);
    /* ink = (background - a) / max(0.5 * background, 1), clipped to [0, 1], float32 throughout */
    for (size_t i = 0; i < n; i++) {
        const float half = 0.5f * st->bg[i];
        const float d = (st->bg[i] - st->a[i]) / (half > 1.0f ? half : 1.0f);
        st->ink[i] = d < 0.0f ? 0.0f : d > 1.0f ? 1.0f : d;
    }
    /* strongest = percentile(ink, 99.5), its work in the background plane (not read again) */
    st->scratch = st->bg;
    if (hw_percentile_np(st->ink, n, 99.5, st->scratch, &st->strongest))
        return -1;
    return 0;
}
#endif

/* strongest < 0.08, compared in float32 (the type of the ink) */
static int too_faint(const hw_word_state *st)
{
    return (float)st->strongest < 0.08f;
}

/* max(floor, factor * strongest): the product in float32, kept only if larger than the floor (compared in float32) */
static double scaled_max(const hw_word_state *st, double floor, double factor)
{
    const float p = (float)factor * (float)st->strongest;
    return p > (float)floor ? (double)p : floor;
}

#ifndef HW_LEAN_WORD
/* the pixels of `lines` in horizontal runs of at least min_length, then widened by one row up and down */
static void long_runs(const uint8_t *lines, int h, int w, int min_length, uint8_t *runs, uint8_t *tmp)
{
    const size_t n = (size_t)h * w;
    hw_remove_long_runs(lines, h, w, min_length, tmp);
    for (size_t i = 0; i < n; i++)
        tmp[i] = lines[i] & !tmp[i];
    /* each row ORed with the original row above it, then each row with the new row below it */
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const size_t i = (size_t)y * w + x;
            runs[i] = tmp[i] | (y > 0 ? tmp[i - w] : 0);
        }
    for (int y = 0; y < h - 1; y++)
        for (int x = 0; x < w; x++) {
            const size_t i = (size_t)y * w + x;
            runs[i] |= runs[i + w];
        }
}
#endif

/*
 * Rows [*y0, *y1) of the main line of text, from the inked pixels of each row (profile): blocks of rows above 8 % of the fullest row (at least 2 pixels), joined
 * across gaps of at most 2 rows; the block of largest ink (the first on a tie), extended to the inked rows around it.
 * 0 if none.
 */
static int profile_rows(const int32_t *profile, int h, int *y0, int *y1)
{
    int32_t top = 0;
    for (int y = 0; y < h; y++)
        top = profile[y] > top ? profile[y] : top;
    if (top == 0)
        return 0;
    const double p = 0.08 * (double)top, limit = p > 2 ? p : 2.0;
    int start = -1, nb = 0, best0 = 0, best1 = 0;
    long long best = -1;
    int b0 = 0, b1 = 0;   /* the block being built */
    for (int y = 0; y <= h; y++) {
        const int on = y < h && (double)profile[y] > limit;
        if (on && start < 0)
            start = y;
        else if (!on && start >= 0) {
            if (nb && start - b1 <= 2)
                b1 = y;
            else {
                if (nb) {   /* the previous block is final: kept if its sum is larger, the first one on equality */
                    long long sum = 0;
                    for (int i = b0; i < b1; i++)
                        sum += profile[i];
                    if (sum > best) {
                        best = sum;
                        best0 = b0;
                        best1 = b1;
                    }
                }
                b0 = start;
                b1 = y;
                nb++;
            }
            start = -1;
        }
    }
    if (!nb)
        return 0;
    {
        long long sum = 0;
        for (int i = b0; i < b1; i++)
            sum += profile[i];
        if (sum > best) {
            best0 = b0;
            best1 = b1;
        }
    }
    while (best0 > 0 && profile[best0 - 1] > 0)
        best0--;
    while (best1 < h && profile[best1] > 0)
        best1++;
    *y0 = best0;
    *y1 = best1;
    return 1;
}

#ifndef HW_LEAN_WORD
/* profile_rows of the row sums of mask (h x w bytes) */
static int text_rows(const uint8_t *mask, int h, int w, int32_t *profile, int *y0, int *y1)
{
    for (int y = 0; y < h; y++) {
        int32_t c = 0;
        for (int x = 0; x < w; x++)
            c += mask[(size_t)y * w + x];
        profile[y] = c;
    }
    return profile_rows(profile, h, y0, y1);
}
#endif

/*
 * Inked columns (ink: the inked pixels of each column of the text rows) grouped where they are more than
 * `height` apart; first and last column of the groups holding at least 3 % of
 * the ink. 0 if no group is kept.
 */
static int column_groups(const int32_t *ink, int w, int height, int *first, int *last)
{
    long long total = 0;
    for (int x = 0; x < w; x++)
        total += ink[x];
    if (total == 0)
        return 0;
    const double limit = 0.03 * (double)total;
    int found = 0, g0 = -1, prev = -1;
    long long gsum = 0;
    for (int x = 0; x <= w; x++) {
        const int inked = x < w && ink[x] > 0;
        if (inked && g0 >= 0 && x - prev > height) {   /* a new group */
            if ((double)gsum >= limit) {
                if (!found)
                    *first = g0;
                *last = prev;
                found = 1;
            }
            g0 = -1;
        }
        if (inked) {
            if (g0 < 0) {
                g0 = x;
                gsum = 0;
            }
            gsum += ink[x];
            prev = x;
        }
    }
    if (g0 >= 0 && (double)gsum >= limit) {
        if (!found)
            *first = g0;
        *last = prev;
        found = 1;
    }
    return found;
}

#ifndef HW_LEAN_WORD
/* column_groups of the column sums of rows [y0, y1) of mask */
static int word_columns(const uint8_t *mask, int w, int y0, int y1, int height, int32_t *ink, int *first, int *last)
{
    for (int x = 0; x < w; x++) {
        int32_t c = 0;
        for (int y = y0; y < y1; y++)
            c += mask[(size_t)y * w + x];
        ink[x] = c;
    }
    return column_groups(ink, w, height, first, last);
}
#endif

#ifdef HW_LEAN_WORD
/* the bits [x0, x1) of a row set */
static void lean_set_bits(uint8_t *row, int x0, int x1)
{
    for (int x = x0; x < x1; x++)
        row[x >> 3] |= (uint8_t)(1u << (x & 7));
}

static inline int lean_bit(const uint8_t *row, int x)
{
    return row[x >> 3] >> (x & 7) & 1;
}

int hw_locate_word(const uint8_t *gray, int w, int h, const hw_word_settings *s, void *work, size_t work_size,
                   uint8_t *out, int *box)
{
    if (!out || !box || w < 1 || h < 1 || !gray || !work)
        return -1;
    int f, rw, rh;
    reduced_size(w, h, s, &f, &rw, &rh);
    const size_t n = (size_t)rw * rh, stride = ((size_t)rw + 7) / 8;
    const int r = rh / 4 > 4 ? rh / 4 : 4;
    hw_arena ar = hw_arena_of(work, work_size);
    uint8_t *word = hw_take(&ar, n);
    const size_t loc = lean_location_size(f, rw, rh), rs = LEAN_ROUND(resample_bound(rw, rh, s));
    uint8_t *u = hw_take(&ar, loc > rs ? loc : rs);
    if (ar.failed)
        return -1;
    hw_arena la = hw_arena_of(u, loc);
    uint8_t *red = f > 1 ? hw_take(&la, n) : NULL;
    uint8_t *mask = hw_take(&la, stride * rh);
    uint8_t *ring = hw_take(&la, 3 * LEAN_ROUND(stride));
    int32_t *profile = hw_take(&la, (size_t)(rh + 2) * sizeof(int32_t));
    int32_t *columns = hw_take(&la, (size_t)(rw + 1) * sizeof(int32_t));
    uint32_t *col = hw_take(&la, (size_t)rw * sizeof(uint32_t));
    float *bg = hw_take(&la, (size_t)rw * sizeof(float));
    float *row = hw_take(&la, (size_t)rw * sizeof(float));
    if (la.failed)
        return -1;
    if (f > 1)
        hw_reduce_l(gray, w, h, f, red);
    lean_ink it = {f > 1 ? red : gray, rw, rh, r, 0, col, bg};
    hw_word_state st;
    if (lean_percentile(&it, row, 99.5, &st.strongest))
        return -1;
    if (too_faint(&st))
        return 0;
    const float threshold = (float)scaled_max(&st, 0.06, 0.35);
    /* mask = ink > threshold; faint = ink > 0.5 * threshold (both compared in float32); the long runs of faint ink
       (at least `rule` pixels), widened by one row up and down, are taken out of the mask */
    const float half = 0.5f * threshold;
    int rule;
    if (s->rule_text_heights < 0)
        rule = rw / 4;
    else
        rule = (int)(s->rule_text_heights * (double)rh / s->rule_crop_heights);
    rule = rule > 24 ? rule : 24;
    uint8_t *runs[3] = {ring, ring + LEAN_ROUND(stride), ring + 2 * LEAN_ROUND(stride)};
    memset(mask, 0, stride * rh);
    lean_ink_start(&it);
    for (int y = 0; y <= rh; y++) {
        if (y < rh) {
            lean_ink_row(&it, row);
            uint8_t *m = mask + (size_t)y * stride, *lr = runs[y % 3];
            memset(lr, 0, stride);
            int x = 0;
            while (x < rw) {
                if (!(row[x] > half)) {
                    x++;
                    continue;
                }
                int e = x;
                while (e < rw && row[e] > half) {
                    if (row[e] > threshold)
                        m[e >> 3] |= (uint8_t)(1u << (e & 7));
                    e++;
                }
                if (e - x >= rule)
                    lean_set_bits(lr, x, e);
                x = e;
            }
        }
        if (y >= 1) {   /* row y - 1 is final: the runs of rows y - 2, y - 1 and y taken out */
            const int k = y - 1;
            uint8_t *m = mask + (size_t)k * stride;
            const uint8_t *a = k >= 1 ? runs[(k - 1) % 3] : NULL, *b = runs[k % 3], *c = y < rh ? runs[y % 3] : NULL;
            int32_t count = 0;
            for (size_t i = 0; i < stride; i++) {
                const uint8_t cut = (uint8_t)(b[i] | (a ? a[i] : 0) | (c ? c[i] : 0));
                m[i] &= (uint8_t)~cut;
                count += __builtin_popcount(m[i]);
            }
            profile[k] = count;
        }
    }
    int y0, y1, c0 = 0, c1 = 0;
    if (!profile_rows(profile, rh, &y0, &y1))
        return 0;
    const int height = y1 - y0;
    for (int x = 0; x < rw; x++) {
        int32_t c = 0;
        for (int y = y0; y < y1; y++)
            c += lean_bit(mask + (size_t)y * stride, x);
        columns[x] = c;
    }
    if (!column_groups(columns, rw, height, &c0, &c1))
        return 0;
    const int my = (int)(0.15 * height), mx = (int)(0.2 * height);
    y0 = y0 - my > 0 ? y0 - my : 0;
    y1 = y1 + my + 1 < rh ? y1 + my + 1 : rh;
    const int x0 = c0 - mx > 0 ? c0 - mx : 0, x1 = c1 + mx + 1 < rw ? c1 + mx + 1 : rw;
    const int ww = x1 - x0, wh = y1 - y0;
    /* the masked ink of the word box, times 255 in float32, truncated to a byte (the ink rows computed again) */
    lean_ink_start(&it);
    for (int y = 0; y < y1; y++) {
        lean_ink_row(&it, row);
        if (y < y0)
            continue;
        const uint8_t *m = mask + (size_t)y * stride;
        for (int x = 0; x < ww; x++) {
            const float v = row[x + x0] * (lean_bit(m, x + x0) ? 1.0f : 0.0f);
            word[(size_t)(y - y0) * ww + x] = (uint8_t)(v * 255.0f);
        }
    }
    long long width = hw_round_half_even((double)ww * s->input_height / wh);
    width = width < 8 ? 8 : width;
    width = width > s->max_input_width ? s->max_input_width : width;
    if (hw_resample_work_size(ww, wh, (int)width, s->input_height, 1) > rs)
        return -1;
    if (hw_resample_l(word, ww, wh, (int)width, s->input_height, 1, u, out))
        return -1;
    box[0] = x0 * f;
    box[1] = y0 * f;
    box[2] = x1 * f;
    box[3] = y1 * f;
    return (int)width;
}
#else
int hw_locate_word(const uint8_t *gray, int w, int h, const hw_word_settings *s, void *work, size_t work_size,
                   uint8_t *out, int *box)
{
    hw_word_state st;
    if (!out || !box || word_start(gray, w, h, s, work, work_size, &st))
        return -1;
    if (too_faint(&st))
        return 0;
    const int rw = st.line.w, rh = st.line.h;
    const size_t n = (size_t)st.line.n;
    const float threshold = (float)scaled_max(&st, 0.06, 0.35);
    /* mask = ink > threshold; faint = ink > 0.5 * threshold (both compared in float32) */
    uint8_t *mask = st.m0, *faint = st.m1, *runs = st.m2;
    const float half = 0.5f * threshold;
    for (size_t i = 0; i < n; i++) {
        mask[i] = st.ink[i] > threshold;
        faint[i] = st.ink[i] > half;
    }
    int rule;
    if (s->rule_text_heights < 0)
        rule = rw / 4;
    else
        rule = (int)(s->rule_text_heights * (double)rh / s->rule_crop_heights);
    long_runs(faint, rh, rw, rule > 24 ? rule : 24, runs, st.m3);
    for (size_t i = 0; i < n; i++)
        mask[i] &= !runs[i];
    int y0, y1, c0 = 0, c1 = 0;
    if (!text_rows(mask, rh, rw, st.profile, &y0, &y1))
        return 0;
    const int height = y1 - y0;
    if (!word_columns(mask, rw, y0, y1, height, st.columns, &c0, &c1))
        return 0;
    const int my = (int)(0.15 * height), mx = (int)(0.2 * height);
    y0 = y0 - my > 0 ? y0 - my : 0;
    y1 = y1 + my + 1 < rh ? y1 + my + 1 : rh;
    const int x0 = c0 - mx > 0 ? c0 - mx : 0, x1 = c1 + mx + 1 < rw ? c1 + mx + 1 : rw;
    const int ww = x1 - x0, wh = y1 - y0;
    /* the masked ink of the word box, times 255 in float32, truncated to a byte */
    for (int y = 0; y < wh; y++)
        for (int x = 0; x < ww; x++) {
            const size_t i = (size_t)(y + y0) * rw + x + x0;
            const float v = st.ink[i] * (mask[i] ? 1.0f : 0.0f);
            st.word[(size_t)y * ww + x] = (uint8_t)(v * 255.0f);
        }
    long long width = hw_round_half_even((double)ww * s->input_height / wh);
    width = width < 8 ? 8 : width;
    width = width > s->max_input_width ? s->max_input_width : width;
    if (hw_resample_work_size(ww, wh, (int)width, s->input_height, 1) > st.resample_size)
        return -1;
    if (hw_resample_l(st.word, ww, wh, (int)width, s->input_height, 1, st.resample, out))
        return -1;
    const int f = st.line.factor;
    box[0] = x0 * f;
    box[1] = y0 * f;
    box[2] = x1 * f;
    box[3] = y1 * f;
    return (int)width;
}
#endif

/* ---------- decoding of the reader outputs: log-sums and fingerprint digits ---------- */



void hw_merge_space(const float *lp, int classes, int frames, float *out)
{
    memcpy(out, lp, (size_t)HW_NUM_CLASSES * frames * sizeof(float));
    if (classes > HW_NUM_CLASSES)
        for (int t = 0; t < frames; t++)
            out[t] = hw_logaddexpf_np(lp[t], lp[(size_t)HW_NUM_CLASSES * frames + t]);
}

void hw_combine_forms(const float *full, const float *shortf, int n, float penalty, int abbreviations, float *out,
                      float *lead)
{
    for (int i = 0; i < n; i++) {
        out[i] = full[i];
        lead[i] = -__builtin_inf();
        if (abbreviations && hw_is_finite(shortf[i])) {
            const float penalized = shortf[i] - penalty;
            lead[i] = penalized - full[i];
            out[i] = hw_logaddexpf_np(full[i], penalized);
        }
    }
}

/* Same combination for the decoder's compact output: n full scores followed by the abbreviated scores and their
   word indices. This avoids materializing a second n-word array in the crop memo. */
void hw_combine_raw_forms(const float *raw, const int32_t *abbreviable, int abbreviated, int n, float penalty,
                          int abbreviations, float *out, float *lead)
{
    for (int i = 0; i < n; i++) {
        out[i] = raw[i];
        lead[i] = -__builtin_inf();
    }
    if (abbreviations)
        for (int k = 0; k < abbreviated; k++) {
            const int i = abbreviable[k];
            const float short_score = raw[n + k];
            if (hw_is_finite(short_score)) {
                const float penalized = short_score - penalty;
                lead[i] = penalized - raw[i];
                out[i] = hw_logaddexpf_np(raw[i], penalized);
            }
        }
}

/* p: exp in float64 of the outputs with the space merged into the blank (hw_merge_space), HW_NUM_CLASSES x frames */
static void merged_probabilities(const float *lp, int classes, int frames, double *p)
{
    for (size_t i = 0; i < (size_t)HW_NUM_CLASSES * frames; i++)
        p[i] = hw_exp((double)lp[i]);
    if (classes > HW_NUM_CLASSES)
        for (int t = 0; t < frames; t++)
            p[t] = hw_exp((double)hw_logaddexpf_np(lp[t], lp[(size_t)HW_NUM_CLASSES * frames + t]));
}

/* exp of a log-probability for the lattice: 0 below the floor of the lattice (exp(-40) < 2^-56 < exp(-38.8)) */
static float lattice_exp(float x)
{
    return x < -40.0f ? 0.0f : hw_lattice_floor(hw_expf(x));
}

/* merged_probabilities in float, for the lattice of the fingerprint, with the floor of the lattice */
static void lattice_probabilities(const float *lp, int classes, int frames, float *p)
{
    for (size_t i = 0; i < (size_t)HW_NUM_CLASSES * frames; i++)
        p[i] = lattice_exp(lp[i]);
    if (classes > HW_NUM_CLASSES)
        for (int t = 0; t < frames; t++)
            p[t] = lattice_exp(hw_logaddexpf_np(lp[t], lp[(size_t)HW_NUM_CLASSES * frames + t]));
}

/* the posterior of the frames added to `post`: en * b * e, the product en * b kept when it is at least 2^-64 and
 * the weight e of the frame when it is at least 2^-56, so that every term is a normal float (at least 2^-120) */
static void add_posterior(float *post, const float *en, const float *b, double weight, int cell)
{
    if (!(weight >= (double)HW_LATTICE_FLOOR))
        return;
    const float e = (float)weight;
    for (int i = 0; i < cell; i++) {
        const float a = en[i] * b[i];
        if (a >= 0x1p-64f)
            post[i] += a * e;
    }
}

/* a copy in float of n values of a table of the engine (double), for the lattice; room advances past it */
static const float *lattice_table(const double *a, size_t n, float **room)
{
    float *out = *room;
    for (size_t i = 0; i < n; i++)
        out[i] = (float)a[i];
    *room += n;
    return out;
}

size_t hw_number_work_size(int frames, int count)
{
    return ((size_t)HW_NUM_CLASSES * frames + 2 * (size_t)frames + 10 * (size_t)count) * sizeof(double);
}

void hw_number_probabilities(const float *lp, int classes, int frames, int count, double *work, double *out)
{
    double *p = work, *other = p + (size_t)HW_NUM_CLASSES * frames, *digit_sum = other + frames;
    double *run1 = digit_sum + frames, *gap1 = run1 + count, *run2 = gap1 + count, *gap2 = run2 + count;
    double *n1 = gap2 + count, *n2 = n1 + count, *n3 = n2 + count, *n4 = n3 + count;
    int *first = (int *)(n4 + count), *second = first + count;
    merged_probabilities(lp, classes, frames, p);
    /* other: the sum of all classes minus the sum of the digits, each summed over the rows in their order */
    for (int t = 0; t < frames; t++) {
        double a = p[t], d = p[(size_t)HW_FIRST_DIGIT * frames + t];
        for (int c = 1; c < HW_NUM_CLASSES; c++)
            a += p[(size_t)c * frames + t];
        for (int c = HW_FIRST_DIGIT + 1; c < HW_NUM_CLASSES; c++)
            d += p[(size_t)c * frames + t];
        other[t] = a - d;
    }
    for (int i = 0; i < count; i++) {
        const int number = i + 1;
        first[i] = number >= 10 ? number / 10 : number;
        second[i] = number % 10;
        run1[i] = gap1[i] = run2[i] = gap2[i] = 0.0;
    }
    double start = 1.0;
    for (int t = 0; t < frames; t++) {
        const double o = other[t];
        const double *d = p + (size_t)HW_FIRST_DIGIT * frames + t;   /* d[k * frames]: digit k */
        for (int i = 0; i < count; i++) {
            const int two = i + 1 >= 10, repeat = two && first[i] == second[i];
            n1[i] = (start + run1[i]) * d[(size_t)first[i] * frames];
            n2[i] = (gap1[i] + run1[i]) * o;
            n3[i] = two ? (run2[i] + gap1[i] + (repeat ? 0.0 : run1[i])) * d[(size_t)second[i] * frames] : 0.0;
            n4[i] = (gap2[i] + run2[i]) * o;
        }
        for (int i = 0; i < count; i++) {
            run1[i] = n1[i];
            gap1[i] = n2[i];
            run2[i] = n3[i];
            gap2[i] = n4[i];
        }
        start = start * o;
    }
    for (int i = 0; i < count; i++)
        out[i] = i + 1 >= 10 ? run2[i] + gap2[i] : run1[i] + gap1[i];
}


static void log_total(const float *h_on, const float *h_off, int count, int batch, int length,
                      double log_scale, float *flat, double *out);

/*
 * Fingerprint posteriors with a checkpointed forward pass. The probabilities of a frame are computed when the frame is
 * read (the same lattice_exp of the same outputs), so no table of classes x frames is kept. The forward pass keeps the
 * lattice state (start, q_on, q_off, h_on, h_off) at the first frame of each segment of `seg` frames; the backward
 * pass then runs over the segments from the last one, each one first run forward again from its checkpoint to give its
 * entering states. The lattice computes the same values in the same order, so the outputs are the same bits as with
 * the entering states of all frames kept (frames x length x 16 floats).
 */

/* lattice state of one checkpoint, in floats: start, q_on, q_off, h_on, h_off */
static size_t lattice_state(int length, int count, int longest)
{
    return (size_t)count * (1 + 2 * (size_t)longest + 2 * (size_t)length * 16);
}

/* frames per segment: the smallest size of the checkpoints and of the entering states of one segment */
static int posterior_segment(int frames, int length, int count, int longest)
{
    const size_t state = lattice_state(length, count, longest), cell = (size_t)length * 16;
    int best = frames > 0 ? frames : 1;
    size_t smallest = (size_t)best * cell;
    for (int seg = 1; seg < frames; seg++) {
        const size_t n = (size_t)((frames + seg - 1) / seg - 1) * state + (size_t)seg * cell;
        if (n < smallest) {
            smallest = n;
            best = seg;
        }
    }
    return best;
}

/* floats of the work after the scales (see hw_digit_posteriors for the layout) */
static size_t posterior_floats(int frames, int length, int count, int longest)
{
    const size_t cell = (size_t)length * 16, state = lattice_state(length, count, longest);
    const int seg = posterior_segment(frames, length, count, longest);
    const size_t segments = frames > 0 ? (size_t)((frames + seg - 1) / seg) : 1;
    size_t lattice = (size_t)count * (length * 17 + 16 + longest);
    if (lattice < 4 * cell)
        lattice = 4 * cell;
    return HW_NUM_CLASSES                       /* probabilities of one frame */
           + cell                               /* mask */
           + state                              /* start, q_on, q_off, h_on, h_off */
           + (size_t)seg * cell                 /* entering states of one segment */
           + lattice                            /* work of hw_fp_lattice, then the backward pass's temporaries */
           + 2 * cell                           /* b_on, b_off */
           + 2 * (size_t)count * longest        /* copies of valid and differs in float */
           + cell                               /* posterior in float */
           + (segments - 1) * state;            /* checkpoints */
}

size_t hw_digit_posteriors_work_size(int frames, int length, int count, int longest)
{
    return (size_t)(frames > 0 ? frames : 0) * sizeof(double)
           + posterior_floats(frames, length, count, longest) * sizeof(float);
}

/* lattice probabilities of frame t (lattice_probabilities for one frame): HW_NUM_CLASSES floats */
static void frame_probabilities(const float *lp, int classes, int frames, int t, float *p)
{
    for (int c = 0; c < HW_NUM_CLASSES; c++)
        p[c] = lattice_exp(lp[(size_t)c * frames + t]);
    if (classes > HW_NUM_CLASSES)
        p[0] = lattice_exp(hw_logaddexpf_np(lp[t], lp[(size_t)HW_NUM_CLASSES * frames + t]));
}

int hw_digit_posteriors(const float *lp, int classes, int frames, int length, int count, int longest,
                        const int32_t *labels, const double *valid, const double *differs, const int32_t *last,
                        const uint8_t *same_as_last, const int32_t *hex_classes, double *work,
                        double *log_likelihood, double *posterior)
{
    const int cell = length * 16, seg = posterior_segment(frames, length, count, longest);
    const size_t state = lattice_state(length, count, longest);
    size_t lattice_size = (size_t)count * (length * 17 + 16 + longest);
    if (lattice_size < 4 * (size_t)cell)
        lattice_size = 4 * (size_t)cell;
    /* the layout of the work: the scales in double, then floats */
    double *scales = work;
    float *p = (float *)(scales + (frames > 0 ? frames : 0)), *mask = p + HW_NUM_CLASSES, *start = mask + cell;
    float *q_on = start + count, *q_off = q_on + (size_t)count * longest, *h_on = q_off + (size_t)count * longest;
    float *h_off = h_on + (size_t)count * cell, *entering = h_off + (size_t)count * cell;
    float *lattice = entering + (size_t)seg * cell;
    float *onward = lattice, *n_on = onward + cell, *n_off = n_on + cell, *total = n_off + cell;
    float *b_on = lattice + lattice_size, *b_off = b_on + cell;
    float *room = b_off + cell;
    const float *valid_l = lattice_table(valid, (size_t)count * longest, &room);
    const float *differs_l = lattice_table(differs, (size_t)count * longest, &room);
    float *post = room;   /* the posterior summed in float, copied to `posterior` at the end */
    float *checkpoints = post + cell;   /* state at the first frame of segments 1, 2, ... */
    for (int i = 0; i < cell; i++)
        mask[i] = 1.0;
    for (int k = 0; k < count; k++)
        start[k] = 1.0;
    memset(q_on, 0, (size_t)count * longest * sizeof(float));
    memset(q_off, 0, (size_t)count * longest * sizeof(float));
    memset(h_on, 0, (size_t)count * cell * sizeof(float));
    memset(h_off, 0, (size_t)count * cell * sizeof(float));
    double log_scale = 0.0;
    /* forward pass: the scales of all frames and the checkpoints */
    for (int t = 0; t < frames; t++) {
        if (t > 0 && t % seg == 0)
            memcpy(checkpoints + (size_t)(t / seg - 1) * state, start, state * sizeof(float));
        frame_probabilities(lp, classes, frames, t, p);
        hw_fp_lattice(p, HW_NUM_CLASSES, 1, mask, 1, length, count, longest, labels, valid_l, differs_l, last,
                      same_as_last, hex_classes, start, q_on, q_off, h_on, h_off, &log_scale, NULL, scales + t,
                      lattice);
    }
    double ll;
    log_total(h_on, h_off, count, 1, length, log_scale, lattice, &ll);   /* the work of hw_fp_lattice is free again */
    if (!hw_is_finite(ll)) {
        *log_likelihood = -__builtin_inf();
        for (int i = 0; i < cell; i++)
            posterior[i] = 1.0 / 16;
        return 0;
    }
    *log_likelihood = ll;
    for (int i = 0; i < cell; i++) {
        b_on[i] = 0.0;
        b_off[i] = 0.0;
    }
    for (int c = 0; c < 16; c++)
        b_on[(length - 1) * 16 + c] = b_off[(length - 1) * 16 + c] = 1.0;
    double back_scale = 0.0;
    for (int i = 0; i < cell; i++)
        post[i] = 0;
    float blank_next = 0, digits_next[16];   /* probabilities of frame t + 1 for the backward step to frame t */
    for (int s = (frames - 1) / seg; s >= 0; s--) {
        const int t0 = s * seg, t1 = t0 + seg < frames ? t0 + seg : frames;
        /* the entering states of the segment, from its checkpoint (the scales are kept from the forward pass) */
        if (s == 0) {
            for (int k = 0; k < count; k++)
                start[k] = 1.0;
            memset(start + count, 0, (state - (size_t)count) * sizeof(float));
        } else {
            memcpy(start, checkpoints + (size_t)(s - 1) * state, state * sizeof(float));
        }
        double unused = 0.0;
        for (int t = t0; t < t1; t++) {
            frame_probabilities(lp, classes, frames, t, p);
            hw_fp_lattice(p, HW_NUM_CLASSES, 1, mask, 1, length, count, longest, labels, valid_l, differs_l, last,
                          same_as_last, hex_classes, start, q_on, q_off, h_on, h_off, &unused,
                          entering + (size_t)(t - t0) * cell, NULL, lattice);
        }
        for (int t = t1 - 1; t >= t0; t--) {
            if (t == frames - 1) {
                add_posterior(post, entering + (size_t)(t - t0) * cell, b_on,
                              hw_exp((scales[frames - 1] + back_scale) - ll), cell);
            } else {
                const float blank = blank_next;
                const float *digits = digits_next;
                for (int j = 0; j < length; j++)
                    for (int c = 0; c < 16; c++)
                        onward[j * 16 + c] = j < length - 1 ? digits[c] * b_on[(j + 1) * 16 + c] : (float)0;
                for (int j = 0; j < length; j++)
                    total[j] = hw_sum_f_np(onward + j * 16, 16);
                for (int j = 0; j < length; j++)
                    for (int c = 0; c < 16; c++) {
                        const int i = j * 16 + c;
                        n_on[i] = digits[c] * b_on[i] + blank * b_off[i] + total[j] - onward[i];
                        n_off[i] = blank * b_off[i] + total[j];
                    }
                float top_on = n_on[0], top_off = n_off[0];
                for (int i = 1; i < cell; i++) {
                    top_on = n_on[i] > top_on ? n_on[i] : top_on;
                    top_off = n_off[i] > top_off ? n_off[i] : top_off;
                }
                const float scale = top_off > top_on ? top_off : top_on;
                if (scale <= 0)
                    goto done;
                for (int i = 0; i < cell; i++) {
                    b_on[i] = hw_lattice_floor(n_on[i] / scale);
                    b_off[i] = hw_lattice_floor(n_off[i] / scale);
                }
                back_scale += hw_log((double)scale);
                if (hw_is_finite(scales[t]))
                    add_posterior(post, entering + (size_t)(t - t0) * cell, b_on,
                                  hw_exp((scales[t] + back_scale) - ll), cell);
            }
            /* frame t's probabilities for the step to frame t - 1 */
            frame_probabilities(lp, classes, frames, t, p);
            blank_next = p[0];
            for (int c = 0; c < 16; c++)
                digits_next[c] = p[hex_classes[c]];
        }
    }
done:
    for (int i = 0; i < cell; i++)
        posterior[i] = post[i];
    return 0;
}

/* ---------- rectified crop: a quad of the photo cut out and straightened ---------- */


/* length of a 2-vector: sqrt of its dot product with itself (as np.linalg.norm, not hypot) */
static double norm2(double x, double y)
{
    return __builtin_sqrt(x * x + y * y);
}

void hw_crop_size(const double *quad, int *w, int *h)
{
    const double *q = quad;   /* (x, y) of the 4 corners, clockwise from the top left */
    const long long cw = hw_round_np((norm2(q[2] - q[0], q[3] - q[1]) + norm2(q[4] - q[6], q[5] - q[7])) / 2);
    const long long ch = hw_round_np((norm2(q[6] - q[0], q[7] - q[1]) + norm2(q[4] - q[2], q[5] - q[3])) / 2);
    *w = cw > 4 ? (int)cw : 4;
    *h = ch > 4 ? (int)ch : 4;
}

/*
 * Solution of the 8 x 8 system a x = b (row-major a) by LU with partial
 * pivoting as reference LAPACK dgesv does it (dgetf2: first largest pivot,
 * column scaled by the reciprocal of the pivot, rank-one update; dgetrs:
 * forward then backward substitution). Returns 1 for a singular matrix.
 */
static int solve8(double a[8][8], double b[8])
{
    int piv[8];
    for (int j = 0; j < 8; j++) {
        int p = j;
        double best = a[j][j] < 0 ? -a[j][j] : a[j][j];
        for (int i = j + 1; i < 8; i++) {
            const double v = a[i][j] < 0 ? -a[i][j] : a[i][j];
            if (v > best) {
                best = v;
                p = i;
            }
        }
        piv[j] = p;
        if (a[p][j] == 0.0)
            return 1;
        if (p != j)
            for (int k = 0; k < 8; k++) {
                const double t = a[j][k];
                a[j][k] = a[p][k];
                a[p][k] = t;
            }
        const double r = 1.0 / a[j][j];
        for (int i = j + 1; i < 8; i++)
            a[i][j] *= r;
        for (int i = j + 1; i < 8; i++)
            for (int k = j + 1; k < 8; k++)
                a[i][k] -= a[i][j] * a[j][k];
    }
    for (int j = 0; j < 8; j++)
        if (piv[j] != j) {
            const double t = b[j];
            b[j] = b[piv[j]];
            b[piv[j]] = t;
        }
    for (int j = 0; j < 8; j++)
        for (int i = j + 1; i < 8; i++)
            b[i] -= b[j] * a[i][j];
    for (int j = 7; j >= 0; j--) {
        b[j] /= a[j][j];
        for (int i = 0; i < j; i++)
            b[i] -= b[j] * a[i][j];
    }
    return 0;
}

int hw_homography(const double *src, const double *dst, double *coefficients)
{
    double a[8][8], b[8];
    for (int k = 0; k < 4; k++) {
        const double u = dst[2 * k], v = dst[2 * k + 1], x = src[2 * k], y = src[2 * k + 1];
        const double r0[8] = {u, v, 1, 0, 0, 0, -x * u, -x * v}, r1[8] = {0, 0, 0, u, v, 1, -y * u, -y * v};
        memcpy(a[2 * k], r0, sizeof r0);
        memcpy(a[2 * k + 1], r1, sizeof r1);
        b[2 * k] = x;
        b[2 * k + 1] = y;
    }
    if (solve8(a, b))
        return 1;
    memcpy(coefficients, b, sizeof b);
    return 0;
}

/* floor of a double as the FLOOR macro of Pillow (Geometry.c) computes it */
static int floor_pil(double v)
{
    if (v >= 0.0)
        return (int)v;
    const int i = (int)v;
    return (double)i == v ? i : i - 1;
}

/*
 * The pixels of a crop: Pillow's ImagingGenericTransform with perspective_transform and bilinear_filter8 (double).
 * HW_FLOAT_CROP=2 (for a processor without double in its FPU): float first, with a bound on its error; the pixel is
 *   kept when no decision of the double path (inside the photo, floor of each coordinate, truncation of the value) can
 *   differ within the bound, and computed again in double otherwise: the bits of Pillow, the same result as without
 *   the option. On a processor with double in its FPU, the double path alone is faster.
 */
#if defined(HW_FLOAT_CROP) && HW_FLOAT_CROP != 2
#error "HW_FLOAT_CROP: only 2 (float with a bound and a fallback to double, the same bits) is supported"
#endif
/* the pixel functions below serve the HW_FLOAT_CROP path only: the double path is written out in transform_part and
   transform_lazy */
#ifdef HW_FLOAT_CROP
typedef struct { const uint8_t *in; size_t stride; const struct lazy_reduced *lazy; } crop_source;
static inline uint8_t lazy_at_source(const crop_source *s, int x, int y);

static inline int crop_at(const crop_source *s, int x, int y)
{
    return s->lazy ? lazy_at_source(s, x, y) : s->in[(size_t)y * s->stride + x];
}

/* the pixel (x, y) of the crop in double, as Pillow */
static inline uint8_t crop_pixel_d(const double *a, const crop_source *s, int w, int h, int fill, int x, int y)
{
    const double xi = x + 0.5, yi = y + 0.5;
    double xin = (a[0] * xi + a[1] * yi + a[2]) / (a[6] * xi + a[7] * yi + 1);
    double yin = (a[3] * xi + a[4] * yi + a[5]) / (a[6] * xi + a[7] * yi + 1);
    /* outside the photo: the fill color; a NaN (degenerate quad) too */
    if (!(xin >= 0.0 && xin < w && yin >= 0.0 && yin < h))
        return (uint8_t)fill;
    xin -= 0.5;
    yin -= 0.5;
    const int xx = floor_pil(xin), yy = floor_pil(yin);
    const double dx = xin - xx, dy = yin - yy;
    const int yc = yy < 0 ? 0 : yy < h ? yy : h - 1;
    const int x0 = xx < 0 ? 0 : xx < w ? xx : w - 1, x1 = xx + 1 < 0 ? 0 : xx + 1 < w ? xx + 1 : w - 1;
    const int p0 = crop_at(s, x0, yc), p1 = crop_at(s, x1, yc);
    double v1 = p0 + (p1 - p0) * dx, v2;
    if (yy + 1 >= 0 && yy + 1 < h) {
        const int q0 = crop_at(s, x0, yy + 1), q1 = crop_at(s, x1, yy + 1);
        v2 = q0 + (q1 - q0) * dx;
    } else
        v2 = v1;
    v1 = v1 + (v2 - v1) * dy;
    return (uint8_t)v1;
}

static inline int floor_f(float v)
{
    if (v >= 0.0f)
        return (int)v;
    const int i = (int)v;
    return (float)i == v ? i : i - 1;
}

static inline float abs_f(float v)
{
    return v < 0.0f ? -v : v;
}

/* distance from v to the nearest integer */
static inline float off_integer(float v)
{
    const float d = v - (float)floor_f(v);
    return d < 0.5f ? d : 1.0f - d;
}

/*
 * The pixel (x, y) in float into *o; with `check`, 0 (and *o unchanged) when the double path could decide otherwise.
 * Bound on the error of xin (and yin): the coefficients rounded to float (u = 2^-24 relative), three products and
 * sums on the numerator and on the denominator (3u of the sum of the absolute terms each), the division and the
 * subtraction of 0.5 (u each); taken 1.5 times, plus 2^-20. The value: each interpolation adds the gradient times the
 * bound of its coordinate, and 2^-12 covers the roundings of values below 256 (16 roundings of at most 2^-16).
 */
static inline int crop_pixel_f(const float *a, const crop_source *s, int w, int h, int fill, int x, int y, int check,
                               uint8_t *o)
{
    const float u = 0x1p-24f;
    const float xi = (float)x + 0.5f, yi = (float)y + 0.5f;
    const float t0 = a[0] * xi, t1 = a[1] * yi, t3 = a[3] * xi, t4 = a[4] * yi, t6 = a[6] * xi, t7 = a[7] * yi;
    const float den = t6 + t7 + 1.0f;
    float xin = (t0 + t1 + a[2]) / den, yin = (t3 + t4 + a[5]) / den;
    float ex = 0.0f, ey = 0.0f;
    if (check) {
        const float ad = abs_f(den);
        if (!(ad > 1e-3f))
            return 0;
        const float sd = abs_f(t6) + abs_f(t7) + 1.0f;
        ex = 1.5f * (3.0f * u * (abs_f(t0) + abs_f(t1) + abs_f(a[2]) + abs_f(xin) * sd) / ad + 2.0f * u * (abs_f(xin) + 1.0f))
             + 0x1p-20f;
        ey = 1.5f * (3.0f * u * (abs_f(t3) + abs_f(t4) + abs_f(a[5]) + abs_f(yin) * sd) / ad + 2.0f * u * (abs_f(yin) + 1.0f))
             + 0x1p-20f;
        /* the test of the photo bounds, and NaN */
        if (!(abs_f(xin) > ex && abs_f(xin - (float)w) > ex && abs_f(yin) > ey && abs_f(yin - (float)h) > ey))
            return 0;
    }
    if (!(xin >= 0.0f && xin < (float)w && yin >= 0.0f && yin < (float)h)) {
        *o = (uint8_t)fill;
        return 1;
    }
    xin -= 0.5f;
    yin -= 0.5f;
    if (check && !(off_integer(xin) > ex && off_integer(yin) > ey))
        return 0;
    const int xx = floor_f(xin), yy = floor_f(yin);
    const float dx = xin - (float)xx, dy = yin - (float)yy;
    const int yc = yy < 0 ? 0 : yy < h ? yy : h - 1;
    const int x0 = xx < 0 ? 0 : xx < w ? xx : w - 1, x1 = xx + 1 < 0 ? 0 : xx + 1 < w ? xx + 1 : w - 1;
    const int p0 = crop_at(s, x0, yc), p1 = crop_at(s, x1, yc);
    float v1 = (float)p0 + (float)(p1 - p0) * dx, v2, e1 = abs_f((float)(p1 - p0)) * ex, e2;
    if (yy + 1 >= 0 && yy + 1 < h) {
        const int q0 = crop_at(s, x0, yy + 1), q1 = crop_at(s, x1, yy + 1);
        v2 = (float)q0 + (float)(q1 - q0) * dx;
        e2 = abs_f((float)(q1 - q0)) * ex;
    } else {
        v2 = v1;
        e2 = e1;
    }
    const float v = v1 + (v2 - v1) * dy;
    /* equal neighbours: v is their value exactly, in float as in double */
    if (check && !(e1 == 0.0f && e2 == 0.0f && v2 == v1)) {
        const float ev = (e1 > e2 ? e1 : e2) + (abs_f(v2 - v1) + 1.0f) * ey + 0x1p-12f;
        if (!(off_integer(v) > ev))
            return 0;
    }
    *o = (uint8_t)v;
    return 1;
}

#ifdef HW_CROP_STATS
#include <stdio.h>
long long hw_crop_pixels, hw_crop_fallbacks;   /* HW_FLOAT_CROP: pixels, pixels computed again in double */
__attribute__((destructor)) static void crop_stats(void)
{
    fprintf(stderr, "crop_stats %lld %lld\n", hw_crop_pixels, hw_crop_fallbacks);
}
#endif

/* the pixel (x, y) of a crop with coefficients a (double) and af (float) */
static inline uint8_t crop_pixel(const double *a, const float *af, const crop_source *s, int w, int h, int fill, int x,
                                 int y)
{
    uint8_t o;
#ifdef HW_CROP_STATS
    hw_crop_pixels++;
#endif
    if (crop_pixel_f(af, s, w, h, fill, x, y, 1, &o))
        return o;
#ifdef HW_CROP_STATS
    hw_crop_fallbacks++;
#endif
    return crop_pixel_d(a, s, w, h, fill, x, y);
}
#endif

typedef struct { const uint8_t *in; int w, h, stride; const double *a; int ow, oh, fill; uint8_t *out; } transform_job;

/* rows [y0, y1) of hw_transform_perspective */
static void transform_part(void *ctx, int part)
{
    const transform_job *j = ctx;
    const int w = j->w, h = j->h, ow = j->ow, fill = j->fill, y0 = part ? j->oh / 2 : 0, y1 = part ? j->oh : j->oh / 2;
#ifndef HW_FLOAT_CROP
    const uint8_t *in = j->in;
    const size_t stride = (size_t)j->stride;
    /* the coefficients in locals (the stores to out could alias them) and the products by yi once per row: the same
     * operations in the same order as (a0 xi + a1 yi + a2) / (a6 xi + a7 yi + 1); xi, a half-integer, exact */
    const double a0 = j->a[0], a1 = j->a[1], a2 = j->a[2], a3 = j->a[3], a4 = j->a[4], a5 = j->a[5], a6 = j->a[6],
                 a7 = j->a[7];
    uint8_t *out = j->out;
    for (int y = y0; y < y1; y++) {
        const double yi = y + 0.5, a1y = a1 * yi, a4y = a4 * yi, a7y = a7 * yi;
        double xi = 0.5;
        for (int x = 0; x < ow; x++, xi += 1.0) {
            const double d = a6 * xi + a7y + 1;
            double xin = (a0 * xi + a1y + a2) / d;
            double yin = (a3 * xi + a4y + a5) / d;
            uint8_t *o = out + (size_t)y * ow + x;
            /* outside the photo: the fill color; a NaN (degenerate quad) too */
            if (!(xin >= 0.0 && xin < w && yin >= 0.0 && yin < h)) {
                *o = (uint8_t)fill;
                continue;
            }
            xin -= 0.5;
            yin -= 0.5;
            const int xx = floor_pil(xin), yy = floor_pil(yin);
            const double dx = xin - xx, dy = yin - yy;
            const int yc = yy < 0 ? 0 : yy < h ? yy : h - 1;
            const int x0 = xx < 0 ? 0 : xx < w ? xx : w - 1, x1 = xx + 1 < 0 ? 0 : xx + 1 < w ? xx + 1 : w - 1;
            const uint8_t *row = in + (size_t)yc * stride;
            double v1 = row[x0] + (row[x1] - row[x0]) * dx, v2;
            if (yy + 1 >= 0 && yy + 1 < h) {
                row = in + (size_t)(yy + 1) * stride;
                v2 = row[x0] + (row[x1] - row[x0]) * dx;
            } else
                v2 = v1;
            v1 = v1 + (v2 - v1) * dy;
            *o = (uint8_t)v1;
        }
    }
#else
    const crop_source s = {j->in, (size_t)j->stride, NULL};
    float af[8];
    for (int i = 0; i < 8; i++)
        af[i] = (float)j->a[i];
    uint8_t *out = j->out;
    for (int y = y0; y < y1; y++)
        for (int x = 0; x < ow; x++)
            out[(size_t)y * ow + x] = crop_pixel(j->a, af, &s, w, h, fill, x, y);
#endif
}

void hw_transform_perspective_rows(const uint8_t *in, int w, int h, int stride, const double *a, int ow, int oh,
                                   int fill, uint8_t *out)
{
    /* the arithmetic of ImagingGenericTransform of Pillow with perspective_transform and bilinear_filter8 on an image
     * filled with `fill`; the rows in two halves (hw_halves) */
    transform_job j = {in, w, h, stride, a, ow, oh, fill, out};
    hw_halves(transform_part, &j);
}

void hw_transform_perspective(const uint8_t *in, int w, int h, const double *a, int ow, int oh, int fill,
                              uint8_t *out)
{
    hw_transform_perspective_rows(in, w, h, w, a, ow, oh, fill, out);
}

int hw_rectified_crop(const uint8_t *photo, int w, int h, const double *quad, int fill, int capacity, uint8_t *out,
                      int *size)
{
    int cw, ch;
    hw_crop_size(quad, &cw, &ch);
    size[0] = cw;
    size[1] = ch;
    if ((long long)cw * ch > capacity)
        return 2;
    const double dst[8] = {0, 0, cw, 0, cw, ch, 0, ch};
    double a[8];
    if (hw_homography(quad, dst, a))
        return 1;
    hw_transform_perspective(photo, w, h, a, cw, ch, fill, out);
    return 0;
}


/* ---------- ink columns: strokes of a strip along a line ---------- */

size_t hw_ink_work_size(int rows, int width)
{
#ifdef HW_LEAN_INK
    (void)rows;
    return 4 * (size_t)width * sizeof(int32_t) + hw_ink_rows_work_size(width) + 64;
#endif
    const size_t n = (size_t)rows * width;
    return 3 * n * sizeof(float) + (size_t)(rows + 4) * (width + 4) * sizeof(double) + 3 * n + 4 * (size_t)width
           * sizeof(int32_t) + 64;
}

/* np.percentile(x, q) of the float32 values of n bytes counted in hist (hw_percentile_np: the same two order
   statistics, interpolated in float32) */
static double hist_percentile(const uint32_t *hist, size_t n, double q)
{
    const double virtual = (double)(n - 1) * (q / 100.0);
    size_t k;
    double t;
    if (virtual >= (double)(n - 1)) {
        k = n - 1;
        t = virtual + 1.0;
    } else {
        k = (size_t)virtual;
        t = virtual - (double)k;
    }
    const size_t k1 = k + 1 < n ? k + 1 : k;
    int v0 = -1, v1 = 255;
    size_t cum = 0;
    for (int v = 0; v < 256; v++) {
        cum += hist[v];
        if (v0 < 0 && cum > k)
            v0 = v;
        if (cum > k1) {
            v1 = v;
            break;
        }
    }
    const float lo = (float)v0, hi = (float)v1, diff = hi - lo;
    return t >= 0.5 ? (double)(hi - diff * (float)(1.0 - t)) : (double)(lo + diff * (float)t);
}

int hw_ink_limit(const uint8_t *strip, int rows, int width, int top, int bottom, int c0, int c1, double level,
                 double contrast, float *limit)
{
    uint32_t hist[256] = {0};
    const size_t n = (size_t)rows * width;
    for (size_t i = 0; i < n; i++)
        hist[strip[i]]++;
    const double background = hist_percentile(hist, n, 90);
    top = top < 0 ? 0 : top > rows ? rows : top;
    bottom = bottom < top ? top : bottom > rows ? rows : bottom;
    c0 = c0 < 0 ? 0 : c0 > width ? width : c0;
    c1 = c1 < c0 ? c0 : c1 > width ? width : c1;
    const size_t inside = (size_t)(bottom - top) * (c1 - c0);
    double ink = background;
    if (inside) {
        memset(hist, 0, sizeof hist);
        for (int y = top; y < bottom; y++)
            for (int x = c0; x < c1; x++)
                hist[strip[(size_t)y * width + x]]++;
        ink = hist_percentile(hist, inside, 3);
    }
    if (background - ink < contrast)
        return 0;
    *limit = (float)(background - level * (background - ink));
    return 1;
}

void hw_ink_column_dark(const uint8_t *strip, int rows, int width, float limit, double dark, uint8_t *column_dark)
{
    for (int x = 0; x < width; x++) {
        int32_t c = 0;
        for (int y = 0; y < rows; y++)
            c += (float)strip[(size_t)y * width + x] < limit;
        column_dark[x] = (double)c / rows >= dark;
    }
}

size_t hw_ink_rows_work_size(int width)
{
    return 5 * (size_t)width + 16;
}

/* the runs row y (strokes below the limit, long runs removed) into out */
static void runs_row(const uint8_t *strip, int width, float limit, int rule, int y, uint8_t *tmp, uint8_t *out)
{
    const uint8_t *p = strip + (size_t)y * width;
    for (int x = 0; x < width; x++)
        tmp[x] = (float)p[x] < limit;
    hw_remove_long_runs(tmp, 1, width, rule, out);
}

void hw_ink_clean_rows(const uint8_t *strip, int rows, int width, float limit, int rule, void *work,
                       void (*fn)(void *, int, const uint8_t *), void *user)
{
    uint8_t *ring = work, *tmp = ring + 3 * (size_t)width, *out = tmp + width;
    runs_row(strip, width, limit, rule, 0, tmp, ring);
    if (rows > 1)
        runs_row(strip, width, limit, rule, 1, tmp, ring + width);
    for (int y = 0; y < rows; y++) {
        if (y >= 1 && y + 1 < rows)
            runs_row(strip, width, limit, rule, y + 1, tmp, ring + (size_t)((y + 1) % 3) * width);
        const uint8_t *up = ring + (size_t)((y > 0 ? y - 1 : 0) % 3) * width, *mid = ring + (size_t)(y % 3) * width;
        const uint8_t *down = ring + (size_t)((y + 1 < rows ? y + 1 : rows - 1) % 3) * width;
        for (int x = 0; x < width; x++) {
            if (!mid[x]) {
                out[x] = 0;
                continue;
            }
            const int l = x > 0 ? x - 1 : 0, r = x + 1 < width ? x + 1 : width - 1;
            const int k = up[l] + up[x] + up[r] + mid[l] + mid[x] + mid[r] + down[l] + down[x] + down[r];
            out[x] = k >= 3;   /* the 3 x 3 box mean (float32) at least 2.5 / 9 */
        }
        fn(user, y, out);
    }
}

#ifdef HW_LEAN_INK
typedef struct {
    int top, bottom, width;
    int32_t *band, *counts, *weighted;
} ink_sums;

static void ink_row(void *user, int y, const uint8_t *row)
{
    ink_sums *u = user;
    const int in_band = y >= u->top && y < u->bottom;
    for (int x = 0; x < u->width; x++) {
        const int m = row[x];
        u->band[x] += in_band ? m : 0;
        u->counts[x] += m;
        u->weighted[x] += m * y;
    }
}
#endif

int hw_ink_columns(const uint8_t *strip, int rows, int width, int top, int bottom, int c0, int c1,
                   const hw_ink_settings *s, void *work, size_t work_size, uint8_t *inked, uint8_t *dark,
                   double *middle)
{
    if (rows < 1 || width < 1)
        return -1;
#ifdef HW_LEAN_INK
    {
        /* the same columns without arrays of the size of the strip (hw_ink_limit, hw_ink_clean_rows) */
        hw_arena ar = hw_arena_of(work, work_size);
        int32_t *band = hw_take(&ar, (size_t)width * sizeof(int32_t)), *counts = hw_take(&ar, (size_t)width * sizeof(int32_t));
        int32_t *weighted = hw_take(&ar, (size_t)width * sizeof(int32_t));
        uint8_t *column_dark = hw_take(&ar, (size_t)width * sizeof(int32_t)), *rw = hw_take(&ar, hw_ink_rows_work_size(width));
        if (ar.failed)
            return -1;
        float limit;
        if (!hw_ink_limit(strip, rows, width, top, bottom, c0, c1, s->level, s->contrast, &limit))
            return 0;
        top = top < 0 ? 0 : top > rows ? rows : top;
        bottom = bottom < top ? top : bottom > rows ? rows : bottom;
        hw_ink_column_dark(strip, rows, width, limit, s->dark, column_dark);
        const int rule = (int)(s->rule * rows / 2);
        memset(band, 0, (size_t)width * sizeof(int32_t));
        memset(counts, 0, (size_t)width * sizeof(int32_t));
        memset(weighted, 0, (size_t)width * sizeof(int32_t));
        ink_sums u = {top, bottom, width, band, counts, weighted};
        hw_ink_clean_rows(strip, rows, width, limit, rule > 3 ? rule : 3, rw, ink_row, &u);
        const double t = s->thick * rows / 2, thick = t > 2 ? t : 2.0;
        const int e = (int)(s->edge * rows / 2), near = e > 1 ? e : 1;
        for (int x = 0; x < width; x++) {
            int any = 0;
            for (int j = x - near; j <= x + near && !any; j++)
                any = j >= 0 && j < width && column_dark[j];
            dark[x] = (uint8_t)any;
            inked[x] = (double)band[x] >= thick && !any;
            const double half = rows / 2.0;
            middle[x] = counts[x] > 0 ? ((double)weighted[x] / (double)counts[x] - half) / half : __builtin_nan("");
        }
        return 1;
    }
#endif
    const size_t n = (size_t)rows * width;
    hw_arena ar = hw_arena_of(work, work_size);
    float *a = hw_take(&ar, n * sizeof(float)), *scratch = hw_take(&ar, n * sizeof(float)), *box = hw_take(&ar, n * sizeof(float));
    double *integral = hw_take(&ar, (size_t)(rows + 4) * (width + 4) * sizeof(double));
    uint8_t *mask = hw_take(&ar, n), *runs = hw_take(&ar, n), *inside_mask = hw_take(&ar, n);
    int32_t *counts = hw_take(&ar, (size_t)width * sizeof(int32_t)), *band = hw_take(&ar, (size_t)width * sizeof(int32_t));
    int32_t *weighted = hw_take(&ar, (size_t)width * sizeof(int32_t)), *column_dark = hw_take(&ar, (size_t)width * sizeof(int32_t));
    if (ar.failed)
        return -1;
    (void)inside_mask;
    for (size_t i = 0; i < n; i++)
        a[i] = (float)strip[i];
    /* background: 90th percentile of the strip; ink: 3rd percentile of rows [top, bottom) and columns [c0, c1),
     * bounds clipped to the strip */
    double background, ink;
    if (hw_percentile_np(a, n, 90, scratch, &background))
        return -1;
    top = top < 0 ? 0 : top > rows ? rows : top;
    bottom = bottom < top ? top : bottom > rows ? rows : bottom;
    c0 = c0 < 0 ? 0 : c0 > width ? width : c0;
    c1 = c1 < c0 ? c0 : c1 > width ? width : c1;
    const size_t inside = (size_t)(bottom - top) * (c1 - c0);
    if (inside) {
        size_t m = 0;
        for (int y = top; y < bottom; y++)
            for (int x = c0; x < c1; x++)
                box[m++] = a[(size_t)y * width + x];
        if (hw_percentile_np(box, inside, 3, scratch, &ink))
            return -1;
    } else
        ink = background;
    if (background - ink < s->contrast)
        return 0;
    /* mask = a < background - level * (background - ink), compared in float32 */
    const float limit = (float)(background - s->level * (background - ink));
    for (size_t i = 0; i < n; i++)
        mask[i] = a[i] < limit;
    /* a column is dark when its share of mask pixels reaches s->dark */
    for (int x = 0; x < width; x++) {
        int32_t c = 0;
        for (int y = 0; y < rows; y++)
            c += mask[(size_t)y * width + x];
        column_dark[x] = (double)c / rows >= s->dark;
    }
    /* runs of at least max(3, (int)(rule * rows / 2)) pixels removed (ruled lines) */
    const int rule = (int)(s->rule * rows / 2);
    hw_remove_long_runs(mask, rows, width, rule > 3 ? rule : 3, runs);
    /* isolated pixels removed: kept where the 3 x 3 box mean (float32) is at least 2.5 / 9 */
    for (size_t i = 0; i < n; i++)
        a[i] = (float)runs[i];
    hw_box_mean(a, rows, width, 1, integral, box);
    const float isolated = (float)(2.5 / 9);
    for (size_t i = 0; i < n; i++)
        mask[i] = runs[i] && box[i] >= isolated;
    /* inked: at least max(2, thick * rows / 2) mask pixels in rows [top, bottom), and no dark column near */
    const double t = s->thick * rows / 2, thick = t > 2 ? t : 2.0;
    for (int x = 0; x < width; x++) {
        int32_t b = 0, c = 0, w = 0;
        for (int y = 0; y < rows; y++) {
            const int m = mask[(size_t)y * width + x];
            if (y >= top && y < bottom)
                b += m;
            c += m;
            w += m * y;
        }
        band[x] = b;
        counts[x] = c;
        weighted[x] = w;
    }
    /* dark: a dark column within `near` columns */
    const int e = (int)(s->edge * rows / 2), near = e > 1 ? e : 1;
    for (int x = 0; x < width; x++) {
        int any = 0;
        for (int j = x - near; j <= x + near && !any; j++)
            any = j >= 0 && j < width && column_dark[j];
        dark[x] = (uint8_t)any;
        inked[x] = (double)band[x] >= thick && !any;
        /* middle = (mean row of the ink - rows / 2) / (rows / 2), NaN without ink */
        const double half = rows / 2.0;
        middle[x] = counts[x] > 0 ? ((double)weighted[x] / (double)counts[x] - half) / half : __builtin_nan("");
    }
    return 1;
}


/* ---------- fingerprint forward pass: log-likelihood of a line under each mask of digits ---------- */

/*
 * Log-likelihood of each of `batch` masks after a lattice run: log of the sum of the states h_on and h_off at the
 * last digit, over the prefixes and the 16 digits, plus the log scale. The order of the sums is the one numpy
 * follows: a single mask as one pairwise sum over the count x 16 values, prefix after prefix; several masks prefix
 * by prefix (a pairwise sum of 16 values each, added in turn to 0), in float. flat: count x 16 floats.
 */
static void log_total(const float *h_on, const float *h_off, int count, int batch, int length,
                      double log_scale, float *flat, double *out)
{
    for (int b = 0; b < batch; b++) {
        float sums[2];
        for (int part = 0; part < 2; part++) {
            const float *h = part ? h_off : h_on;
            if (batch == 1) {
                for (int k = 0; k < count; k++)
                    memcpy(flat + k * 16, h + ((size_t)k * length + length - 1) * 16, 16 * sizeof(float));
                sums[part] = hw_sum_f_np(flat, count * 16);
            } else {
                float acc = 0;
                for (int k = 0; k < count; k++)
                    acc += hw_pairwise_f(h + (((size_t)k * batch + b) * length + length - 1) * 16, 16);
                sums[part] = acc;
            }
        }
        out[b] = hw_log((double)(sums[0] + sums[1])) + log_scale;
    }
}

size_t hw_fp_forward_work_size(int frames, int batch, int length, int count, int longest)
{
    return ((size_t)HW_NUM_CLASSES * frames + (size_t)count * (1 + 2 * longest)
            + 2 * (size_t)count * batch * length * 16
            + (size_t)count * (batch * length * 17 + 16 + longest) + (size_t)count * 16
            + 2 * (size_t)count * longest + (size_t)batch * length * 16)
#ifdef HW_LEAN_SEARCH
           * sizeof(float);    /* board: every part of the work is in float (the tables copied in float too) */
#else
           * sizeof(double);   /* copies of the tables in float */
#endif
}

void hw_fp_forward(const float *lp, int classes, int frames, const double *mask, int batch, int length, int count,
                   int longest, const int32_t *labels, const double *valid, const double *differs,
                   const int32_t *last, const uint8_t *same_as_last, const int32_t *hex_classes, double *work,
                   double *out)
{
    const size_t cell = (size_t)batch * length * 16;
    float *p = (float *)work, *start = p + (size_t)HW_NUM_CLASSES * frames, *q_on = start + count;
    float *q_off = q_on + (size_t)count * longest, *h_on = q_off + (size_t)count * longest;
    float *h_off = h_on + (size_t)count * cell, *lattice = h_off + (size_t)count * cell;
    float *flat = lattice + (size_t)count * (batch * length * 17 + 16 + longest);
    float *room = flat + (size_t)count * 16;
    const float *valid_l = lattice_table(valid, (size_t)count * longest, &room);
    const float *differs_l = lattice_table(differs, (size_t)count * longest, &room);
    const float *mask_l = lattice_table(mask, cell, &room);
    lattice_probabilities(lp, classes, frames, p);
    for (int k = 0; k < count; k++)
        start[k] = 1.0;
    memset(q_on, 0, (size_t)count * longest * sizeof(float));
    memset(q_off, 0, (size_t)count * longest * sizeof(float));
    memset(h_on, 0, (size_t)count * cell * sizeof(float));
    memset(h_off, 0, (size_t)count * cell * sizeof(float));
    double log_scale = 0.0;
    if (frames)
        hw_fp_lattice(p, HW_NUM_CLASSES, frames, mask_l, batch, length, count, longest, labels, valid_l, differs_l, last,
                      same_as_last, hex_classes, start, q_on, q_off, h_on, h_off, &log_scale, NULL, NULL, lattice);
    log_total(h_on, h_off, count, batch, length, log_scale, flat, out);
}


/* ---------- CTC of a short text: log-probabilities of the numbers ---------- */

/*
 * log P(labels | frames) by the CTC forward algorithm, blank = class 0, on lp (HW_NUM_CLASSES x frames float32,
 * merged), in float64 with hw_logaddexp_np: the states of a step are computed from those of the previous one, the
 * skip transitions added after the others. work: 2 * (2 * length + 1) doubles.
 */
static double ctc_text(const float *lp, int frames, const int32_t *labels, int length, double *work)
{
    if (length < 0 || frames < 1)
        return -__builtin_inf();
    const int n = 2 * length + 1;
    double *a = work, *previous = work + n;
    for (int i = 0; i < n; i++)
        a[i] = -__builtin_inf();
#define EXT(i) ((i) % 2 ? labels[(i) / 2] : 0)
    a[0] = (double)lp[0];
    if (n > 1)
        a[1] = (double)lp[(size_t)EXT(1) * frames];
    for (int t = 1; t < frames; t++) {
        memcpy(previous, a, (size_t)n * sizeof(double));
        for (int i = 1; i < n; i++)
            a[i] = hw_logaddexp_np(previous[i], previous[i - 1]);
        for (int i = 3; i < n; i += 2)
            if (labels[i / 2] != labels[i / 2 - 1])
                a[i] = hw_logaddexp_np(a[i], previous[i - 2]);
        for (int i = 0; i < n; i++)
            a[i] = a[i] + (double)lp[(size_t)EXT(i) * frames + t];
    }
#undef EXT
    return n > 1 ? hw_logaddexp_np(a[n - 1], a[n - 2]) : a[0];
}

void hw_number_ctc(const float *lp, int frames, int count, const int32_t *labels, const int32_t *lengths,
                   const int32_t *values, int max_number, double *work, double *out)
{
    double *scores = work, *scratch = work + max_number;
    for (int v = 0; v < max_number; v++)
        scores[v] = -__builtin_inf();
    /* the log-probability of each label string added (logaddexp) to the score of its value, in the order of the
     * labels */
    for (int i = 0; i < count; i++) {
        const double x = ctc_text(lp, frames, labels + 2 * i, lengths[i], scratch);
        scores[values[i]] = hw_logaddexp_np(scores[values[i]], x);
    }
    /* scores normalized: exp(score - logaddexp of all scores, left to right) */
    double total = scores[0];
    for (int v = 1; v < max_number; v++)
        total = hw_logaddexp_np(total, scores[v]);
    for (int v = 0; v < max_number; v++)
        out[v] = hw_exp(scores[v] - total);
}

/* ---------- analysis: choice of the seed among the readings of its words ---------- */

#define HW_AN_OTHERS 8   /* other words kept per uncertain position (an_mark adds at most 3) */

typedef struct {
    int n, rs, os, width, compensated, m, nvalid, status, nmarked;
    int compacted;   /* HW_LEAN_SEARCH: 1 once made compact, the arrays read only by the run left out */
    double min_alternative, chance, total, confidence;
} an_head;

typedef struct {
    an_head *h;
    int32_t *rcount, *rid, *best, *ocount, *oid, *oj, *opt, *vidx, *mnemonic, *order, *ucount, *uid, *sort_a, *sort_b,
        *out;
    double *rp, *ologq, *logp, *p, *vsum, *bsum, *q, *q_out, *w;
    uint8_t *valid, *marked;
    void *beam_work;
} an_view;

/* the arrays of the state, cut in the same order for the same sizes from `base` (offsets only if base is NULL);
   returns the bytes needed. compacted (HW_LEAN_SEARCH): oj, ologq, p and valid, read only by the run, take no room */
static size_t an_layout(uint8_t *base, int n, int rs, int os, int width, int compacted, an_view *v)
{
    size_t at = 0;
#ifdef HW_LEAN_SEARCH
    const size_t run = compacted ? 0 : 1;
#else
    const size_t run = 1;
    (void)compacted;
#endif
#define AN_TAKE(member, bytes) (v->member = base ? (void *)(base + at) : NULL, at += ((size_t)(bytes) + 7) & ~(size_t)7)
    const size_t nr = (size_t)n * rs, no = (size_t)n * os, cand = (size_t)rs + 1;
    const size_t scratch = (size_t)(rs > width ? rs : width) > (size_t)n ? (size_t)(rs > width ? rs : width) : (size_t)n;
    AN_TAKE(h, sizeof(an_head));
    AN_TAKE(rcount, n * sizeof(int32_t));
    AN_TAKE(rid, nr * sizeof(int32_t));
    AN_TAKE(rp, nr * sizeof(double));
    AN_TAKE(best, n * sizeof(int32_t));
    AN_TAKE(ocount, n * sizeof(int32_t));
    AN_TAKE(oid, no * sizeof(int32_t));
    AN_TAKE(oj, run * no * sizeof(int32_t));
    AN_TAKE(ologq, run * no * sizeof(double));
    AN_TAKE(logp, width * sizeof(double));
    AN_TAKE(p, run * width * sizeof(double));
    AN_TAKE(opt, (size_t)width * n * sizeof(int32_t));
    AN_TAKE(valid, run * width);
    AN_TAKE(vsum, no * sizeof(double));
    AN_TAKE(bsum, no * sizeof(double));
    AN_TAKE(vidx, width * sizeof(int32_t));
    AN_TAKE(mnemonic, n * sizeof(int32_t));
    AN_TAKE(order, n * sizeof(int32_t));
    AN_TAKE(ucount, n * sizeof(int32_t));
    AN_TAKE(uid, (size_t)n * HW_AN_OTHERS * sizeof(int32_t));
    AN_TAKE(marked, n);
    AN_TAKE(sort_a, cand * sizeof(int32_t));
    AN_TAKE(sort_b, cand * sizeof(int32_t));
    AN_TAKE(out, cand * sizeof(int32_t));
    AN_TAKE(q, cand * sizeof(double));
    AN_TAKE(q_out, cand * sizeof(double));
    AN_TAKE(w, scratch * sizeof(double));   /* w and beam_work: the work of the run (hw_analysis_compact) */
    AN_TAKE(beam_work, hw_seed_beam_work_size(n, os, width));
#undef AN_TAKE
    return at;
}

size_t hw_analysis_size(int n, int stride, int max_readings, int width)
{
    if (n < 1 || stride < 1 || max_readings < 1 || width < 1)
        return 0;
    an_view v;
    return an_layout(NULL, n, stride, max_readings < stride ? max_readings : stride, width, 0, &v);
}


static double an_abs(double x)
{
    return x < 0 ? -x : x;
}

/* sum of n >= 1 floats from left to right, starting from 0: plain, or with `compensated` the Neumaier compensated sum
   (the arithmetic of Python's sum() from 3.12; plain up to 3.11) */
static double py_sum(const double *x, int n, int compensated)
{
    double hi = 0.0 + x[0], lo = 0.0;
    for (int i = 1; i < n; i++) {
        if (!compensated) {
            hi += x[i];
            continue;
        }
        const double t = hi + x[i];
        if (an_abs(hi) >= an_abs(x[i]))
            lo += (hi - t) + x[i];
        else
            lo += (x[i] - t) + hi;
        hi = t;
    }
    if (compensated && lo != 0.0 && hw_is_finite(lo))
        hi += lo;
    return hi;
}

double hw_py_sum(const double *x, int n, int compensated)
{
    return n ? py_sum(x, n, compensated) : 0.0;
}

/* reading of word id at position k, or -1 */
static int an_reading(const an_view *v, int k, int32_t id)
{
    const int32_t *r = v->rid + (size_t)k * v->h->rs;
    for (int j = 0; j < v->rcount[k]; j++)
        if (r[j] == id)
            return j;
    return -1;
}

static int32_t an_chosen(const an_view *v, int k)
{
    return v->rid[(size_t)k * v->h->rs + v->mnemonic[k]];
}

/*
 * Probability of word id at position k: its reading probability when no seed is valid; otherwise the probability of
 * the valid seeds holding it, plus the share passing the checksum by chance of its probability not enumerated by the
 * beam, over the total of the valid seeds; at most 1.
 */
static double an_word_probability(const an_view *v, int k, int32_t id)
{
    const int j = an_reading(v, k, id);
    const double p = j < 0 ? 0.0 : v->rp[(size_t)k * v->h->rs + j];
    if (!v->h->nvalid)
        return p;
    double valid = 0.0, enumerated = 0.0;
    for (int o = 0; o < v->ocount[k]; o++)
        if (v->oid[(size_t)k * v->h->os + o] == id) {
            valid = v->vsum[(size_t)k * v->h->os + o];
            enumerated = v->bsum[(size_t)k * v->h->os + o];
            break;
        }
    const double d = p - enumerated;
    const double x = (valid + v->h->chance * (d > 0.0 ? d : 0.0)) / v->h->total;
    return x < 1.0 ? x : 1.0;
}

typedef struct {
    const double *q, *p;
} an_keys;

/* decreasing q, then decreasing p: a strictly before b */
static int an_cmp_qp(const void *a, const void *b, const void *context)
{
    const an_keys *c = context;
    const int i = *(const int32_t *)a, j = *(const int32_t *)b;
    if (c->q[i] != c->q[j])
        return -c->q[i] < -c->q[j] ? -1 : 1;
    return -c->p[i] < -c->p[j] ? -1 : 0;
}

/* decreasing q: a strictly before b */
static int an_cmp_q(const void *a, const void *b, const void *context)
{
    const an_keys *c = context;
    return -c->q[*(const int32_t *)a] < -c->q[*(const int32_t *)b] ? -1 : 0;
}

/*
 * Words proposed at position k: the chosen word and the first n - 1 other readings of probability >= min_alternative
 * (by decreasing word probability, then reading probability), all sorted by decreasing word probability (stable).
 * Writes their reading indices (out) and word probabilities (q_out); returns their count.
 */
static int an_options(const an_view *v, int k, int n, int32_t *out, double *q_out)
{
    const int rs = v->h->rs;
    const double *p = v->rp + (size_t)k * rs;
    const int32_t chosen = v->mnemonic[k];
    int32_t *others = v->sort_a;
    int count = 0;
    for (int j = 0; j < v->rcount[k]; j++)
        if (j != chosen && p[j] >= v->h->min_alternative)
            others[count++] = j;
    v->q[chosen] = an_word_probability(v, k, v->rid[(size_t)k * rs + chosen]);
    for (int i = 0; i < count; i++)
        v->q[others[i]] = an_word_probability(v, k, v->rid[(size_t)k * rs + others[i]]);
    an_keys keys = {v->q, p};
    hw_stable_sort(others, count, sizeof(int32_t), an_cmp_qp, &keys, v->sort_b);
    /* the first n - 1 others; for n < 1, all but the last 1 - n (the semantics of a Python slice [:n - 1]) */
    int keep = n - 1 >= 0 ? (n - 1 < count ? n - 1 : count) : (count + n - 1 > 0 ? count + n - 1 : 0);
    out[0] = chosen;
    memcpy(out + 1, others, (size_t)keep * sizeof(int32_t));
    hw_stable_sort(out, keep + 1, sizeof(int32_t), an_cmp_q, &keys, v->sort_b);
    for (int i = 0; i <= keep; i++)
        q_out[i] = v->q[out[i]];
    return keep + 1;
}

/* position k marked uncertain (once, in the order of marking), with the words an_options proposes for it (n = 4)
   other than the chosen one, without repeats, at most HW_AN_OTHERS */
static void an_mark(an_view *v, int k)
{
    if (!v->marked[k]) {
        v->marked[k] = 1;
        v->order[v->h->nmarked++] = k;
        v->ucount[k] = 0;
    }
    int32_t idx[HW_AN_OTHERS + 1];
    double q[HW_AN_OTHERS + 1];
    const int count = an_options(v, k, 4, idx, q);
    int32_t *u = v->uid + (size_t)k * HW_AN_OTHERS;
    for (int i = 0; i < count; i++) {
        const int32_t id = v->rid[(size_t)k * v->h->rs + idx[i]];
        if (idx[i] == v->mnemonic[k])
            continue;
        int seen = 0;
        for (int j = 0; j < v->ucount[k]; j++)
            seen |= u[j] == id;
        if (!seen && v->ucount[k] < HW_AN_OTHERS)
            u[v->ucount[k]++] = id;
    }
}

static void an_mark_all(an_view *v)
{
    for (int k = 0; k < v->h->n; k++)
        if (v->rcount[k] > 1)
            an_mark(v, k);
}

/* decreasing p: a strictly before b */
static int an_cmp_p(const void *a, const void *b, const void *context)
{
    const double *p = context;
    return -p[*(const int32_t *)a] < -p[*(const int32_t *)b] ? -1 : 0;
}

int hw_analysis_run(void *state, size_t size, int n, int stride, const int32_t *counts, const int32_t *ids,
                    const double *scores, const hw_analysis_settings *s, const int32_t *doubtful, int ndoubtful)
{
    if ((s->no_checksum ? n < 1 : n < 3 || n % 3) || n > 24 || stride < 1 || s->max_readings < 1 || s->width < 1
        || s->width > 32767 || stride > 32767)   /* the links of the beam hold a parent and a reading in 16 bits */
        return -1;
    for (int k = 0; k < n; k++)
        if (counts[k] < 1 || counts[k] > stride)
            return -1;
    for (int i = 0; i < ndoubtful; i++)
        if (doubtful[i] < 0 || doubtful[i] >= n)
            return -1;
    const int os = s->max_readings < stride ? s->max_readings : stride;
    an_view v;
    if (!state || an_layout(NULL, n, stride, os, s->width, 0, &v) > size)
        return -1;
    an_layout(state, n, stride, os, s->width, 0, &v);
    double *work = v.w;
    an_head *h = v.h;
    memset(h, 0, sizeof *h);
    h->n = n, h->rs = stride, h->os = os, h->width = s->width, h->compensated = s->compensated;
    h->min_alternative = s->min_alternative;
    memset(v.marked, 0, n);
    int unknown = 0;
    for (int k = 0; k < n; k++) {
        /* softmax of the scores; a word read twice keeps its first place and its last probability */
        const double *sc = scores + (size_t)k * stride;
        const int32_t *id = ids + (size_t)k * stride;
        double top = sc[0];
        for (int j = 1; j < counts[k]; j++)
            if (sc[j] > top)
                top = sc[j];
        for (int j = 0; j < counts[k]; j++)
            work[j] = hw_exp(sc[j] - top);
        const double total = py_sum(work, counts[k], s->compensated);
        int32_t *rid = v.rid + (size_t)k * stride;
        double *rp = v.rp + (size_t)k * stride;
        int rc = 0;
        for (int j = 0; j < counts[k]; j++) {
            const double prob = work[j] / total;
            int at = 0;
            while (at < rc && rid[at] != id[j])
                at++;
            if (at == rc)
                rid[rc++] = id[j];
            rp[at] = prob;
        }
        v.rcount[k] = rc;
        int best = 0;
        for (int j = 1; j < rc; j++)
            if (rp[j] > rp[best])
                best = j;
        v.best[k] = best;
        /* the readings followed by the beam: most probable first (stable), at most max_readings, those of probability
         * >= min_alternative, or the most probable one alone */
        int32_t *order = v.sort_a;
        for (int j = 0; j < rc; j++)
            order[j] = j;
        hw_stable_sort(order, rc, sizeof(int32_t), an_cmp_p, rp, v.sort_b);
        const int top_n = rc < s->max_readings ? rc : s->max_readings;
        int oc = 0;
        for (int i = 0; i < top_n; i++)
            if (rp[order[i]] >= s->min_alternative) {
                v.oj[(size_t)k * os + oc] = order[i];
                oc++;
            }
        if (!oc)
            v.oj[(size_t)k * os + oc++] = order[0];
        for (int i = 0; i < oc; i++) {
            const int j = v.oj[(size_t)k * os + i];
            v.oid[(size_t)k * os + i] = rid[j];
            v.ologq[(size_t)k * os + i] = hw_log(rp[j]);
            unknown |= rid[j] < 0 || rid[j] >= 2048;
        }
        v.ocount[k] = oc;
    }
    if (unknown)
        return -2;   /* a word followed by the beam is not a BIP39 word */
    h->m = hw_seed_beam(n, os, v.ocount, v.oid, v.ologq, s->width, s->max_log_ratio, !s->no_checksum, v.logp, v.p,
                        v.opt, v.valid, v.vsum, v.bsum, v.beam_work);
    for (int i = 0; i < h->m; i++)
        if (v.valid[i])
            v.vidx[h->nvalid++] = i;
    if (!h->nvalid) {
        memcpy(v.mnemonic, v.best, n * sizeof(int32_t));
        h->status = 0;
        h->confidence = 0.0;
        an_mark_all(&v);
        return 0;
    }
    for (int k = 0; k < n; k++)
        v.mnemonic[k] = v.oj[(size_t)k * os + v.opt[(size_t)v.vidx[0] * n + k]];
    /* probability of the valid seeds: the enumerated ones, and the share of the others passing by chance */
    /* without a checksum, every combination left out of the beam would count as valid too */
    h->chance = s->no_checksum ? 1.0 : 1.0 / (double)(1 << (n / 3));
    for (int i = 0; i < h->nvalid; i++)
        work[i] = v.p[v.vidx[i]];
    const double valid = py_sum(work, h->nvalid, s->compensated), rest = 1.0 - py_sum(v.p, h->m, s->compensated);
    h->total = valid + h->chance * (rest > 0.0 ? rest : 0.0);
    h->confidence = v.p[v.vidx[0]] / h->total;
    if (h->confidence < s->min_plausible_seed)
        an_mark_all(&v);
    else {
        double *word_p = work;
        for (int k = 0; k < n; k++)
            word_p[k] = an_word_probability(&v, k, an_chosen(&v, k));
        for (int k = 0; k < n; k++)
            if (v.mnemonic[k] != v.best[k] || word_p[k] < s->min_confident_word)
                an_mark(&v, k);
        if (!h->nmarked && h->confidence < s->min_seed_probability) {
            int least = 0;
            for (int k = 1; k < n; k++)
                if (word_p[k] < word_p[least])
                    least = k;
            an_mark(&v, least);
        }
    }
    for (int i = 0; i < ndoubtful; i++)
        if (v.rcount[doubtful[i]] > 1)
            an_mark(&v, doubtful[i]);
    h->status = h->nmarked ? 1 : 2;
    return 0;
}

static void an_view_of(void *state, an_view *v)
{
    const an_head *h = state;
    an_layout(state, h->n, h->rs, h->os, h->width, h->compacted, v);
}

/* the state of a run made compact in place: the beams that are not valid seeds left out of logp, p, opt,
   valid and vidx (the valid ones kept in their order, vidx then 0, 1, ...), the work of the run (w, beam_work) left
   out. The functions on the state read the same values. Each array moves to an offset no larger than its own, the
   rows of a beam to a row no later than its own: memmove in the order of the layout */
size_t hw_analysis_compact(void *state)
{
    an_head *h = state;
    an_view src, dst;
    an_layout(state, h->n, h->rs, h->os, h->width, h->compacted, &src);
    const int n = h->n, nvalid = h->nvalid, width = nvalid > 0 ? nvalid : 1;
    const size_t no = (size_t)n * h->os, cand = (size_t)h->rs + 1;
#ifdef HW_LEAN_SEARCH
    const int lean = 1;
#else
    const int lean = 0;
#endif
    an_layout(state, n, h->rs, h->os, width, lean, &dst);
    for (int i = 0; i < nvalid; i++)
        dst.logp[i] = src.logp[src.vidx[i]];
    if (!lean)
        for (int i = 0; i < nvalid; i++)
            dst.p[i] = src.p[src.vidx[i]];
    for (int i = 0; i < nvalid; i++)
        memmove(dst.opt + (size_t)i * n, src.opt + (size_t)src.vidx[i] * n, (size_t)n * sizeof(int32_t));
    if (!lean)
        for (int i = 0; i < nvalid; i++)
            dst.valid[i] = src.valid[src.vidx[i]];
    memmove(dst.vsum, src.vsum, no * sizeof(double));
    memmove(dst.bsum, src.bsum, no * sizeof(double));
    for (int i = 0; i < nvalid; i++)
        dst.vidx[i] = i;
    memmove(dst.mnemonic, src.mnemonic, (size_t)n * sizeof(int32_t));
    memmove(dst.order, src.order, (size_t)n * sizeof(int32_t));
    memmove(dst.ucount, src.ucount, (size_t)n * sizeof(int32_t));
    memmove(dst.uid, src.uid, (size_t)n * HW_AN_OTHERS * sizeof(int32_t));
    memmove(dst.marked, src.marked, (size_t)n);
    memmove(dst.sort_a, src.sort_a, cand * sizeof(int32_t));
    memmove(dst.sort_b, src.sort_b, cand * sizeof(int32_t));
    memmove(dst.out, src.out, cand * sizeof(int32_t));
    memmove(dst.q, src.q, cand * sizeof(double));
    memmove(dst.q_out, src.q_out, cand * sizeof(double));
    h->width = width;
    h->m = nvalid;
    h->compacted = lean;
    return (size_t)((uint8_t *)dst.w - (uint8_t *)state);
}

int hw_analysis_result(void *state, int32_t *mnemonic, double *confidence, int32_t *uncertain_count)
{
    an_view v;
    an_view_of(state, &v);
    for (int k = 0; k < v.h->n; k++)
        mnemonic[k] = an_chosen(&v, k);
    *confidence = v.h->confidence;
    *uncertain_count = v.h->nmarked;
    return v.h->status;
}

int hw_analysis_uncertain(void *state, int i, int32_t *position, int32_t *others)
{
    an_view v;
    an_view_of(state, &v);
    if (i < 0 || i >= v.h->nmarked)
        return -1;
    const int k = v.order[i];
    *position = k;
    memcpy(others, v.uid + (size_t)k * HW_AN_OTHERS, v.ucount[k] * sizeof(int32_t));
    return v.ucount[k];
}

int hw_analysis_valid(void *state, int count, double *log_p, int32_t *ids)
{
    an_view v;
    an_view_of(state, &v);
    const int n = v.h->n, c = count < v.h->nvalid ? (count > 0 ? count : 0) : v.h->nvalid;
    for (int i = 0; i < c; i++) {
        const int b = v.vidx[i];
        log_p[i] = v.logp[b];
        for (int k = 0; k < n; k++)
            ids[(size_t)i * n + k] = v.oid[(size_t)k * v.h->os + v.opt[(size_t)b * n + k]];
    }
    return c;
}

double hw_analysis_word_probability(void *state, int k, int32_t id)
{
    an_view v;
    an_view_of(state, &v);
    return k < 0 || k >= v.h->n ? 0.0 : an_word_probability(&v, k, id);
}

int hw_analysis_options(void *state, int k, int count, int32_t *ids, double *probabilities)
{
    an_view v;
    an_view_of(state, &v);
    if (k < 0 || k >= v.h->n)
        return -1;
    const int c = an_options(&v, k, count, v.out, v.q_out);
    for (int i = 0; i < c; i++) {
        ids[i] = v.rid[(size_t)k * v.h->rs + v.out[i]];
        probabilities[i] = v.q_out[i];
    }
    return c;
}


/* ---------- boxes of the detector ---------- */

size_t hw_box_work_size(int n)
{
    return n > 0 ? (size_t)n * 3 * sizeof(double) : 0;
}

/* value of a map (float32 or float64) at row y, column x */
static double map_at(const void *map, int is_double, int w, int64_t y, int64_t x)
{
    const size_t i = (size_t)y * (size_t)w + (size_t)x;
    return is_double ? ((const double *)map)[i] : (double)((const float *)map)[i];
}

int hw_box_init(const int64_t *pixels, int n, const void *probability, int probability_double, const void *height,
                int height_double, int map_h, int map_w, double ux, double uy, double height_scale,
                void *work, size_t work_size, double *out)
{
    if (n < 1 || map_h < 1 || map_w < 1 || work_size < hw_box_work_size(n))
        return -1;
    for (int i = 0; i < n; i++)
        if (pixels[2 * i] < 0 || pixels[2 * i] >= map_h || pixels[2 * i + 1] < 0 || pixels[2 * i + 1] >= map_w)
            return -1;
    double *across = work, *buffer = across + n;   /* buffer: n values of the maps, then n of work */
    /* extent along the text and center across it, in float64: x * ux + y * uy, -x * uy + y * ux (a NaN propagates
     * to the extent) */
    double lo = 0.0, hi = 0.0;
    for (int i = 0; i < n; i++) {
        const double y = (double)pixels[2 * i] + 0.5, x = (double)pixels[2 * i + 1] + 0.5;
        const double along = x * ux + y * uy;
        across[i] = -x * uy + y * ux;
        if (i == 0 || along < lo || along != along)
            lo = lo != lo ? lo : along;
        if (i == 0 || along > hi || along != along)
            hi = hi != hi ? hi : along;
    }
    /* height: median of the height map under the kernel (in the type of the map), times height_scale, at least 1 */
    double median;
    if (height_double) {
        for (int i = 0; i < n; i++)
            buffer[i] = map_at(height, 1, map_w, pixels[2 * i], pixels[2 * i + 1]);
        if (hw_median_np(buffer, n, buffer + n, &median))
            median = 0.0 / 0.0;
    } else {
        float *f = (float *)buffer, m;
        for (int i = 0; i < n; i++)
            f[i] = ((const float *)height)[(size_t)pixels[2 * i] * map_w + pixels[2 * i + 1]];
        median = hw_median_f_np(f, n, f + n, &m) ? 0.0 / 0.0 : (double)m;
    }
    const double scaled = median * height_scale, h = scaled > 1.0 ? scaled : 1.0;
    /* score: mean of the probability map under the kernel (pairwise sum in the type of the map, divided by n) */
    double score;
    if (probability_double) {
        for (int i = 0; i < n; i++)
            buffer[i] = map_at(probability, 1, map_w, pixels[2 * i], pixels[2 * i + 1]);
        score = hw_mean_np(buffer, n);
    } else {
        float *f = (float *)buffer;
        for (int i = 0; i < n; i++)
            f[i] = ((const float *)probability)[(size_t)pixels[2 * i] * map_w + pixels[2 * i + 1]];
        score = (double)(float)((double)hw_sum_f_np(f, n) / (double)n);
    }
    out[0] = h;
    out[1] = lo - 0.5 - 0.25 * h;
    out[2] = hi + 0.5 + 0.25 * h;
    out[3] = hw_mean_np(across, n);
    out[4] = score;
    return 0;
}


int hw_box_init_f(const int64_t *pixels, int n, const float *probability, const float *height, double ux, double uy,
                  double height_scale, void *work, size_t work_size, double *out)
{
    if (n < 1 || work_size < hw_box_work_size(n))
        return -1;
    double *across = work, *buffer = across + n;
    double lo = 0.0, hi = 0.0;
    for (int i = 0; i < n; i++) {
        const double y = (double)pixels[2 * i] + 0.5, x = (double)pixels[2 * i + 1] + 0.5;
        const double along = x * ux + y * uy;
        across[i] = -x * uy + y * ux;
        if (i == 0 || along < lo || along != along)
            lo = lo != lo ? lo : along;
        if (i == 0 || along > hi || along != along)
            hi = hi != hi ? hi : along;
    }
    float *f = (float *)buffer, m;
    for (int i = 0; i < n; i++)
        f[i] = height[i];
    const double median = hw_median_f_np(f, n, f + n, &m) ? 0.0 / 0.0 : (double)m;
    const double scaled = median * height_scale, h = scaled > 1.0 ? scaled : 1.0;
    for (int i = 0; i < n; i++)
        f[i] = probability[i];
    const double score = (double)(float)((double)hw_sum_f_np(f, n) / (double)n);
    out[0] = h;
    out[1] = lo - 0.5 - 0.25 * h;
    out[2] = hi + 0.5 + 0.25 * h;
    out[3] = hw_mean_np(across, n);
    out[4] = score;
    return 0;
}


/* ---------- connected components and sigmoid ---------- */

int hw_component_pixels(const uint8_t *mask, int h, int w, int32_t *labels, int32_t *work, hw_px *pixels,
                        int32_t *ends)
{
    if (h < 1 || w < 1)
        return -1;
    const int n = hw_components(mask, h, w, labels, work);
    /* pixels of label k in raster order, labels 1..n one after the other (a counting sort) */
    for (int k = 0; k <= n; k++)
        ends[k] = 0;
    const size_t size = (size_t)h * w;
    for (size_t i = 0; i < size; i++)
        if (labels[i] > 0)
            ends[labels[i]]++;
    for (int k = 1; k <= n; k++)
        ends[k] += ends[k - 1];
    int32_t *at = work;   /* next slot of each label */
    for (int k = 1; k <= n; k++)
        at[k] = ends[k - 1];
    for (size_t i = 0; i < size; i++) {
        const int32_t k = labels[i];
        if (k > 0) {
            pixels[2 * (size_t)at[k]] = (hw_px)(i / (size_t)w);
            pixels[2 * (size_t)at[k] + 1] = (hw_px)(i % (size_t)w);
            at[k]++;
        }
    }
    return n;
}

typedef struct { const float *z; size_t n; float *out; } sigmoid_job;

static void sigmoid_part(void *ctx, int part)
{
    const sigmoid_job *j = ctx;
    const size_t m = j->n / 2, i0 = part ? m : 0, i1 = part ? j->n : m;
    for (size_t i = i0; i < i1; i++) {
        const float v = j->z[i] < -50.0f ? -50.0f : j->z[i] > 50.0f ? 50.0f : j->z[i];   /* clip, NaN kept */
        j->out[i] = 1.0f / (1.0f + hw_expf(-v));
    }
}

void hw_sigmoid_f(const float *z, size_t n, float *out)
{
    sigmoid_job j = {z, n, out};
    hw_halves(sigmoid_part, &j);
}

/* variances of x and y and their covariance, (x - mean x) * (y - mean y) averaged, over the pixel coordinates (x the
   column, y the row); every mean a pairwise sum divided by n (hw_mean_np). work: 3 * n doubles. */
int hw_principal_moments(const hw_px *pixels, int n, double *work, double *out)
{
    if (n < 1)
        return -1;
    double *x = work, *y = work + n;
    for (int i = 0; i < n; i++) {
        y[i] = (double)pixels[2 * i];
        x[i] = (double)pixels[2 * i + 1];
    }
    return hw_principal_moments_filled(n, work, out);
}

int hw_principal_moments_filled(int n, double *work, double *out)
{
    if (n < 1)
        return -1;
    double *x = work, *y = work + n, *t = work + 2 * (size_t)n;
    const double mx = hw_mean_np(x, n), my = hw_mean_np(y, n);
    for (int i = 0; i < n; i++) {
        x[i] -= mx;
        y[i] -= my;
        t[i] = x[i] * y[i];
    }
    out[2] = hw_mean_np(t, n);
    for (int i = 0; i < n; i++) {
        x[i] *= x[i];
        y[i] *= y[i];
    }
    out[0] = hw_mean_np(x, n);
    out[1] = hw_mean_np(y, n);
    return 0;
}


/* ---------- words on the lines of the numbers ---------- */

void hw_line_matrix(const double *words, int nw, const double *numbers, int nn, const double *following,
                    double drift_slope, double drift_offset, const double *tolerance, int nt, double *gap,
                    uint8_t *on)
{
    for (int k = 0; k < nw; k++) {
        const double *b = words + 4 * (size_t)k;   /* a0, a1, c, h */
        const double bm = (b[0] + b[1]) / 2;
        for (int j = 0; j < nn; j++) {
            const double *n = numbers + 4 * (size_t)j;
            const double nm = (n[0] + n[1]) / 2;
            const double d = b[2] - n[2] - drift_slope * (bm - nm) - drift_offset;
            const double g = d < 0 ? -d : d;   /* absolute value; -0.0 is written to gap as 0.0 */
            const size_t at = (size_t)k * nn + j;
            gap[at] = g == 0.0 ? 0.0 : g;
            const double hmax = n[3] > b[3] ? n[3] : b[3];
            const int along = b[1] > n[1] && bm < following[j] - 0.3 * n[3];
            for (int t = 0; t < nt; t++)
                on[(size_t)t * nw * nn + at] = (uint8_t)(along && g < tolerance[t] * hmax);
        }
    }
}

/* rows of n boxes sorted by c (their c and h), row of each box written to row[] (see harness.h) */
int hw_rows_across(const double *c, const double *bh, int n, double h, double same_line, int32_t *row)
{
    int rows = 0, start = 0;
    for (int i = 0; i < n; i++) {
        if (rows) {
            const double mean = hw_mean_np(c + start, (size_t)(i - start)), d = c[i] - mean;
            const double m = bh[i] > h ? bh[i] : h;
            if ((d < 0 ? -d : d) < same_line * m) {
                row[i] = rows - 1;
                continue;
            }
        }
        start = i;
        row[i] = rows++;
    }
    return rows;
}


/* ---------- rectified crop of a photo reduced lazily (hw_reduce_l, then hw_rectified_crop) ---------- */

/* pixel (x, y) of in (w x h) reduced by n: the arithmetic of hw_reduce_l for its block */
static uint8_t reduce_pixel(const uint8_t *in, int w, int h, int n, int x, int y)
{
    const int nx = w / n, ny = h / n, x0 = x * n, y0 = y * n;
    const int x1 = x < nx ? x0 + n : w, y1 = y < ny ? y0 + n : h;
    uint32_t ss = 0;
    for (int yy = y0; yy < y1; yy++)
        for (int xx = x0; xx < x1; xx++)
            ss += in[(size_t)yy * w + xx];
    if (x < nx && y < ny) {
        const uint32_t amend = (uint32_t)(n * n / 2);
        if (n == 2)
            return (uint8_t)((ss + amend) >> 2);
        if (n == 4)
            return (uint8_t)((ss + amend) >> 4);
        return (uint8_t)(((ss + amend) * reduce_multiplier(n * n)) >> 24);
    }
    const int scale = (x1 - x0) * (y1 - y0);
    return (uint8_t)(((ss + (uint32_t)(scale / 2)) * reduce_multiplier(scale)) >> 24);
}

#ifdef HW_ROW_SOURCE
/* the same from the rows of a row source */
static uint8_t reduce_pixel_src(hw_rowsrc *src, int w, int h, int n, int x, int y)
{
    const int nx = w / n, ny = h / n, x0 = x * n, y0 = y * n;
    const int x1 = x < nx ? x0 + n : w, y1 = y < ny ? y0 + n : h;
    uint32_t ss = 0;
    for (int yy = y0; yy < y1; yy++) {
        const uint8_t *row = hw_rowsrc_row(src, yy);
        for (int xx = x0; xx < x1; xx++)
            ss += row[xx];
    }
    if (x < nx && y < ny) {
        const uint32_t amend = (uint32_t)(n * n / 2);
        if (n == 2)
            return (uint8_t)((ss + amend) >> 2);
        if (n == 4)
            return (uint8_t)((ss + amend) >> 4);
        return (uint8_t)(((ss + amend) * reduce_multiplier(n * n)) >> 24);
    }
    const int scale = (x1 - x0) * (y1 - y0);
    return (uint8_t)(((ss + (uint32_t)(scale / 2)) * reduce_multiplier(scale)) >> 24);
}
#endif

struct lazy_reduced {
    const uint8_t *in;
    int w, h, n, rw;
    uint8_t *cache, *known;
#ifdef HW_ROW_SOURCE
    hw_rowsrc *src;               /* NULL, or the rows of the photo read from it (no cache) */
#endif
};
typedef struct lazy_reduced lazy_reduced;

static inline uint8_t lazy_at(const lazy_reduced *s, int x, int y)
{
#ifdef HW_ROW_SOURCE
    if (s->src)
        return reduce_pixel_src(s->src, s->w, s->h, s->n, x, y);
#endif
    if (!s->cache)   /* no cache (board): the same pixel computed again */
        return reduce_pixel(s->in, s->w, s->h, s->n, x, y);
    const size_t i = (size_t)y * s->rw + x;
    if (!s->known[i]) {
        s->cache[i] = reduce_pixel(s->in, s->w, s->h, s->n, x, y);
        s->known[i] = 1;
    }
    return s->cache[i];
}

#ifdef HW_FLOAT_CROP
static inline uint8_t lazy_at_source(const crop_source *s, int x, int y)
{
    return lazy_at(s->lazy, x, y);
}
#endif

/* hw_transform_perspective on the reduced image, read through lazy_at */
static void transform_lazy(const lazy_reduced *s, int w, int h, const double *a, int ow, int oh, int fill,
                           uint8_t *out)
{
#ifndef HW_FLOAT_CROP
    /* as transform_part: coefficients in locals, products by yi once per row, the same operations */
    const double a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3], a4 = a[4], a5 = a[5], a6 = a[6], a7 = a[7];
    for (int y = 0; y < oh; y++) {
        const double yi = y + 0.5, a1y = a1 * yi, a4y = a4 * yi, a7y = a7 * yi;
        double xi = 0.5;
        for (int x = 0; x < ow; x++, xi += 1.0) {
            const double d = a6 * xi + a7y + 1;
            double xin = (a0 * xi + a1y + a2) / d;
            double yin = (a3 * xi + a4y + a5) / d;
            uint8_t *o = out + (size_t)y * ow + x;
            if (!(xin >= 0.0 && xin < w && yin >= 0.0 && yin < h)) {
                *o = (uint8_t)fill;
                continue;
            }
            xin -= 0.5;
            yin -= 0.5;
            const int xx = floor_pil(xin), yy = floor_pil(yin);
            const double dx = xin - xx, dy = yin - yy;
            const int yc = yy < 0 ? 0 : yy < h ? yy : h - 1;
            const int x0 = xx < 0 ? 0 : xx < w ? xx : w - 1, x1 = xx + 1 < 0 ? 0 : xx + 1 < w ? xx + 1 : w - 1;
            const int p0 = lazy_at(s, x0, yc), p1 = lazy_at(s, x1, yc);
            double v1 = p0 + (p1 - p0) * dx, v2;
            if (yy + 1 >= 0 && yy + 1 < h) {
                const int q0 = lazy_at(s, x0, yy + 1), q1 = lazy_at(s, x1, yy + 1);
                v2 = q0 + (q1 - q0) * dx;
            } else
                v2 = v1;
            v1 = v1 + (v2 - v1) * dy;
            *o = (uint8_t)v1;
        }
    }
#else
    const crop_source src = {NULL, 0, s};
    float af[8];
    for (int i = 0; i < 8; i++)
        af[i] = (float)a[i];
    for (int y = 0; y < oh; y++)
        for (int x = 0; x < ow; x++)
            out[(size_t)y * ow + x] = crop_pixel(a, af, &src, w, h, fill, x, y);
#endif
}

int hw_rectified_crop_reduced(const uint8_t *photo, int w, int h, int factor, const double *quad, int fill,
                              int capacity, uint8_t *out, int *size, uint8_t *cache, uint8_t *known)
{
    if (factor < 1 || w < 1 || h < 1)
        return 3;
    int cw, ch;
    hw_crop_size(quad, &cw, &ch);
    size[0] = cw;
    size[1] = ch;
    if ((long long)cw * ch > capacity)
        return 2;
    const double dst[8] = {0, 0, cw, 0, cw, ch, 0, ch};
    double a[8];
    if (hw_homography(quad, dst, a))
        return 1;
#ifdef HW_ROW_SOURCE
    const lazy_reduced s = {photo, w, h, factor, (w - 1) / factor + 1, cache, known, NULL};
#else
    const lazy_reduced s = {photo, w, h, factor, (w - 1) / factor + 1, cache, known};
#endif
    transform_lazy(&s, (w - 1) / factor + 1, (h - 1) / factor + 1, a, cw, ch, fill, out);
    return 0;
}


/* ---------- strokes followed along a line, the gray level of the paper (median of a reduced photo) ---------- */

void hw_follow_strokes(const uint8_t *inked, const uint8_t *dark, int n, int first, int last, double gap, int *out)
{
    int j = last + 1;
    while (j < n && (double)(j - last) <= gap && !dark[j]) {
        if (inked[j])
            last = j;
        j++;
    }
    j = first - 1;
    while (j >= 0 && (double)(first - j) <= gap && !dark[j]) {
        if (inked[j])
            first = j;
        j--;
    }
    out[0] = first;
    out[1] = last;
}

/* the k-th smallest of a histogram of bytes */
static int histogram_rank(const size_t *count, size_t k)
{
    size_t seen = 0;
    for (int v = 0; v < 256; v++) {
        seen += count[v];
        if (seen > k)
            return v;
    }
    return 255;
}

int hw_reduced_median(const uint8_t *photo, int w, int h, int factor, uint8_t *work)
{
    if (w < 1 || h < 1 || factor < 1)
        return -1;
    const int rw = (w - 1) / factor + 1, rh = (h - 1) / factor + 1;
    const size_t n = (size_t)rw * rh;
    hw_reduce_l(photo, w, h, factor, work);
    size_t count[256] = {0};
    for (size_t i = 0; i < n; i++)
        count[work[i]]++;
    /* the median: the middle value, or the mean of the two middle ones truncated */
    if (n % 2)
        return histogram_rank(count, n / 2);
    return (histogram_rank(count, n / 2 - 1) + histogram_rank(count, n / 2)) / 2;
}

#ifdef HW_ROW_SOURCE
#ifdef HW_FLOAT_CROP
#error "HW_ROW_SOURCE: crops in double only (no HW_FLOAT_CROP)"
#endif
/* the rectified crop on the photo of a row source reduced by factor (1: the photo itself), the arithmetic of
   transform_part and transform_lazy: the crop is cut in strips of columns narrow enough that the rows read by one
   output row of a strip take at most half the band; each strip is made top to bottom with its rows asked first, so
   that the band slides along the strip (a tilted line read from a band of a few rows does not refill it for every
   pixel). Every output pixel is computed by the same operations as in the whole photo. */
static void crop_src(hw_rowsrc *src, int factor, const double *quad, const double *a, int ow, int oh, int fill,
                     uint8_t *out)
{
    const int w = factor == 1 ? src->w : (src->w - 1) / factor + 1, h = factor == 1 ? src->h : (src->h - 1) / factor + 1;
    const lazy_reduced lz = {NULL, src->w, src->h, factor, w, NULL, NULL, src};
    /* the largest rise of the quad's top and bottom sides, in rows of the photo */
    double rise = quad[3] - quad[1], r2 = quad[5] - quad[7];
    if (rise < 0)
        rise = -rise;
    if (r2 < 0)
        r2 = -r2;
    if (r2 > rise)
        rise = r2;
    rise *= factor;
    int strips = 1;
    if (rise >= 0 && rise < 1e7)
        strips = 1 + (int)(2.0 * (rise + 2 * factor + 2) / src->rows);
    if (strips > ow)
        strips = ow;
    if (strips < 1)
        strips = 1;
    const double a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3], a4 = a[4], a5 = a[5], a6 = a[6], a7 = a[7];
    for (int k = 0; k < strips; k++) {
        const int xa = (int)((long long)ow * k / strips), xb = (int)((long long)ow * (k + 1) / strips);
        if (xa >= xb)
            continue;
        for (int y = 0; y < oh; y++) {
            const double yi = y + 0.5, a1y = a1 * yi, a4y = a4 * yi, a7y = a7 * yi;
            {
                /* the rows this row of the strip reads: between those of its two end pixels (a line maps to a line) */
                const double xl = xa + 0.5, xr = xb - 0.5;
                const double yl = (a3 * xl + a4y + a5) / (a6 * xl + a7y + 1);
                const double yr = (a3 * xr + a4y + a5) / (a6 * xr + a7y + 1);
                double lo = yl < yr ? yl : yr, hi = yl < yr ? yr : yl;
                if (lo < 0)
                    lo = 0;
                if (hi > h)
                    hi = h;
                if (lo <= hi)
                    hw_rowsrc_want(src, ((int)lo - 1) * factor, ((int)hi + 2) * factor - 1);
            }
            double xi = xa + 0.5;
            for (int x = xa; x < xb; x++, xi += 1.0) {
                const double d = a6 * xi + a7y + 1;
                double xin = (a0 * xi + a1y + a2) / d;
                double yin = (a3 * xi + a4y + a5) / d;
                uint8_t *o = out + (size_t)y * ow + x;
                if (!(xin >= 0.0 && xin < w && yin >= 0.0 && yin < h)) {
                    *o = (uint8_t)fill;
                    continue;
                }
                xin -= 0.5;
                yin -= 0.5;
                const int xx = floor_pil(xin), yy = floor_pil(yin);
                const double dx = xin - xx, dy = yin - yy;
                const int yc = yy < 0 ? 0 : yy < h ? yy : h - 1;
                const int x0 = xx < 0 ? 0 : xx < w ? xx : w - 1, x1 = xx + 1 < 0 ? 0 : xx + 1 < w ? xx + 1 : w - 1;
                double v1, v2;
                if (factor == 1) {
                    const uint8_t *row = hw_rowsrc_row(src, yc);
                    v1 = row[x0] + (row[x1] - row[x0]) * dx;
                    if (yy + 1 >= 0 && yy + 1 < h) {
                        row = hw_rowsrc_row(src, yy + 1);
                        v2 = row[x0] + (row[x1] - row[x0]) * dx;
                    } else
                        v2 = v1;
                } else {
                    const int p0 = lazy_at(&lz, x0, yc), p1 = lazy_at(&lz, x1, yc);
                    v1 = p0 + (p1 - p0) * dx;
                    if (yy + 1 >= 0 && yy + 1 < h) {
                        const int q0 = lazy_at(&lz, x0, yy + 1), q1 = lazy_at(&lz, x1, yy + 1);
                        v2 = q0 + (q1 - q0) * dx;
                    } else
                        v2 = v1;
                }
                v1 = v1 + (v2 - v1) * dy;
                *o = (uint8_t)v1;
            }
        }
    }
}

int hw_rectified_crop_src(hw_rowsrc *src, const double *quad, int fill, int capacity, uint8_t *out, int *size)
{
    return hw_rectified_crop_reduced_src(src, 1, quad, fill, capacity, out, size);
}

int hw_rectified_crop_reduced_src(hw_rowsrc *src, int factor, const double *quad, int fill, int capacity,
                                  uint8_t *out, int *size)
{
    if (factor < 1)
        return 3;
    int cw, ch;
    hw_crop_size(quad, &cw, &ch);
    size[0] = cw;
    size[1] = ch;
    if ((long long)cw * ch > capacity)
        return 2;
    const double dst[8] = {0, 0, cw, 0, cw, ch, 0, ch};
    double a[8];
    if (hw_homography(quad, dst, a))
        return 1;
    crop_src(src, factor, quad, a, cw, ch, fill, out);
    return src->failed ? 3 : 0;
}

int hw_reduced_median_src(hw_rowsrc *src, int factor, uint8_t *work)
{
    const int w = src->w, h = src->h;
    if (factor < 1)
        return -1;
    const int rw = (w - 1) / factor + 1, rh = (h - 1) / factor + 1;
    const size_t n = (size_t)rw * rh;
    for (int y = 0; y < rh; y++)
        for (int x = 0; x < rw; x++)
            work[(size_t)y * rw + x] = reduce_pixel_src(src, w, h, factor, x, y);
    if (src->failed)
        return -1;
    size_t count[256] = {0};
    for (size_t i = 0; i < n; i++)
        count[work[i]]++;
    if (n % 2)
        return histogram_rank(count, n / 2);
    return (histogram_rank(count, n / 2 - 1) + histogram_rank(count, n / 2)) / 2;
}
#endif


/* ---------- probabilities of the fingerprints of a line ---------- */

static int finite_d(double x)
{
    return x == x && x - x == 0.0;
}

/* probability of one fingerprint (digit indices d, length L) for the line read with L - 1 (minus) or L + 1 digits,
   over the positions of the digit missed or added: products of the digit probabilities in order, summed plainly
   from left to right, divided by the number of cases */
static double fp_shifted(const double *digits, const int32_t *d, int L, int minus)
{
    double acc = 0.0;
    for (int i = 0; i < (minus ? L : L + 1); i++) {
        double p;
        if (minus) {   /* digit i missed: the line holds d without it */
            p = 1.0;
            int first = 1;
            for (int j = 0, k = 0; k < L; k++) {
                if (k == i)
                    continue;
                const double v = digits[(size_t)j * 16 + d[k]];
                p = first ? v : p * v;
                first = 0;
                j++;
            }
        } else {   /* a digit too many before position i: digits before i read at j, the others at j + 1 */
            double a = 1.0, b = 1.0;
            for (int j = 0; j < i; j++)
                a = j ? a * digits[(size_t)j * 16 + d[j]] : digits[(size_t)j * 16 + d[j]];
            for (int j = i; j < L; j++)
                b = j > i ? b * digits[(size_t)(j + 1) * 16 + d[j]] : digits[(size_t)(j + 1) * 16 + d[j]];
            p = a * b;
        }
        acc = i ? acc + p : 0.0 + p;
    }
    return acc / (double)(minus ? L * 16 : L + 1);
}

void hw_fp_mixture(const double *scores, int count, int L, double log_likelihood, int shifts, const double *shift_ll,
                   const double *digits_minus, const double *digits_plus, const int32_t *fps, double shift_prior,
                   int compensated, double *out)
{
    /* the line read as exactly L digits */
    for (int i = 0; i < count; i++)
        out[i] = finite_d(log_likelihood) ? hw_exp(scores[i] - log_likelihood) : 0.0;
    if (!shifts)
        return;
    /* weights of the readings as L, L - 1 and L + 1 digits (a softmax of their log-likelihoods with the prior), the
     * sum in this order */
    double logs[3] = {hw_log(1 - 2 * shift_prior) + log_likelihood, hw_log(shift_prior) + shift_ll[0],
                      hw_log(shift_prior) + shift_ll[1]};
    double w[3] = {0.0, 0.0, 0.0}, top = 0.0;
    int any = 0;
    for (int k = 0; k < 3; k++)
        if (finite_d(logs[k]) && (!any || logs[k] > top)) {
            top = logs[k];
            any = 1;
        }
    if (any) {
        for (int k = 0; k < 3; k++)
            w[k] = finite_d(logs[k]) ? hw_exp(logs[k] - top) : 0.0;
        const double total = py_sum(w, 3, compensated);
        for (int k = 0; k < 3; k++)
            w[k] = w[k] / total;
    }
    /* w[L] * p + (w[L - 1] * shifted to L - 1 + w[L + 1] * shifted to L + 1), summed from 0 in this order */
    for (int i = 0; i < count; i++) {
        const int32_t *d = fps + (size_t)i * L;
        const double sm = finite_d(shift_ll[0]) ? fp_shifted(digits_minus, d, L, 1) : 0.0;
        const double sp = finite_d(shift_ll[1]) ? fp_shifted(digits_plus, d, L, 0) : 0.0;
        out[i] = w[0] * out[i] + ((0.0 + w[1] * sm) + w[2] * sp);
    }
}


/* ---------- grouping: lines in columns ---------- */

/* boxes a and b overlap along the text by more than a third of the shorter one (min and max keep a's bound unless
   b's is strictly beyond it) */
static int gl_stacked(const double *a0, const double *a1, int a, int b)
{
    const double lo = a1[b] < a1[a] ? a1[b] : a1[a], hi = a0[b] > a0[a] ? a0[b] : a0[a];
    const double la = a1[a] - a0[a], lb = a1[b] - a0[b];
    return lo - hi > 0.33 * (lb < la ? lb : la);
}

/* box b merged into box a (in place): union of the extents, center weighted by the pixels, largest height */
static void gl_merge(double *a0, double *a1, double *c, double *h, int64_t *px, int a, int b)
{
    a0[a] = a0[b] < a0[a] ? a0[b] : a0[a];
    a1[a] = a1[b] > a1[a] ? a1[b] : a1[a];
    const int64_t n = px[a] + px[b];
    c[a] = (c[a] * (double)px[a] + c[b] * (double)px[b]) / (double)n;
    h[a] = h[b] > h[a] ? h[b] : h[a];
    px[a] = n;
}

typedef struct {
    const double *x, *y;
} gl_keys;

static int gl_cmp_span(const void *pa, const void *pb, const void *context)
{
    const gl_keys *k = context;
    const int a = *(const int32_t *)pa, b = *(const int32_t *)pb;
    if (k->x[a] != k->x[b])
        return k->x[a] < k->x[b] ? -1 : 1;
    return k->y[a] < k->y[b] ? -1 : 0;
}

static int gl_cmp_key(const void *pa, const void *pb, const void *context)
{
    const double *key = context;
    return key[*(const int32_t *)pa] < key[*(const int32_t *)pb] ? -1 : 0;
}

int hw_group_lines(int n, double *a0, double *a1, double *c, double *h, int64_t *px, double column_gap,
                   double same_word, double same_line, int32_t *heads, int32_t *column_lengths, void *work,
                   size_t work_size)
{
    if (n < 1)
        return 0;
    hw_arena ar = hw_arena_of(work, work_size);
    int32_t *order = hw_take(&ar, (size_t)n * sizeof(int32_t)), *tmp = hw_take(&ar, (size_t)n * sizeof(int32_t));
    double *key = hw_take(&ar, (size_t)n * sizeof(double)), *col = hw_take(&ar, 2 * (size_t)n * sizeof(double));
    if (ar.failed)
        return -1;
    /* hm: median of the heights */
    double hm;
    memcpy(key, h, (size_t)n * sizeof(double));
    if (hw_median_np(key, (size_t)n, col, &hm))
        hm = 0.0 / 0.0;
    /* columns: sorted (a0, a1) spans, split by an empty corridor of column_gap heights */
    for (int i = 0; i < n; i++)
        order[i] = i;
    gl_keys spans = {a0, a1};
    hw_stable_sort(order, (size_t)n, sizeof(int32_t), gl_cmp_span, &spans, tmp);
    int ncols = 0;
    double s0 = a0[order[0]], s1 = a1[order[0]];
    for (int k = 1; k < n; k++) {
        const double x0 = a0[order[k]], x1 = a1[order[k]];
        if (x0 - s1 > column_gap * hm) {
            col[2 * ncols] = s0, col[2 * ncols + 1] = s1, ncols++;
            s0 = x0, s1 = x1;
        } else
            s1 = x1 > s1 ? x1 : s1;
    }
    col[2 * ncols] = s0, col[2 * ncols + 1] = s1, ncols++;
    /* lines of each column, top to bottom, the boxes of the column (middle within it, at that time) by their center */
    int at = 0;
    for (int j = 0; j < ncols; j++) {
        int m = 0;
        for (int i = 0; i < n; i++) {
            const double mid = (a0[i] + a1[i]) / 2;
            if (col[2 * j] <= mid && mid <= col[2 * j + 1])
                order[m++] = i;
        }
        memcpy(key, c, (size_t)n * sizeof(double));
        hw_stable_sort(order, (size_t)m, sizeof(int32_t), gl_cmp_key, key, tmp);
        int lines = 0;
        for (int k = 0; k < m; k++) {
            const int b = order[k];
            int merged = 0;
            if (lines) {
                const int last = heads[at + lines - 1];
                const double d = c[b] - c[last], gap = d < 0 ? -d : d, hb = h[b] > hm ? h[b] : hm;
                if (gap < same_word * hb || (gap < same_line * hb && !gl_stacked(a0, a1, last, b))) {
                    gl_merge(a0, a1, c, h, px, last, b);
                    merged = 1;
                }
            }
            if (!merged)
                heads[at + lines++] = b;
        }
        column_lengths[j] = lines;
        at += lines;
    }
    return ncols;
}

/* boxes idx[0..k) of one row split into words: sorted by a0 (stable), a box merged into the word before it unless the
   gap exceeds gap * hm or they are stacked; heads of the words written to out, their count returned */
static int gl_split(const int32_t *idx, int k, double *a0, double *a1, double *c, double *h, int64_t *px, double gap,
                    double hm, int32_t *out, int32_t *tmp)
{
    if (k < 1)
        return 0;
    memcpy(out, idx, (size_t)k * sizeof(int32_t));
    hw_stable_sort(out, (size_t)k, sizeof(int32_t), gl_cmp_key, a0, tmp);
    int count = 1;
    for (int i = 1; i < k; i++) {
        const int b = out[i], last = out[count - 1];
        if (a0[b] - a1[last] > gap * hm || gl_stacked(a0, a1, last, b))
            out[count++] = b;
        else
            gl_merge(a0, a1, c, h, px, last, b);
    }
    return count;
}

int hw_grid_columns(int n, double *a0, double *a1, double *c, double *h, int64_t *px, double grid_word_gap,
                    double min_rows_share, double same_line, int32_t *cells, int32_t *rows_out,
                    void *work, size_t work_size)
{
    if (n < 4)
        return 0;
    hw_arena ar = hw_arena_of(work, work_size);
    int32_t *order = hw_take(&ar, (size_t)n * sizeof(int32_t)), *tmp = hw_take(&ar, (size_t)n * sizeof(int32_t));
    int32_t *row = hw_take(&ar, (size_t)n * sizeof(int32_t)), *words = hw_take(&ar, (size_t)n * sizeof(int32_t));
    int32_t *start = hw_take(&ar, ((size_t)n + 1) * sizeof(int32_t)), *len = hw_take(&ar, ((size_t)n + 1) * sizeof(int32_t));
    double *v = hw_take(&ar, 2 * (size_t)n * sizeof(double)), *sc = hw_take(&ar, 2 * (size_t)n * sizeof(double));
    if (ar.failed)
        return -1;
    double hm;
    memcpy(v, h, (size_t)n * sizeof(double));
    if (hw_median_np(v, (size_t)n, sc, &hm))
        hm = 0.0 / 0.0;
    /* rows across the document (hw_rows_across): boxes sorted by c, a row while within same_line of the mean center
       of the row above */
    for (int i = 0; i < n; i++)
        order[i] = i;
    hw_stable_sort(order, (size_t)n, sizeof(int32_t), gl_cmp_key, c, tmp);
    for (int i = 0; i < n; i++) {
        sc[i] = c[order[i]];
        sc[n + i] = h[order[i]];
    }
    const int nrows = hw_rows_across(sc, sc + n, n, hm, same_line, row);
    /* words of each row (gl_split, merges in place) */
    int at = 0, m = 0;
    for (int r = 0, i = 0; r < nrows; r++) {
        int k = 0;
        while (i + k < n && row[i + k] == r)
            k++;
        start[r] = at;
        len[r] = gl_split(order + i, k, a0, a1, c, h, px, grid_word_gap, hm, words + at, tmp);
        at += len[r];
        m = len[r] > m ? len[r] : m;
        i += k;
    }
    if (m < 2 || nrows < 2)
        return 0;
    int full = 0;
    for (int r = 0; r < nrows; r++) {
        if (r < nrows - 1 && len[r] != m)
            return 0;
        full += len[r] == m;
    }
    if ((double)full < min_rows_share * (double)nrows)
        return 0;
    /* columns may not overlap: start of column j + 1 after the end of column j less half a height (medians) */
    double prev_end = 0.0;
    for (int j = 0; j < m; j++) {
        int k = 0;
        for (int r = 0; r < nrows; r++)
            if (j < len[r])
                v[k++] = a0[words[start[r] + j]];
        double s;
        if (hw_median_np(v, (size_t)k, sc, &s))
            s = 0.0 / 0.0;   /* (the median of values holding a NaN is NaN) */
        if (j > 0 && s <= prev_end - 0.5 * hm)
            return 0;
        k = 0;
        for (int r = 0; r < nrows; r++)
            if (j < len[r])
                v[k++] = a1[words[start[r] + j]];
        if (hw_median_np(v, (size_t)k, sc, &prev_end))
            prev_end = 0.0 / 0.0;
    }
    for (int r = 0; r < nrows; r++)
        for (int j = 0; j < m; j++)
            cells[(size_t)r * m + j] = j < len[r] ? words[start[r] + j] : -1;
    *rows_out = nrows;
    return m;
}

int hw_row_words(int n, double *a0, double *a1, double *c, double *h, int64_t *px, int chained, int min_row_words,
                 double min_row_word_length, double grid_word_gap, double same_line, int32_t *words,
                 int32_t *lengths, void *work, size_t work_size)
{
    if (n < min_row_words)
        return 0;
    hw_arena ar = hw_arena_of(work, work_size);
    int32_t *order = hw_take(&ar, (size_t)n * sizeof(int32_t)), *tmp = hw_take(&ar, (size_t)n * sizeof(int32_t));
    int32_t *row = hw_take(&ar, (size_t)n * sizeof(int32_t)), *rstart = hw_take(&ar, ((size_t)n + 1) * sizeof(int32_t));
    int32_t *rlen = hw_take(&ar, ((size_t)n + 1) * sizeof(int32_t)), *member = hw_take(&ar, (size_t)n * n * sizeof(int32_t));
    int32_t *rorder = hw_take(&ar, ((size_t)n + 1) * sizeof(int32_t));
    double *v = hw_take(&ar, 2 * (size_t)n * sizeof(double)), *sc = hw_take(&ar, 2 * (size_t)n * sizeof(double));
    double *mean = hw_take(&ar, ((size_t)n + 1) * sizeof(double));
    if (ar.failed)
        return -1;
    double hm;
    memcpy(v, h, (size_t)n * sizeof(double));
    if (hw_median_np(v, (size_t)n, sc, &hm))
        hm = 0.0 / 0.0;
    int nrows = 0, at = 0;
    if (chained) {
        /* rows followed from box to box: by a0, each box joins the row whose last box is nearest across the text
           (gap, then the first row), within same_line heights and not stacked; rows sorted by their mean center */
        for (int i = 0; i < n; i++)
            order[i] = i;
        hw_stable_sort(order, (size_t)n, sizeof(int32_t), gl_cmp_key, a0, tmp);
        for (int k = 0; k < n; k++) {
            const int b = order[k];
            int best = -1;
            double best_gap = 0.0;
            for (int r = 0; r < nrows; r++) {
                const int last = member[(size_t)r * n + rlen[r] - 1];
                const double d = c[b] - c[last], gap = d < 0 ? -d : d, hb = h[b] > hm ? h[b] : hm;
                if (gap < same_line * hb && !gl_stacked(a0, a1, last, b) && (best < 0 || gap < best_gap))
                    best = r, best_gap = gap;
            }
            if (best < 0)
                best = nrows, rlen[nrows++] = 0;
            member[(size_t)best * n + rlen[best]++] = b;
        }
        for (int r = 0; r < nrows; r++) {
            for (int i = 0; i < rlen[r]; i++)
                v[i] = c[member[(size_t)r * n + i]];
            mean[r] = hw_mean_np(v, (size_t)rlen[r]);
            rorder[r] = r;
        }
        hw_stable_sort(rorder, (size_t)nrows, sizeof(int32_t), gl_cmp_key, mean, tmp);
        for (int q = 0; q < nrows; q++) {
            const int r = rorder[q];
            rstart[q] = at;
            memcpy(words + at, member + (size_t)r * n, (size_t)rlen[r] * sizeof(int32_t));
            hw_stable_sort(words + at, (size_t)rlen[r], sizeof(int32_t), gl_cmp_key, a0, tmp);   /* by a0 */
            lengths[q] = rlen[r];
            at += rlen[r];
        }
    } else {
        /* rows across the document (hw_rows_across), then each row split into words (gl_split) */
        for (int i = 0; i < n; i++)
            order[i] = i;
        hw_stable_sort(order, (size_t)n, sizeof(int32_t), gl_cmp_key, c, tmp);
        for (int i = 0; i < n; i++) {
            sc[i] = c[order[i]];
            sc[n + i] = h[order[i]];
        }
        nrows = hw_rows_across(sc, sc + n, n, hm, same_line, row);
        for (int r = 0, i = 0; r < nrows; r++) {
            int k = 0;
            while (i + k < n && row[i + k] == r)
                k++;
            rstart[r] = at;
            lengths[r] = gl_split(order + i, k, a0, a1, c, h, px, grid_word_gap, hm, words + at, tmp);
            at += lengths[r];
            i += k;
        }
    }
    for (int r = 0; r + 1 < nrows; r++)
        if (lengths[r] < min_row_words)
            return 0;
    for (int r = 0; r < nrows; r++)
        for (int i = 0; i < lengths[r]; i++) {
            const int b = words[rstart[r] + i];
            if (a1[b] - a0[b] < min_row_word_length * hm)
                return 0;
        }
    return nrows;
}

/* median of n doubles (hw_median_np; NaN if n is 0 or a value is NaN); work: 2 * n doubles (x is not changed) */
double hw_median(const double *x, int n, double *work)
{
    double m;
    if (n < 1)
        return 0.0 / 0.0;
    memcpy(work, x, (size_t)n * sizeof(double));
    return hw_median_np(work, (size_t)n, work + n, &m) ? 0.0 / 0.0 : m;
}


/* ---------- detection: cover of the word kernels, card of a point, link score ---------- */

void hw_kernel_cover(const hw_px *pixels, const int32_t *ends, int count, const uint8_t *mask, int w, double *out)
{
    for (int k = 0; k < count; k++) {
        int64_t on = 0;
        const int32_t b = k ? ends[k - 1] : 0, e = ends[k];
        for (int32_t i = b; i < e; i++)
            on += mask[(size_t)pixels[2 * (size_t)i] * w + pixels[2 * (size_t)i + 1]] != 0;
        out[k] = (double)on / (double)(e - b);   /* an exact count over n */
    }
}

void hw_card_centers(const hw_px *pixels, const int32_t *ends, int count, double *out)
{
    for (int k = 0; k < count; k++) {
        int64_t sy = 0, sx = 0;
        const int32_t b = k ? ends[k - 1] : 0, e = ends[k];
        for (int32_t i = b; i < e; i++)
            sy += pixels[2 * (size_t)i], sx += pixels[2 * (size_t)i + 1];
        out[2 * k] = (double)sx / (double)(e - b);       /* mean column: an exact sum over n */
        out[2 * k + 1] = (double)sy / (double)(e - b);   /* mean row */
    }
}

/* a finite double within the range of int32 truncated toward zero; 0 with *ok = 0 beyond (or for a NaN) */
static int py_int(double v, int *ok)
{
    *ok = v > -2147483648.0 && v < 2147483648.0;
    return *ok ? (int)v : 0;
}

int hw_card_of(double x, double y, int count, const double *centers, const int32_t *labels, const uint8_t *card_area,
               int h, int w, double shrink)
{
    for (int i = 0; i < count; i++) {
        const double cx = centers[2 * i] + 0.5, cy = centers[2 * i + 1] + 0.5;
        const double u = cx + shrink * (x - cx), v = cy + shrink * (y - cy);
        int ou, ov;
        const int iu = py_int(u, &ou), iv = py_int(v, &ov);
        if (ou && ov && 0 <= iv && iv < h && 0 <= iu && iu < w && labels[(size_t)iv * w + iu] == i + 1)
            return i;
    }
    int ox, oy;
    const int ix = py_int(x, &ox), iy = py_int(y, &oy);
    if (count && ox && oy && 0 <= iy && iy < h && 0 <= ix && ix < w && card_area[(size_t)iy * w + ix]) {
        int best = 0;
        double best_d = 0.0;
        for (int i = 0; i < count; i++) {
            const double d = hw_hypot(x - centers[2 * i] - 0.5, y - centers[2 * i + 1] - 0.5);
            if (i == 0 || d < best_d)
                best = i, best_d = d;
        }
        return best;
    }
    return -1;
}

#ifdef HW_LINK_CODED
static unsigned link_zigzag(int d) { return d >= 0 ? 2u * (unsigned)d : 2u * (unsigned)(-d) - 1u; }

static void link_put(uint8_t *out, size_t *bit, unsigned v, int n)
{
    for (int i = n - 1; i >= 0; i--, (*bit)++)
        if (out && ((v >> i) & 1u))
            out[*bit >> 3] |= (uint8_t)(0x80u >> (*bit & 7));
}

size_t hw_link_encode(const hw_link_t *raw, int h, int w, uint8_t *out)
{
    if (h <= 0 || w <= 0 || (size_t)h * ((size_t)w + 1) > 65535)
        return 0;
    size_t at = 0;   /* bytes of the rows written */
    for (int y = 0; y < h; y++) {
        const hw_link_t *r = raw + (size_t)y * w;
        /* the mode with the fewest bits: Rice 0 to 7, else 15 (8 bits per code) */
        int mode = 15;
        size_t best = (size_t)8 * (w - 1);
        for (int k = 0; k < 8; k++) {
            size_t bits = 0;
            for (int x = 1; x < w; x++)
                bits += (link_zigzag(r[x] - r[x - 1]) >> k) + 1 + (size_t)k;
            if (bits < best)
                best = bits, mode = k;
        }
        const size_t bytes = (4 + 8 + best + 7) / 8;
        if (out) {
            out[2 * (size_t)y] = (uint8_t)(at & 0xFF);
            out[2 * (size_t)y + 1] = (uint8_t)(at >> 8);
            uint8_t *row = out + 2 * (size_t)h + at;
            memset(row, 0, bytes);
            size_t bit = 0;
            link_put(row, &bit, (unsigned)mode, 4);
            link_put(row, &bit, (uint8_t)r[0], 8);
            for (int x = 1; x < w; x++) {
                if (mode == 15) {
                    link_put(row, &bit, (uint8_t)r[x], 8);
                    continue;
                }
                const unsigned u = link_zigzag(r[x] - r[x - 1]);
                for (unsigned q = u >> mode; q; q--)
                    link_put(row, &bit, 1u, 1);
                link_put(row, &bit, 0u, 1);
                link_put(row, &bit, u & ((1u << mode) - 1u), mode);
            }
        }
        at += bytes;
    }
    return 2 * (size_t)h + at;
}

static unsigned link_get(const uint8_t *row, size_t *bit, int n)
{
    unsigned v = 0;
    for (int i = 0; i < n; i++, (*bit)++)
        v = (v << 1) | ((row[*bit >> 3] >> (7 - (*bit & 7))) & 1u);
    return v;
}

int hw_link_code_at(const hw_link_map *code, int h, int y, int x, hw_link_cursor *cur)
{
    const uint8_t *row = code + 2 * (size_t)h + (code[2 * (size_t)y] | (size_t)code[2 * (size_t)y + 1] << 8);
    if (cur->y != y || x < cur->x) {
        cur->y = y;
        cur->x = 0;
        cur->bit = 0;
        cur->mode = (int)link_get(row, &cur->bit, 4);
        cur->value = (int8_t)link_get(row, &cur->bit, 8);
    }
    while (cur->x < x) {
        if (cur->mode == 15)
            cur->value = (int8_t)link_get(row, &cur->bit, 8);
        else {
            unsigned q = 0;
            while (link_get(row, &cur->bit, 1))
                q++;
            const unsigned u = (q << cur->mode) | link_get(row, &cur->bit, cur->mode);
            cur->value += u & 1u ? -(int)((u + 1) / 2) : (int)(u / 2);
        }
        cur->x++;
    }
    return cur->value;
}
#endif

double hw_link_score(const hw_link_map *link, int h, int w, double ax, double ay, double bx, double by,
                     void *work)
{
    int ok;
    const int len = py_int(hw_hypot(bx - ax, by - ay), &ok), n = ok && len > 2 ? len : 2;
    float *values = work;
    const int div = n - 1;
    const double dx = bx - ax, dy = by - ay, sx = dx / div, sy = dy / div;
#ifdef HW_LINK_CODED
    /* the points taken by increasing column (from b to a when b is on the left), so that each row is decoded once
       from its start; each value goes to its own place, the sum below is the same */
    hw_link_cursor cur = {-1, 0, 0, 0, 0};
    const int back = bx < ax;
    for (int t = 0; t < n; t++) {
        const int i = back ? n - 1 - t : t;
#else
    for (int i = 0; i < n; i++) {
#endif
        /* n points evenly spaced from a to b (np.linspace: i * step + start, the last one exactly b), truncated
         * toward zero, clipped to the map */
        double px = sx == 0 ? ((double)i / div) * dx + ax : i * sx + ax;
        double py = sy == 0 ? ((double)i / div) * dy + ay : i * sy + ay;
        if (i == n - 1)
            px = bx, py = by;
        int okx, oky, ix = py_int(px, &okx), iy = py_int(py, &oky);
        ix = !okx ? (px < 0 ? 0 : w - 1) : ix < 0 ? 0 : ix > w - 1 ? w - 1 : ix;
        iy = !oky ? (py < 0 ? 0 : h - 1) : iy < 0 ? 0 : iy > h - 1 ? h - 1 : iy;
#ifdef HW_LINK_CODED
        values[i] = hw_link_load((hw_link_t)hw_link_code_at(link, h, iy, ix, &cur));
#else
        values[i] = hw_link_load(link[(size_t)iy * w + ix]);
#endif
    }
    hw_sigmoid_f(values, (size_t)n, values);
    return (double)(float)((double)hw_sum_f_np(values, (size_t)n) / (double)n);
}


/* ---------- numbers: numbers before the words, links of the numbers, words cut at the numbers ---------- */

/* boxes as rows of 6 doubles: a0, a1, c, h, ux, uy */
#define NB_A0(b, i) (b)[6 * (size_t)(i)]
#define NB_A1(b, i) (b)[6 * (size_t)(i) + 1]
#define NB_C(b, i) (b)[6 * (size_t)(i) + 2]
#define NB_H(b, i) (b)[6 * (size_t)(i) + 3]
#define NB_UX(b, i) (b)[6 * (size_t)(i) + 4]
#define NB_UY(b, i) (b)[6 * (size_t)(i) + 5]

static double nb_abs(double x) { return x < 0 ? -x : x; }
static double nb_max(double a, double b) { return b > a ? b : a; }   /* a unless b is strictly larger */

int hw_numbers_before(const double *lines, int nl, const double *numbers, int nn, double same_line)
{
    int count = 0;
    for (int j = 0; j < nn; j++) {
        const double nm = (NB_A0(numbers, j) + NB_A1(numbers, j)) / 2;
        for (int i = 0; i < nl; i++) {
            const double m = nb_max(NB_H(lines, i), NB_H(numbers, j));
            if (nb_abs(NB_C(lines, i) - NB_C(numbers, j)) < same_line * m && nm < NB_A0(lines, i) + 0.5 * NB_H(lines, i)
                && NB_A0(lines, i) - nm < 3 * m) {
                count++;
                break;
            }
        }
    }
    return count >= 3;
}

typedef struct {
    double key, gap;
    int32_t i, j;
} nb_pair;

static int nb_cmp_pair(const void *pa, const void *pb, const void *context)
{
    (void)context;
    const nb_pair *a = pa, *b = pb;
    if (a->key != b->key)
        return a->key < b->key ? -1 : 1;
    if (a->gap != b->gap)
        return a->gap < b->gap ? -1 : 1;
    if (a->i != b->i)
        return a->i < b->i ? -1 : 1;
    return a->j < b->j ? -1 : a->j > b->j;
}

int hw_link_numbers(const double *lines, int nl, const double *numbers, int nn, const hw_link_map *link, int h, int w,
                    int link_channel, double link_threshold, double number_gap, double same_line,
                    int32_t *out, void *work, size_t work_size)
{
    hw_arena ar = hw_arena_of(work, work_size);
    nb_pair *pairs = hw_take(&ar, ((size_t)nl * nn + 1) * sizeof(nb_pair)), *tmp = hw_take(&ar, ((size_t)nl * nn + 1) * sizeof(nb_pair));
    uint8_t *linked = hw_take(&ar, (size_t)nl + 1), *used = hw_take(&ar, (size_t)nn + 1);
    float *lwork = hw_take(&ar, 4096 * sizeof(float));
    if (ar.failed)
        return -1;
    int np_ = 0;
    for (int j = 0; j < nn; j++) {
        const double nm = (NB_A0(numbers, j) + NB_A1(numbers, j)) / 2;
        for (int i = 0; i < nl; i++) {
            const double m = nb_max(NB_H(lines, i), NB_H(numbers, j));
            if (nb_abs(NB_C(lines, i) - NB_C(numbers, j)) > same_line * m * 1.6)
                continue;
            const double gap = nb_max(NB_A0(lines, i) - nm, nm - NB_A1(lines, i));
            if (gap < -0.3 * NB_H(lines, i))
                continue;   /* inside the word */
            double s = 0.0;
            if (link_channel) {
                /* from the center of the number to the start of the word (number before it) or to its center */
                const double nc = NB_C(numbers, j), nux = NB_UX(numbers, j), nuy = NB_UY(numbers, j);
                const double ax = nm * nux - nc * nuy, ay = nm * nuy + nc * nux;
                const double along = nm < NB_A0(lines, i) ? NB_A0(lines, i) : (NB_A0(lines, i) + NB_A1(lines, i)) / 2;
                const double bc = NB_C(lines, i), bux = NB_UX(lines, i), buy = NB_UY(lines, i);
                const double bx = along * bux - bc * buy, by = along * buy + bc * bux;
                if (hw_hypot(bx - ax, by - ay) >= 4090.0)
                    return -1;   /* (a segment longer than the work: never on a detector map) */
                s = hw_link_score(link, h, w, ax, ay, bx, by, lwork);
            }
            const int near = gap <= number_gap * m;
            if (s >= link_threshold || near) {
                pairs[np_].key = -(s + (near ? 0.5 : 0.0));
                pairs[np_].gap = gap;
                pairs[np_].i = i;
                pairs[np_].j = j;
                np_++;
            }
        }
    }
    hw_stable_sort(pairs, (size_t)np_, sizeof(nb_pair), nb_cmp_pair, NULL, tmp);
    memset(linked, 0, (size_t)nl + 1);
    memset(used, 0, (size_t)nn + 1);
    int count = 0;
    for (int k = 0; k < np_; k++)
        if (!linked[pairs[k].i] && !used[pairs[k].j]) {
            linked[pairs[k].i] = used[pairs[k].j] = 1;
            out[2 * count] = pairs[k].i;
            out[2 * count + 1] = pairs[k].j;
            count++;
        }
    return count;
}

int hw_split_at_numbers(const double *words, const int64_t *pixels, int nw, const double *numbers, int nn,
                        double same_line, int32_t *src, double *spans, int64_t *out_pixels, int32_t *tmp)
{
    int count = 0;
    for (int k = 0; k < nw; k++) {
        int nc = 0;
        for (int j = 0; j < nn; j++) {
            const double nm = (NB_A0(numbers, j) + NB_A1(numbers, j)) / 2;
            if (nb_abs(NB_C(numbers, j) - NB_C(words, k)) < same_line * nb_max(NB_H(words, k), NB_H(numbers, j))
                && NB_A0(words, k) + 0.5 * NB_H(numbers, j) < nm && nm < NB_A1(words, k) - 0.5 * NB_H(numbers, j))
                tmp[nc++] = j;
        }
        if (!nc) {   /* the box itself (not a copy) */
            src[count] = k;
            spans[2 * count] = spans[2 * count + 1] = 0.0 / 0.0;
            out_pixels[count] = -1;
            count++;
            continue;
        }
        /* cuts sorted by a0 (stable, insertion) */
        for (int a = 1; a < nc; a++)
            for (int b = a; b > 0 && NB_A0(numbers, tmp[b]) < NB_A0(numbers, tmp[b - 1]); b--) {
                const int32_t t = tmp[b];
                tmp[b] = tmp[b - 1];
                tmp[b - 1] = t;
            }
        for (int p = 0; p <= nc; p++) {
            const double a0 = p == 0 ? NB_A0(words, k) : NB_A1(numbers, tmp[p - 1]);
            const double a1 = p == nc ? NB_A1(words, k) : NB_A0(numbers, tmp[p]);
            if (a1 - a0 > 0.5 * NB_H(words, k)) {   /* a piece: its share of the pixels, rounded, at least 1 */
                const long long r = hw_round_np((double)pixels[k] * (a1 - a0) / (NB_A1(words, k) - NB_A0(words, k)));
                src[count] = k;
                spans[2 * count] = a0;
                spans[2 * count + 1] = a1;
                out_pixels[count] = r > 1 ? r : 1;
                count++;
            }
        }
    }
    return count;
}


/* ---------- checkcode: the Word Check Code of a seed (Reed-Solomon over GF(2^12)) ---------- */

#define CC_Q 4096
#define CC_POLY 0x1053
#define CC_VERSION_TAG 0x5C1

#ifdef HW_LEAN_SEARCH
/* board: the field computed without tables (the code has 2 parity symbols and a few dozen positions, so a few hundred
   products per decoding; the tables would take 24 KB of RAM). The same values as the tables below: a product by
   shifts reduced by CC_POLY, powers of the generator 2 by squaring; the quotient by 0 gives a, as the tables do
   (log of 0 left at 0) */
static void cc_init(void) {}
static int cc_mul(int a, int b)
{
    int r = 0;
    while (a && b) {
        if (b & 1)
            r ^= a;
        b >>= 1;
        a <<= 1;
        if (a & CC_Q)
            a ^= CC_POLY;
    }
    return r;
}
static int cc_mod(long v) { v %= CC_Q - 1; return (int)(v < 0 ? v + CC_Q - 1 : v); }   /* modulo, never negative */
static int cc_pow(int a, int k)   /* a^k for k taken modulo the order of the group, as by the logarithms */
{
    if (a == 0)
        return 0;
    int r = 1, e = cc_mod(k);
    while (e) {
        if (e & 1)
            r = cc_mul(r, a);
        a = cc_mul(a, a);
        e >>= 1;
    }
    return r;
}
#define CC_EXP(j) cc_pow(2, (j))
static int cc_div(int a, int b) { return a == 0 ? 0 : b == 0 ? a : cc_mul(a, cc_pow(b, CC_Q - 2)); }
#else
static uint16_t cc_exp[2 * CC_Q], cc_log[CC_Q];
static int cc_ready;

static void cc_init(void)
{
    if (cc_ready)
        return;
    int x = 1;
    for (int i = 0; i < CC_Q - 1; i++) {
        cc_exp[i] = (uint16_t)x;
        cc_log[x] = (uint16_t)i;
        x <<= 1;
        if (x & CC_Q)
            x ^= CC_POLY;
    }
    for (int i = CC_Q - 1; i < 2 * CC_Q; i++)
        cc_exp[i] = cc_exp[i - (CC_Q - 1)];
    cc_ready = 1;
}

#define CC_EXP(j) cc_exp[j]
static int cc_mul(int a, int b) { return a == 0 || b == 0 ? 0 : cc_exp[cc_log[a] + cc_log[b]]; }
static int cc_mod(long v) { v %= CC_Q - 1; return (int)(v < 0 ? v + CC_Q - 1 : v); }   /* modulo, never negative */
static int cc_pow(int a, int k) { return a == 0 ? 0 : cc_exp[cc_mod((long)cc_log[a] * k)]; }
static int cc_div(int a, int b) { return a == 0 ? 0 : cc_exp[cc_mod((long)cc_log[a] - cc_log[b])]; }
#endif

/* the message: version tag, number of words, word indices; then the symbols */
static int cc_codeword(const int32_t *idx, int n, const int32_t *sym, int r, int32_t *c)
{
    c[0] = CC_VERSION_TAG;
    c[1] = n;
    for (int i = 0; i < n; i++)
        c[2 + i] = idx[i];
    for (int j = 0; j < r; j++)
        c[2 + n + j] = sym ? sym[j] : 0;
    return 2 + n + r;
}

int hw_cc_parity(const int32_t *idx, int n, int r, int32_t *out)
{
    if (n < 0 || n > 64 || r < 1 || r > 8)
        return -1;
    cc_init();
    int32_t g[9] = {1}, ng[9], rem[2 + 64 + 8];   /* g: r + 1 coefficients */
    int gl = 1;
    for (int j = 1; j <= r; j++) {   /* g(x) = (x - a)...(x - a^r) */
        const int root = CC_EXP(j);
        for (int i = 0; i <= gl; i++)
            ng[i] = (i < gl ? g[i] : 0) ^ cc_mul(root, i > 0 ? g[i - 1] : 0);
        gl++;
        memcpy(g, ng, (size_t)gl * sizeof(int32_t));
    }
    const int len = cc_codeword(idx, n, NULL, r, rem);
    for (int i = 0; i < len - r; i++) {
        const int c = rem[i];
        if (c)
            for (int j = 1; j <= r; j++)
                rem[i + j] ^= cc_mul(g[j], c);
    }
    memcpy(out, rem + len - r, (size_t)r * sizeof(int32_t));
    return 0;
}

static void cc_syndromes(const int32_t *c, int len, int r, int32_t *out)
{
    for (int j = 1; j <= r; j++) {
        const int a = CC_EXP(j);
        int s = 0;
        for (int i = 0; i < len; i++)
            s = cc_mul(s, a) ^ c[i];
        out[j - 1] = s;
    }
}

/* Gauss-Jordan over GF(2^12) of a k x k system (k <= 8, augmented column k), first nonzero pivot; 0 if singular */
static int cc_solve(int32_t a[8][9], int k, int32_t *x)
{
    for (int col = 0; col < k; col++) {
        int piv = -1;
        for (int i = col; i < k && piv < 0; i++)
            if (a[i][col])
                piv = i;
        if (piv < 0)
            return 0;
        int32_t t[9];
        memcpy(t, a[col], sizeof t);
        memcpy(a[col], a[piv], sizeof t);
        memcpy(a[piv], t, sizeof t);
        const int inv = cc_div(1, a[col][col]);
        for (int m = 0; m <= k; m++)
            a[col][m] = cc_mul(a[col][m], inv);
        for (int i = 0; i < k; i++)
            if (i != col && a[i][col]) {
                const int f = a[i][col];
                for (int m = 0; m <= k; m++)
                    a[i][m] ^= cc_mul(f, a[col][m]);
            }
    }
    for (int i = 0; i < k; i++)
        x[i] = a[i][k];
    return 1;
}

static int cc_in(const int32_t *v, int n, int x)
{
    for (int i = 0; i < n; i++)
        if (v[i] == x)
            return 1;
    return 0;
}

int hw_cc_decode(const int32_t *idx, int n, const int32_t *symbols_in, int r, const int32_t *erasures_in, int ne,
                 const int32_t *parity_erasures_in, int npe, int32_t *out_idx, int32_t *out_sym, int32_t *out_pos,
                 int *npos)
{
    cc_init();
    if (n < 1 || n > 64 || r < 1 || r > 8)
        return -1;
    const int N = 2 + n + r;
    int32_t sym[8], s[8], er[64 + 8], pe[8], erased[72], pos[73], c[2 + 64 + 8], best_c[2 + 64 + 8], best_pos[8];
    int ner = 0, npe_u = 0, nerased = 0, have = 0, best_np = 0;
    for (int i = 0; i < ne; i++)
        if (erasures_in[i] < 0 || erasures_in[i] >= n)
            return -1;
    for (int i = 0; i < npe; i++)
        if (parity_erasures_in[i] < 0 || parity_erasures_in[i] >= r)
            return -1;
    /* parity erasures without repeats, sorted; symbols erased read as 0 (at most r distinct values) */
    for (int i = 0; i < npe; i++)
        if (!cc_in(pe, npe_u, parity_erasures_in[i]))
            pe[npe_u++] = parity_erasures_in[i];
    for (int a = 1; a < npe_u; a++)
        for (int b = a; b > 0 && pe[b] < pe[b - 1]; b--) { const int32_t t = pe[b]; pe[b] = pe[b - 1]; pe[b - 1] = t; }
    for (int j = 0; j < r; j++)
        sym[j] = cc_in(pe, npe_u, j) ? 0 : symbols_in[j];
    cc_syndromes(c, cc_codeword(idx, n, sym, r, c), r, s);
    /* word erasures without repeats, sorted; more erasures than symbols: no solution (f > r), checked before they
       would overflow er */
    for (int i = 0; i < ne; i++)
        if (!cc_in(er, ner, erasures_in[i])) {
            if (ner + npe_u >= r)
                return 0;
            er[ner++] = erasures_in[i];
        }
    for (int a = 1; a < ner; a++)
        for (int b = a; b > 0 && er[b] < er[b - 1]; b--) { const int32_t t = er[b]; er[b] = er[b - 1]; er[b - 1] = t; }
    const int f = ner + npe_u;
    if (f > r)
        return 0;
    const int max_errors = (r - f) / 2;
    for (int i = 0; i < ner; i++)
        erased[nerased++] = 2 + er[i];
    for (int i = 0; i < npe_u; i++)
        erased[nerased++] = 2 + n + pe[i];
    /* candidates: no extra error, then one extra error at each free position */
    const int ncand = 1 + (max_errors >= 1 ? N - 2 : 0);
    for (int cand = 0; cand < ncand; cand++) {
        int np_ = nerased;
        memcpy(pos, erased, (size_t)nerased * sizeof(int32_t));
        if (cand > 0) {
            const int p = 2 + cand - 1;
            if (cc_in(erased, nerased, p))
                continue;
            pos[np_++] = p;
        }
        if (!np_) {
            int zero = 1;
            for (int j = 0; j < r; j++)
                zero &= s[j] == 0;
            if (zero && hw_bip39_checksum_ok(idx, n) == 1) {
                memcpy(out_idx, idx, (size_t)n * sizeof(int32_t));
                memcpy(out_sym, sym, (size_t)r * sizeof(int32_t));
                *npos = 0;
                return 1;
            }
            continue;
        }
        if (np_ > 8)
            continue;
        int32_t X[8], e[8], a[8][9];
        for (int i = 0; i < np_; i++)
            X[i] = CC_EXP(N - 1 - pos[i]);
        for (int j = 1; j <= np_; j++) {
            for (int i = 0; i < np_; i++)
                a[j - 1][i] = cc_pow(X[i], j);
            a[j - 1][np_] = s[j - 1];
        }
        if (!cc_solve(a, np_, e))
            continue;
        int ok = 1;
        for (int j = np_ + 1; j <= r && ok; j++) {
            int sum = 0;
            for (int i = 0; i < np_; i++)
                sum ^= cc_mul(e[i], cc_pow(X[i], j));
            ok = s[j - 1] == sum;
        }
        for (int i = 0; i < np_ && ok; i++)
            if (!cc_in(erased, nerased, pos[i]) && e[i] == 0)
                ok = 0;
        if (!ok)
            continue;
        cc_codeword(idx, n, sym, r, c);
        for (int i = 0; i < np_; i++)
            c[pos[i]] ^= e[i];
        int words_ok = 1;
        for (int i = 0; i < n; i++)
            words_ok &= c[2 + i] < 2048;
        if (!words_ok || hw_bip39_checksum_ok(c + 2, n) != 1)
            continue;
        if (have)
            return 0;   /* more than one solution */
        have = 1;
        memcpy(best_c, c, (size_t)N * sizeof(int32_t));
        best_np = 0;
        for (int i = 0; i < np_; i++)
            if (e[i] && pos[i] < 2 + n)
                best_pos[best_np++] = pos[i] - 2;
        for (int a2 = 1; a2 < best_np; a2++)
            for (int b = a2; b > 0 && best_pos[b] < best_pos[b - 1]; b--) { const int32_t t = best_pos[b]; best_pos[b] = best_pos[b - 1]; best_pos[b - 1] = t; }
        if (cand == 0)
            break;
    }
    if (!have)
        return 0;
    memcpy(out_idx, best_c + 2, (size_t)n * sizeof(int32_t));
    memcpy(out_sym, best_c + 2 + n, (size_t)r * sizeof(int32_t));
    memcpy(out_pos, best_pos, (size_t)best_np * sizeof(int32_t));
    *npos = best_np;
    return 1;
}

/* the free reading of reader outputs: the sum over the frames of the best class (float32, pairwise) */
double hw_free_reading(const float *lp, int classes, int frames, float *work)
{
    for (int t = 0; t < frames; t++) {
        float m = lp[t];
        for (int k = 1; k < classes; k++) {
            const float v = lp[(size_t)k * frames + t];
            if (v > m || v != v)
                m = m != m ? m : v;   /* a NaN propagates */
        }
        work[t] = m;
    }
    return (double)hw_sum_f_np(work, (size_t)frames);
}


typedef struct {
    double a, i;
} al_start;

static int al_cmp_start(const void *pa, const void *pb, const void *context)
{
    (void)context;
    const al_start *a = pa, *b = pb;
    if (a->a != b->a)
        return a->a < b->a ? -1 : 1;
    return a->i < b->i ? -1 : 0;
}

int hw_aligned_columns(int n, int capacity, double *a0, double *a1, double *c, double *h, int64_t *px, int32_t *origin,
                       double piece_gap, double alignment, double min_rows_share, double min_cut_length,
                       double min_word_length, double same_line, int32_t *cells, int32_t *rows_out,
                       int32_t *records_out, void *work, size_t work_size)
{
    if (n < 4)
        return 0;
    hw_arena ar = hw_arena_of(work, work_size);
    int32_t *order = hw_take(&ar, (size_t)capacity * sizeof(int32_t)), *tmp = hw_take(&ar, (size_t)capacity * sizeof(int32_t));
    int32_t *row = hw_take(&ar, (size_t)n * sizeof(int32_t));
    int32_t *cur = hw_take(&ar, (size_t)capacity * sizeof(int32_t)), *next = hw_take(&ar, (size_t)capacity * sizeof(int32_t));
    int32_t *rs = hw_take(&ar, ((size_t)n + 1) * sizeof(int32_t)), *rl = hw_take(&ar, ((size_t)n + 1) * sizeof(int32_t));
    int32_t *cell = hw_take(&ar, (size_t)capacity * sizeof(int32_t)), *seen = hw_take(&ar, ((size_t)n + 1) * sizeof(int32_t));
    double *col = hw_take(&ar, (size_t)capacity * sizeof(double)), *v = hw_take(&ar, 2 * (size_t)capacity * sizeof(double));
    double *sc = hw_take(&ar, 2 * (size_t)capacity * sizeof(double));
    al_start *starts = hw_take(&ar, (size_t)capacity * sizeof(al_start)), *stmp = hw_take(&ar, (size_t)capacity * sizeof(al_start));
    if (ar.failed)
        return -1;
    int records = n;
    for (int i = 0; i < n; i++)
        origin[i] = i;
    double hm;
    memcpy(v, h, (size_t)n * sizeof(double));
    if (hw_median_np(v, (size_t)n, sc, &hm))
        hm = 0.0 / 0.0;
    /* rows across, then the pieces of each row (gl_split with piece_gap) */
    for (int i = 0; i < n; i++)
        order[i] = i;
    hw_stable_sort(order, (size_t)n, sizeof(int32_t), gl_cmp_key, c, tmp);
    for (int i = 0; i < n; i++) {
        sc[i] = c[order[i]];
        sc[n + i] = h[order[i]];
    }
    const int nrows = hw_rows_across(sc, sc + n, n, hm, same_line, row);
    if (nrows < 2)
        return 0;
    int at = 0, total = 0;
    for (int r = 0, i = 0; r < nrows; r++) {
        int k = 0;
        while (i + k < n && row[i + k] == r)
            k++;
        rs[r] = at;
        rl[r] = gl_split(order + i, k, a0, a1, c, h, px, piece_gap, hm, cur + at, tmp);
        at += rl[r];
        i += k;
    }
    total = at;
    /* columns: sorted (start, row) pairs, clusters of steps of at most alignment heights, kept if they start pieces of
       enough rows; a column starts at the least start of its cluster */
    int ns = 0;
    for (int r = 0; r < nrows; r++)
        for (int q = 0; q < rl[r]; q++) {
            starts[ns].a = a0[cur[rs[r] + q]];
            starts[ns].i = r;
            ns++;
        }
    hw_stable_sort(starts, (size_t)ns, sizeof(al_start), al_cmp_start, NULL, stmp);
    int m = 0;
    for (int s = 0; s < ns;) {
        int e = s + 1;
        while (e < ns && starts[e].a - starts[e - 1].a <= alignment * hm)
            e++;
        int distinct = 0;
        double least = starts[s].a;
        for (int r = 0; r < nrows; r++)
            seen[r] = 0;
        for (int q = s; q < e; q++) {
            if (!seen[(int)starts[q].i])
                seen[(int)starts[q].i] = 1, distinct++;
            least = starts[q].a < least ? starts[q].a : least;
        }
        if ((double)distinct >= min_rows_share * (double)nrows)
            col[m++] = least;
        s = e;
    }
    if (m < 2)
        return 0;
    /* a piece running over the start of the next column is cut there into two new records, each with its share of
       the pixels (rounded, at least 1) */
    for (int j = 1; j < m; j++) {
        int ne = 0;
        for (int q = 0; q < total; q++) {
            const int p = cur[q];
            if (col[j - 1] - alignment * hm <= a0[p] && a0[p] <= col[j - 1] + alignment * hm && a1[p] < col[j])
                v[ne++] = a1[p];
        }
        if (!ne)
            continue;
        double med;
        if (hw_median_np(v, (size_t)ne, sc, &med))
            med = 0.0 / 0.0;
        const double cut = (med + col[j]) / 2;
        int nat = 0;
        for (int r = 0; r < nrows; r++) {
            const int start = nat;
            for (int q = 0; q < rl[r]; q++) {
                const int p = cur[rs[r] + q];
                if (a0[p] < cut - min_cut_length * hm && a1[p] > col[j] + min_cut_length * hm) {
                    if (records + 2 > capacity)
                        return -1;
                    const double spans[2][2] = {{a0[p], cut}, {col[j], a1[p]}};
                    for (int part = 0; part < 2; part++) {
                        const int x = records++;
                        const long long rr = hw_round_np((double)px[p] * (spans[part][1] - spans[part][0]) / (a1[p] - a0[p]));
                        a0[x] = spans[part][0], a1[x] = spans[part][1], c[x] = c[p], h[x] = h[p];
                        px[x] = rr > 1 ? rr : 1;
                        origin[x] = origin[p];
                        next[nat++] = x;
                    }
                } else
                    next[nat++] = p;
            }
            rs[r] = start;
            rl[r] = nat - start;
        }
        memcpy(cur, next, (size_t)nat * sizeof(int32_t));
        total = nat;
    }
    /* grid: each piece in the last column starting before it (alignment heights of slack), merged there */
    if ((size_t)nrows * m > (size_t)capacity)   /* the cells in `cell` (capacity values) */
        return -1;
    for (int r = 0; r < nrows; r++) {
        int32_t *cl = cell + (size_t)r * m;
        for (int j = 0; j < m; j++)
            cl[j] = -1;
        for (int q = 0; q < rl[r]; q++) {
            const int p = cur[rs[r] + q];
            int j = 0;
            for (int t = 0; t < m; t++)
                if (col[t] <= a0[p] + alignment * hm)
                    j = t;
            if (cl[j] >= 0)
                gl_merge(a0, a1, c, h, px, cl[j], p);
            else
                cl[j] = p;
        }
        /* every row full but the last, which fills its first columns */
        int filled = 0;
        for (int j = 0; j < m; j++)
            filled += cl[j] >= 0;
        if (r < nrows - 1 && filled != m)
            return 0;
        if (r == nrows - 1 && filled != m) {
            for (int j = 0; j < m; j++)
                if ((j < filled) != (cl[j] >= 0))
                    return 0;
        }
    }
    for (int j = 0; j < m; j++) {
        int k = 0;
        for (int r = 0; r < nrows; r++) {
            const int p = cell[(size_t)r * m + j];
            if (p >= 0)
                v[k++] = a1[p] - a0[p];
        }
        double med;
        if (hw_median_np(v, (size_t)k, sc, &med))
            med = 0.0 / 0.0;
        if (med < min_word_length * hm)
            return 0;
    }
    memcpy(cells, cell, (size_t)nrows * m * sizeof(int32_t));
    *rows_out = nrows;
    *records_out = records;
    return m;
}
