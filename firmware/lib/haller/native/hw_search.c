/*
 * Search of the words: the boxes decoded from the detector maps and their geometry, the detection of the document (on
 * the whole photo, then on the region of the document), the crops of the photo and the ink statistics of the boxes.
 */
#include "hw_read.h"
#if defined(HW8_BENCH)
#include "int8/hw8_bench.h"   /* bench build only (int8/hw8_bench.c) */
#endif
#ifdef HW_DETECTOR_ORIENT
#include <stdlib.h>
#endif

#ifdef HW8_IN_PLACE
/* a device build: a row of a map of the detector into the store as it is computed, the height map brought to the
   scale of the reference first (the same float32 product as on the whole map) */
#define HW_MAPS_ROW_MAX 256
typedef struct {
    hw_maps *store;
    int height_channel;
    float factor;
    int scale;
} map_sink;

static void sink_row(void *ctx, int row, int channel, const float *values)
{
    const map_sink *k = ctx;
    if (k->scale && channel == k->height_channel) {
        float scaled[HW_MAPS_ROW_MAX];
        const int n = k->store->mw;
        for (int i = 0; i < n; i++)
            scaled[i] = values[i] * k->factor;
        hw_maps_row(k->store, row, channel, scaled);
        return;
    }
    hw_maps_row(k->store, row, channel, values);
}
#endif
#ifdef HW_MAP_STATS
#include <stdio.h>
#endif

/* ---------- boxes ---------- */

/* a new box (all fields zero, ink NaN: unknown), or -1 when the table is full */
int hw_box_new(hw_ctx *ctx)
{
    if (ctx->nboxes >= ctx->box_capacity)
        return HW_FAIL;
#ifdef HW_LEAN_SEARCH
    /* one more slot below the table, taken from the end of the arena */
    if (ctx->search.failed || ctx->search.left < sizeof(hw_obox))
        return HW_FAIL;
    ctx->search.left -= sizeof(hw_obox);
    if (ctx->marks && (!ctx->marks->boxes || (uint8_t *)&HW_BOX(ctx, ctx->nboxes) < ctx->marks->boxes))
        ctx->marks->boxes = (uint8_t *)&HW_BOX(ctx, ctx->nboxes);
#endif
    hw_obox *b = &HW_BOX(ctx, ctx->nboxes);
    memset(b, 0, sizeof *b);
    b->ink = __builtin_nan("");
#if defined(HW_MEMORY_STATS) && defined(HW_LEAN_SEARCH)
    ctx->nboxes++;
    hw_stat_box();
    return ctx->nboxes - 1;
#else
    return ctx->nboxes++;
#endif
}

#ifdef HW_LEAN_SEARCH
/* the table cut back to its first n boxes: the slots of the others go back to the search part (the table grows
   down from its end, so they lie right above the arena's free space) */
void hw_boxes_back(hw_ctx *ctx, int n)
{
    if (n < 0 || n >= ctx->nboxes)
        return;
    ctx->search.left += (size_t)(ctx->nboxes - n) * sizeof(hw_obox);
    ctx->nboxes = n;
}
#endif

/* a copy of box id appended to the table, or -1 when the table is full */
int (hw_box_copy)(hw_ctx *ctx, int id)
{
    const int c = hw_box_new(ctx);
    if (c >= 0) {
        HW_BOX(ctx, c) = HW_BOX(ctx, id);
#ifdef HW_LEAN_SEARCH
        HW_BOX(ctx, c).fitted_gen = 0;   /* kept by box index on the desktop: none */
#endif
    }
    return c;
}

/* the point at `a` along the text and `across` across it, in map coordinates */
static void point(const hw_obox *b, double a, double across, double *x, double *y)
{
    *x = a * HW_UX(b) - across * HW_UY(b);
    *y = a * HW_UY(b) + across * HW_UX(b);
}

/* the quad of the box widened by margins (along, top, bottom, in heights), its center line following the slope k
   for a slanted box: 4 corners (x, y), clockwise from the top left */
void hw_box_quad(const hw_obox *b, const double *margins, double *q)
{
    const double mx = margins[0] * b->h, mt = margins[1] * b->h, mb = margins[2] * b->h;
    const double a0 = b->a0 - mx, a1 = b->a1 + mx;
    if (b->slanted) {
        const double middle = (b->a0 + b->a1) / 2;
        const double c0 = b->c + b->k * (a0 - middle), c1 = b->c + b->k * (a1 - middle);
        point(b, a0, c0 - mt, &q[0], &q[1]);
        point(b, a1, c1 - mt, &q[2], &q[3]);
        point(b, a1, c1 + mb, &q[4], &q[5]);
        point(b, a0, c0 + mb, &q[6], &q[7]);
        return;
    }
    const double b0 = b->c - mt, b1 = b->c + mb;
    point(b, a0, b0, &q[0], &q[1]);
    point(b, a1, b0, &q[2], &q[3]);
    point(b, a1, b1, &q[4], &q[5]);
    point(b, a0, b1, &q[6], &q[7]);
}

static const double QUAD_DEFAULT[3] = {0.0, 0.5, 0.5};

/* the center of the box, in map coordinates */
void hw_box_center(const hw_obox *b, double *x, double *y)
{
    point(b, (b->a0 + b->a1) / 2, b->c, x, y);
}

/* a list of n indices from the search arena (NULL ids and n = -1 when it is exhausted) */
hw_ids hw_ids_take(hw_ctx *ctx, int n)
{
    hw_ids v;
    v.id = hw_take(&ctx->search, (size_t)(n > 0 ? n : 1) * sizeof(int32_t));
    v.n = v.id ? 0 : -1;
    return v;
}

/* ---------- detection: decoding of the maps ---------- */

/* a point of the output maps mapped to the photo */
void hw_to_photo(const hw_det *d, double u, double v, double *x, double *y)
{
    *x = (2 * u - d->ox) / d->s + d->x0;
    *y = (2 * v - d->oy) / d->s + d->y0;
}

/* connected components of a map > 0 with at least `least` pixels: pixels (y, x) and cumulated ends */
#ifdef HW_LEAN_SEARCH
/* board: the kernels as runs (6 B per run instead of 4 B per pixel), their pixels listed in the same order */
typedef struct {
    int count;
    hw_run *runs;
    int32_t *run_ends;   /* cumulated, without a leading 0 */
    int32_t *ends;       /* pixels, cumulated, without a leading 0 */
} hw_kernels;

static int kernels_of(hw_ctx *ctx, const hw_maps *m, int k, int least, hw_kernels *out)
{
    hw_arena a = hw_scratch(ctx);
    const int kept = hw_maps_component_runs(m, k, least, &a, &ctx->search, &out->runs, &out->run_ends, &out->ends);
    if (kept < 0)
        return HW_FAIL;
    out->count = kept;
    return 0;
}

/* calls body with (y, x) set to each pixel of kernel i of k, in order */
#define FOR_KERNEL_PIXELS(k, i, y, x, body) \
    for (int32_t r_ = (i) ? (k)->run_ends[(i) - 1] : 0; r_ < (k)->run_ends[i]; r_++) { \
        const int y = (k)->runs[r_].y; \
        for (int x = (k)->runs[r_].x0; x <= (k)->runs[r_].x1; x++) { body } \
    }
#else
typedef struct {
    int count;
    hw_px *pixels;
    int32_t *ends;   /* cumulated, without a leading 0 */
} hw_kernels;

static int kernels_of(hw_ctx *ctx, const hw_maps *m, int k, int least, hw_kernels *out)
{
    hw_arena a = hw_scratch(ctx);
    const int kept = hw_maps_components(m, k, least, &a, &ctx->search, &out->pixels, &out->ends);
    if (kept < 0)
        return HW_FAIL;
    out->count = kept;
    return 0;
}
#endif

/* angle of the principal axis of the n pixels of kernel i and their elongation (ratio of the eigenvalues of their
   covariance, the smaller one at least 0.05) */
static int principal_angle(hw_ctx *ctx, const hw_kernels *k, int i, int n, double *angle, double *elongation)
{
    hw_arena a = hw_scratch(ctx);
    double *work = hw_take(&a, 3 * (size_t)n * sizeof(double)), m[3];
    if (!work)
        return HW_FAIL;
#ifdef HW_LEAN_SEARCH
    int j = 0;
    FOR_KERNEL_PIXELS(k, i, y, x, {
        work[j] = (double)x;
        work[n + j] = (double)y;
        j++;
    })
    if (hw_principal_moments_filled(n, work, m))
        return HW_FAIL;
#else
    if (hw_principal_moments(k->pixels + 2 * (size_t)(i ? k->ends[i - 1] : 0), n, work, m))
        return HW_FAIL;
#endif
    const double cxx = m[0], cyy = m[1], cxy = m[2];
    *angle = 0.5 * hw_atan2(2 * cxy, cxx - cyy);
    const double trace = cxx + cyy, det = cxx * cyy - cxy * cxy;
    double v = trace * trace / 4 - det;
    if (0.0 > v)   /* max(0.0, v) */
        v = 0.0;
    const double d = __builtin_sqrt(v);
    double low = trace / 2 - d;
    if (0.05 > low)   /* max(low, 0.05) */
        low = 0.05;
    *elongation = (trace / 2 + d) / low;
    return 0;
}

/* angle of the text: mean of the doubled angles of the elongated word kernels (at least 6 pixels, elongation > 6),
   weighted by their pixels, halved; 0 without such a kernel */
static int text_angle(hw_ctx *ctx, const hw_kernels *k, double *out)
{
    double *cw = hw_take(&ctx->search, (size_t)(k->count + 1) * sizeof(double));
    double *sw = hw_take(&ctx->search, (size_t)(k->count + 1) * sizeof(double));
    double *wt = hw_take(&ctx->search, (size_t)(k->count + 1) * sizeof(double));
    if (!cw || !sw || !wt)
        return HW_FAIL;
    int n = 0;
    for (int i = 0; i < k->count; i++) {
        const int b = i ? k->ends[i - 1] : 0, len = k->ends[i] - b;
        if (len < 6)
            continue;
        double angle = 0, elongation = 0;
        if (principal_angle(ctx, k, i, len, &angle, &elongation))
            return HW_FAIL;
        if (elongation > 6) {
            /* weighted means sum(cos * w) / sum(w), each sum pairwise as numpy computes np.average */
            cw[n] = hw_cos(2 * angle) * (double)len;
            sw[n] = hw_sin(2 * angle) * (double)len;
            wt[n] = (double)len;
            n++;
        }
    }
    if (!n) {
        *out = 0.0;
        return 0;
    }
    const double scale = hw_sum_np(wt, n);
    const double c = hw_sum_np(cw, n) / scale, s = hw_sum_np(sw, n) / scale;
    *out = 0.5 * hw_atan2(s, c);
    return 0;
}

