/*
 * Line numbers written before the words, on the boxes of the context: slots anchored on the numbers, reading
 * orders, the reading of a number.
 */
#include "hw_read.h"

/* boxes as rows of (a0, a1, c, h, ux, uy) for harness.c, from the arena `a` */
static double *rows6(hw_ctx *ctx, hw_arena *a, const hw_ids *boxes)
{
    double *r = hw_take(a, (size_t)(6 * boxes->n + 6) * sizeof(double));
    if (!r)
        return NULL;
    for (int i = 0; i < boxes->n; i++) {
        const hw_obox *b = &HW_BOX(ctx, boxes->id[i]);
        r[6 * i] = b->a0, r[6 * i + 1] = b->a1, r[6 * i + 2] = b->c, r[6 * i + 3] = b->h;
        r[6 * i + 4] = HW_UX(b), r[6 * i + 5] = HW_UY(b);
    }
    return r;
}

/* 1 if at least three numbers lie just before a line (hw_numbers_before) */
int hw_numbers_before_boxes(hw_ctx *ctx, const hw_ids *lines, const hw_ids *numbers)
{
    hw_arena a = hw_scratch(ctx);
    double *l = rows6(ctx, &a, lines), *n = rows6(ctx, &a, numbers);
    if (!l || !n)
        return HW_FAIL;
    return hw_numbers_before(l, lines->n, n, numbers->n, ctx->s->same_line);
}

/* pairs (line index, number box) linked by hw_link_numbers, best link first; returns their count */
int hw_link_numbers_boxes(hw_ctx *ctx, const hw_det *d, const hw_ids *lines, const hw_ids *numbers, int32_t **pairs)
{
    const hw_settings *s = ctx->s;
    hw_arena a = hw_scratch(ctx);
    double *l = rows6(ctx, &a, lines), *n = rows6(ctx, &a, numbers);
    const size_t size = (size_t)48 * lines->n * numbers->n + lines->n + numbers->n + 16448 + 64;
    void *work = hw_take(&a, size);
    int32_t *out = hw_take(&ctx->search, (size_t)2 * ((size_t)lines->n * numbers->n + 1) * sizeof(int32_t));
    if (!l || !n || !work || !out)
        return HW_FAIL;
    const int count = hw_link_numbers(l, lines->n, n, numbers->n, HW_DET_LINK(d),
                                      d->mh, d->mw, s->link_channel, s->link_threshold, s->number_gap, s->same_line, out, work, size);
    if (count < 0)
        return HW_FAIL;
    for (int k = 0; k < count; k++)
        out[2 * k + 1] = numbers->id[out[2 * k + 1]];
    *pairs = out;
    return count;
}

/* the words cut at the numbers inside them; a piece is a copy of its word with its own span and pixel count */
int hw_split_at_numbers_boxes(hw_ctx *ctx, const hw_ids *words, const hw_ids *numbers, hw_ids *out)
{
    hw_arena a = hw_scratch(ctx);
    double *w = rows6(ctx, &a, words), *n = rows6(ctx, &a, numbers);
    const size_t most = (size_t)words->n * (numbers->n + 1) + 1;
    int64_t *pixels = hw_take(&a, (size_t)(words->n + 1) * sizeof(int64_t)), *px = hw_take(&a, most * sizeof(int64_t));
    int32_t *src = hw_take(&a, most * sizeof(int32_t)), *tmp = hw_take(&a, (size_t)(numbers->n + 1) * sizeof(int32_t));
    double *spans = hw_take(&a, 2 * most * sizeof(double));
    if (a.failed || !w || !n)
        return HW_FAIL;
    for (int i = 0; i < words->n; i++)
        pixels[i] = HW_BOX(ctx, words->id[i]).pixels;
    const int count = hw_split_at_numbers(w, pixels, words->n, n, numbers->n, ctx->s->same_line, src, spans, px, tmp);
    *out = hw_ids_take(ctx, count);
    if (out->n < 0)
        return HW_FAIL;
    for (int k = 0; k < count; k++) {
        int id = words->id[src[k]];
        if (px[k] >= 0) {
            id = hw_box_copy(ctx, id);
            if (id < 0)
                return HW_FAIL;
            hw_obox *b = &HW_BOX(ctx, id);
            b->a0 = spans[2 * k], b->a1 = spans[2 * k + 1], b->pixels = px[k];
        }
        out->id[out->n++] = id;
    }
    return 0;
}

/* merges o into `into`: union of the spans, centers weighted by pixel count, the larger height */
static void merge(hw_obox *into, const hw_obox *o)
{
    if (o->a0 < into->a0)
        into->a0 = o->a0;
    if (o->a1 > into->a1)
        into->a1 = o->a1;
    const int64_t n = into->pixels + o->pixels;
    into->c = (into->c * (double)into->pixels + o->c * (double)o->pixels) / (double)n;
    if (o->h > into->h)
        into->h = o->h;
    into->pixels = n;
}

