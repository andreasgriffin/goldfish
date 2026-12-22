/*
 * The lines tried as the fingerprint or the Word Check Code, and the judge that reads a crop to accept or reject them:
 * among the lines of the layout, among the lines of a channel of the detector, and the Word Check Code at the end of a
 * column.
 */
#include "hw_read.h"

/* ---------- the judge of the reading ---------- */

static void step(hw_ctx *ctx, double cost)
{
    if (ctx->step)
        ctx->step(ctx->user, cost);
}

static void stage(hw_ctx *ctx, const char *name, int done, int total)
{
    if (ctx->stage)
        ctx->stage(ctx->user, name, done, total);
}

/* log-likelihood ratio of a crop read as a fingerprint (hw_line_llr): 1 and *llr, 0 without ink, < 0 on error;
   the reading is counted for the display */
static int judge_llr(hw_ctx *ctx, const hw_crop *c, double *llr)
{
    uint8_t *px;
    if (hw_crop_pixels(ctx, c, &px))
        return HW_FAIL;
    const int found = hw_line_llr(ctx, px, c->w, c->h, llr);
    hw_crop_pixels_done(ctx, c, px);
    if (found > 0)
        stage(ctx, "spare", ++ctx->tried_lines, -1);
    return found;
}

/* 1 if the crop reads as a fingerprint with a ratio of at least fingerprint_llr, 0 if not, < 0 on error */
int hw_judge(hw_ctx *ctx, const hw_crop *c)
{
    step(ctx, ctx->s->word_cost);
    double llr;
    const int found = judge_llr(ctx, c, &llr);
    if (found < 0)
        return found;
    return found && llr >= ctx->s->fingerprint_llr;
}

/* 1 if the crop reads as a fingerprint with a ratio of at least loose_fingerprint_llr, 0 if not, < 0 on error */
int hw_judge_margin(hw_ctx *ctx, const hw_crop *c)
{
    step(ctx, ctx->s->word_cost);
    double llr;
    const int found = judge_llr(ctx, c, &llr);
    if (found < 0)
        return found;
    return found && llr >= ctx->s->loose_fingerprint_llr;
}

/* 1 if the crop reads as the Word Check Code (never when check_code is off), 0 if not, < 0 on error */
int hw_judge_code(hw_ctx *ctx, const hw_crop *c)
{
    step(ctx, ctx->s->word_cost);
    if (!ctx->s->check_code)
        return 0;
    double llr, ll, letters[6 * 16];
    uint8_t *px;
    if (hw_crop_pixels(ctx, c, &px))
        return HW_FAIL;
    const int found = hw_read_code_line(ctx, px, c->w, c->h, &llr, &ll, letters);
    hw_crop_pixels_done(ctx, c, px);
    return found;
}

/* ---------- crops of the lines tried ---------- */

/* the rectified crop of the photo under the quad of the box with these margins (on the detection d), stored in the
   table of crops (keep: the crop remembers its box, for hw_read_crop), or NULL on error (*err: HW_SINGULAR or -1) */
static hw_crop *crop_of(hw_ctx *ctx, const hw_det *d, int box, const double *margins, int keep, int *err)
{
    if (!ctx->crops) {
        ctx->crops = hw_take(&ctx->search, HW_CROP_CAPACITY * sizeof(hw_crop));
        ctx->crop_capacity = ctx->crops ? HW_CROP_CAPACITY : 0;
        ctx->ncrops = 0;
    }
    *err = -1;
    if (ctx->ncrops >= ctx->crop_capacity)
        return NULL;
    double q[8];
    hw_box_quad(&HW_BOX(ctx, box), margins, q);
    for (int j = 0; j < 4; j++)
        hw_to_photo(d, q[2 * j], q[2 * j + 1], &q[2 * j], &q[2 * j + 1]);
    hw_crop *c = &ctx->crops[ctx->ncrops];
    const int done = hw_crop_reduced(ctx, 1, q, ctx->fill, &c->pixels, &c->h, &c->w);
    if (done) {
        *err = done;
        return NULL;
    }
    c->box = keep ? box : -1;
    memcpy(c->margins, margins, sizeof c->margins);
    c->framed = 1;
    memcpy(c->quad, q, sizeof c->quad);
#ifdef HW_RECUT_CROPS
    /* board: the pixels given back at once, cut again from the quad when read (hw_crop_pixels) */
    c->fill = ctx->fill;
    hw_recut_done(ctx, c, c->pixels);
    c->pixels = NULL;
#endif
    ctx->ncrops++;
    *err = 0;
    return c;
}

hw_crop *hw_fp_crop(hw_ctx *ctx, const hw_det *d, int box, const double *margins, int *err)
{
    return crop_of(ctx, d, box, margins, 1, err);
}

/* ---------- the line fitted to its ink ---------- */

static long long py_ceil(double v)
{
    const long long t = (long long)v;
    return (double)t < v ? t + 1 : t;
}

#ifdef HW_LEAN_INK
/* the cleaned mask of a strip as bits, dark columns cleared (hw_ink_clean_rows callback) */
typedef struct {
    uint8_t *bits;
    int width;
    const uint8_t *dark;
} fit_bits;

static void fit_row(void *user, int y, const uint8_t *row)
{
    fit_bits *u = user;
    const size_t at = (size_t)y * u->width;
    for (int x = 0; x < u->width; x++)
        if (row[x] && !u->dark[x])
            u->bits[(at + x) >> 3] |= (uint8_t)(1u << ((at + x) & 7));
}

/* the strokes of columns [i0, i1) within `band` rows of the line cc + slope_k (x - centre_x), in raster order, as a
   stream of values: x, y, (x - xm)^2 or (x - xm)(y - ym) */
enum { STROKE_X, STROKE_Y, STROKE_XX, STROKE_XY };
typedef struct {
    const uint8_t *bits;
    int rows, width, i0, i1, band;
    double cc, slope_k, centre_x;
    int kind;
    double xm, ym;
    int r, c;   /* the next pixel to look at */
} stroke_stream;

/* the next stroke near the line: 1 and (x, y), or 0 at the end */
static int stroke_next(stroke_stream *s, int *x, int *y)
{
    for (; s->r < s->rows; s->r++, s->c = s->i0)
        for (; s->c < s->i1; s->c++) {
            const size_t at = (size_t)s->r * s->width + s->c;
            if (!((s->bits[at >> 3] >> (at & 7)) & 1))
                continue;
            const double dv = s->r - (s->cc + s->slope_k * (s->c - s->centre_x));
            if ((dv < 0 ? -dv : dv) <= s->band) {
                *x = s->c++;
                *y = s->r;
                return 1;
            }
        }
    return 0;
}