/* boxes of the kernels (hw_box_init on the probabilities of value list v and the height map), listed in `out` */
static int boxes_of(hw_ctx *ctx, const hw_kernels *k, const hw_maps *m, int v, double ux, double uy, hw_ids *out)
{
#ifdef HW_LEAN_SEARCH
    /* the direction of the detection decoded last (hw_det_decode), equal to (ux, uy) */
    (void)ux;
    const double *dir = ctx->dirs[ctx->ndirs - 1];
#endif
    *out = hw_ids_take(ctx, k->count);
    if (out->n < 0)
        return HW_FAIL;
    for (int i = 0; i < k->count; i++) {
        const int b = i ? k->ends[i - 1] : 0, len = k->ends[i] - b;
#ifdef HW_LEAN_SEARCH
        (void)b;
#endif
        hw_arena a = hw_scratch(ctx);
        int64_t *p = hw_take(&a, 2 * (size_t)len * sizeof(int64_t));
        float *prob = hw_take(&a, (size_t)len * sizeof(float)), *height = hw_take(&a, (size_t)len * sizeof(float));
        const size_t size = hw_box_work_size(len);
        void *work = hw_take(&a, size);
        if (a.failed)
            return HW_FAIL;
#ifdef HW_LEAN_SEARCH
        int j = 0;
        FOR_KERNEL_PIXELS(k, i, y, x, {
            p[2 * j] = y;
            p[2 * j + 1] = x;
            prob[j] = hw_maps_value(m, v, y, x);
            height[j] = hw_maps_value(m, HW_MV_HEIGHT, y, x);
            j++;
        })
#else
        for (int j = 0; j < len; j++) {
            const int y = (int)k->pixels[2 * (size_t)(b + j)], x = (int)k->pixels[2 * (size_t)(b + j) + 1];
            p[2 * j] = y;
            p[2 * j + 1] = x;
            prob[j] = hw_maps_value(m, v, y, x);
            height[j] = hw_maps_value(m, HW_MV_HEIGHT, y, x);
        }
#endif
        double f[5];
        if (hw_box_init_f(p, len, prob, height, ux, uy, ctx->s->height_scale, work, size, f))
            return HW_FAIL;
        const int id = hw_box_new(ctx);
        if (id < 0)
            return HW_FAIL;
        hw_obox *box = &HW_BOX(ctx, id);
#ifdef HW_LEAN_SEARCH
        (void)uy;
        box->u = dir;
#else
        box->ux = ux;
        box->uy = uy;
#endif
        box->h = f[0];
        box->a0 = f[1];
        box->a1 = f[2];
        box->c = f[3];
        box->score = f[4];
        box->pixels = len;
        out->id[out->n++] = id;
    }
    return 0;
}

int hw_det_decode(hw_ctx *ctx, hw_det *d)
{
    const hw_settings *s = ctx->s;
    const int *ch = ctx->e->channels;
    const hw_maps *m = d->maps;
    d->reassigned = ch[HW_CH_FINGERPRINT] >= 0;
    hw_kernels wk, nk, ck;
    if (kernels_of(ctx, m, HW_MS_WORD, s->min_kernel_pixels, &wk)
        || kernels_of(ctx, m, HW_MS_NUMBER, s->min_kernel_pixels, &nk))
        return HW_FAIL;
    double angle = 0;
    if (text_angle(ctx, &wk, &angle))
        return HW_FAIL;
    const double ux = hw_cos(angle), uy = hw_sin(angle);
#ifdef HW_LEAN_SEARCH
    if (ctx->ndirs >= HW_DIRS)
        return HW_FAIL;
    ctx->dirs[ctx->ndirs][0] = ux;
    ctx->dirs[ctx->ndirs][1] = uy;
    ctx->ndirs++;
#endif
    if (boxes_of(ctx, &wk, m, HW_MV_WORD, ux, uy, &d->words) || boxes_of(ctx, &nk, m, HW_MV_NUMBER, ux, uy, &d->numbers))
        return HW_FAIL;
    if (kernels_of(ctx, m, HW_MS_CARD_KERNEL, s->min_card_kernel, &ck))
        return HW_FAIL;
    d->cards = ck.count;
#ifdef HW_LEAN_SEARCH
    d->card_runs = ck.runs;
    d->card_ends = ck.run_ends;
    d->card_centers = hw_take(&ctx->search, (size_t)(2 * ck.count + 1) * sizeof(double));
    if (!d->card_centers)
        return HW_FAIL;
    /* hw_card_centers from the runs: the same exact integer sums */
    for (int k = 0; k < ck.count; k++) {
        int64_t sy = 0, sx = 0;
        for (int32_t r = k ? ck.run_ends[k - 1] : 0; r < ck.run_ends[k]; r++) {
            const int64_t n = ck.runs[r].x1 - ck.runs[r].x0 + 1;
            sy += (int64_t)ck.runs[r].y * n;
            sx += ((int64_t)ck.runs[r].x0 + ck.runs[r].x1) * n / 2;
        }
        const double np = (double)(ck.ends[k] - (k ? ck.ends[k - 1] : 0));
        d->card_centers[2 * k] = (double)sx / np;       /* mean column */
        d->card_centers[2 * k + 1] = (double)sy / np;   /* mean row */
    }
#else
    d->card_pixels = ck.pixels;
    d->card_ends = ck.ends;
    d->card_centers = hw_take(&ctx->search, (size_t)(2 * ck.count + 1) * sizeof(double));
    if (!d->card_centers)
        return HW_FAIL;
    hw_card_centers(ck.pixels, ck.ends, ck.count, d->card_centers);
#endif
    d->set_aside = hw_ids_take(ctx, 0);
    for (int r = 0; r < HW_LINE_ROLES; r++)
        d->lines[r] = hw_ids_take(ctx, 0);
    if (d->set_aside.n < 0)
        return HW_FAIL;
    if (d->reassigned) {
        for (int r = 0; r < HW_LINE_ROLES; r++) {
            if (ch[HW_CH_FINGERPRINT + r] < 0)
                continue;
            hw_kernels lk;
            if (kernels_of(ctx, m, HW_MS_LINE + r, s->line_kernel_pixels, &lk)
                || boxes_of(ctx, &lk, m, HW_MV_LINE + r, ux, uy, &d->lines[r]))
                return HW_FAIL;
            /* share of each word kernel on the channel, kept in cover[r] of its box (an exact count over n) */
            for (int i = 0; i < wk.count; i++) {
                const int32_t b = i ? wk.ends[i - 1] : 0, e = wk.ends[i];
                int64_t on = 0;
#ifdef HW_LEAN_SEARCH
                FOR_KERNEL_PIXELS(&wk, i, y, x, { on += hw_maps_bit(m, HW_MS_LINE + r, y, x); })
#else
                for (int32_t j = b; j < e; j++)
                    on += hw_maps_bit(m, HW_MS_LINE + r, (int)wk.pixels[2 * (size_t)j], (int)wk.pixels[2 * (size_t)j + 1]);
#endif
#ifdef HW_LEAN_SEARCH
                if ((double)on / (double)(e - b) > s->cover_share)   /* the test of hw_words.c, made here */
                    HW_BOX(ctx, d->words.id[i]).on_line |= (uint8_t)(1u << r);
#else
                HW_BOX(ctx, d->words.id[i]).cover[r] = (double)on / (double)(e - b);
#endif
            }
        }
    }
    return 0;
}

/* ---------- detection on the photo or a region of it ---------- */

/* median of n bytes truncated to an int (the middle value, or the mean of the two middle ones), by a histogram */
static int median_of_counts(const size_t *count, size_t n);

#ifndef HW_STREAM_INPUT
static int median_byte(const uint8_t *a, size_t n)
{
    size_t count[256] = {0};
    for (size_t i = 0; i < n; i++)
        count[a[i]]++;
    return median_of_counts(count, n);
}
#endif

/* the median of n bytes from their counts (numpy's median: the mean of the two middle values for an even n) */
static int median_of_counts(const size_t *count, size_t n)
{
    const size_t k = (n - 1) / 2;
    int lo = -1, hi = -1;
    size_t seen = 0;
    for (int v = 0; v < 256; v++) {
        seen += count[v];
        if (lo < 0 && seen > k)
            lo = v;
        if (hi < 0 && seen > k + 1) {
            hi = v;
            break;
        }
    }
    if (n % 2)
        return lo;
    return (int)(((double)lo + (double)hi) / 2.0);
}

#ifdef HW_STREAM_INPUT
#if !defined(HW_LEAN_RESAMPLE) || !defined(HW_DETECTOR_ORIENT)
#error "HW_STREAM_INPUT needs HW_LEAN_RESAMPLE and HW_DETECTOR_ORIENT"
#endif
/* the rows of the detector input: the resampled photo at (ox, oy) on its median gray */
typedef struct {
    hw_resample_stream rs;
    int w, h, ox, oy, width, fill;
} input_rows;

static int input_row(void *ctx, int pass, int y, int n, uint8_t *dst)
{
    (void)pass;
    input_rows *r = ctx;
    for (int k = 0; k < n; k++) {
        uint8_t *row = dst + (size_t)k * r->width;
        const int yy = y + k - r->oy;
        memset(row, r->fill, (size_t)r->width);
        if (yy >= 0 && yy < r->h && hw_resample_stream_row(&r->rs, yy, row + r->ox))
            return -1;
    }
    return 0;
}
#endif

#ifdef HW_LEAN_SEARCH
/* board: after the decoding, the objects of the detection that the search reads are moved down to the start of its
   map store, the rest given back: the store's struct, its link map and its card and written masks, the box lists,
   the card kernels' runs, ends and centers. The word, number and line kernels, the other masks, the value lists and
   their row starts are read by the decoding only (the test of words too small, which reads the heights, is made
   before). Nothing is moved if an object is not where expected. */