/* the least squares line y = slope x + offset of n points, by the centered closed form with pairwise sums
   (hw_sum_np), reproducible to the bit where a LAPACK solver (dgelsd) is not */
static void fit_line(const double *x, const double *y, int n, double *work, double *slope, double *offset)
{
    for (int i = 0; i < n; i++)
        work[i] = x[i];
    const double xm = hw_sum_np(work, (size_t)n) / n;
    for (int i = 0; i < n; i++)
        work[i] = y[i];
    const double ym = hw_sum_np(work, (size_t)n) / n;
    for (int i = 0; i < n; i++)
        work[i] = (x[i] - xm) * (y[i] - ym);
    const double sxy = hw_sum_np(work, (size_t)n);
    for (int i = 0; i < n; i++)
        work[i] = (x[i] - xm) * (x[i] - xm);
    const double sxx = hw_sum_np(work, (size_t)n);
    *slope = sxy / sxx;
    *offset = ym - *slope * xm;
}

/* the order of columns of number boxes split into two bands, top then bottom, at the same widest gap in every
   column: 1 and the order (word indices numbered column by column), 0 if the columns show no such bands */
static int band_order(hw_ctx *ctx, const hw_cols *columns, int32_t *order)
{
    if (columns->n < 2 || columns->col[0].n < 4)
        return 0;
    for (int i = 1; i < columns->n; i++)
        if (columns->col[i].n != columns->col[0].n)
            return 0;
    const int rows = columns->col[0].n;
    hw_arena a = hw_scratch(ctx);
    double *gaps = hw_take(&a, (size_t)rows * sizeof(double)), *work = hw_take(&a, (size_t)(2 * rows) * sizeof(double));
    if (a.failed)
        return HW_FAIL;
    int cut = -1;
    for (int ci = 0; ci < columns->n; ci++) {
        const hw_ids *c = &columns->col[ci];
        int k = 0;
        for (int i = 0; i + 1 < rows; i++) {
            gaps[i] = HW_BOX(ctx, c->id[i + 1]).c - HW_BOX(ctx, c->id[i]).c;
            if (gaps[i] > gaps[k])
                k = i;
        }
        const double g = gaps[k];
        if (g <= ctx->s->band_gap * hw_median(gaps, rows - 1, work) || (cut >= 0 && cut != k))
            return 0;
        cut = k;
    }
    int at = 0;
    for (int band = 0; band < 2; band++)
        for (int k = 0; k < columns->n; k++)
            for (int r = band ? cut + 1 : 0; r < (band ? rows : cut + 1); r++)
                order[at++] = k * rows + r;
    return 1;
}

static int same_order(const int32_t *a, const int32_t *b, int n)
{
    return !memcmp(a, b, (size_t)n * sizeof(int32_t));
}

/* the orders the layout makes plausible: column by column, row by row, by bands; no order twice */
int hw_candidate_orders(hw_ctx *ctx, const hw_cols *columns, hw_orders *out)
{
    const int count = hw_word_count(columns);
    out->count = count;
    out->n = 0;
    out->order = hw_take(&ctx->search, 3 * sizeof(int32_t *));
    for (int k = 0; k < 3 && out->order; k++)
        if (!(out->order[k] = hw_take(&ctx->search, (size_t)(count + 1) * sizeof(int32_t))))
            return HW_FAIL;
    if (!out->order)
        return HW_FAIL;
    for (int i = 0; i < count; i++)
        out->order[0][i] = i;
    out->n = 1;
    if (columns->n > 1) {
        int rows = 0, at = 0;
        for (int k = 0; k < columns->n; k++)
            if (columns->col[k].n > rows)
                rows = columns->col[k].n;
        int32_t *by_rows = out->order[1];
        for (int r = 0; r < rows; r++) {
            int start = 0;
            for (int k = 0; k < columns->n; k++) {
                if (r < columns->col[k].n)
                    by_rows[at++] = start + r;
                start += columns->col[k].n;
            }
        }
        if (!same_order(by_rows, out->order[0], count))
            out->n = 2;
        int32_t *banded = out->order[out->n];
        const int b = band_order(ctx, columns, banded);
        if (b < 0)
            return HW_FAIL;
        if (b) {
            int known = 0;
            for (int k = 0; k < out->n; k++)
                known |= same_order(banded, out->order[k], count);
            if (!known)
                out->n++;
        }
    }
    return 0;
}

/* 1 if every order puts at least max(2, half of the numbers read) lines at a position other than their number;
   values[k]: the number read on line k (0: none) */