static size_t stroke_count(stroke_stream *s)
{
    size_t n = 0;
    int x, y;
    s->r = 0;
    s->c = s->i0;
    while (stroke_next(s, &x, &y))
        n++;
    return n;
}

static double stroke_value(stroke_stream *s)
{
    int x, y;
    stroke_next(s, &x, &y);
    const double xd = x, yd = y;
    switch (s->kind) {
    case STROKE_X:
        return xd;
    case STROKE_Y:
        return yd;
    case STROKE_XX:
        return (xd - s->xm) * (xd - s->xm);
    default:
        return (xd - s->xm) * (yd - s->ym);
    }
}

/* hw_pairwise over the next n values of the stream (the same additions in the same order) */
static double stroke_pairwise(stroke_stream *s, size_t n)
{
    if (n < 8) {
        double res = 0.0;
        for (size_t i = 0; i < n; i++)
            res += stroke_value(s);
        return res;
    }
    if (n <= 128) {
        double r[8];
        size_t i;
        for (int j = 0; j < 8; j++)
            r[j] = stroke_value(s);
        for (i = 8; i < n - (n % 8); i += 8)
            for (int j = 0; j < 8; j++)
                r[j] += stroke_value(s);
        double res = ((r[0] + r[1]) + (r[2] + r[3])) + ((r[4] + r[5]) + (r[6] + r[7]));
        for (; i < n; i++)
            res += stroke_value(s);
        return res;
    }
    size_t n2 = n / 2;
    n2 -= n2 % 8;
    const double left = stroke_pairwise(s, n2);
    return left + stroke_pairwise(s, n - n2);
}

/* hw_sum_np of the n values of the given kind */
static double stroke_sum(stroke_stream *s, int kind, size_t n)
{
    s->kind = kind;
    s->r = 0;
    s->c = s->i0;
    return 0.0 + stroke_pairwise(s, n);
}
#endif

/* the box fitted to the ink of its row between before and after: a slanted copy with the slope and ends of its
   strokes, or `box` itself when its ink allows no fit or the fit changes nothing; < 0 on error */