typedef struct {
    void **at;      /* the field holding the object's address */
    size_t bytes;
} det_object;

#ifdef HW_LINK_CODED
int hw_det_code_link(hw_ctx *ctx, hw_maps *m)
{
    const size_t bytes = hw_link_encode(m->link, m->mh, m->mw, NULL);
    hw_arena a = hw_scratch(ctx);
    uint8_t *code = bytes ? hw_take(&a, bytes) : NULL;
    if (!code)
        return HW_FAIL;
    hw_link_encode(m->link, m->mh, m->mw, code);
#ifdef HW_MAP_STATS
    {   /* bench: runs of equal codes along the rows (LINKRUNS runs codes), the coded size and every code decoded
           again against the map (LINKCODE bytes codes differing) */
        long runs = 0, differ = 0;
        hw_link_cursor cur = {-1, 0, 0, 0, 0};
        for (int y = 0; y < m->mh; y++)
            for (int x = 0; x < m->mw; x++) {
                const hw_link_t v = m->link[(size_t)y * m->mw + x];
                runs += x == 0 || v != m->link[(size_t)y * m->mw + x - 1];
                differ += hw_link_code_at(code, m->mh, y, x, &cur) != v;
            }
        fprintf(stderr, "LINKRUNS %ld %ld\n", runs, (long)m->mh * m->mw);
        fprintf(stderr, "LINKCODE %ld %ld\n", (long)bytes, differ);
    }
#endif
    memcpy(m->link, code, bytes);
    m->link_code = (hw_link_map *)m->link;
    m->link_code_bytes = bytes;
    m->link = NULL;
    return 0;
}
#endif

static int det_cut_down(hw_ctx *ctx, hw_det *d, hw_maps *m)
{
    d->too_small = hw_det_too_small(ctx, d);
#ifdef HW_LINK_CODED
    if (hw_det_code_link(ctx, m))
        return HW_FAIL;
#endif
    uint8_t *base = (uint8_t *)m, *top = ctx->search.next;
    det_object o[9 + HW_LINE_ROLES];
    int n = 0;
#define DET_OBJECT(field, size) (o[n].at = (void **)&(field), o[n++].bytes = (size))
    const int runs = d->cards ? d->card_ends[d->cards - 1] : 0;
    DET_OBJECT(d->maps, sizeof(hw_maps));
#ifdef HW_LINK_CODED
    DET_OBJECT(m->link_code, m->link_code_bytes);
#else
    DET_OBJECT(m->link, (size_t)m->mh * m->mw * sizeof(hw_link_t));
#endif
    DET_OBJECT(m->mask, 2 * (size_t)m->mh * m->wpr * sizeof(uint32_t));
    DET_OBJECT(d->words.id, (size_t)(d->words.n > 0 ? d->words.n : 1) * sizeof(int32_t));
    DET_OBJECT(d->numbers.id, (size_t)(d->numbers.n > 0 ? d->numbers.n : 1) * sizeof(int32_t));
    DET_OBJECT(d->set_aside.id, sizeof(int32_t));
    for (int r = 0; r < HW_LINE_ROLES; r++)
        DET_OBJECT(d->lines[r].id, (size_t)(d->lines[r].n > 0 ? d->lines[r].n : 1) * sizeof(int32_t));
    DET_OBJECT(d->card_runs, (size_t)(runs + 1) * sizeof(hw_run));
    DET_OBJECT(d->card_ends, (size_t)(d->cards + 1) * sizeof(int32_t));
    DET_OBJECT(d->card_centers, (size_t)(2 * d->cards + 1) * sizeof(double));
#undef DET_OBJECT
    /* by address; each inside [base, top) and apart from the others, else nothing is moved */
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && (uint8_t *)*o[j - 1].at > (uint8_t *)*o[j].at; j--) {
            const det_object t = o[j];
            o[j] = o[j - 1];
            o[j - 1] = t;
        }
    for (int i = 0; i < n; i++) {
        const uint8_t *p = *o[i].at;
        if (p < base || p + o[i].bytes > top || (i + 1 < n && p + o[i].bytes > (uint8_t *)*o[i + 1].at))
            return 0;
    }
    if ((uint8_t *)*o[0].at != base)
        return 0;
#if defined(HW_MAP_STATS) && !defined(HW_LINK_CODED)
    {   /* bench: runs of equal codes along the rows of the link map, and its values (LINKRUNS runs values) */
        long runs = 0;
        for (int y = 0; y < m->mh; y++)
            for (int x = 0; x < m->mw; x++)
                runs += x == 0 || m->link[(size_t)y * m->mw + x] != m->link[(size_t)y * m->mw + x - 1];
        fprintf(stderr, "LINKRUNS %ld %ld\n", runs, (long)m->mh * m->mw);
    }
#endif
    hw_maps_keep_masks(m);   /* before the moves: the masks kept go to the start of `mask` */
    uint8_t *to = base;
    hw_maps *moved = m;
    for (int i = 0; i < n; i++) {
        uint8_t *p = *o[i].at;
        uint8_t *dest = to + ((uintptr_t)(p - to) & 7);   /* the same place within a word of 8 bytes */
        if (o[i].at == (void **)&d->maps)
            moved = (hw_maps *)dest;
        memmove(dest, p, o[i].bytes);
#ifdef HW_LINK_CODED
        void **link = (void **)&m->link_code;
#else
        void **link = (void **)&m->link;
#endif
        if (o[i].at != link && o[i].at != (void **)&m->mask)
            *o[i].at = dest;
        else if (o[i].at == link)
#ifdef HW_LINK_CODED
            moved->link_code = (hw_link_map *)dest;
#else
            moved->link = (hw_link_t *)dest;
#endif
        else
            moved->mask = (uint32_t *)dest;
        to = dest + ((o[i].bytes + 7) & ~(size_t)7);
    }
#ifdef HW_KEEP_POISON
    memset(to, 0xA5, (size_t)(top - to));
#endif
    hw_rewind(&ctx->search, to);
#ifdef HW_MEMORY_STATS
    if (ctx->search.high)
        hw_stat_take(ctx->search.high, base, (size_t)(to - base), __FILE__, __LINE__);
#endif
    return 0;
}
#endif