int hw_numbers_contradict(const hw_orders *orders, const int *values)
{
    int read = 0;
    for (int k = 0; k < orders->count; k++)
        read += values[k] > 0;
    if (!read)
        return 0;
    int wrong = -1;
    for (int o = 0; o < orders->n; o++) {
        int w = 0;
        for (int p = 0; p < orders->count; p++) {
            const int k = orders->order[o][p];
            if (values[k] > 0 && p + 1 != values[k])
                w++;
        }
        if (wrong < 0 || w < wrong)
            wrong = w;
    }
    const double least = 2.0 > read / 2.0 ? 2.0 : read / 2.0;
    return wrong >= least;
}

/* the index of the order the numbers read support by order_margin over the others, or -1. probabilities[k]: the
   probabilities of the numbers 1..max of line k (NULL: not read), of `lengths[k]` values */
int hw_order_by_numbers(hw_ctx *ctx, const hw_orders *orders, double *const *probabilities, const int *lengths)
{
    const hw_settings *s = ctx->s;
    int read = 0;
    for (int k = 0; k < orders->count; k++)
        read += probabilities[k] != NULL;
    if (read < s->min_numbers_read)
        return -1;
    double scores[3];
    int best = 0;
    for (int o = 0; o < orders->n; o++) {
        double sc = 0.0;
        for (int p = 0; p < orders->count; p++) {
            const int k = orders->order[o][p];
            if (!probabilities[k])
                continue;
            const double q = p < lengths[k] ? probabilities[k][p] : 0.0;
            sc += hw_log(s->number_trust * q + (1 - s->number_trust) / s->max_number);
        }
        scores[o] = sc;
        if (sc > scores[best])
            best = o;
    }
    for (int o = 0; o < orders->n; o++)
        if (o != best && !(scores[best] - scores[o] >= s->order_margin))
            return -1;
    return best;
}

/* 1 and the columns of lines of the words in the band of each column of numbers, 0 if none */
int hw_numbered_columns(hw_ctx *ctx, const hw_ids *words_in, const hw_ids *numbers, hw_cols *out)
{
    hw_ids copies, words, ncopies;
    if (hw_copies(ctx, words_in, &copies) || hw_split_at_numbers_boxes(ctx, &copies, numbers, &words))
        return HW_FAIL;
    const int before = hw_numbers_before_boxes(ctx, &words, numbers);
    if (before <= 0)
        return before;
    hw_cols ncols;
    if (hw_copies(ctx, numbers, &ncopies) || hw_group_boxes(ctx, &ncopies, &ncols))
        return HW_FAIL;
    double *starts = hw_take(&ctx->search, (size_t)(ncols.n + 1) * sizeof(double));
    if (!starts)
        return HW_FAIL;
    int ns = 0;
    for (int i = 0; i < ncols.n; i++) {
        if (ncols.col[i].n < 2)
            continue;
        double m = 0;
        for (int j = 0; j < ncols.col[i].n; j++)
            if (!j || HW_BOX(ctx, ncols.col[i].id[j]).a0 < m)
                m = HW_BOX(ctx, ncols.col[i].id[j]).a0;
        /* insertion sort, stable: equal starts keep their order */
        int at = ns;
        while (at > 0 && starts[at - 1] > m) {
            starts[at] = starts[at - 1];
            at--;
        }
        starts[at] = m;
        ns++;
    }
    if (ns < 2)
        return 0;
    hw_ids *bands = hw_take(&ctx->search, (size_t)ns * sizeof(hw_ids));
    if (!bands)
        return HW_FAIL;
    for (int k = 0; k < ns; k++)
        if ((bands[k] = hw_ids_take(ctx, words.n)).n < 0)
            return HW_FAIL;
    for (int i = 0; i < words.n; i++) {
        const hw_obox *b = &HW_BOX(ctx, words.id[i]);
        const double middle = (b->a0 + b->a1) / 2;
        int k = 0;
        for (int j = 0; j < ns; j++)
            if (starts[j] <= middle)
                k = j;   /* max of the indices whose start lies before the middle, 0 by default */
        bands[k].id[bands[k].n++] = words.id[i];
    }
    hw_cols all;
    all.col = hw_take(&ctx->search, (size_t)(words.n + 1) * sizeof(hw_ids));
    all.n = 0;
    if (!all.col)
        return HW_FAIL;
    for (int k = 0; k < ns; k++) {
        hw_cols c;
        if (hw_group_boxes(ctx, &bands[k], &c))
            return HW_FAIL;
        for (int j = 0; j < c.n; j++)
            all.col[all.n++] = c.col[j];
    }
    *out = all;
    return 1;
}

/* ---------- slots anchored on the numbers ---------- */