static int fit(hw_ctx *ctx, const hw_det *d, int box, double before, double after)
{
    const hw_settings *s = ctx->s;
    const hw_obox b = HW_BOX(ctx, box);
    const double h = b.h;
    double lo = b.a0 - s->fp_fit_reach * h > before ? b.a0 - s->fp_fit_reach * h : before;
    double hi = b.a1 + s->fp_fit_reach * h < after ? b.a1 + s->fp_fit_reach * h : after;
    if (b.a0 < lo)
        lo = b.a0;
    if (b.a1 > hi)
        hi = b.a1;
    const double span = s->fp_fit_max_extent + 0.5;
    uint8_t *strip;
    int rows, width;
    const int done = hw_ink_strip(ctx, d, box, lo, hi, span, &strip, &rows, &width);
    if (done)
        return done;
    if (rows < 8 || width < 8) {
        hw_give_back(&ctx->search, strip, (size_t)rows * width + 1);
        return box;
    }
    double range = hi - lo;
    if (1e-6 > range)
        range = 1e-6;
    const double per_a = width / range, per_c = rows / (2 * span * h);
    const int i0 = (int)((b.a0 - lo) * per_a);
    const long long e1 = py_ceil((b.a1 - lo) * per_a);
    const int i1 = e1 < width ? (int)e1 : width;
    const double mid = rows / 2.0;
    const int band = (int)py_ceil(s->fp_fit_band * h * per_c);
#ifdef HW_LEAN_INK
    /* the same fit without arrays of the size of the strip: levels from histograms (hw_ink_limit), the cleaned mask
       as bits, row after row (hw_ink_clean_rows), the means over the strokes as streams in numpy's pairwise order */
    hw_arena a = hw_scratch(ctx);
    const size_t n = (size_t)rows * width;
    uint8_t *dark = hw_take(&a, (size_t)width), *dcol = hw_take(&a, (size_t)width), *inked = hw_take(&a, (size_t)width);
    uint8_t *bits = hw_take(&a, (n + 7) / 8), *rw = hw_take(&a, hw_ink_rows_work_size(width));
    int result = HW_FAIL;
    if (a.failed)
        goto done;
    {
        long long r0 = (long long)(mid - s->ink_band * h * per_c), r1 = py_ceil(mid + s->ink_band * h * per_c);
        if (r0 < 0)
            r0 = 0;
        if (r1 > rows)
            r1 = rows;
        const int c0 = i0 < width ? i0 : width, c1 = i1;
        float level;
        result = box;
        if (!hw_ink_limit(strip, rows, width, (int)r0, (int)(r1 > r0 ? r1 : r0), c0, c1 > c0 ? c1 : c0, s->ink_level,
                          s->ink_contrast, &level))
            goto done;
        long long near = (long long)(s->ink_edge * h * per_a);
        if (near < 1)
            near = 1;
        hw_ink_column_dark(strip, rows, width, level, s->ink_dark, dcol);
        for (int c = 0; c < width; c++) {
            dark[c] = 0;
            for (long long j = c - near; j <= c + near; j++)
                if (j >= 0 && j < width && dcol[j])
                    dark[c] = 1;
        }
        long long rule = (long long)(s->ink_rule * h * per_a);
        if (rule < 3)
            rule = 3;
        fit_bits fb = {bits, width, dark};
        memset(bits, 0, (n + 7) / 8);
        hw_ink_clean_rows(strip, rows, width, level, (int)rule, rw, fit_row, &fb);
    }
    /* slope: least squares on the strokes near the center line, then near the fitted line */
    double slope_k = 0.0, cc = mid;
    const double centre_x = (i0 + i1) / 2.0;
    for (int it = 0; it < 2; it++) {
        stroke_stream st = {bits, rows, width, i0, i1, band, cc, slope_k, centre_x, 0, 0.0, 0.0, 0, 0};
        const size_t c = stroke_count(&st);
        result = box;
        if (c < 8)
            goto done;
        const double xm = stroke_sum(&st, STROKE_X, c) / (double)c;
        st.xm = xm;
        const double vx = stroke_sum(&st, STROKE_XX, c) / (double)c;
        if (vx <= 0)
            goto done;
        const double ym = stroke_sum(&st, STROKE_Y, c) / (double)c;
        st.ym = ym;
        slope_k = stroke_sum(&st, STROKE_XY, c) / (double)c / vx;
        cc = ym + slope_k * (centre_x - xm);
    }
    result = 0;
done:
    hw_give_back(&ctx->search, strip, n + 1);   /* read until here: its space goes back to the arena */
    if (result)
        return result;
#define MASK_AT(r, c) ((bits[((size_t)(r) * width + (c)) >> 3] >> (((size_t)(r) * width + (c)) & 7)) & 1)
#else
    hw_arena a = hw_scratch(ctx);
    const size_t n = (size_t)rows * width;
    float *f = hw_take(&a, n * sizeof(float)), *work = hw_take(&a, n * sizeof(float));
    uint8_t *mask = hw_take(&a, n), *runs = hw_take(&a, n), *dark = hw_take(&a, (size_t)width), *dcol = hw_take(&a, (size_t)width);
    uint8_t *inked = hw_take(&a, (size_t)width);
    float *mf = hw_take(&a, n * sizeof(float)), *mean = hw_take(&a, n * sizeof(float));
    double *bwork = hw_take(&a, ((size_t)(rows + 4) * (width + 4)) * sizeof(double));
    int32_t *ys = hw_take(&a, n * sizeof(int32_t)), *xs = hw_take(&a, n * sizeof(int32_t));
    double *x = hw_take(&a, n * sizeof(double)), *y = hw_take(&a, n * sizeof(double)), *t = hw_take(&a, n * sizeof(double));
    if (a.failed)
        return HW_FAIL;
    for (size_t i = 0; i < n; i++)
        f[i] = (float)strip[i];
    hw_give_back(&ctx->search, strip, n + 1);   /* read once, into f: its space goes back to the arena */
    /* background: 90th percentile of the strip; ink: 3rd percentile of the band of the line in the box */
    double background, ink;
    if (hw_percentile_np(f, n, 90, work, &background))
        return HW_FAIL;
    long long r0 = (long long)(mid - s->ink_band * h * per_c), r1 = py_ceil(mid + s->ink_band * h * per_c);
    if (r0 < 0)
        r0 = 0;
    if (r1 > rows)
        r1 = rows;
    const int c0 = i0 < width ? i0 : width, c1 = i1;
    size_t m = 0;
    for (long long r = r0; r < r1; r++)
        for (int c = c0; c < c1; c++)
            work[m++] = f[(size_t)r * width + c];
    if (m) {
        float *w2 = (float *)t;   /* (t is free here) */
        if (hw_percentile_np(work, m, 3, w2, &ink))
            return HW_FAIL;
    } else {
        ink = background;
    }
    if (background - ink < s->ink_contrast)
        return box;
    /* strokes: darker than ink_level of the way to the ink (the threshold rounded to float32, then compared) */
    const float level = (float)(background - s->ink_level * (background - ink));
    for (size_t i = 0; i < n; i++)
        mask[i] = f[i] < level;
    /* columns dark on most of the strip, and those next to them, are the edge of the sheet */
    long long near = (long long)(s->ink_edge * h * per_a);
    if (near < 1)
        near = 1;
    for (int c = 0; c < width; c++) {
        int on = 0;
        for (int r = 0; r < rows; r++)
            on += mask[(size_t)r * width + c];
        dcol[c] = (double)on / (double)rows >= s->ink_dark;
    }
    for (int c = 0; c < width; c++) {
        dark[c] = 0;
        for (long long j = c - near; j <= c + near; j++)
            if (j >= 0 && j < width && dcol[j])
                dark[c] = 1;
    }
    long long rule = (long long)(s->ink_rule * h * per_a);
    if (rule < 3)
        rule = 3;
    hw_remove_long_runs(mask, rows, width, (int)rule, runs);
    for (size_t i = 0; i < n; i++)
        mf[i] = (float)runs[i];
    hw_box_mean(mf, rows, width, 1, bwork, mean);
    const float isolated = (float)(2.5 / 9);
    for (size_t i = 0; i < n; i++)
        mask[i] = runs[i] && mean[i] >= isolated;
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < width; c++)
            if (dark[c])
                mask[(size_t)r * width + c] = 0;
    /* the ink of the box: the strokes of columns i0..i1, row after row */
    size_t k = 0;
    for (int r = 0; r < rows; r++)
        for (int c = i0; c < i1; c++)
            if (mask[(size_t)r * width + c])
                ys[k] = r, xs[k++] = c;
    /* slope: least squares on the strokes near the center line, then near the fitted line */
    double slope_k = 0.0, cc = mid;
    const double centre_x = (i0 + i1) / 2.0;
    for (int it = 0; it < 2; it++) {
        size_t c = 0;
        for (size_t i = 0; i < k; i++) {
            const double dv = ys[i] - (cc + slope_k * (xs[i] - centre_x));
            if ((dv < 0 ? -dv : dv) <= band)
                x[c] = xs[i], y[c++] = ys[i];
        }
        if (c < 8)
            return box;
        const double xm = hw_mean_np(x, c);
        for (size_t i = 0; i < c; i++)
            t[i] = (x[i] - xm) * (x[i] - xm);
        const double vx = hw_mean_np(t, c);
        if (vx <= 0)
            return box;
        const double ym = hw_mean_np(y, c);
        for (size_t i = 0; i < c; i++)
            t[i] = (x[i] - xm) * (y[i] - ym);
        slope_k = hw_mean_np(t, c) / vx;
        cc = ym + slope_k * (centre_x - xm);
    }
