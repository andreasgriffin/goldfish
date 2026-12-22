// Haller-2 Lite full-frame detector and Haller's word-layout engine.
// The Haller native sources are vendored unchanged; this is the Goldfish board adapter.
#ifndef HW_LEAN_SEARCH
#define HW_LEAN_SEARCH
#endif
#ifndef HW_LEAN_RESAMPLE
#define HW_LEAN_RESAMPLE
#endif
#define HW_BOX_CAPACITY 80
#define HW_MAPS_VALUES 4096
#define HW_LINK_Q 8
#define HW_LINE_MEMOS 1
#define HW_DETECTOR_WIDTH 224
#define HW_DETECTOR_HEIGHT 160

#include "page_reader.h"
#include "../../lib/haller/native/hw_read.h"
#include "hw8.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
#include <stddef.h>
#ifdef HALLER_DEBUG
#include <stdio.h>
#define HDBG(...) fprintf(stderr, __VA_ARGS__)
#else
#define HDBG(...) ((void)0)
#endif

extern const hw_settings hw_settings_default;
extern const uint8_t hw8_weights[], hw8_weights_end[];
extern void haller_parallel_bridge(void *, void (*)(void *), void *, void *);

static void wipe(void *p, size_t n) {
    volatile uint8_t *q = (volatile uint8_t *)p;
    while (n--) *q++ = 0;
}

#define DET_W HW_DETECTOR_WIDTH
#define DET_H HW_DETECTOR_HEIGHT
// 224x160 detector pass: 45,312 bytes of network work + 17,067 bytes of
// streaming resampler work for the 240x180 camera preview, plus row/alignment.
#define SCRATCH_BYTES (64u * 1024u)
#define HEIGHT_FACTOR 0.957
static const double BOX_MARGINS[3] = {0.15, 0.5, 0.5}; // a little room for faint first/last strokes

static hw8_detector detector;
static bool detector_opened;
static uint8_t memo_buffer[512] __attribute__((aligned(16)));
static char page_diagnostic[48];
static void page_diag(const char *s) { snprintf(page_diagnostic, sizeof(page_diagnostic), "%s", s); }
const char *page_find_diagnostic(void) { return page_diagnostic; }

static void haller_parallel(void *, void (*job)(void *), void *a, void *b) {
    haller_parallel_bridge(NULL, job, a, b);
}

#ifdef HALLER_DEBUG
static void haller_stage(void *arg, const char *name, int done, int total) {
    const hw_ctx *ctx = (const hw_ctx *)arg;
    HDBG("HALLER stage=%s %d/%d search_left=%u\n", name, done, total,
         ctx ? (unsigned)ctx->search.left : 0);
}
#endif

static bool open_detector() {
    if (detector_opened) return true;
    const size_t n = (size_t)(hw8_weights_end - hw8_weights);
    if (hw8_open(hw8_weights, n, &detector, NULL) != HW8_OK) return false;
    hw8_set_parallel(haller_parallel, NULL);
    detector_opened = true;
    return true;
}

static int round_half_even(double x) {
    const double lo = floor(x);
    const double f = x - lo;
    if (f > 0.5 || (f == 0.5 && (((long long)lo) & 1))) return (int)lo + 1;
    return (int)lo;
}

static size_t align8_size(size_t n) { return (n + 7) & ~(size_t)7; }

// The board's 240x180 camera fits in the 64 KiB floor. Native page fixtures
// can be larger, so size the same streaming-resampler + detector arena for
// their input instead of failing halfway through detection.
static size_t scratch_required(int pw, int ph) {
    const double s0 = DET_W * ph < DET_H * pw ? (double)DET_W / pw : (double)DET_H / ph;
    const double s1 = DET_H * ph < DET_W * pw ? (double)DET_H / pw : (double)DET_W / ph;
    const bool turn = s1 > s0;
    const int width = turn ? DET_H : DET_W;
    const int height = turn ? DET_W : DET_H;
    const double sw = (double)width / pw, sh = (double)height / ph;
    const double scale = sw < sh ? sw : sh;
    int rw = round_half_even(pw * scale), rh = round_half_even(ph * scale);
    if (rw < 1) rw = 1;
    if (rh < 1) rh = 1;
    const size_t network = hw8_detector_work_size(&detector, height, width, NULL);
    const size_t resample = hw_resample_stream_size(pw, ph, rw, rh, 0);
    if (!network || !resample) return 0;
    return align8_size(resample + 8) + align8_size((size_t)rw) + align8_size(network + 8) + 16;
}