/* the columns of numbers kept (keep: their indices in `grouped`, sorted), as columns of number boxes */
static int cols_of_numbers(hw_ctx *ctx, const hw_cols *grouped, const int32_t *keep, int ncol, hw_cols *out)
{
    out->col = hw_take(&ctx->search, (size_t)(ncol + 1) * sizeof(hw_ids));
    if (!out->col)
        return HW_FAIL;
    for (int ci = 0; ci < ncol; ci++)
        out->col[ci] = grouped->col[keep[ci]];
    out->n = ncol;
    return 0;
}

typedef struct {
    int box, number;
    int filled, synthetic;
} slot;

static int compare_start(const void *x, const void *y, const void *context)
{
    const double *starts = context;
    const double a = starts[*(const int32_t *)x], b = starts[*(const int32_t *)y];
    return a < b ? -1 : (b < a ? 1 : 0);
}

typedef struct {
    double gap;
    int k, j;
} pair;

static int compare_pair(const void *x, const void *y, const void *context)
{
    (void)context;
    const pair *a = x, *b = y;
    if (a->gap != b->gap)
        return a->gap < b->gap ? -1 : 1;
    if (a->k != b->k)
        return a->k < b->k ? -1 : 1;
    /* then the number index, which follows the order of creation of the number boxes */
    return a->j < b->j ? -1 : (a->j > b->j);
}