#define MASK_AT(r, c) mask[(size_t)(r) * width + (c)]
#endif
    double slope = slope_k * per_a / per_c;
    const double as = slope < 0 ? -slope : slope;
    if (as < s->fp_fit_min_slope || as > s->fp_fit_max_slope) {
        slope = 0.0;
        slope_k = 0.0;
        cc = mid;
    }
    /* strokes on the fitted line: a column is inked if the band of the line holds ink_thick heights of ink */
    const double band_c = s->ink_band * h * per_c;
    double least = s->ink_thick * h * per_c;
    if (2 > least)
        least = 2;
    for (int c = 0; c < width; c++) {
        const double centre = cc + slope_k * ((double)c - centre_x);
        int on = 0;
        for (int r = 0; r < rows; r++) {
            const double dv = r - centre;
            on += MASK_AT(r, c) && (dv < 0 ? -dv : dv) <= band_c;
        }
        inked[c] = on >= least;
    }
    double a0 = b.a0, a1 = b.a1;
    int first_own = -1, last_own = -1;
    for (int c = i0; c < i1; c++)
        if (inked[c]) {
            if (first_own < 0)
                first_own = c;
            last_own = c;
        }
    if (first_own >= 0) {
        int ends[2];
        hw_follow_strokes(inked, dark, width, first_own, last_own, s->fp_fit_gap * h * per_a, ends);
        const double n0 = lo + ends[0] / per_a - 0.25 * h, n1 = lo + (ends[1] + 1) / per_a + 0.25 * h;
        if (n0 <= b.a0 - s->fp_fit_min_growth * h)
            a0 = lo > n0 ? lo : n0;
        if (n1 >= b.a1 + s->fp_fit_min_growth * h)
            a1 = hi < n1 ? hi : n1;
    }
    if (slope == 0.0 && a0 == b.a0 && a1 == b.a1)
        return box;
    /* center line at the middle of the fitted box */
    const double centre_line = b.c + (cc + slope_k * ((a0 + a1) / 2 - lo) * per_a - slope_k * centre_x - mid) / per_c;
    const int fitted = hw_box_copy(ctx, box);
    if (fitted < 0)
        return HW_FAIL;
    hw_obox *o = &HW_BOX(ctx, fitted);
    o->a0 = a0, o->a1 = a1, o->k = slope, o->c = centre_line, o->slanted = 1;
    return fitted;
}

/* the box fitted to its ink (fit), computed once per box and kept in ctx->fitted */
static int fitted_box(hw_ctx *ctx, const hw_det *d, int box)
{
#ifdef HW_LEAN_SEARCH
    /* board: kept in the box for this search instead of a table of the box capacity */
    if (HW_BOX(ctx, box).fitted_gen != ctx->search_gen) {
        hw_ids others = hw_ids_take(ctx, d->words.n + d->numbers.n);
        if (others.n < 0)
            return HW_FAIL;
        for (int i = 0; i < d->words.n; i++)
            if (HW_BOX(ctx, d->words.id[i]).score > 0)
                others.id[others.n++] = d->words.id[i];
        for (int i = 0; i < d->numbers.n; i++)
            others.id[others.n++] = d->numbers.id[i];
        double before, after;
        hw_row_bounds(ctx, box, &others, __builtin_inf(), &before, &after);
        const int f = fit(ctx, d, box, before, after);
        if (f < 0)
            return f;
        HW_BOX(ctx, box).fitted = f;
        HW_BOX(ctx, box).fitted_gen = ctx->search_gen;
    }
    return HW_BOX(ctx, box).fitted;
#endif
    if (!ctx->fitted) {
        ctx->fitted = hw_take(&ctx->search, (size_t)ctx->box_capacity * sizeof(int32_t));
        if (!ctx->fitted)
            return HW_FAIL;
        for (int i = 0; i < ctx->box_capacity; i++)
            ctx->fitted[i] = -1;
    }
    if (ctx->fitted[box] < 0) {
        /* bounds of the row against the word boxes found and the numbers */
        hw_ids others = hw_ids_take(ctx, d->words.n + d->numbers.n);
        if (others.n < 0)
            return HW_FAIL;
        for (int i = 0; i < d->words.n; i++)
            if (HW_BOX(ctx, d->words.id[i]).score > 0)
                others.id[others.n++] = d->words.id[i];
        for (int i = 0; i < d->numbers.n; i++)
            others.id[others.n++] = d->numbers.id[i];
        double before, after;
        hw_row_bounds(ctx, box, &others, __builtin_inf(), &before, &after);
        const int f = fit(ctx, d, box, before, after);
        if (f < 0)
            return f;
        ctx->fitted[box] = f;
    }
    return ctx->fitted[box];
}

/* the crop cut again from its box fitted to its ink, with the same margins (or the crop itself) */
hw_crop *hw_read_crop(hw_ctx *ctx, const hw_det *d, hw_crop *c, int *err)
{
    *err = 0;
    if (!c || c->box < 0)
        return c;
    const int f = fitted_box(ctx, d, c->box);
    if (f < 0) {
        *err = f;
        return NULL;
    }
    if (f == c->box)
        return c;
    return crop_of(ctx, d, f, c->margins, 0, err);
}

/* the first crop accepted by the judge, boxes in order and the margins of each in order, NULL if none
   (*err < 0 on error) */
static hw_crop *first_accepted(hw_ctx *ctx, const hw_det *d, const int *boxes, int n, const double (*margins)[3],
                               int nm, int *err)
{
    *err = 0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < nm; j++) {
            hw_crop *c = hw_fp_crop(ctx, d, boxes[i], margins[j], err);
            if (!c)
                return NULL;
            const int ok = hw_judge(ctx, c);
            if (ok < 0) {
                *err = ok;
                return NULL;
            }
            if (ok)
                return c;
        }
    return NULL;
}

/* ---------- the fingerprint among the lines of the layout ---------- */

/* a copy of the line widened to the numbers on its row just before it (and with `after`, just beyond it), or -1
   if there is none (-2 on error) */
int hw_with_number(hw_ctx *ctx, int line, const hw_ids *numbers, int after)
{
    const hw_settings *s = ctx->s;
    const hw_obox l = HW_BOX(ctx, line);
    const double middle = (l.a0 + l.a1) / 2;
    int before_n = 0, beyond_n = 0;
    double a0 = l.a0, a1 = l.a1;
    int first_b = 1, first_e = 1;
    double min_b = 0, max_e = 0;
    for (int i = 0; i < numbers->n; i++) {
        const hw_obox *n = &HW_BOX(ctx, numbers->id[i]);
        const double dc = n->c - l.c, mh = l.h > n->h ? l.h : n->h;
        if (!((dc < 0 ? -dc : dc) < s->same_line * mh))
            continue;
        const double nm = (n->a0 + n->a1) / 2;
        if (nm < l.a0 && n->a1 >= l.a0 - s->fingerprint_number_gap * l.h) {
            before_n++;
            if (first_b || n->a0 < min_b)
                min_b = n->a0, first_b = 0;
        }
        if (after && nm > middle && n->a1 > l.a1 && n->a0 <= l.a1 + s->fingerprint_number_gap * l.h) {
            beyond_n++;
            if (first_e || n->a1 > max_e)
                max_e = n->a1, first_e = 0;
        }
    }
    if (!before_n && !beyond_n)
        return -1;
    if (before_n && min_b < a0)
        a0 = min_b;
    if (beyond_n && max_e > a1)
        a1 = max_e;
    const int wide = hw_box_copy(ctx, line);
    if (wide < 0)
        return -2;
    HW_BOX(ctx, wide).a0 = a0;
    HW_BOX(ctx, wide).a1 = a1;
    return wide;
}