int hw_detect(hw_ctx *ctx, const int *region, hw_det *d)
{
    const hw_engine *e = ctx->e;
    int x0 = 0, y0 = 0, x1 = ctx->pw, y1 = ctx->ph;
    if (region)
        x0 = region[0], y0 = region[1], x1 = region[2], y1 = region[3];
    const int pw = x1 - x0, ph = y1 - y0;
    if (pw <= 0 || ph <= 0 || x0 < 0 || y0 < 0 || x1 > ctx->pw || y1 > ctx->ph || !e->detector)
        return HW_FAIL;
    memset(d, 0, sizeof *d);
    hw_arena a = hw_scratch(ctx);
#ifdef HW_STREAM_INPUT
    /* board: the input of the detector made row by row from the photo as the network asks for it (the region read in
       place, no copy, no resampled picture, no canvas) */
#ifdef HW_ROW_SOURCE
    /* or from the row source (HW_ROW_SOURCE: the rows of the region asked of it in order) */
    const uint8_t *part = ctx->rows ? NULL : ctx->photo + (size_t)y0 * ctx->pw + x0;
#else
    const uint8_t *part = ctx->photo + (size_t)y0 * ctx->pw + x0;
#endif
#else
    /* the photo itself, or a copy of its region (in the objects of the photo: it may be larger than the scratch) */
#ifdef HW_ROW_SOURCE
    if (ctx->rows)   /* a row source is read by the detector input stream only (HW_STREAM_INPUT) */
        return HW_FAIL;
#endif
    const uint8_t *part = ctx->photo;
    if (region) {
        uint8_t *copy = hw_take(&ctx->search, (size_t)pw * ph);
        if (!copy)
            return HW_FAIL;
        for (int y = 0; y < ph; y++)
            memcpy(copy + (size_t)y * pw, ctx->photo + (size_t)(y0 + y) * ctx->pw + x0, (size_t)pw);
        part = copy;
    }
#endif
    /* the photo fitted into the input of the detector, aspect kept, padded with its median gray */
#ifdef HW_DETECTOR_ORIENT
    /* board build (int8 detector of the bench build, any input size): the input turned to the orientation that
       fits the part detected at the larger scale, same size */
    const double s0 = HW_DETECTOR_WIDTH * ph < HW_DETECTOR_HEIGHT * pw ? (double)HW_DETECTOR_WIDTH / pw
                                                                        : (double)HW_DETECTOR_HEIGHT / ph;
    const double s1 = HW_DETECTOR_HEIGHT * ph < HW_DETECTOR_WIDTH * pw ? (double)HW_DETECTOR_HEIGHT / pw
                                                                        : (double)HW_DETECTOR_WIDTH / ph;
    const int turn = s1 > s0;
    const int width = turn ? HW_DETECTOR_HEIGHT : HW_DETECTOR_WIDTH, height = turn ? HW_DETECTOR_WIDTH : HW_DETECTOR_HEIGHT;
#else
    const int width = HW_DETECTOR_WIDTH, height = HW_DETECTOR_HEIGHT;
#endif
    const double sw = (double)width / pw, sh = (double)height / ph, s = sw < sh ? sw : sh;
    long long w = hw_round_half_even(pw * s), h = hw_round_half_even(ph * s);
    if (w < 1)
        w = 1;
    if (h < 1)
        h = 1;
#ifdef HW_STREAM_INPUT
    input_rows src;
    void *rs_work = hw_take(&a, hw_resample_stream_size(pw, ph, (int)w, (int)h, 0) + 8);
    /* the double coefficients above it, given back once rounded (the detector's work takes their place) */
    hw_arena rs_temp = a;
    void *rs_doubles = hw_take(&rs_temp, hw_resample_stream_temp_size(pw, ph, (int)w, (int)h, 0) + 8);
    if (a.failed || !rs_doubles
        || hw_resample_stream_init(&src.rs, part, pw, ph, ctx->pw, (int)w, (int)h, 0, rs_work, rs_doubles))
        return HW_FAIL;
#ifdef HW_ROW_SOURCE
    if (ctx->rows) {
        src.rs.src = ctx->rows;
        src.rs.x0 = x0;
        src.rs.y0 = y0;
    }
#endif
    uint8_t *line = hw_take(&a, (size_t)w);
    if (!line)
        return HW_FAIL;
    /* the median gray of the resampled picture from a first pass over its rows */
    size_t count[256] = {0};
    for (int y = 0; y < h; y++) {
        if (hw_resample_stream_row(&src.rs, y, line))
            return HW_FAIL;
        for (int x = 0; x < w; x++)
            count[line[x]]++;
    }
#ifdef HW_ROW_SOURCE
    if (ctx->rows && ctx->rows->failed)
        return HW_FAIL;
#endif
    const int fill = median_of_counts(count, (size_t)w * h);
    const int ox = (width - (int)w) / 2, oy = (height - (int)h) / 2;
    src.w = (int)w, src.h = (int)h, src.ox = ox, src.oy = oy, src.width = width, src.fill = fill;
#else
    uint8_t *small = hw_take(&a, (size_t)w * h);
    void *work = hw_take(&a, hw_resample_work_size(pw, ph, (int)w, (int)h, 0) + 8);
    if (a.failed || hw_resample_l(part, pw, ph, (int)w, (int)h, 0, work, small))
        return HW_FAIL;
    if (region)   /* the copy of the region is read by the resampling only */
        hw_give_back(&ctx->search, (void *)part, (size_t)pw * ph);
    uint8_t *canvas = hw_take(&ctx->search, (size_t)width * height);
    if (!canvas)
        return HW_FAIL;
    const int fill = median_byte(small, (size_t)w * h);
    memset(canvas, fill, (size_t)width * height);
    const int ox = (width - (int)w) / 2, oy = (height - (int)h) / 2;
    for (int y = 0; y < h; y++)
        memcpy(canvas + (size_t)(oy + y) * width + ox, small + (size_t)y * w, (size_t)w);
#endif
    /* sides of the region that are sides of the photo, where the photo ends in the output maps */
    const int on[4] = {y0 <= 0, y1 >= ctx->ph, x0 <= 0, x1 >= ctx->pw};
    const double at[4] = {-oy / 2.0, (oy + h) / 2.0, -ox / 2.0, (ox + w) / 2.0};
    for (int k = 0; k < 4; k++)
        if (on[k]) {
            d->frame_side[d->frames] = k;
            d->frame_at[d->frames++] = at[k];
        }
    /* the network */
    d->mh = height / 2;
    d->mw = width / 2;
    /* the store of the maps the decoding reads, then the float maps of the network on top of it, given back once
       their rows are in the store */
    hw_maps *store = hw_maps_new(&ctx->search, ctx, d->mh, d->mw, HW_MAPS_CAPACITY(d->mh, d->mw));
    const size_t maps_size = (size_t)HW_DETECTOR_OUTPUTS * d->mh * d->mw * sizeof(float);
#ifdef HW8_IN_PLACE
#if !defined(HW_DETECTOR_ORIENT) || !defined(HW_STREAM_INPUT)
#error "HW8_IN_PLACE needs HW_DETECTOR_ORIENT and HW_STREAM_INPUT"
#endif
    /* a device build: the detector gives its maps row by row to the store, no float map is kept */
    (void)maps_size;
#elif defined(HW_DETECTOR_ORIENT)
    /* board bench build: the board's detector gives its maps row by row to the store; the float maps of the bench
       detector are in a buffer of their own, not counted in the block */
    static float *bench_maps;
    static size_t bench_maps_size;
    if (maps_size > bench_maps_size) {
        free(bench_maps);
        bench_maps = malloc(maps_size);
        bench_maps_size = bench_maps ? maps_size : 0;
    }
    float *maps = store ? bench_maps : NULL;
#else
    float *maps = store ? hw_take(&ctx->search, maps_size) : NULL;
#endif
    hw_arena b = hw_scratch(ctx);
#ifdef HW_DETECTOR_ORIENT
#ifndef HW8_BENCH
#error "HW_DETECTOR_ORIENT needs the int8 detector of the bench build (HW8_BENCH)"
#endif
#ifdef HW_STREAM_INPUT
    /* the work of the int8 detector after the resampler's, both live during the run */
    const size_t nsize = hw8_bench_detector_work(height, width) + 8;
    void *nwork = hw_take(&a, nsize);
    (void)b;
#ifdef HW8_IN_PLACE
    /* a device build: the detector runs in that work and each row goes to the store as it is computed */
    map_sink sink = {store, e->channels[HW_CH_HEIGHT], (float)e->height_factor,
                     e->height_factor > 0 && e->height_factor != 1.0};
    if (!store || !nwork || d->mw > HW_MAPS_ROW_MAX)
        return HW_FAIL;
    if (hw8_bench_detector_run_rows(input_row, &src, height, width, sink_row, &sink, nwork, nsize) <= 0)
        return HW_FAIL;
#else
    if (!maps || !nwork)
        return HW_FAIL;
    if (!hw8_bench_detector_maps_rows(input_row, &src, height, width, maps))
        return HW_FAIL;
#endif
#ifdef HW_ROW_SOURCE
    if (ctx->rows && ctx->rows->failed)
        return HW_FAIL;
#endif
#else
    /* the work of the int8 detector taken in the scratch part, as on the board (the bench runs it in its own buffer) */
    void *nwork = hw_take(&b, hw8_bench_detector_work(height, width) + 8);
    if (!maps || !nwork)
        return HW_FAIL;
    if (!hw8_bench_detector_maps(canvas, height, width, maps))
        return HW_FAIL;
#endif
#else
    void *nwork = hw_take(&b, hw_detector_work_size(e->detector) + 8);
    if (!maps || !nwork)
        return HW_FAIL;
    hw_detector_maps(e->detector, canvas, nwork, maps);
#endif
#ifndef HW8_IN_PLACE
#if defined(HW8_BENCH)
    hw8_bench_height_mul(maps, e->channels[HW_CH_HEIGHT], (size_t)d->mh * d->mw);
#endif
    if (e->height_factor > 0 && e->height_factor != 1.0) {
        /* the height map brought to the scale of the reference: product in float32, the factor rounded
           to float32 */
        const float f = (float)e->height_factor;
        float *hm = maps + (size_t)e->channels[HW_CH_HEIGHT] * d->mh * d->mw;
        for (int i = 0; i < d->mh * d->mw; i++)
            hm[i] = hm[i] * f;
    }
    for (int y = 0; y < d->mh; y++)
        for (int c = 0; c < HW_DETECTOR_OUTPUTS; c++)
            hw_maps_row(store, y, c, maps + ((size_t)c * d->mh + y) * d->mw);
#endif
#ifndef HW_DETECTOR_ORIENT
    hw_give_back(&ctx->search, maps, maps_size);
#endif
#ifdef HW_MAP_STATS
    fprintf(stderr, "MAPSTORE %d %d %d\n", d->mh, d->mw, store->used);
#endif
    if (store->overflow)
        return HW_FAIL;
#ifdef HW_LEAN_SEARCH
    hw_maps_done(&ctx->search, store);
#endif
    d->maps = store;
    d->s = s;
    d->ox = ox;
    d->oy = oy;
    d->x0 = x0;
    d->y0 = y0;
#ifdef HW_LEAN_SEARCH
    if (hw_det_decode(ctx, d))
        return HW_FAIL;
    return det_cut_down(ctx, d, store);
#else
    return hw_det_decode(ctx, d);
#endif
}

/* ---------- region of the document, detections of the photo ---------- */

/* extent on the photo of the points of the document (output pixels mapped by hw_to_photo) */
typedef struct {
    double xmin, xmax, ymin, ymax;
    int points;
} extent;

static void add_point(extent *e, const hw_det *d, double u, double v)
{
    double x, y;
    hw_to_photo(d, u, v, &x, &y);
    if (!e->points || x < e->xmin)
        e->xmin = x;
    if (!e->points || x > e->xmax)
        e->xmax = x;
    if (!e->points || y < e->ymin)
        e->ymin = y;
    if (!e->points || y > e->ymax)
        e->ymax = y;
    e->points++;
}

/* region of the photo holding the document: the extent of the word boxes and card kernels (with line channels,
   also of the number and line boxes), widened by zoom_margin. 1 and the region (x0, y0, x1, y1); 0 for too few
   points or a region not smaller than zoom_share of the photo */
static int document_region(hw_ctx *ctx, const hw_det *d, int *region)
{
    const hw_settings *s = ctx->s;
    extent e = {0, 0, 0, 0, 0};
    double q[8];
    for (int i = 0; i < d->words.n; i++) {
        const hw_obox *b = &HW_BOX(ctx, d->words.id[i]);
        if (b->score <= 0)
            continue;
        hw_box_quad(b, QUAD_DEFAULT, q);
        for (int j = 0; j < 4; j++)
            add_point(&e, d, q[2 * j], q[2 * j + 1]);
    }
    for (int k = 0; k < d->cards; k++) {
        intptr_t cx0 = 0, cx1 = 0, cy0 = 0, cy1 = 0;
#ifdef HW_LEAN_SEARCH
        for (int i = k ? d->card_ends[k - 1] : 0; i < d->card_ends[k]; i++) {
            const hw_run *r = &d->card_runs[i];
            if (i == (k ? d->card_ends[k - 1] : 0) || r->x0 < cx0) cx0 = r->x0;
            if (i == (k ? d->card_ends[k - 1] : 0) || r->x1 > cx1) cx1 = r->x1;
            if (i == (k ? d->card_ends[k - 1] : 0) || r->y < cy0) cy0 = r->y;
            if (i == (k ? d->card_ends[k - 1] : 0) || r->y > cy1) cy1 = r->y;
        }
#else
        for (int i = k ? d->card_ends[k - 1] : 0; i < d->card_ends[k]; i++) {
            const intptr_t y = d->card_pixels[2 * (size_t)i], x = d->card_pixels[2 * (size_t)i + 1];
            if (i == (k ? d->card_ends[k - 1] : 0) || x < cx0) cx0 = x;
            if (i == (k ? d->card_ends[k - 1] : 0) || x > cx1) cx1 = x;
            if (i == (k ? d->card_ends[k - 1] : 0) || y < cy0) cy0 = y;
            if (i == (k ? d->card_ends[k - 1] : 0) || y > cy1) cy1 = y;
        }
#endif
        add_point(&e, d, (double)cx0, (double)cy0);
        add_point(&e, d, (double)(cx1 + 1), (double)(cy1 + 1));
    }
    if (e.points < 4 * s->min_group_words)
        return 0;
    if (d->reassigned) {
        for (int i = 0; i < d->numbers.n; i++) {
            const hw_obox *b = &HW_BOX(ctx, d->numbers.id[i]);
            if (b->score <= 0)
                continue;
            hw_box_quad(b, QUAD_DEFAULT, q);
            for (int j = 0; j < 4; j++)
                add_point(&e, d, q[2 * j], q[2 * j + 1]);
        }
        for (int r = HW_LINE_FINGERPRINT; r <= HW_LINE_CODE; r++)
            for (int i = 0; i < d->lines[r].n; i++) {
                hw_box_quad(&HW_BOX(ctx, d->lines[r].id[i]), QUAD_DEFAULT, q);
                for (int j = 0; j < 4; j++)
                    add_point(&e, d, q[2 * j], q[2 * j + 1]);
            }
    }
    const double mx = s->zoom_margin * (e.xmax - e.xmin), my = s->zoom_margin * (e.ymax - e.ymin);
    long long x0 = (long long)(e.xmin - mx), x1 = (long long)(e.xmax + mx) + 1;
    long long y0 = (long long)(e.ymin - my), y1 = (long long)(e.ymax + my) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > ctx->pw) x1 = ctx->pw;
    if (y1 > ctx->ph) y1 = ctx->ph;
    if ((double)((x1 - x0) * (y1 - y0)) >= s->zoom_share * ctx->pw * ctx->ph || x1 - x0 < 8 || y1 - y0 < 8)
        return 0;
    region[0] = (int)x0;
    region[1] = (int)y0;
    region[2] = (int)x1;
    region[3] = (int)y1;
    return 1;
}