int hw_anchored_slots(hw_ctx *ctx, const hw_det *d, const hw_ids *words_in, const hw_ids *numbers, int use_reach,
                      int fill_slots, hw_anchored *out)
{
    const hw_settings *s = ctx->s;
    hw_arena *A = &ctx->search;
    hw_ids copies, words;
    if (hw_copies(ctx, words_in, &copies) || hw_split_at_numbers_boxes(ctx, &copies, numbers, &words))
        return HW_FAIL;
    const int before = hw_numbers_before_boxes(ctx, &words, numbers);
    if (before <= 0)
        return before;
    hw_ids ncopies;
    hw_cols grouped;
    if (hw_copies(ctx, numbers, &ncopies) || hw_group_boxes(ctx, &ncopies, &grouped))
        return HW_FAIL;
    /* columns of two numbers or more, sorted by their start */
    int ncol = 0;
    int32_t *keep = hw_take(A, (size_t)(grouped.n + 1) * sizeof(int32_t));
    double *start_of = hw_take(A, (size_t)(grouped.n + 1) * sizeof(double));
    if (!keep || !start_of)
        return HW_FAIL;
    for (int i = 0; i < grouped.n; i++) {
        double m = 0;
        for (int j = 0; j < grouped.col[i].n; j++)
            if (!j || HW_BOX(ctx, grouped.col[i].id[j]).a0 < m)
                m = HW_BOX(ctx, grouped.col[i].id[j]).a0;
        start_of[i] = m;
        if (grouped.col[i].n >= 2)
            keep[ncol++] = i;
    }
    if (!ncol)
        return 0;
    {
        hw_arena a = hw_scratch(ctx);
        int32_t *tmp = hw_take(&a, (size_t)(ncol + 1) * sizeof(int32_t));
        hw_stable_sort(keep, (size_t)ncol, sizeof(int32_t), compare_start, start_of, tmp);
    }
    double *followings = hw_take(A, (size_t)ncol * sizeof(double));
    int nn = 0;
    for (int ci = 0; ci < ncol; ci++)
        nn += grouped.col[keep[ci]].n;
    const int nw = words.n;
    int32_t *flat = hw_take(A, (size_t)(nn + 1) * sizeof(int32_t)), *column_of = hw_take(A, (size_t)(nn + 1) * sizeof(int32_t));
    double *fol = hw_take(A, (size_t)(nn + 1) * sizeof(double));
    double *w4 = hw_take(A, (size_t)(4 * nw + 4) * sizeof(double)), *n4 = hw_take(A, (size_t)(4 * nn + 4) * sizeof(double));
#ifdef HW_LEAN_SEARCH
    /* board: the gaps are read only until the pairs are listed (no other use of the scratch part meanwhile): in the
       scratch part when they fit there */
    hw_arena gap_arena = hw_scratch(ctx);
    double *gap = hw_take(&gap_arena, ((size_t)nw * nn + 1) * sizeof(double));
    if (!gap)
        gap = hw_take(A, ((size_t)nw * nn + 1) * sizeof(double));
#else
    double *gap = hw_take(A, ((size_t)nw * nn + 1) * sizeof(double));
#endif
    uint8_t *on = hw_take(A, 2 * (size_t)nw * nn + 2);
    if (!followings || !flat || !column_of || !fol || !w4 || !n4 || !gap || !on)
        return HW_FAIL;
    for (int ci = 0; ci < ncol; ci++)
        followings[ci] = ci + 1 < ncol ? start_of[keep[ci + 1]] : __builtin_inf();
    int at = 0;
    for (int ci = 0; ci < ncol; ci++)
        for (int j = 0; j < grouped.col[keep[ci]].n; j++) {
            flat[at] = grouped.col[keep[ci]].id[j];
            column_of[at] = ci;
            fol[at++] = followings[ci];
        }
    for (int k = 0; k < nw; k++) {
        const hw_obox *b = &HW_BOX(ctx, words.id[k]);
        w4[4 * k] = b->a0, w4[4 * k + 1] = b->a1, w4[4 * k + 2] = b->c, w4[4 * k + 3] = b->h;
    }
    for (int j = 0; j < nn; j++) {
        const hw_obox *b = &HW_BOX(ctx, flat[j]);
        n4[4 * j] = b->a0, n4[4 * j + 1] = b->a1, n4[4 * j + 2] = b->c, n4[4 * j + 3] = b->h;
    }
    double drift[2] = {0.0, 0.0};
    /* drift of the words from the lines of their numbers, fitted on the words nearest to a number on its line */
    double tol[2] = {s->same_line, s->slot_slack * s->same_line};
    hw_line_matrix(w4, nw, n4, nn, fol, drift[0], drift[1], tol, 1, gap, on);
    {
        double *x = hw_take(A, (size_t)(nw + 1) * sizeof(double)), *y = hw_take(A, (size_t)(nw + 1) * sizeof(double));
        double *hh = hw_take(A, (size_t)(nw + 1) * sizeof(double)), *work = hw_take(A, (size_t)(2 * nw + 2) * sizeof(double));
        int32_t *ord = hw_take(A, (size_t)(nw + 1) * sizeof(int32_t)), *firsts = hw_take(A, (size_t)(nw + 1) * sizeof(int32_t));
        uint8_t *kept = hw_take(A, (size_t)nw + 1);
        if (!x || !y || !hh || !work || !ord || !firsts || !kept)
            return HW_FAIL;
        int m = 0;
        if (nw && nn) {
            /* words on the line of a number, by (first number on whose line they are, index) */
            for (int k = 0; k < nw; k++) {
                int first = -1;
                for (int j = 0; j < nn; j++)
                    if (on[(size_t)k * nn + j]) {
                        first = j;
                        break;
                    }
                if (first < 0)
                    continue;
                int pos = m;
                while (pos > 0 && firsts[ord[pos - 1]] > first) {
                    ord[pos] = ord[pos - 1];
                    pos--;
                }
                ord[pos] = k;
                firsts[k] = first;
                m++;
            }
            for (int i = 0; i < m; i++) {
                const int k = ord[i];
                int best = -1;
                for (int j = 0; j < nn; j++)
                    if (on[(size_t)k * nn + j] && (best < 0 || gap[(size_t)k * nn + j] < gap[(size_t)k * nn + best]))
                        best = j;
                const hw_obox *b = &HW_BOX(ctx, words.id[k]), *n = &HW_BOX(ctx, flat[best]);
                x[i] = (b->a0 + b->a1) / 2 - (n->a0 + n->a1) / 2;
                y[i] = b->c - n->c;
                hh[i] = b->h > n->h ? b->h : n->h;
            }
        }
        if (m >= s->min_drift_words) {
            double slope = 0, offset = 0, *xs = hw_take(A, (size_t)(m + 1) * sizeof(double));
            double *ys = hw_take(A, (size_t)(m + 1) * sizeof(double));
            if (!xs || !ys)
                return HW_FAIL;
            for (int i = 0; i < m; i++)
                kept[i] = 1;
            for (int it = 0; it < 2; it++) {
                int c = 0;
                double lo = 0, hi = 0;
                for (int i = 0; i < m; i++)
                    if (kept[i]) {
                        if (!c || x[i] < lo) lo = x[i];
                        if (!c || x[i] > hi) hi = x[i];
                        xs[c] = x[i];
                        ys[c++] = y[i];
                    }
                if (hi - lo > 0) {
                    fit_line(xs, ys, c, work, &slope, &offset);
                } else {
                    slope = 0.0;
                    offset = hw_median(y, m, work);
                }
                int count = 0;
                for (int i = 0; i < m; i++) {
                    const double r = y[i] - slope * x[i] - offset;
                    kept[i] = (r < 0 ? -r : r) < 0.5 * s->same_line * hh[i];
                    count += kept[i];
                }
                if (count < s->min_drift_words)
                    break;
            }
            const double limit = s->same_line * hw_median(hh, m, work);
            drift[0] = slope < -s->max_drift ? -s->max_drift : (slope > s->max_drift ? s->max_drift : slope);
            drift[1] = offset < -limit ? -limit : (offset > limit ? limit : offset);
        }
    }
    hw_line_matrix(w4, nw, n4, nn, fol, drift[0], drift[1], tol, 2, gap, on);
    const uint8_t *on1 = on, *slack = on + (size_t)nw * nn;
    /* words on the line of their number; a word left over goes to the nearest number with no word on its line */
    uint8_t *taken = hw_take(A, (size_t)nw + 1), *freen = hw_take(A, (size_t)nn + 1), *placed = hw_take(A, (size_t)nw + 1);
#ifdef HW_LEAN_SEARCH
    /* board: the pairs counted first, their table taken at its size (nw x nn at most) after the flags are set */
    pair *pairs = NULL;
#else
    pair *pairs = hw_take(A, ((size_t)nw * nn + 1) * sizeof(pair));
#endif
    int32_t *extra_of = hw_take(A, (size_t)(nw + 1) * sizeof(int32_t));   /* number of each word placed */
#ifdef HW_LEAN_SEARCH
    if (!taken || !freen || !placed || !extra_of)
#else
    if (!taken || !freen || !placed || !pairs || !extra_of)
#endif
        return HW_FAIL;
    for (int k = 0; k < nw; k++) {
        taken[k] = 0;
        for (int j = 0; j < nn; j++)
            taken[k] |= on1[(size_t)k * nn + j];
        placed[k] = 0;
        extra_of[k] = -1;
    }
    for (int j = 0; j < nn; j++) {
        freen[j] = 1;
        for (int k = 0; k < nw; k++)
            if (on1[(size_t)k * nn + j])
                freen[j] = 0;
    }
    int np = 0;
#ifdef HW_LEAN_SEARCH
    for (int k = 0; k < nw; k++)
        if (!taken[k])
            for (int j = 0; j < nn; j++)
                np += slack[(size_t)k * nn + j] && freen[j];
    pairs = hw_take(A, ((size_t)np + 1) * sizeof(pair));
    if (!pairs)
        return HW_FAIL;
    np = 0;
#endif
    for (int k = 0; k < nw; k++)
        if (!taken[k])
            for (int j = 0; j < nn; j++)
                if (slack[(size_t)k * nn + j] && freen[j])
                    pairs[np].gap = gap[(size_t)k * nn + j], pairs[np].k = k, pairs[np++].j = j;
    {
        hw_arena a = hw_scratch(ctx);
        pair *tmp = hw_take(&a, ((size_t)np + 1) * sizeof(pair));
        if (!tmp)
            return HW_FAIL;
        hw_stable_sort(pairs, (size_t)np, sizeof(pair), compare_pair, NULL, tmp);
    }
    /* extra[j]: words placed on number j, in order */
    int32_t *extra = hw_take(A, ((size_t)nn * (nw + 1) + 1) * sizeof(int32_t)), *extras = hw_take(A, (size_t)(nn + 1) * sizeof(int32_t));
    if (!extra || !extras)
        return HW_FAIL;
    for (int j = 0; j < nn; j++)
        extras[j] = 0;
    for (int p = 0; p < np; p++) {
        const int k = pairs[p].k, j = pairs[p].j;
        if (placed[k])
            continue;
        const hw_obox *b = &HW_BOX(ctx, words.id[k]);
        int fits = 1;
        for (int i = 0; i < extras[j] && fits; i++) {
            const hw_obox *w = &HW_BOX(ctx, words.id[extra[(size_t)j * (nw + 1) + i]]);
            const double dc = w->c - b->c, mh = w->h > b->h ? w->h : b->h;
            fits = (dc < 0 ? -dc : dc) < s->same_line * mh;
        }
        if (fits) {
            extra[(size_t)j * (nw + 1) + extras[j]++] = k;
            placed[k] = 1;
        }
    }
    /* found_of[j]: the words on the line of number j, or else those placed on it (word indices) */
    int32_t *found = hw_take(A, ((size_t)nn * (nw + 1) + 1) * sizeof(int32_t)), *founds = hw_take(A, (size_t)(nn + 1) * sizeof(int32_t));
    int32_t *users = hw_take(A, (size_t)(nw + 1) * sizeof(int32_t));
    if (!found || !founds || !users)
        return HW_FAIL;
    for (int k = 0; k < nw; k++)
        users[k] = 0;
    for (int j = 0; j < nn; j++) {
        founds[j] = 0;
        for (int k = 0; k < nw; k++)
            if (on1[(size_t)k * nn + j])
                found[(size_t)j * (nw + 1) + founds[j]++] = k;
        if (!founds[j])
            for (int i = 0; i < extras[j]; i++)
                found[(size_t)j * (nw + 1) + founds[j]++] = extra[(size_t)j * (nw + 1) + i];
        for (int i = 0; i < founds[j]; i++)
            users[found[(size_t)j * (nw + 1) + i]]++;
    }
    /* the box of each found word, for each number (a word box shared by several numbers: a part on each line) */
    int32_t *found_box = hw_take(A, ((size_t)nn * (nw + 1) + 1) * sizeof(int32_t));
    if (!found_box)
        return HW_FAIL;
    int shared = 0;
    for (int k = 0; k < nw; k++)
        shared |= users[k] > 1;
    double single_h = 0;
    int have_single = 0;
    if (shared) {
        double *hs = hw_take(A, (size_t)(nw + 1) * sizeof(double)), *work = hw_take(A, (size_t)(2 * nw + 2) * sizeof(double));
        if (!hs || !work)
            return HW_FAIL;
        int c = 0;
        for (int k = 0; k < nw; k++)
            if (users[k] == 1)
                hs[c++] = HW_BOX(ctx, words.id[k]).h;
        if (c) {
            single_h = hw_median(hs, c, work);
            have_single = 1;
        }
    }
    for (int j = 0; j < nn; j++) {
        const hw_obox *n = &HW_BOX(ctx, flat[j]);
        for (int i = 0; i < founds[j]; i++) {
            const int k = found[(size_t)j * (nw + 1) + i];
            int id = words.id[k];
            if (users[k] > 1) {
                id = hw_box_copy(ctx, id);
                if (id < 0)
                    return HW_FAIL;
                hw_obox *b = &HW_BOX(ctx, id);
                b->h = have_single ? single_h : 1.5 * n->h;
                b->c = n->c + drift[0] * ((b->a0 + b->a1) / 2 - (n->a0 + n->a1) / 2) + drift[1];
            }
            found_box[(size_t)j * (nw + 1) + i] = id;
        }
    }
    /* slots, column after column */
    slot *slots = hw_take(A, (size_t)(nn + 1) * sizeof(slot));
    if (!slots)
        return HW_FAIL;
    int count = 0;
    for (int j = 0; j < nn; j++) {
        const hw_obox *n = &HW_BOX(ctx, flat[j]);
        slot *sl = &slots[j];
        sl->number = flat[j];
        sl->synthetic = !founds[j];
        if (founds[j]) {
            const int box = hw_box_copy(ctx, found_box[(size_t)j * (nw + 1)]);
            if (box < 0)
                return HW_FAIL;
            hw_obox *b = &HW_BOX(ctx, box);
            for (int i = 1; i < founds[j]; i++)
                merge(b, &HW_BOX(ctx, found_box[(size_t)j * (nw + 1) + i]));
            b->ink = b->a1 - b->a0;
            const double lead = n->a1 + s->number_word_gap * n->h;
            if (lead < b->a0)
                b->a0 = lead;
            sl->box = box;
            sl->filled = 1;
        } else {
            const int box = hw_box_copy(ctx, flat[j]);
            if (box < 0)
                return HW_FAIL;
            hw_obox *b = &HW_BOX(ctx, box);
            b->a0 = n->a1 + 0.3 * n->h;
            const double end = fol[j] - 0.5 * n->h, len = b->a0 + s->slot_length * n->h;
            b->a1 = len < end ? len : end;
            b->h = 1.2 * n->h;
            const int written = hw_band_written(ctx, d, box);
            if (written < 0)
                return HW_FAIL;
            sl->box = box;
            sl->filled = written;
        }
        count += sl->filled;
    }
    if (!hw_valid_count(ctx, count) && use_reach && fill_slots) {
        /* words too faint for the word map: empty slots holding strokes on the line of the words */
        double *hs = hw_take(A, (size_t)(nn + 1) * sizeof(double)), *work = hw_take(A, (size_t)(2 * nn + 2) * sizeof(double));
        int32_t *inked = hw_take(A, (size_t)(nn + 1) * sizeof(int32_t)), *inked_box = hw_take(A, (size_t)(nn + 1) * sizeof(int32_t));
        if (!hs || !work || !inked || !inked_box)
            return HW_FAIL;
        int c = 0;
        for (int j = 0; j < nn; j++)
            if (!slots[j].synthetic)
                hs[c++] = HW_BOX(ctx, slots[j].box).h;
        double h;
        if (c) {
            h = hw_median(hs, c, work);
        } else {
            for (int j = 0; j < nn; j++)
                hs[j] = HW_BOX(ctx, slots[j].number).h;
            h = 1.2 * hw_median(hs, nn, work);
        }
        int ni = 0;
        for (int j = 0; j < nn; j++) {
            if (slots[j].filled)
                continue;
            const hw_obox *n = &HW_BOX(ctx, slots[j].number);
            const int box = hw_box_copy(ctx, slots[j].box);
            if (box < 0)
                return HW_FAIL;
            hw_obox *b = &HW_BOX(ctx, box);
            b->h = h;
            b->c = n->c + drift[0] * ((b->a0 + b->a1) / 2 - (n->a0 + n->a1) / 2) + drift[1];
            double ext[2];
            const int f = hw_ink_slot(ctx, d, box, ext);
            if (f < 0)
                return f;
            if (f) {
                b = &HW_BOX(ctx, box);
                b->a0 = ext[0];
                b->a1 = ext[1];
                inked[ni] = j;
                inked_box[ni++] = box;
            }
        }
        if (ni && hw_valid_count(ctx, count + ni)) {
            for (int i = 0; i < ni; i++) {
                slots[inked[i]].box = inked_box[i];
                slots[inked[i]].filled = 1;
            }
            count += ni;
        }
    }
    if (!count)
        return 0;
    /* reading orders of the grid; the filled slots must come first */
    int rows = 0;
    int32_t *col_start = hw_take(A, (size_t)(ncol + 1) * sizeof(int32_t));
    if (!col_start)
        return HW_FAIL;
    for (int ci = 0, st = 0; ci < ncol; ci++) {
        col_start[ci] = st;
        st += grouped.col[keep[ci]].n;
        if (grouped.col[keep[ci]].n > rows)
            rows = grouped.col[keep[ci]].n;
    }
    int32_t *grid_orders[3];
    int ngrid = 0;
    for (int k = 0; k < 3; k++)
        if (!(grid_orders[k] = hw_take(A, (size_t)(nn + 1) * sizeof(int32_t))))
            return HW_FAIL;
    for (int i = 0; i < nn; i++)
        grid_orders[0][i] = i;
    ngrid = 1;
    if (ncol > 1) {
        int a = 0;
        for (int r = 0; r < rows; r++)
            for (int ci = 0; ci < ncol; ci++)
                if (r < grouped.col[keep[ci]].n)
                    grid_orders[1][a++] = col_start[ci] + r;
        ngrid = 2;
        hw_cols numbers_grid;
        if (cols_of_numbers(ctx, &grouped, keep, ncol, &numbers_grid))
            return HW_FAIL;
        const int b = band_order(ctx, &numbers_grid, grid_orders[2]);
        if (b < 0)
            return HW_FAIL;
        if (b && !same_order(grid_orders[2], grid_orders[0], nn) && !same_order(grid_orders[2], grid_orders[1], nn))
            ngrid = 3;
    }
    int32_t *index = hw_take(A, (size_t)(nn + 1) * sizeof(int32_t));
    if (!index)
        return HW_FAIL;
    for (int i = 0, j = 0; i < nn; i++)
        index[i] = slots[i].filled ? j++ : -1;
    out->count = count;
    out->orders.count = count;
    out->orders.n = 0;
    out->orders.order = hw_take(A, 3 * sizeof(int32_t *));
    if (!out->orders.order)
        return HW_FAIL;
    for (int g = 0; g < ngrid; g++) {
        int all = 1;
        for (int p = 0; p < count; p++)
            all &= slots[grid_orders[g][p]].filled;
        if (!all)
            continue;
        int32_t *mapped = hw_take(A, (size_t)(count + 1) * sizeof(int32_t));
        if (!mapped)
            return HW_FAIL;
        for (int p = 0; p < count; p++)
            mapped[p] = index[grid_orders[g][p]];
        int known = 0;
        for (int o = 0; o < out->orders.n; o++)
            known |= same_order(mapped, out->orders.order[o], count);
        if (!known)
            out->orders.order[out->orders.n++] = mapped;
    }
    if (!out->orders.n)
        return 0;
    /* columns of the filled slots, the number of each word, the words found by no word box */
    hw_cols cols;
    if ((cols.col = hw_take(A, (size_t)(ncol + 1) * sizeof(hw_ids))) == NULL)
        return HW_FAIL;
    cols.n = 0;
    for (int ci = 0; ci < ncol; ci++) {
        hw_ids c = hw_ids_take(ctx, grouped.col[keep[ci]].n);
        if (c.n < 0)
            return HW_FAIL;
        for (int j = col_start[ci]; j < col_start[ci] + grouped.col[keep[ci]].n; j++)
            if (slots[j].filled)
                c.id[c.n++] = slots[j].box;
        if (c.n)
            cols.col[cols.n++] = c;
    }
    out->columns = cols;
    out->number_of = hw_take(A, (size_t)(count + 1) * sizeof(int32_t));
    out->synthetic = hw_take(A, (size_t)count + 1);
    if (!out->number_of || !out->synthetic)
        return HW_FAIL;
    for (int j = 0; j < nn; j++)
        if (index[j] >= 0) {
            out->number_of[index[j]] = slots[j].number;
            out->synthetic[index[j]] = (uint8_t)slots[j].synthetic;
        }
    return 1;
}