/* the lines that may be one too many: the first line of the first column, the last line of each column, the first
   line of each other column, when the columns left keep equal lengths. (column, line) pairs, written to out (2 values
   each); returns their count */
static int spare_lines(const hw_cols *columns, int *out)
{
    int found = 0;
    const int candidates = 1 + 2 * columns->n;
    for (int t = 0; t < candidates; t++) {
        int c, i;
        if (t == 0)
            c = 0, i = 0;
        else if (t <= columns->n)
            c = t - 1, i = columns->col[c].n - 1;
        else
            c = t - columns->n, i = 0;
        if (c >= columns->n || (t > columns->n && c < 1))
            continue;
        int known = 0;
        for (int k = 0; k < found; k++)
            known |= out[2 * k] == c && out[2 * k + 1] == i;
        if (known)
            continue;
        /* with two columns or more: the nonzero lengths left are equal */
        int ok = columns->n == 1, length = -1;
        if (!ok) {
            ok = 1;
            for (int j = 0; j < columns->n; j++) {
                const int len = columns->col[j].n - (j == c);
                if (!len)
                    continue;
                if (length < 0)
                    length = len;
                else if (len != length)
                    ok = 0;
            }
        }
        if (ok && (columns->n == 1 || length >= 0)) {   /* (one distinct nonzero length: not none) */
            out[2 * found] = c;
            out[2 * found + 1] = i;
            found++;
        }
    }
    return found;
}

/* a line tried as the fingerprint by hw_among_lines: the line, its pieces (along the text), the columns without it */
typedef struct {
    int line;
    hw_ids pieces;
    hw_cols rest;
} tried_line;

/* the boxes of `boxes` whose center lies on the line, sorted along the text */
static int pieces_of(hw_ctx *ctx, int line, const hw_ids *boxes, hw_ids *out)
{
    *out = hw_ids_take(ctx, boxes->n);
    if (out->n < 0)
        return HW_FAIL;
    for (int i = 0; i < boxes->n; i++) {
        double x, y;
        hw_box_center(&HW_BOX(ctx, boxes->id[i]), &x, &y);
        if (hw_covers(&HW_BOX(ctx, line), x, y, 0.2, 0.6))
            out->id[out->n++] = boxes->id[i];
    }
    hw_sort_ids(ctx, out, 1);
    return 0;
}

/* the first and last rows of the document that may hold no words: at most max_extra_row_pieces pieces, and the
   other boxes form columns of a valid word count; each row as one merged line, with its pieces and those columns.
   Returns their count (0 to 2) */
static int extra_rows(hw_ctx *ctx, const hw_ids *boxes, tried_line *out)
{
    const hw_settings *s = ctx->s;
    if (boxes->n < s->min_group_words + 1)
        return 0;
    const double h = hw_median_height(ctx, boxes);
    hw_cols rows;
    if (hw_rows_boxes(ctx, boxes, h, &rows))
        return HW_FAIL;
    int found = 0;
    for (int e = 0; e < (rows.n > 1 ? 2 : 0); e++) {
        hw_ids row = hw_ids_take(ctx, rows.col[e ? rows.n - 1 : 0].n);
        if (row.n < 0)
            return HW_FAIL;
        memcpy(row.id, rows.col[e ? rows.n - 1 : 0].id, (size_t)rows.col[e ? rows.n - 1 : 0].n * sizeof(int32_t));
        row.n = rows.col[e ? rows.n - 1 : 0].n;
        hw_sort_ids(ctx, &row, 1);
        if (hw_piece_count(ctx, &row, h) > s->max_extra_row_pieces)
            continue;
        hw_ids rest = hw_ids_take(ctx, boxes->n);
        if (rest.n < 0)
            return HW_FAIL;
        for (int i = 0; i < boxes->n; i++) {
            int in_row = 0;
            for (int j = 0; j < row.n; j++)
                in_row |= boxes->id[i] == row.id[j];
            if (!in_row)
                rest.id[rest.n++] = boxes->id[i];
        }
        hw_cols columns;
        const int w = hw_word_columns(ctx, &rest, &columns);
        if (w < 0)
            return HW_FAIL;
        if (!w)
            continue;
        const int line = hw_merged_line(ctx, &row);
        if (line < 0)
            return HW_FAIL;
        out[found].line = line;
        out[found].pieces = row;
        out[found].rest = columns;
        found++;
    }
    return found;
}

/* the margins of the fingerprint crops (fingerprint_crops) */
static int fingerprint_crops(const hw_ctx *ctx, const double (**margins)[3])
{
    *margins = (const double (*)[3])ctx->s->fingerprint_crops;
    return ctx->s->fingerprint_crops_count;
}

/*
 * The fingerprint among the lines of the layout (spare lines and extra rows): 1 with the columns without the line kept
 * and the line found (line, crop, hypothesis), 0 if no single line is accepted, < 0 on error.
 */