typedef struct InputRows {
    hw_resample_stream resampler;
    int h, ox, oy, width, fill;
} InputRows;

typedef struct MapSink {
    hw_maps *maps;
    int width;
} MapSink;

typedef struct RunContext {
    InputRows input;
    MapSink sink;
} RunContext;

static int median_of_counts(const size_t *count, size_t n) {
    const size_t k = (n - 1) / 2;
    int lo = -1, hi = -1;
    size_t seen = 0;
    for (int v = 0; v < 256; v++) {
        seen += count[v];
        if (lo < 0 && seen > k) lo = v;
        if (hi < 0 && seen > k + 1) { hi = v; break; }
    }
    return n % 2 ? lo : (int)(((double)lo + (double)hi) / 2.0);
}

static int detector_rows(void *arg, int pass, int y, int n, uint8_t *dst) {
    (void)pass;
    RunContext *run = (RunContext *)arg;
    InputRows *r = &run->input;
    for (int k = 0; k < n; k++) {
        uint8_t *row = dst + (size_t)k * r->width;
        const int yy = y + k - r->oy;
        memset(row, r->fill, (size_t)r->width);
        if (yy >= 0 && yy < r->h &&
            hw_resample_stream_row(&r->resampler, yy, row + r->ox))
            return -1;
    }
    return 0;
}

static void detector_map(void *arg, int row, int channel, const float *values) {
    const RunContext *run = (const RunContext *)arg;
    const MapSink *s = &run->sink;
    if (channel == 7) {
        float scaled[DET_W / 2];
#ifdef HALLER_DEBUG
        if (row == 0) {
            float lo = INFINITY, hi = -INFINITY;
            int bad = 0;
            for (int x = 0; x < s->width; x++) {
                if (!isfinite(values[x])) bad++;
                if (values[x] < lo) lo = values[x];
                if (values[x] > hi) hi = values[x];
            }
            HDBG("HALLER height logits: min=%g max=%g nonfinite=%d first=%g\n", lo, hi, bad, values[0]);
        }
#endif
        for (int x = 0; x < s->width; x++) scaled[x] = values[x] * (float)HEIGHT_FACTOR;
        hw_maps_row(s->maps, row, channel, scaled);
    } else {
        hw_maps_row(s->maps, row, channel, values);
    }
}