/* the detection of the photo of the context: on the whole photo, then on the region of the document if there is
   one; made once, then kept in ctx->det */
int hw_detections(hw_ctx *ctx, hw_det **out)
{
    if (!ctx->det) {
        const hw_arena before = ctx->search;
        hw_det *d = hw_take(&ctx->search, sizeof(hw_det));
        if (!d || hw_detect(ctx, NULL, d))
            return HW_FAIL;
        int region[4];
#ifdef HW_MAP_STATS
        const int first_boxes = ctx->nboxes;   /* bench: boxes of the first detection */
#endif
        const int found = document_region(ctx, d, region);
        if (found < 0)
            return HW_FAIL;
        if (found) {
            /* the first detection gives the region only: its objects are given back. Its boxes stay in
               the table of the context, the indices of the boxes of the second one unchanged */
#ifdef HW_LEAN_SEARCH
            hw_rewind(&ctx->search, before.next);   /* the slots of the box table taken since are kept */
#else
            ctx->search = before;
#endif
            hw_det *closer = hw_take(&ctx->search, sizeof(hw_det));
            if (!closer || hw_detect(ctx, region, closer))
                return HW_FAIL;
            d = closer;
        }
        ctx->det = d;
        ctx->det_boxes = ctx->nboxes;
#ifdef HW_MAP_STATS
        fprintf(stderr, "DETBOXES %d %d\n", found ? first_boxes : ctx->nboxes, ctx->nboxes);
#endif
    }
    *out = ctx->det;
    return 0;
}

/* ---------- geometry of the boxes ---------- */

/* 1 if the point (x, y) lies on the line box: within margin heights of its ends along the text, within `across`
   heights of its center line across it */
int hw_covers(const hw_obox *line, double x, double y, double margin, double across)
{
    const double a = x * HW_UX(line) + y * HW_UY(line), b = -x * HW_UY(line) + y * HW_UX(line);
    const double d = b - line->c;
    return line->a0 - margin * line->h <= a && a <= line->a1 + margin * line->h
           && (d < 0 ? -d : d) <= across * line->h;
}

/* 1 if the center of box lies on one of lines (margin 0.2, across 0.6) */
int hw_covered(const hw_ctx *ctx, const hw_ids *lines, int box)
{
    double x, y;
    hw_box_center(&HW_BOX(ctx, box), &x, &y);
    for (int i = 0; i < lines->n; i++)
        if (hw_covers(&HW_BOX(ctx, lines->id[i]), x, y, 0.2, 0.6))
            return 1;
    return 0;
}

/* median of the heights of the boxes (NaN for none) */
double hw_median_height(hw_ctx *ctx, const hw_ids *boxes)
{
    hw_arena a = hw_scratch(ctx);
    double *h = hw_take(&a, (size_t)(boxes->n + 1) * sizeof(double));
    double *work = hw_take(&a, (size_t)(2 * boxes->n + 1) * sizeof(double));
    if (a.failed)
        return __builtin_nan("");
    for (int i = 0; i < boxes->n; i++)
        h[i] = HW_BOX(ctx, boxes->id[i]).h;
    return hw_median(h, boxes->n, work);
}

/* 1 if the bounding box of the quad comes within margin of a side of the w x h frame */
int hw_touches_frame(const double *q, double w, double h, double margin)
{
    double xmin = q[0], xmax = q[0], ymin = q[1], ymax = q[1];
    for (int j = 1; j < 4; j++) {
        if (q[2 * j] < xmin) xmin = q[2 * j];
        if (q[2 * j] > xmax) xmax = q[2 * j];
        if (q[2 * j + 1] < ymin) ymin = q[2 * j + 1];
        if (q[2 * j + 1] > ymax) ymax = q[2 * j + 1];
    }
    return xmin < margin || ymin < margin || xmax > w - margin || ymax > h - margin;
}

/* 1 if a column of lines may go on past the maps (w x h output pixels): the point edge_lines median line spacings
   above its first line or below its last one lies outside them; 0 for fewer than 2 lines */
int hw_column_at_edge(hw_ctx *ctx, const hw_ids *lines, double w, double h)
{
    if (lines->n < 2)
        return 0;
    hw_arena a = hw_scratch(ctx);
    double *gaps = hw_take(&a, (size_t)lines->n * sizeof(double)), *work = hw_take(&a, 2 * (size_t)lines->n * sizeof(double));
    if (a.failed)
        return HW_FAIL;
    for (int i = 1; i < lines->n; i++)
        gaps[i - 1] = HW_BOX(ctx, lines->id[i]).c - HW_BOX(ctx, lines->id[i - 1]).c;
    const double spacing = hw_median(gaps, lines->n - 1, work);
    for (int e = 0; e < 2; e++) {
        const hw_obox *b = &HW_BOX(ctx, lines->id[e ? lines->n - 1 : 0]);
        const double sign = e ? 1.0 : -1.0;
        double x, y;
        point(b, (b->a0 + b->a1) / 2, b->c + sign * ctx->s->edge_lines * spacing, &x, &y);
        if (!(0 <= x && x <= w && 0 <= y && y <= h))
            return 1;
    }
    return 0;
}

/* free space of b on its row, along the text: the end of the nearest box before it (-inf without one) and the start
   of the nearest box after it, at most following - 0.5 h */
void hw_row_bounds(const hw_ctx *ctx, int b, const hw_ids *others, double following, double *before, double *after)
{
    const hw_obox *box = &HW_BOX(ctx, b);
    int have_lo = 0, have_hi = 0;
    double best_lo = 0, best_hi = 0;
    for (int i = 0; i < others->n; i++) {
        if (others->id[i] == b)
            continue;
        const hw_obox *o = &HW_BOX(ctx, others->id[i]);
        const double dc = o->c - box->c;
        if (!((dc < 0 ? -dc : dc) < 0.5 * (o->h + box->h)
              && (o->a1 <= box->a0 + 0.5 * box->h || o->a0 >= box->a1 - 0.5 * box->h)))
            continue;
        const double middle = (o->a0 + o->a1) / 2;
        if (middle < box->a0 && (!have_lo || o->a1 > best_lo))
            best_lo = o->a1, have_lo = 1;
        if (middle > box->a1 && (!have_hi || o->a0 < best_hi))
            best_hi = o->a0, have_hi = 1;
    }
    const double last = following - 0.5 * box->h;
    *before = have_lo ? best_lo : -__builtin_inf();
    *after = have_hi && best_hi < last ? best_hi : last;
}

/* ---------- polygon fill, as Pillow 9.4 fills a mode "1" image (libImaging/Draw.c) ---------- */

typedef struct {
    int x0, y0, xmin, ymin, xmax, ymax;
    float dx;
} edge;

static void add_edge(edge *e, int x0, int y0, int x1, int y1)
{
    e->xmin = x0 <= x1 ? x0 : x1;
    e->xmax = x0 <= x1 ? x1 : x0;
    e->ymin = y0 <= y1 ? y0 : y1;
    e->ymax = y0 <= y1 ? y1 : y0;
    e->dx = y0 == y1 ? 0.0f : ((float)(x1 - x0)) / (y1 - y0);
    e->x0 = x0;
    e->y0 = y0;
}

static double floor_d(double v)
{
    const double t = (double)(long long)v;
    return t > v ? t - 1.0 : t;
}

static double ceil_d(double v)
{
    const double t = (double)(long long)v;
    return t < v ? t + 1.0 : t;
}

/* ROUND_UP and ROUND_DOWN of Draw.c (the sum with 0.5F in float) */
/* (f + 0.5F in float; fabs(f) is a double, so fabs(f) + 0.5F in double) */
static int round_up(float f)
{
    return (int)(f >= 0.0 ? floor_d((double)(f + 0.5F)) : -floor_d((f < 0 ? -(double)f : (double)f) + 0.5));
}

static int round_down(float f)
{
    return (int)(f >= 0.0 ? ceil_d((double)(f - 0.5F)) : -ceil_d((f < 0 ? -(double)f : (double)f) - 0.5));
}

static void hline_mask(uint8_t *m, int w, int h, int x0, int y0, int x1)
{
    if (y0 < 0 || y0 >= h)
        return;
    if (x0 > x1) {
        const int t = x0;
        x0 = x1;
        x1 = t;
    }
    if (x0 < 0)
        x0 = 0;
    else if (x0 >= w)
        return;
    if (x1 < 0)
        return;
    else if (x1 >= w)
        x1 = w - 1;
    if (x0 <= x1)
        memset(m + (size_t)y0 * w + x0, 1, (size_t)(x1 - x0 + 1));
}