int hw_among_lines(hw_ctx *ctx, const hw_det *d, const hw_cols *columns, int count, const hw_ids *boxes,
                   const hw_ids *numbers, hw_cols *out_columns, hw_fp_line *found)
{
    const double (*margins)[3];
    const int nm = fingerprint_crops(ctx, &margins);
    memset(found, 0, sizeof *found);
    found->line = found->loose = found->other_line = -1;
    tried_line *tried = hw_take(&ctx->search, (size_t)(2 * columns->n + 4) * sizeof(tried_line));
    if (!tried)
        return HW_FAIL;
    int nt = 0;
    if (hw_valid_count(ctx, count - 1)) {
        int pairs[2 * 64];
        const int np = spare_lines(columns, pairs);
        for (int p = 0; p < np; p++) {
            const int c = pairs[2 * p], i = pairs[2 * p + 1];
            tried_line *t = &tried[nt++];
            t->line = columns->col[c].id[i];
            if (pieces_of(ctx, t->line, boxes, &t->pieces))
                return HW_FAIL;
            t->rest.col = hw_take(&ctx->search, (size_t)(columns->n + 1) * sizeof(hw_ids));
            t->rest.n = 0;
            if (!t->rest.col)
                return HW_FAIL;
            for (int k = 0; k < columns->n; k++) {
                hw_ids col = hw_ids_take(ctx, columns->col[k].n);
                if (col.n < 0)
                    return HW_FAIL;
                for (int j = 0; j < columns->col[k].n; j++)
                    if (k != c || j != i)
                        col.id[col.n++] = columns->col[k].id[j];
                if (col.n)
                    t->rest.col[t->rest.n++] = col;
            }
        }
    }
    tried_line rows[2];
    const int nr = extra_rows(ctx, boxes, rows);
    if (nr < 0)
        return HW_FAIL;
    for (int r = 0; r < nr; r++) {
        double x, y;
        hw_box_center(&HW_BOX(ctx, rows[r].line), &x, &y);
        int covered = 0;
        for (int t = 0; t < nt; t++)
            covered |= hw_covers(&HW_BOX(ctx, tried[t].line), x, y, 0.2, 0.6);
        if (!covered)
            tried[nt++] = rows[r];
    }
    /* around: the word boxes found, the numbers, the lines of the columns */
    hw_ids around = hw_ids_take(ctx, d->words.n + d->numbers.n + hw_word_count(columns));
    if (around.n < 0)
        return HW_FAIL;
    for (int i = 0; i < d->words.n; i++)
        if (HW_BOX(ctx, d->words.id[i]).score > 0)
            around.id[around.n++] = d->words.id[i];
    for (int i = 0; i < d->numbers.n; i++)
        around.id[around.n++] = d->numbers.id[i];
    for (int c = 0; c < columns->n; c++)
        for (int j = 0; j < columns->col[c].n; j++)
            around.id[around.n++] = columns->col[c].id[j];
    /* each line extended by the ink of its row, then its crops (the widest first) until one is accepted */
    hw_crop ***crops = hw_take(&ctx->search, (size_t)(nt + 1) * sizeof(hw_crop **));
    int *ncrops = hw_take(&ctx->search, (size_t)(nt + 1) * sizeof(int));
    int accepted_t = -1, accepted = 0;
    hw_crop *accepted_crop = NULL;
    if (!crops || !ncrops)
        return HW_FAIL;
    for (int t = 0; t < nt; t++) {
        crops[t] = hw_take(&ctx->search, (size_t)(3 * nm + 1) * sizeof(hw_crop *));
        ncrops[t] = 0;
        if (!crops[t])
            return HW_FAIL;
        const int line = hw_box_copy(ctx, tried[t].line);
        if (line < 0)
            return HW_FAIL;
        double ext[2];
        const int e = hw_ink_line(ctx, d, line, &around, __builtin_inf(), ctx->s->ink_digit_gap, ext);
        if (e)
            return e;
        HW_BOX(ctx, line).a0 = ext[0];
        HW_BOX(ctx, line).a1 = ext[1];
        const int wide = hw_with_number(ctx, line, numbers, 1);
        if (wide < -1)
            return HW_FAIL;
        int cand[3], nc = 0;
        if (wide >= 0)
            cand[nc++] = wide;
        cand[nc++] = line;
        if (tried[t].pieces.n > 1)
            cand[nc++] = tried[t].pieces.id[tried[t].pieces.n - 1];
        int stop = 0;
        for (int b = 0; b < nc && !stop; b++)
            for (int m = 0; m < nm && !stop; m++) {
                int err;
                hw_crop *c = hw_fp_crop(ctx, d, cand[b], margins[m], &err);
                if (!c)
                    return err;
                crops[t][ncrops[t]++] = c;
                const int ok = hw_judge(ctx, c);
                if (ok < 0)
                    return ok;
                if (ok) {
                    accepted++;
                    if (accepted_t < 0)
                        accepted_t = t, accepted_crop = c;
                    stop = 1;
                }
            }
    }
    if (!accepted) {
        /* the one line passing the loose margin (its first crop passing it) is left out as a hypothesis */
        int passing = 0, pass_t = -1;
        hw_crop *pass_crop = NULL;
        for (int t = 0; t < nt; t++) {
            if (!ncrops[t])
                continue;
            for (int k = 0; k < ncrops[t]; k++) {
                const int ok = hw_judge_margin(ctx, crops[t][k]);
                if (ok < 0)
                    return ok;
                if (ok) {
                    passing++;
                    if (pass_t < 0)
                        pass_t = t, pass_crop = crops[t][k];
                    break;
                }
            }
        }
        if (passing == 1) {
            accepted = 1;
            accepted_t = pass_t;
            accepted_crop = pass_crop;
            found->hypothesis = 1;
        }
    }
    if (accepted != 1)
        return 0;
    found->crop = accepted_crop;
    found->line = tried[accepted_t].line;
    *out_columns = tried[accepted_t].rest;
    return 1;
}

/* ---------- the fingerprint among the lines of a channel ---------- */

static int compare_length_desc(const void *x, const void *y, const void *context)
{
    const hw_ctx *ctx = context;
    const hw_obox *a = &HW_BOX(ctx, *(const int32_t *)x), *b = &HW_BOX(ctx, *(const int32_t *)y);
    const double la = -(a->a1 - a->a0), lb = -(b->a1 - b->a0);
    return la < lb ? -1 : (lb < la ? 1 : 0);
}

/* stable sort of the boxes, longest first, in place */
void hw_sort_longest_first(hw_ctx *ctx, hw_ids *ids)
{
    hw_arena a = hw_scratch(ctx);
    int32_t *tmp = hw_take(&a, (size_t)(ids->n + 1) * sizeof(int32_t));
    hw_stable_sort(ids->id, (size_t)ids->n, sizeof(int32_t), compare_length_desc, ctx, tmp);
}

/* 1 if the point (x, y) lies on document g (the card of the point, or no card), or if g is ctx->s->all */
int hw_in_document(const hw_ctx *ctx, const hw_det *d, double x, double y, int g)
{
    if (g == ctx->s->all)
        return 1;
    const int card = hw_det_card_of(d, x, y, ctx->s->kernel_shrink);
    return card == g || card == -1;
}