static bool detect(hw_ctx *ctx, const int *region, void *work, size_t work_size, hw_det **out) {
    const int x0 = region ? region[0] : 0;
    const int y0 = region ? region[1] : 0;
    const int x1 = region ? region[2] : ctx->pw;
    const int y1 = region ? region[3] : ctx->ph;
    const int pw = x1 - x0, ph = y1 - y0;
    if (pw < 8 || ph < 8) { page_diag("Detect region too small"); return false; }

    const double s0 = DET_W * ph < DET_H * pw ? (double)DET_W / pw : (double)DET_H / ph;
    const double s1 = DET_H * ph < DET_W * pw ? (double)DET_H / pw : (double)DET_W / ph;
    const bool turn = s1 > s0;
    const int width = turn ? DET_H : DET_W;
    const int height = turn ? DET_W : DET_H;
    const double sw = (double)width / pw, sh = (double)height / ph;
    const double scale = sw < sh ? sw : sh;
    int rw = round_half_even(pw * scale), rh = round_half_even(ph * scale);
    if (rw < 1) rw = 1;
    if (rh < 1) rh = 1;
    const int ox = (width - rw) / 2, oy = (height - rh) / 2;
    const int mh = height / 2, mw = width / 2;

    const size_t need = hw8_detector_work_size(&detector, height, width, NULL);
    if (!need) { page_diag("Detector work size zero"); HDBG("HALLER detect: no network work size\n"); return false; }

    hw_arena arena = hw_arena_of(work, work_size);
    const size_t rs_size = hw_resample_stream_size(pw, ph, rw, rh, 0);
    void *rs_work = hw_take(&arena, rs_size + 8);
    uint8_t *line = (uint8_t *)hw_take(&arena, (size_t)rw);
    void *detector_work = hw_take(&arena, need + 8);
    if (arena.failed || !rs_work || !line || !detector_work) {
        snprintf(page_diagnostic, sizeof(page_diagnostic), "Scratch short %u/%u", (unsigned)work_size, (unsigned)(rs_size + need));
        HDBG("HALLER detect: scratch short size=%u need=%u resample=%u\n", (unsigned)work_size, (unsigned)need, (unsigned)rs_size);
        return false;
    }

    InputRows rows;
    memset(&rows, 0, sizeof(rows));
    if (hw_resample_stream_init(&rows.resampler, ctx->photo + (size_t)y0 * ctx->pw + x0,
                                pw, ph, ctx->pw, rw, rh, 0, rs_work)) {
        page_diag("Resampler init failed");
        HDBG("HALLER detect: resampler init failed\n");
        return false;
    }
    size_t count[256] = {0};
    for (int y = 0; y < rh; y++) {
        if (hw_resample_stream_row(&rows.resampler, y, line)) { page_diag("Resampler row failed"); HDBG("HALLER detect: resampler row failed\n"); return false; }
        for (int x = 0; x < rw; x++) count[line[x]]++;
    }
    rows.h = rh;
    rows.ox = ox;
    rows.oy = oy;
    rows.width = width;
    rows.fill = median_of_counts(count, (size_t)rw * rh);

    hw_maps *maps = hw_maps_new(&ctx->search, ctx, mh, mw, HW_MAPS_CAPACITY(mh, mw));
    if (!maps) { snprintf(page_diagnostic, sizeof(page_diagnostic), "Map memory %u/%u", (unsigned)(ctx->search_size - ctx->search.left), (unsigned)ctx->search_size); HDBG("HALLER detect: map arena exhausted used=%u size=%u\n", (unsigned)ctx->search.left, (unsigned)ctx->search_size); return false; }

    MapSink sink = {maps, mw};
    RunContext run = {rows, sink};
    const int run_status = hw8_detector_run(&detector, height, width, detector_rows, detector_map,
                         &run, detector_work, need);
    if (run_status != HW8_OK) { snprintf(page_diagnostic, sizeof(page_diagnostic), "Network error %d", run_status); HDBG("HALLER detect: network run=%d\n", run_status); return false; }
    if (maps->overflow) { page_diag("Map values overflow"); HDBG("HALLER detect: map values overflow\n"); return false; }
    hw_maps_done(&ctx->search, maps);

    hw_det *d = (hw_det *)hw_take(&ctx->search, sizeof(hw_det));
    if (!d) { page_diag("No detector struct memory"); HDBG("HALLER detect: no room for det struct\n"); return false; }
    memset(d, 0, sizeof(*d));
    d->maps = maps;
    d->mh = mh;
    d->mw = mw;
    d->s = scale;
    d->ox = ox;
    d->oy = oy;
    d->x0 = x0;
    d->y0 = y0;
    const int on[4] = {y0 <= 0, y1 >= ctx->ph, x0 <= 0, x1 >= ctx->pw};
    const double at[4] = {-oy / 2.0, (oy + rh) / 2.0, -ox / 2.0, (ox + rw) / 2.0};
    for (int k = 0; k < 4; k++)
        if (on[k]) {
            d->frame_side[d->frames] = k;
            d->frame_at[d->frames++] = at[k];
        }
    if (hw_det_decode(ctx, d)) { page_diag("Detector decode failed"); HDBG("HALLER detect: decode failed\n"); return false; }
    if (d->words.n > 0) {
        const hw_obox *b = &HW_BOX(ctx, d->words.id[0]);
        HDBG("HALLER raw word box: id=%d ux=%g uy=%g h=%g a0=%g a1=%g c=%g k=%g\n",
             d->words.id[0], b->ux, b->uy, b->h, b->a0, b->a1, b->c, b->k);
    }

    // Goldfish uses Haller's word geometry and its own BIP39 reader, not the
    // optional fingerprint/code line recognizers. Mark this Haller-2 detector
    // as reassigned for the layout engine while leaving those line maps empty.
    d->reassigned = true;
    ctx->det = d;
    *out = d;
    return true;
}