static int is_integral_f(float x)   /* roundf(x) == x */
{
    if (x != x)
        return 0;
    if (x > 8388608.0f || x < -8388608.0f)
        return 1;   /* (infinities and floats without a fraction) */
    return x == (float)(long long)x;
}

/* ImageDraw.polygon(quad, fill=1) on a mode "1" image of w x h pixels (Pillow 9.4): the mask m (w x h bytes, 0 or 1) */
void hw_fill_polygon(const double *quad, int count, int w, int h, uint8_t *m)
{
    int xy[16];
    edge e[8], *table[8];
    float xx[16];
    memset(m, 0, (size_t)w * h);
    for (int i = 0; i < 2 * count; i++)
        xy[i] = (int)quad[i];   /* (int) of the coordinates (_draw_polygon) */
    int n = 0, i;
    for (i = 0; i < count - 1; i++) {
        const int x0 = xy[i * 2], y0 = xy[i * 2 + 1], x1 = xy[i * 2 + 2], y1 = xy[i * 2 + 3];
        if (y0 == y1 && i != 0 && y0 == xy[i * 2 - 1]) {
            edge *last = &e[n - 1];
            if (x1 > x0 && x0 > xy[i * 2 - 2]) {
                last->xmax = x1;
                continue;
            } else if (x1 < x0 && x0 < xy[i * 2 - 2]) {
                last->xmin = x1;
                continue;
            }
        }
        add_edge(&e[n++], x0, y0, x1, y1);
    }
    if (xy[i * 2] != xy[0] || xy[i * 2 + 1] != xy[1])
        add_edge(&e[n++], xy[i * 2], xy[i * 2 + 1], xy[0], xy[1]);
    /* polygon_generic */
    int ymin = h - 1, ymax = 0, edges = 0;
    for (i = 0; i < n; i++) {
        if (ymin > e[i].ymin)
            ymin = e[i].ymin;
        if (ymax < e[i].ymax)
            ymax = e[i].ymax;
        if (e[i].ymin == e[i].ymax) {
            hline_mask(m, w, h, e[i].xmin, e[i].ymin, e[i].xmax);
            continue;
        }
        table[edges++] = &e[i];
    }
    if (ymin < 0)
        ymin = 0;
    if (ymax > h)
        ymax = h;
    for (; ymin <= ymax; ymin++) {
        int j = 0;
        for (i = 0; i < edges; i++) {
            const edge *current = table[i];
            if (ymin >= current->ymin && ymin <= current->ymax) {
                xx[j++] = (ymin - current->y0) * current->dx + current->x0;
                if (ymin == current->ymax && ymin < ymax) {
                    xx[j] = xx[j - 1];
                    j++;
                } else if (current->dx != 0 && is_integral_f(xx[j - 1])) {
                    for (int k = 0; k < i; k++) {
                        const edge *other = table[k];
                        if ((current->dx > 0 && other->dx <= 0) || (current->dx < 0 && other->dx >= 0))
                            continue;
                        if (((ymin == current->ymin && ymin == other->ymin)
                             || (ymin == current->ymax && ymin == other->ymax))
                            && xx[j - 1] == (ymin - other->y0) * other->dx + other->x0) {
                            const int offset = ymin == ymax ? -1 : 1;
                            const float adjacent = (ymin + offset - current->y0) * current->dx + current->x0;
                            const float adjacent_other = (ymin + offset - other->y0) * other->dx + other->x0;
                            const float hi = adjacent > adjacent_other ? adjacent : adjacent_other;
                            const float lo = adjacent < adjacent_other ? adjacent : adjacent_other;
                            if (ymin == current->ymax)
                                xx[k] = current->dx > 0 ? (float)((double)hi + 1) : (float)((double)lo - 1);
                            else
                                xx[k] = current->dx > 0 ? lo : (float)((double)hi + 1);
                            break;
                        }
                    }
                }
            }
        }
        /* qsort with x_cmp: equal values are indistinguishable, any order of them gives the same lines */
        for (int a = 1; a < j; a++) {
            const float v = xx[a];
            int b = a - 1;
            while (b >= 0 && xx[b] - v > 0) {
                xx[b + 1] = xx[b];
                b--;
            }
            xx[b + 1] = v;
        }
        for (i = 1; i < j; i += 2)
            hline_mask(m, w, h, round_up(xx[i - 1]), ymin, round_down(xx[i]));
    }
}

int hw_band_written(hw_ctx *ctx, const hw_det *d, int box)
{
    const int w = d->mw, h = d->mh;
    hw_arena a = hw_scratch(ctx);
    uint8_t *m = hw_take(&a, (size_t)w * h);
    if (!m)
        return HW_FAIL;
    static const double band[3] = {0.0, 0.3, 0.3};
    double q[8];
    hw_box_quad(&HW_BOX(ctx, box), band, q);
    hw_fill_polygon(q, 4, w, h, m);
    /* the sigmoid is monotonic: the highest probability of the band reaches `written` if one of its pixels does */
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if (m[(size_t)y * w + x] && hw_maps_bit(d->maps, HW_MS_WRITTEN, y, x))
                return 1;
    return 0;
}

/* ---------- crops of the photo ---------- */

enum { HW_SINGULAR = -2 };

/* the rectified crop of the photo reduced by factor (quad in reduced pixels, reduced pixels cached per factor) into
   the arena `a`: 0, HW_SINGULAR for a singular perspective system, -1 */
static int crop_reduced_in(hw_ctx *ctx, hw_arena *a, int factor, const double *quad, int fill, uint8_t **out,
                           int *rows, int *cols)
{
    int w, h;
    hw_crop_size(quad, &w, &h);
    uint8_t *px = hw_take(a, (size_t)w * h + 1);
    if (!px)
        return HW_FAIL;
    int size[2], done;
#ifdef HW_ROW_SOURCE
    if (ctx->rows) {
        done = factor == 1 ? hw_rectified_crop_src(ctx->rows, quad, fill, w * h, px, size)
                           : hw_rectified_crop_reduced_src(ctx->rows, factor, quad, fill, w * h, px, size);
    } else
#endif
    if (factor == 1) {
        done = hw_rectified_crop(ctx->photo, ctx->pw, ctx->ph, quad, fill, w * h, px, size);
    } else {
#ifdef HW_LEAN_SEARCH
        /* board: no cache of the reduced photo (no photo kept either: pixels cut from the camera's rows), each reduced
           pixel computed when read, the same bytes */
        done = hw_rectified_crop_reduced(ctx->photo, ctx->pw, ctx->ph, factor, quad, fill, w * h, px, size, NULL, NULL);
#else
        int k = 0;
        while (k < ctx->nreduced && ctx->reduced[k].factor != factor)
            k++;
        if (k == ctx->nreduced) {
            if (k == (int)(sizeof ctx->reduced / sizeof ctx->reduced[0]))
                return HW_FAIL;
            const size_t n = (size_t)((ctx->pw - 1) / factor + 1) * ((ctx->ph - 1) / factor + 1);
            ctx->reduced[k].factor = factor;
            ctx->reduced[k].cache = hw_take(&ctx->search, n);
            ctx->reduced[k].known = hw_take(&ctx->search, n);
            if (!ctx->reduced[k].cache || !ctx->reduced[k].known)
                return HW_FAIL;
            memset(ctx->reduced[k].known, 0, n);
            ctx->nreduced++;
        }
        done = hw_rectified_crop_reduced(ctx->photo, ctx->pw, ctx->ph, factor, quad, fill, w * h, px, size,
                                         ctx->reduced[k].cache, ctx->reduced[k].known);
#endif
    }
    if (done == 1)
        return HW_SINGULAR;
    if (done)
        return HW_FAIL;
    *out = px;
    *rows = h;
    *cols = w;
    return 0;
}

/* the same into the search arena */
int (hw_crop_reduced)(hw_ctx *ctx, int factor, const double *quad, int fill, uint8_t **out, int *rows, int *cols)
{
    return crop_reduced_in(ctx, &ctx->search, factor, quad, fill, out, rows, cols);
}

/* q-th percentile of n bytes, interpolated in float64 as np.percentile does (linear method) */
static double percentile_bytes(const uint8_t *a, size_t n, double q)
{
    size_t count[256] = {0};
    for (size_t i = 0; i < n; i++)
        count[a[i]]++;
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
    int lo = -1, hi = -1;
    size_t seen = 0;
    for (int v = 0; v < 256 && hi < 0; v++) {
        seen += count[v];
        if (lo < 0 && seen > k)
            lo = v;
        if (lo >= 0 && seen > k + 1)
            hi = v;
    }
    if (hi < 0)
        hi = lo;   /* k is the largest value */
    const double diff = (double)hi - (double)lo;
    return t >= 0.5 ? (double)hi - diff * (1 - t) : (double)lo + diff * t;
}

/* ---------- ink statistics of the boxes: levels of their crops ---------- */

#ifdef HW_LEAN_SEARCH
/* board: the crop of the ink statistics of a box cut again into `a` (a copy of the scratch arena) at each use, not
   kept in the search part: the same bytes as a crop kept */
static int stats_crop_in(hw_ctx *ctx, hw_arena *a, const hw_det *d, int box, uint8_t **px, size_t *n)
{
    const double margins[3] = {0.0, ctx->s->stats_margin, ctx->s->stats_margin};
    double q[8];
    hw_box_quad(&HW_BOX(ctx, box), margins, q);
    for (int j = 0; j < 4; j++) {
        double x, y;
        hw_to_photo(d, q[2 * j], q[2 * j + 1], &x, &y);
        q[2 * j] = x / ctx->s->stats_reduce;
        q[2 * j + 1] = y / ctx->s->stats_reduce;
    }
    int rows, cols;
    const int done = crop_reduced_in(ctx, a, ctx->s->stats_reduce, q, 0, px, &rows, &cols);
    if (done)
        return done;
    *n = (size_t)rows * cols;
    return 0;
}

static int background_in(hw_ctx *ctx, hw_arena a, const hw_det *d, int box, double *out)
{
    uint8_t *px;
    size_t n;
    const int done = stats_crop_in(ctx, &a, d, box, &px, &n);
    if (done)
        return done;
    *out = n ? percentile_bytes(px, n, ctx->s->off_sheet_percentile) : 0.0;
    return 0;
}

int hw_stats_background(hw_ctx *ctx, const hw_det *d, int box, double *out)
{
    return background_in(ctx, hw_scratch(ctx), d, box, out);
}