/* a box among the words of the layout: covered by one of its lines, or holding the center of one of its words */
static int among_words(hw_ctx *ctx, const hw_ids *words, int b)
{
    if (hw_covered(ctx, words, b))
        return 1;
    for (int w = 0; w < words->n; w++) {
        double x, y;
        hw_box_center(&HW_BOX(ctx, words->id[w]), &x, &y);
        if (hw_covers(&HW_BOX(ctx, b), x, y, 0.2, 0.6))
            return 1;
    }
    return 0;
}

/* the boxes of the columns of `groups` outside the words of the layout, appended to `out` */
static void outside_words(hw_ctx *ctx, const hw_cols *groups, const hw_ids *words, hw_ids *out)
{
    for (int c = 0; c < groups->n; c++)
        for (int j = 0; j < groups->col[c].n; j++)
            if (!among_words(ctx, words, groups->col[c].id[j]))
                out->id[out->n++] = groups->col[c].id[j];
}

/* the lines of extra reached by a line of `lines` on its row merged into it, in place; the lines of extra left
   appended to `left` */
static void join_rows(hw_ctx *ctx, const hw_ids *lines, const hw_ids *extra, hw_ids *left)
{
    const hw_settings *s = ctx->s;
    for (int i = 0; i < extra->n; i++) {
        const hw_obox *e = &HW_BOX(ctx, extra->id[i]);
        int joined = 0;
        for (int k = 0; k < lines->n && !joined; k++) {
            hw_obox *l = &HW_BOX(ctx, lines->id[k]);
            const double h = e->h > l->h ? e->h : l->h;
            const double across = e->c > l->c ? e->c - l->c : l->c - e->c;
            if (across < s->same_line * h && e->a0 <= l->a1 + s->ink_digit_gap * h
                && e->a1 >= l->a0 - s->ink_digit_gap * h) {
                /* merge: each bound replaced only by a value strictly beyond it */
                if (e->a0 < l->a0)
                    l->a0 = e->a0;
                if (e->a1 > l->a1)
                    l->a1 = e->a1;
                const int64_t n = l->pixels + e->pixels;
                l->c = (l->c * (double)l->pixels + e->c * (double)e->pixels) / (double)n;
                if (e->h > l->h)
                    l->h = e->h;
                l->pixels = n;
                joined = 1;
            }
        }
        if (!joined)
            left->id[left->n++] = extra->id[i];
    }
}

/*
 * The fingerprint line of document g among the lines of the channel `role` outside the words of the layout.
 * margins: NULL for the fingerprint crops (and the widening to the numbers), else nm margins. loose: with no line
 * accepted, a single line passing the loose margin is kept as optional. left_out: the word boxes left out of the
 * layout are grouped into lines, extended by the ink of their row, merged into a line of the channel that reaches
 * them on its row (join_rows) or tried as lines of their own; nothing is tried when no word box is left out.
 * Returns 0 (found filled, its line -1 when none), < 0 on error.
 */