typedef struct Extent {
    double xmin, xmax, ymin, ymax;
    int points;
} Extent;

static void add_extent(Extent *e, const hw_det *d, double u, double v) {
    double x, y;
    hw_to_photo(d, u, v, &x, &y);
    if (!e->points || x < e->xmin) e->xmin = x;
    if (!e->points || x > e->xmax) e->xmax = x;
    if (!e->points || y < e->ymin) e->ymin = y;
    if (!e->points || y > e->ymax) e->ymax = y;
    e->points++;
}

static bool document_region(hw_ctx *ctx, const hw_det *d, int region[4]) {
    const double *margins = BOX_MARGINS;
    double q[8];
    Extent e = {0, 0, 0, 0, 0};
    for (int i = 0; i < d->words.n; i++) {
        const hw_obox *b = &HW_BOX(ctx, d->words.id[i]);
        if (b->score <= 0) continue;
        hw_box_quad(b, margins, q);
        for (int j = 0; j < 4; j++) add_extent(&e, d, q[2 * j], q[2 * j + 1]);
    }
    for (int k = 0; k < d->cards; k++) {
        const int begin = k ? d->card_ends[k - 1] : 0;
        const int end = d->card_ends[k];
        if (end <= begin) continue;
        intptr_t xmin = 0, xmax = 0, ymin = 0, ymax = 0;
        for (int i = begin; i < end; i++) {
            const intptr_t y = d->card_pixels[2 * (size_t)i];
            const intptr_t x = d->card_pixels[2 * (size_t)i + 1];
            if (i == begin || x < xmin) xmin = x;
            if (i == begin || x > xmax) xmax = x;
            if (i == begin || y < ymin) ymin = y;
            if (i == begin || y > ymax) ymax = y;
        }
        add_extent(&e, d, (double)xmin, (double)ymin);
        add_extent(&e, d, (double)(xmax + 1), (double)(ymax + 1));
    }
    // A card detection is itself a useful page ROI. If the page is small
    // in the camera view, zoom into that Haller card before requiring enough
    // word boxes to define the region.
    if (e.points < 4 * ctx->s->min_group_words && !d->cards) return false;

    if (d->reassigned) {
        for (int i = 0; i < d->numbers.n; i++) {
            const hw_obox *b = &HW_BOX(ctx, d->numbers.id[i]);
            if (b->score <= 0) continue;
            hw_box_quad(b, margins, q);
            for (int j = 0; j < 4; j++) add_extent(&e, d, q[2 * j], q[2 * j + 1]);
        }
        for (int r = HW_LINE_FINGERPRINT; r <= HW_LINE_CODE; r++)
            for (int i = 0; i < d->lines[r].n; i++) {
                hw_box_quad(&HW_BOX(ctx, d->lines[r].id[i]), margins, q);
                for (int j = 0; j < 4; j++) add_extent(&e, d, q[2 * j], q[2 * j + 1]);
            }
    }

    const double mx = ctx->s->zoom_margin * (e.xmax - e.xmin);
    const double my = ctx->s->zoom_margin * (e.ymax - e.ymin);
    long long x0 = (long long)(e.xmin - mx), x1 = (long long)(e.xmax + mx) + 1;
    long long y0 = (long long)(e.ymin - my), y1 = (long long)(e.ymax + my) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > ctx->pw) x1 = ctx->pw;
    if (y1 > ctx->ph) y1 = ctx->ph;
    if ((double)((x1 - x0) * (y1 - y0)) >= ctx->s->zoom_share * ctx->pw * ctx->ph ||
        x1 - x0 < 8 || y1 - y0 < 8)
        return false;
    region[0] = (int)x0;
    region[1] = (int)y0;
    region[2] = (int)x1;
    region[3] = (int)y1;
    return true;
}