int hw_off_sheet(hw_ctx *ctx, const hw_det *d, const hw_ids *boxes, uint8_t *flags)
{
    hw_arena a = hw_scratch(ctx);
    double *levels = hw_take(&a, (size_t)(boxes->n + 1) * sizeof(double));
    double *work = hw_take(&a, (size_t)(2 * boxes->n + 1) * sizeof(double));
    if (a.failed)
        return HW_FAIL;
    for (int i = 0; i < boxes->n; i++) {
        const int done = background_in(ctx, a, d, boxes->id[i], &levels[i]);
        if (done)
            return done;
    }
    const double median = hw_median(levels, boxes->n, work);
    int count = 0;
    for (int i = 0; i < boxes->n; i++) {
        flags[i] = levels[i] < ctx->s->off_sheet * median;
        count += flags[i];
    }
    return count;
}

int hw_crossed_out(hw_ctx *ctx, const hw_det *d, const hw_ids *boxes, uint8_t *flags)
{
    memset(flags, 0, (size_t)boxes->n);
    if (boxes->n < ctx->s->min_group_words)
        return 0;
    hw_arena a = hw_scratch(ctx);
    double *inks = hw_take(&a, (size_t)(boxes->n + 1) * sizeof(double));
    double *bgs = hw_take(&a, (size_t)(boxes->n + 1) * sizeof(double));
    double *shares = hw_take(&a, (size_t)(boxes->n + 1) * sizeof(double));
    double *work = hw_take(&a, (size_t)(2 * boxes->n + 1) * sizeof(double));
    if (a.failed)
        return HW_FAIL;
    /* ink and background of each crop, then the crop cut again for its share of dark pixels */
    for (int i = 0; i < boxes->n; i++) {
        hw_arena b = a;
        uint8_t *px;
        size_t n;
        const int done = stats_crop_in(ctx, &b, d, boxes->id[i], &px, &n);
        if (done)
            return done;
        inks[i] = n ? percentile_bytes(px, n, 5) : 0.0;
        bgs[i] = n ? percentile_bytes(px, n, ctx->s->off_sheet_percentile) : 0.0;
    }
    const double ink = hw_median(inks, boxes->n, work);
    for (int i = 0; i < boxes->n; i++) {
        hw_arena b = a;
        uint8_t *px;
        size_t n;
        const int done = stats_crop_in(ctx, &b, d, boxes->id[i], &px, &n);
        if (done)
            return done;
        if (!n) {
            shares[i] = 0.0;
            continue;
        }
        const double level = bgs[i] - 0.5 * (bgs[i] - ink);
        size_t dark = 0;
        for (size_t j = 0; j < n; j++)
            dark += (double)px[j] < level;
        shares[i] = (double)dark / (double)n;
    }
    const double median = hw_median(shares, boxes->n, work);
    int count = 0;
    for (int i = 0; i < boxes->n; i++) {
        flags[i] = median > 0 && shares[i] >= ctx->s->crossed_out * median;
        count += flags[i];
    }
    return count;
}
#else
static int stats_crop(hw_ctx *ctx, const hw_det *d, int box, hw_stats_crop **out)
{
    if (!ctx->stats) {
        ctx->stats = hw_take(&ctx->search, (size_t)ctx->box_capacity * sizeof(hw_stats_crop));
        if (!ctx->stats)
            return HW_FAIL;
        memset(ctx->stats, 0, (size_t)ctx->box_capacity * sizeof(hw_stats_crop));
    }
    hw_stats_crop *c = &ctx->stats[box];
    if (!c->known) {
        const double margins[3] = {0.0, ctx->s->stats_margin, ctx->s->stats_margin};
        double q[8];
        hw_box_quad(&HW_BOX(ctx, box), margins, q);
        for (int j = 0; j < 4; j++) {
            double x, y;
            hw_to_photo(d, q[2 * j], q[2 * j + 1], &x, &y);
            q[2 * j] = x / ctx->s->stats_reduce;
            q[2 * j + 1] = y / ctx->s->stats_reduce;
        }
        const int done = hw_crop_reduced(ctx, ctx->s->stats_reduce, q, 0, &c->pixels, &c->rows, &c->cols);
        if (done)
            return done;
        c->known = 1;
    }
    *out = c;
    return 0;
}

int hw_stats_background(hw_ctx *ctx, const hw_det *d, int box, double *out)
{
    hw_stats_crop *c = NULL;
    const int done = stats_crop(ctx, d, box, &c);
    if (done)
        return done;
    const size_t n = (size_t)c->rows * c->cols;
    *out = n ? percentile_bytes(c->pixels, n, ctx->s->off_sheet_percentile) : 0.0;
    return 0;
}

static int stats_ink(hw_ctx *ctx, const hw_det *d, int box, double *out)
{
    hw_stats_crop *c = NULL;
    const int done = stats_crop(ctx, d, box, &c);
    if (done)
        return done;
    const size_t n = (size_t)c->rows * c->cols;
    *out = n ? percentile_bytes(c->pixels, n, 5) : 0.0;
    return 0;
}

/* flags (one byte per box) of the boxes off the sheet, their background darker than off_sheet times the median
   background; returns their count or < 0 */
int hw_off_sheet(hw_ctx *ctx, const hw_det *d, const hw_ids *boxes, uint8_t *flags)
{
    hw_arena a = hw_scratch(ctx);
    double *levels = hw_take(&a, (size_t)(boxes->n + 1) * sizeof(double));
    double *work = hw_take(&a, (size_t)(2 * boxes->n + 1) * sizeof(double));
    if (a.failed)
        return HW_FAIL;
    for (int i = 0; i < boxes->n; i++) {
        const int done = hw_stats_background(ctx, d, boxes->id[i], &levels[i]);
        if (done)
            return done;
    }
    const double median = hw_median(levels, boxes->n, work);
    int count = 0;
    for (int i = 0; i < boxes->n; i++) {
        flags[i] = levels[i] < ctx->s->off_sheet * median;
        count += flags[i];
    }
    return count;
}

/* flags of the words scribbled over, their share of dark pixels at least crossed_out times the median share;
   returns their count or < 0 */
int hw_crossed_out(hw_ctx *ctx, const hw_det *d, const hw_ids *boxes, uint8_t *flags)
{
    memset(flags, 0, (size_t)boxes->n);
    if (boxes->n < ctx->s->min_group_words)
        return 0;
    hw_arena a = hw_scratch(ctx);
    double *inks = hw_take(&a, (size_t)(boxes->n + 1) * sizeof(double));
    double *shares = hw_take(&a, (size_t)(boxes->n + 1) * sizeof(double));
    double *work = hw_take(&a, (size_t)(2 * boxes->n + 1) * sizeof(double));
    if (a.failed)
        return HW_FAIL;
    for (int i = 0; i < boxes->n; i++) {
        const int done = stats_ink(ctx, d, boxes->id[i], &inks[i]);
        if (done)
            return done;
    }
    const double ink = hw_median(inks, boxes->n, work);
    for (int i = 0; i < boxes->n; i++) {
        hw_stats_crop *c;
        double bg;
        int done = stats_crop(ctx, d, boxes->id[i], &c);
        if (!done)
            done = hw_stats_background(ctx, d, boxes->id[i], &bg);
        if (done)
            return done;
        const size_t n = (size_t)c->rows * c->cols;
        if (!n) {
            shares[i] = 0.0;
            continue;
        }
        const double level = bg - 0.5 * (bg - ink);
        size_t dark = 0;
        for (size_t j = 0; j < n; j++)
            dark += (double)c->pixels[j] < level;
        shares[i] = (double)dark / (double)n;
    }
    const double median = hw_median(shares, boxes->n, work);
    int count = 0;
    for (int i = 0; i < boxes->n; i++) {
        flags[i] = median > 0 && shares[i] >= ctx->s->crossed_out * median;
        count += flags[i];
    }
    return count;
}

#endif

/* ---------- reach of the ink along a row ---------- */

static double norm_2(double x, double y)   /* np.linalg.norm of a 2-vector */
{
    return __builtin_sqrt(x * x + y * y);
}

/* the strip of the box from a0 to a1 along the text and span heights each side of its center line (bytes,
   rows x cols), cut from the photo reduced so that it is about 2 * span * ink_strip pixels high */
int hw_ink_strip(hw_ctx *ctx, const hw_det *d, int box, double a0, double a1, double span, uint8_t **out,
                     int *rows, int *cols)
{
    hw_obox strip = HW_BOX(ctx, box);
    strip.a0 = a0;
    strip.a1 = a1;
    const double margins[3] = {0.0, span, span};
    double q[8];
    hw_box_quad(&strip, margins, q);
    for (int j = 0; j < 4; j++)
        hw_to_photo(d, q[2 * j], q[2 * j + 1], &q[2 * j], &q[2 * j + 1]);
    const double height = (norm_2(q[6] - q[0], q[7] - q[1]) + norm_2(q[4] - q[2], q[5] - q[3])) / 2;
    long long r = (long long)(height / (2 * span * ctx->s->ink_strip));
    if (r < 1)
        r = 1;
    for (int j = 0; j < 8; j++)
        q[j] = q[j] / (double)r;
    return hw_crop_reduced(ctx, (int)r, q, ctx->fill, out, rows, cols);
}

int hw_recut(hw_ctx *ctx, const hw_crop *c, uint8_t **pixels)
{
    int rows, cols;
    const int done = hw_crop_reduced(ctx, 1, c->quad, c->fill, pixels, &rows, &cols);
    if (done)
        return done;
    return rows == c->h && cols == c->w ? 0 : HW_FAIL;
}

void hw_recut_done(hw_ctx *ctx, const hw_crop *c, uint8_t *pixels)
{
    int w, h;
    hw_crop_size(c->quad, &w, &h);
    hw_give_back(&ctx->search, pixels, (size_t)w * h + 1);
}

int hw_crop_pixels(hw_ctx *ctx, const hw_crop *c, uint8_t **pixels)
{
    if (c->pixels) {
        *pixels = c->pixels;
        return 0;
    }
    return hw_recut(ctx, c, pixels);
}

void hw_crop_pixels_done(hw_ctx *ctx, const hw_crop *c, uint8_t *pixels)
{
    if (!c->pixels && pixels)
        hw_recut_done(ctx, c, pixels);
}