int hw_channel_fingerprint(hw_ctx *ctx, const hw_det *d, int g, const hw_cols *columns, int loose, int role,
                           const double (*margins)[3], int nm, int left_out, hw_fp_line *found)
{
    memset(found, 0, sizeof *found);
    found->line = found->loose = found->other_line = -1;
    const int widen = margins == NULL;
    const double (*all)[3];
    const int nall = fingerprint_crops(ctx, &all);
    if (!margins)
        margins = all, nm = nall;
    hw_ids words = hw_ids_take(ctx, hw_word_count(columns));
    if (words.n < 0)
        return HW_FAIL;
    for (int c = 0; c < columns->n; c++)
        for (int j = 0; j < columns->col[c].n; j++)
            words.id[words.n++] = columns->col[c].id[j];
    /* the word boxes of the document on no line of the layout and holding none of its words */
    hw_ids extra = {NULL, 0};
    if (left_out) {
        extra = hw_ids_take(ctx, d->words.n);
        if (extra.n < 0)
            return HW_FAIL;
        for (int i = 0; i < d->words.n; i++) {
            const int b = d->words.id[i];
            double x, y;
            hw_box_center(&HW_BOX(ctx, b), &x, &y);
            if (HW_BOX(ctx, b).score > 0 && hw_in_document(ctx, d, x, y, g) && !among_words(ctx, &words, b))
                extra.id[extra.n++] = b;
        }
        if (!extra.n)
            return 0;
    }
    /* the lines of the channel on the document, grouped into lines (on copies) */
    const hw_ids *channel = &d->lines[role];
    hw_ids on_doc = hw_ids_take(ctx, channel->n);
    if (on_doc.n < 0)
        return HW_FAIL;
    for (int i = 0; i < channel->n; i++) {
        double x, y;
        hw_box_center(&HW_BOX(ctx, channel->id[i]), &x, &y);
        if (hw_in_document(ctx, d, x, y, g))
            on_doc.id[on_doc.n++] = channel->id[i];
    }
    hw_ids copies;
    hw_cols grouped;
    if (hw_copies(ctx, &on_doc, &copies) || hw_group_boxes(ctx, &copies, &grouped))
        return HW_FAIL;
    /* a line kept among the words of the layout (a word partly covered by the channel) is a word */
    hw_ids extra_lines = {NULL, 0};
    hw_cols extra_grouped = {NULL, 0};
    if (extra.n) {
        hw_ids extra_copies;
        if (hw_copies(ctx, &extra, &extra_copies) || hw_group_boxes(ctx, &extra_copies, &extra_grouped))
            return HW_FAIL;
        extra_lines = hw_ids_take(ctx, hw_word_count(&extra_grouped));
        if (extra_lines.n < 0)
            return HW_FAIL;
        outside_words(ctx, &extra_grouped, &words, &extra_lines);
    }
    hw_ids lines = hw_ids_take(ctx, hw_word_count(&grouped) + extra_lines.n);
    if (lines.n < 0)
        return HW_FAIL;
    outside_words(ctx, &grouped, &words, &lines);
    if (!lines.n && !extra_lines.n)
        return 0;
    /* each line extended by the ink of its row up to the words, numbers and other lines around it */
    const hw_ids *code = &d->lines[HW_LINE_CODE], *other = &d->lines[HW_LINE_OTHER_TEXT];
    hw_ids around = hw_ids_take(ctx, d->words.n + d->numbers.n + words.n + code->n + other->n);
    if (around.n < 0)
        return HW_FAIL;
    for (int i = 0; i < d->words.n; i++) {
        int is_extra = 0;   /* the word boxes left out no longer stop the ink of a line */
        for (int k = 0; k < extra.n && !is_extra; k++)
            is_extra = extra.id[k] == d->words.id[i];
        if (HW_BOX(ctx, d->words.id[i]).score > 0 && !is_extra)
            around.id[around.n++] = d->words.id[i];
    }
    for (int i = 0; i < d->numbers.n; i++)
        around.id[around.n++] = d->numbers.id[i];
    for (int i = 0; i < words.n; i++)
        around.id[around.n++] = words.id[i];
    for (int i = 0; i < code->n; i++)
        around.id[around.n++] = code->id[i];
    for (int i = 0; i < other->n; i++)
        around.id[around.n++] = other->id[i];
    if (lines.n) {
        hw_cols one = {&lines, 1};
        const int e = hw_ink_extend(ctx, d, &one, &around, NULL, ctx->s->ink_digit_gap);
        if (e)
            return e;
    }
    if (extra_lines.n) {
        hw_cols one = {&extra_lines, 1};
        const int e = hw_ink_extend(ctx, d, &one, &around, NULL, ctx->s->ink_digit_gap);
        if (e)
            return e;
        const hw_ids channel_lines = lines;   /* join_rows appends to `lines` the extra lines it joins to none */
        join_rows(ctx, &channel_lines, &extra_lines, &lines);
    }
    hw_ids tried = hw_ids_take(ctx, lines.n);
    if (tried.n < 0)
        return HW_FAIL;
    memcpy(tried.id, lines.id, (size_t)lines.n * sizeof(int32_t));
    tried.n = lines.n;
    hw_sort_longest_first(ctx, &tried);
    if (tried.n > ctx->s->fingerprint_max_lines)
        tried.n = ctx->s->fingerprint_max_lines;
    int nacc = 0, acc_line[64];
    hw_crop *acc_crop[64];
    hw_crop **first = hw_take(&ctx->search, (size_t)(tried.n * nall + 1) * sizeof(hw_crop *));
    if (!first)
        return HW_FAIL;
    for (int t = 0; t < tried.n; t++) {
        const int line = tried.id[t];
        int cand[2], nc = 0;
        if (widen) {
            const int wide = hw_with_number(ctx, line, &d->numbers, 1);
            if (wide < -1)
                return HW_FAIL;
            if (wide >= 0)
                cand[nc++] = wide;
        }
        cand[nc++] = line;
        /* with `loose`, the crops of every fingerprint margin, for the loose margin tried below */
        if (loose)
            for (int m = 0; m < nall; m++) {
                int err;
                if (!(first[t * nall + m] = hw_fp_crop(ctx, d, line, all[m], &err)))
                    return err;
            }
        int err;
        hw_crop *c = first_accepted(ctx, d, cand, nc, margins, nm, &err);
        if (err)
            return err;
        if (c && nacc < 64) {
            acc_line[nacc] = line;
            acc_crop[nacc++] = c;
        }
    }
    if (!nacc && loose) {
        int passing = 0, pass_line = -1;
        hw_crop *pass_crop = NULL;
        for (int t = 0; t < tried.n; t++) {
            /* a first pass finds whether a crop passes, a second the first that passes: the crops are read twice,
               which only adds to the count of lines read shown on the display */
            int any = 0;
            for (int m = 0; m < nall && !any; m++) {
                const int ok = hw_judge_margin(ctx, first[t * nall + m]);
                if (ok < 0)
                    return ok;
                any = ok;
            }
            if (!any)
                continue;
            for (int m = 0; m < nall; m++) {
                const int ok = hw_judge_margin(ctx, first[t * nall + m]);
                if (ok < 0)
                    return ok;
                if (ok) {
                    if (!passing)
                        pass_line = tried.id[t], pass_crop = first[t * nall + m];
                    passing++;
                    break;
                }
            }
        }
        if (passing == 1) {
            nacc = 1;
            acc_line[0] = pass_line;
            acc_crop[0] = pass_crop;
            found->optional = 1;
            found->loose = pass_line;
        }
    }
    if (nacc == 1 || nacc == 2) {
        found->line = acc_line[0];
        found->crop = acc_crop[0];
        if (nacc == 2) {
            found->other_crop = acc_crop[1];
            found->other_line = acc_line[1];
        }
    }
    return 0;
}

/* ---------- the Word Check Code among the lines ---------- */

/* the Word Check Code as one of the last two lines of a column, when the count is one or two words over a valid count
   and the columns left keep equal lengths: 1 with the columns without the line read as the code (*line, *crop), 0 if
   unchanged, < 0 on error */
int hw_code_among_lines(hw_ctx *ctx, const hw_det *d, const hw_cols *columns, int count, hw_cols *out, int *line,
                        hw_crop **crop)
{
    if (hw_valid_count(ctx, count) || !(hw_valid_count(ctx, count - 1) || hw_valid_count(ctx, count - 2)))
        return 0;
    const double *margins = ctx->s->crop_variants[0];
    for (int c = columns->n - 1; c >= 0; c--)
        for (int t = 0; t < 2; t++) {
            const int i = columns->col[c].n - 1 - t;
            if (i < 1)
                continue;
            if (columns->n > 1) {
                int same = 1;
                for (int j = 0; j < columns->n; j++)
                    same &= columns->col[j].n - (j == c) == columns->col[0].n - (0 == c);
                if (!same)
                    continue;
            }
            int err;
            hw_crop *cr = hw_fp_crop(ctx, d, columns->col[c].id[i], margins, &err);
            if (!cr)
                return err;
            const int ok = hw_judge_code(ctx, cr);
            if (ok < 0)
                return ok;
            if (!ok)
                continue;
            out->col = hw_take(&ctx->search, (size_t)(columns->n + 1) * sizeof(hw_ids));
            out->n = 0;
            if (!out->col)
                return HW_FAIL;
            for (int k = 0; k < columns->n; k++) {
                hw_ids col = hw_ids_take(ctx, columns->col[k].n);
                if (col.n < 0)
                    return HW_FAIL;
                for (int j = 0; j < columns->col[k].n; j++)
                    if (k != c || j != i)
                        col.id[col.n++] = columns->col[k].id[j];
                out->col[out->n++] = col;
            }
            *line = columns->col[c].id[i];
            *crop = cr;
            return 1;
        }
    return 0;
}