static bool page_from_layout(const hw_layout *layout, int w, int h, Page *page);

// Use Haller's own column grouping and candidate reading orders without invoking
// its full seed reader: Goldfish performs BIP39 recognition and review itself.
static bool page_from_haller_layout(hw_ctx *ctx, const hw_det *d, int w, int h, Page *page) {
    hw_cols columns = {0};
    const int grouped = hw_word_columns(ctx, &d->words, &columns);
    HDBG("HALLER columns status=%d columns=%d words=%d search_left=%u\n",
         grouped, columns.n, grouped > 0 ? hw_word_count(&columns) : d->words.n,
         (unsigned)ctx->search.left);
    if (grouped <= 0 || !columns.col || columns.n <= 0) { snprintf(page_diagnostic, sizeof(page_diagnostic), "Columns %d boxes %d", grouped, d->words.n); return false; }

    const int count = hw_word_count(&columns);
    if (count <= 0 || count > PAGE_MAX_WORDS || count > HW_BOX_CAPACITY) { snprintf(page_diagnostic, sizeof(page_diagnostic), "Word count %d", count); return false; }

    hw_layout layout = {0};
    layout.count = count;
    const int order_status = hw_candidate_orders(ctx, &columns, &layout.orders);
    if (order_status || layout.orders.n <= 0 || layout.orders.count != count) { snprintf(page_diagnostic, sizeof(page_diagnostic), "Order %d n%d c%d", order_status, layout.orders.n, layout.orders.count); return false; }

    layout.quads = (double *)hw_take(&ctx->search, (size_t)count * 8 * sizeof(double));
    layout.doubtful = (uint8_t *)hw_take(&ctx->search, (size_t)count);
    if (!layout.quads || !layout.doubtful) { page_diag("Layout memory"); return false; }
    memset(layout.doubtful, 0, (size_t)count);

    int at = 0;
    for (int c = 0; c < columns.n; c++) {
        for (int j = 0; j < columns.col[c].n; j++) {
            const int id = columns.col[c].id[j];
            if (id < 0 || id >= ctx->nboxes || at >= count) { page_diag("Bad box index"); return false; }
            double *q = layout.quads + (size_t)at++ * 8;
            hw_box_quad(&HW_BOX(ctx, id), BOX_MARGINS, q);
            for (int k = 0; k < 4; k++)
                hw_to_photo(d, q[2 * k], q[2 * k + 1], &q[2 * k], &q[2 * k + 1]);
        }
    }
    if (at != count) { page_diag("Box count mismatch"); return false; }

    HDBG("HALLER candidate orders=%d words=%d; selecting Haller's primary order\n",
         layout.orders.n, count);
    return page_from_layout(&layout, w, h, page);
}

static bool page_from_layout(const hw_layout *layout, int w, int h, Page *page) {
    if (!layout || layout->count <= 0 || layout->count > PAGE_MAX_WORDS || !layout->quads ||
        !layout->orders.order || layout->orders.n <= 0 || layout->orders.count != layout->count) { page_diag("Invalid layout"); return false; }
    const int count = layout->count;
    const int32_t *order = layout->orders.order[0];
    double dx_sum = 0, dy_sum = 0;
    for (int k = 0; k < count; k++) {
        const int idx = order[k];
        if (idx < 0 || idx >= count) { page_diag("Bad order index"); return false; }
        const double *q = layout->quads + (size_t)idx * 8;  // first Haller crop variant, already in photo pixels
        const double dx = (q[2] - q[0]) + (q[4] - q[6]);
        const double dy = (q[3] - q[1]) + (q[5] - q[7]);
        const double len = sqrt(dx * dx + dy * dy);
        if (len > 0) dx_sum += dx / len, dy_sum += dy / len;
    }
    const double angle = atan2(dy_sum, dx_sum), c = cos(angle), s = sin(angle);
    page->w = w;
    page->h = h;
    page->cos_a = (float)c;
    page->sin_a = (float)s;
    page->n = count;
    for (int k = 0; k < count; k++) {
        const int idx = order[k];
        const double *q = layout->quads + (size_t)idx * 8;
        double u0 = 1e30, u1 = -1e30, v0 = 1e30, v1 = -1e30;
        for (int j = 0; j < 4; j++) {
            const double x = q[2 * j], y = q[2 * j + 1];
            const double u = x * c + y * s, v = -x * s + y * c;
            if (u < u0) u0 = u;
            if (u > u1) u1 = u;
            if (v < v0) v0 = v;
            if (v > v1) v1 = v;
        }
        if (u1 <= u0 || v1 <= v0) { page_diag("Invalid word geometry"); return false; }
        PageWord *p = &page->words[k];
        memset(p, 0, sizeof(*p));
        p->u0 = (float)u0;
        p->u1 = (float)u1;
        p->v0 = (float)v0;
        p->v1 = (float)v1;
        p->u_text = p->u0;
        p->column = 0;  // Haller's orders are already flattened into reading order.
        p->guessed = layout->doubtful && layout->doubtful[idx];
    }
    return true;
}