static long long py_ceil(double v)
{
    const long long t = (long long)v;
    return (double)t < v ? t + 1 : t;
}

/* the columns of the strip from a0 to a1 (hw_ink_columns; reference: a0, a1 of the reference part, or NULL for
   the whole strip), per: columns per map unit. 1, 0 if the strip has too little contrast, < 0 on error; the arrays
   in `a` */
static int ink_columns(hw_ctx *ctx, hw_arena *a, const hw_det *d, int box, double a0, double a1,
                       const double *reference, uint8_t **inked, uint8_t **dark, double **middle, int *width,
                       double *per)
{
    const hw_settings *s = ctx->s;
    uint8_t *strip;
    int rows, cols;
    const int done = hw_ink_strip(ctx, d, box, a0, a1, 1.0, &strip, &rows, &cols);
    if (done)
        return done;
    double span = a1 - a0;
    if (1e-6 > span)
        span = 1e-6;
    *per = cols / span;
    const int top = (int)(rows * (0.5 - s->ink_band / 2)), bottom = (int)py_ceil(rows * (0.5 + s->ink_band / 2));
    int c0 = 0, c1 = cols;
    if (reference) {
        const long long r0 = (long long)((reference[0] - a0) * *per), r1 = py_ceil((reference[1] - a0) * *per);
        c0 = r0 > 0 ? (int)r0 : 0;
        c1 = r1 > 1 ? (int)r1 : 1;
    }
    const hw_ink_settings settings = {s->ink_level, s->ink_contrast, s->ink_rule, s->ink_dark,
                                      s->ink_thick, s->ink_edge};
    const size_t size = hw_ink_work_size(rows, cols);
    void *work = hw_take(a, size);
    *inked = hw_take(a, (size_t)cols + 1);
    *dark = hw_take(a, (size_t)cols + 1);
    *middle = hw_take(a, (size_t)(cols + 1) * sizeof(double));
    if (a->failed)
        return HW_FAIL;
    *width = cols;
    const int r = hw_ink_columns(strip, rows, cols, top, bottom, c0, c1, &settings, work, size, *inked, *dark, *middle);
    hw_give_back(&ctx->search, strip, (size_t)rows * cols + 1);   /* read by hw_ink_columns only */
    return r;
}

/* the extent (a0, a1) of the box grown by the ink of its row, within (before, after) and ink_reach heights of its
   ends, strokes followed across gaps of at most gap heights */
int hw_ink_reach(hw_ctx *ctx, const hw_det *d, int box, double before, double after, double gap, double *out)
{
    const hw_settings *s = ctx->s;
    const hw_obox *b = &HW_BOX(ctx, box);
    const double h = b->h, a0 = b->a0, a1 = b->a1;
    out[0] = a0;
    out[1] = a1;
    double lo = a0 - s->ink_reach * h > before ? a0 - s->ink_reach * h : before;
    double hi = a1 + s->ink_reach * h < after ? a1 + s->ink_reach * h : after;
    if (lo >= a0 && hi <= a1)
        return 0;
    if (a0 < lo)
        lo = a0;
    if (a1 > hi)
        hi = a1;
    hw_arena a = hw_scratch(ctx);
    uint8_t *inked, *dark;
    double *middle, per;
    int width;
    const double reference[2] = {a0, a1};
    const int found = ink_columns(ctx, &a, d, box, lo, hi, reference, &inked, &dark, &middle, &width, &per);
    if (found < 0)
        return found;
    if (!found)
        return 0;
    const int i0 = (int)((a0 - lo) * per);
    long long last_col = (long long)((a1 - lo) * per);
    const int i1 = last_col < width - 1 ? (int)last_col : width - 1;
    /* inked columns of the box itself, i0..i1 clipped to the strip */
    int first_own = -1, last_own = -1, owns = 0;
    double *levels = hw_take(&a, (size_t)(width + 1) * sizeof(double));
    double *work = hw_take(&a, (size_t)(2 * width + 2) * sizeof(double));
    if (a.failed)
        return HW_FAIL;
    for (int i = i0 > 0 ? i0 : 0; i <= i1 && i < width; i++)
        if (inked[i]) {
            if (first_own < 0)
                first_own = i;
            last_own = i;
            levels[owns++] = middle[i];
        }
    if (!owns)
        return 0;
    /* strokes of another line lie higher or lower than those of the line */
    const double level = hw_median(levels, owns, work);
    for (int i = 0; i < width; i++) {
        const double m = middle[i] != middle[i] ? 9.0 : middle[i];
        const double dm = m - level;
        inked[i] = inked[i] && (dm < 0 ? -dm : dm) <= s->ink_shift;
    }
    int ends[2];
    hw_follow_strokes(inked, dark, width, first_own, last_own, gap * h * per, ends);
    double n0 = lo + ends[0] / per - 0.25 * h, n1 = lo + (ends[1] + 1) / per + 0.25 * h;
    if (lo > n0)
        n0 = lo;
    if (n1 > hi)
        n1 = hi;
    out[0] = n0 <= a0 - s->ink_min_lead * h ? n0 : a0;
    out[1] = n1 >= a1 + s->ink_min_growth * h ? n1 : a1;
    return 0;
}

/* 1 and (a0, a1) of the longest group of strokes of an empty slot, 0 if none, < 0 on error */
int hw_ink_slot(hw_ctx *ctx, const hw_det *d, int box, double *out)
{
    const hw_obox *b = &HW_BOX(ctx, box);
    hw_arena a = hw_scratch(ctx);
    uint8_t *inked, *dark;
    double *middle, per;
    int width;
    const int found = ink_columns(ctx, &a, d, box, b->a0, b->a1, NULL, &inked, &dark, &middle, &width, &per);
    if (found <= 0)
        return found;
    /* groups of inked columns split where they are more than ink_gap heights apart; the widest (first) one */
    const double split = ctx->s->ink_gap * b->h * per;
    int best0 = -1, best1 = -1, g0 = -1, prev = -1;
    for (int i = 0; i <= width; i++) {
        const int on = i < width && inked[i];
        if (on && g0 >= 0 && (double)(i - prev) > split) {
            if (best0 < 0 || prev - g0 > best1 - best0)
                best0 = g0, best1 = prev;
            g0 = -1;
        }
        if (on) {
            if (g0 < 0)
                g0 = i;
            prev = i;
        }
        if (i == width && g0 >= 0 && (best0 < 0 || prev - g0 > best1 - best0))
            best0 = g0, best1 = prev;
    }
    if (best0 < 0)
        return 0;
    if ((best1 + 1 - best0) / per < ctx->s->ink_min_word * b->h)
        return 0;
    out[0] = b->a0 + best0 / per - 0.25 * b->h;
    out[1] = b->a0 + (best1 + 1) / per + 0.25 * b->h;
    return 1;
}

/* the extent of line b grown by its ink, bounded by the other boxes of its row (hw_row_bounds) */
int hw_ink_line(hw_ctx *ctx, const hw_det *d, int b, const hw_ids *others, double following, double gap, double *out)
{
    double before, after;
    hw_row_bounds(ctx, b, others, following, &before, &after);
    return hw_ink_reach(ctx, d, b, before, after, gap, out);
}

/* every line of the columns extended in place by its ink (hw_ink_line), the ink of the box grown by the length added;
   in a column of at least min_column_lines lines, no start before the median start less ink_align median heights
   (skip: flags by line index in the reading of the columns one after the other, or NULL) */
int hw_ink_extend(hw_ctx *ctx, const hw_det *d, const hw_cols *cols, const hw_ids *others, const uint8_t *skip,
                  double gap)
{
    const hw_settings *s = ctx->s;
    hw_arena *a = &ctx->search;   /* (the scratch is used by ink_line) */
    double *starts = hw_take(a, (size_t)(cols->n + 1) * sizeof(double));
    int total = 0;
    for (int ci = 0; ci < cols->n; ci++)
        total += cols->col[ci].n;
    double *found = hw_take(a, (size_t)(2 * total + 2) * sizeof(double));
    double *v = hw_take(a, (size_t)(total + 1) * sizeof(double)), *work = hw_take(a, (size_t)(2 * total + 2) * sizeof(double));
    if (!starts || !found || !v || !work)
        return HW_FAIL;
    for (int ci = 0; ci < cols->n; ci++) {
        double m = 0;
        for (int i = 0; i < cols->col[ci].n; i++) {
            const double a0 = HW_BOX(ctx, cols->col[ci].id[i]).a0;
            if (!i || a0 < m)
                m = a0;
        }
        starts[ci] = m;
    }
    int k = 0;
    for (int ci = 0; ci < cols->n; ci++) {
        const hw_ids *column = &cols->col[ci];
        double following = __builtin_inf();
        for (int j = 0; j < cols->n; j++)
            if (starts[j] > starts[ci] && starts[j] < following)
                following = starts[j];
        for (int i = 0; i < column->n; i++, k++) {
            const hw_obox *b = &HW_BOX(ctx, column->id[i]);
            if (skip && skip[k]) {
                found[2 * i] = b->a0;
                found[2 * i + 1] = b->a1;
                continue;
            }
            const int done = hw_ink_line(ctx, d, column->id[i], others, following, gap, &found[2 * i]);
            if (done)
                return done;
        }
        if (column->n >= s->min_column_lines) {
            /* the words of a column start together */
            for (int i = 0; i < column->n; i++)
                v[i] = found[2 * i];
            const double m0 = hw_median(v, column->n, work);
            for (int i = 0; i < column->n; i++)
                v[i] = HW_BOX(ctx, column->id[i]).h;
            const double start = m0 - s->ink_align * hw_median(v, column->n, work);
            for (int i = 0; i < column->n; i++) {
                const double a0 = HW_BOX(ctx, column->id[i]).a0;
                const double inner = start < a0 ? start : a0;   /* min(b.a0, start) */
                if (inner > found[2 * i])                        /* max(a0, ...) */
                    found[2 * i] = inner;
            }
        }
        for (int i = 0; i < column->n; i++) {
            hw_obox *b = &HW_BOX(ctx, column->id[i]);
            const double a0 = found[2 * i], a1 = found[2 * i + 1];
            if (b->ink == b->ink)
                b->ink += (b->a0 - a0) + (a1 - b->a1);
            b->a0 = a0;
            b->a1 = a1;
        }
    }
    return 0;
}