// Haller's top-level layout search uses the same detected boxes already produced
// by the board's streaming int8 detector. Number/fingerprint OCR is disabled;
// Goldfish's Haller-2 Lite reader handles each resulting word strip.

bool page_find_with_workspace(const uint8_t *gray, int w, int h, void *search, size_t search_size, Page *page) {
    page_diag("Starting");
    if (page) memset(page, 0, sizeof(*page));
    if (!gray || !page || w < 8 || h < 8 || !search || search_size < 20 * 1024) { page_diag("Invalid input/workspace"); return false; }
    HDBG("HALLER page input=%dx%d search=%u\n", w, h, (unsigned)search_size);
    if (!open_detector()) {
        page_diag("Detector weights failed");
        wipe(search, search_size);
        return false;
    }

    // Use the measured requirement, not a rounded 64 KiB floor. At 240x180
    // the streaming resampler + network work is about 62.4 KiB; reclaiming
    // the unused tail gives the Haller map arena another ~3 KiB.
    size_t scratch_size = scratch_required(w, h);
    if (!scratch_size) {
        page_diag("Scratch sizing failed");
        wipe(search, search_size);
        return false;
    }
    // The board lends the camera's 86,400-byte frame buffer as disposable
    // workspace. The original still has already been copied to preview_buf,
    // so split that buffer into Haller's search arena and detector scratch.
    // This avoids both a 64 KiB heap allocation and a 64 KiB static-RAM cost.
    uint8_t *aligned_search = (uint8_t *)(((uintptr_t)search + 7) & ~(uintptr_t)7);
    const size_t offset = (size_t)(aligned_search - (uint8_t *)search);
    size_t usable_search = search_size > offset ? search_size - offset : 0;
    const bool shared_workspace = usable_search >= scratch_size + 20 * 1024;
    void *scratch = NULL;
    bool allocated_scratch = false;
    if (shared_workspace) {
        usable_search -= scratch_size;
        scratch = aligned_search + usable_search;
        memset(scratch, 0, scratch_size);
    } else {
        scratch = malloc(scratch_size);
        allocated_scratch = true;
    }
    if (!scratch) {
        page_diag("Scratch allocation failed");
        wipe(search, search_size);
        return false;
    }
    bool ok = false;

    hw_settings settings = hw_settings_default;
    settings.fingerprint_crops_count = 0;
    settings.check_code = 0;
    hw_engine engine = {0};
    engine.classes = 38;
    engine.words = 2048;
    engine.channels[HW_CH_WORD] = 0;
    engine.channels[HW_CH_NUMBER] = -1;
    engine.channels[HW_CH_CARD] = 2;
    engine.channels[HW_CH_HEIGHT] = 7;
    engine.channels[HW_CH_CARD_KERNEL] = 8;
    engine.channels[HW_CH_LINK] = -1;
    // Goldfish reviews BIP39 words itself; it does not use Haller's optional
    // fingerprint, Word Check Code, or other-text recognizers. The detector
    // adapter marks its Haller-2 output as reassigned after decoding.
    engine.channels[HW_CH_FINGERPRINT] = -1;
    engine.channels[HW_CH_CODE] = -1;
    engine.channels[HW_CH_OTHER_TEXT] = -1;
    engine.height_factor = 1.0;
    static hw_network layout_net = {0};
    layout_net.classes = 38;
    engine.net = &layout_net;
    engine.word = (hw_word_settings){HW_INPUT_HEIGHT, 256, 64, 3.0, 1.6};
    engine.beam = 30.0f;

    wipe(memo_buffer, sizeof(memo_buffer));
    hw_ctx ctx = {0};
    if (usable_search < 20 * 1024 ||
        hw_ctx_init(&ctx, &settings, &engine, memo_buffer, sizeof(memo_buffer),
                    aligned_search, usable_search, scratch, scratch_size)) { page_diag("Haller context init"); goto done; }
#ifdef HALLER_DEBUG
    hw_ctx_callbacks(&ctx, NULL, haller_stage, &ctx);
#endif
    if (hw_ctx_photo(&ctx, gray, w, h)) { page_diag("Photo preprocessing"); goto done; }

    hw_det *d = NULL;
    if (!detect(&ctx, NULL, scratch, scratch_size, &d)) { HDBG("HALLER full detect failed: %s\n", page_diagnostic); goto done; }
    HDBG("HALLER full: word_boxes=%d cards=%d numbers=%d all_boxes=%d reassigned=%d search_left=%u\n",
          d->words.n, d->cards, d->numbers.n, ctx.nboxes, d->reassigned, (unsigned)ctx.search.left);
    int region[4];
    if (document_region(&ctx, d, region)) {
        HDBG("HALLER doc ROI=%d,%d-%d,%d\n", region[0], region[1], region[2], region[3]);
        // Haller's own two-stage flow: first locate the document in the full
        // photo, then run the detector again on that region at higher scale.
        if (hw_ctx_photo(&ctx, gray, w, h) || !detect(&ctx, region, scratch, scratch_size, &d)) {
            HDBG("HALLER doc detect failed: %s; retry full\n", page_diagnostic);
            if (hw_ctx_photo(&ctx, gray, w, h) || !detect(&ctx, NULL, scratch, scratch_size, &d))
                goto done;
        }
        HDBG("HALLER doc: word_boxes=%d cards=%d numbers=%d all_boxes=%d\n", d->words.n, d->cards, d->numbers.n, ctx.nboxes);
    } else {
        HDBG("HALLER no doc ROI\n");
    }
    ctx.det = d;

    // Haller's layout primitives group its detections into valid seed columns
    // and produce plausible reading orders. Do not call hw_find_words: that
    // top-level function also runs Haller's separate seed reader, while
    // Goldfish deliberately uses Haller-2 Lite + its own BIP39 review.
    ok = page_from_haller_layout(&ctx, d, w, h, page);
    if (!ok) {
        // Raw detector boxes are not words until Haller validates their count
        // and grouping. Reject marks and incomplete layouts.
        HDBG("HALLER layout rejected page; no raw-box fallback\\n");
        goto done;
    }

    // Haller's grouping and primary candidate order are the sole source of
    // word segmentation and reading order. Document refinement above is
    // derived from detections on the complete camera image.

done:
    if (ok) page_diag("OK");
    else if (!page_diagnostic[0] || !strcmp(page_diagnostic, "Starting")) page_diag("Layout rejected");
    HDBG("HALLER page result=%d words=%d\n", ok, ok ? page->n : 0);
    if (!ok) memset(page, 0, sizeof(*page));
    wipe(&ctx, sizeof(ctx));
    wipe(memo_buffer, sizeof(memo_buffer));
    wipe(scratch, scratch_size);
    if (allocated_scratch) free(scratch);
    wipe(search, search_size);
    return ok;
}

bool page_find(const uint8_t *gray, int w, int h, Page *page) {
    const size_t n = 96 * 1024;
    void *search = malloc(n);
    if (!search) {
        if (page) memset(page, 0, sizeof(*page));
        return false;
    }
    const bool ok = page_find_with_workspace(gray, w, h, search, n, page);
    wipe(search, n);
    free(search);
    return ok;
}
