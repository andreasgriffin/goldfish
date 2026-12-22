/*
 * Search of the words on the photo with a detector of reassigned channels: documents, layout, lines of the
 * fingerprint and the code, numbers read, and the resulting hw_layout.
 */
#include "hw_read.h"

/* ---------- helpers ---------- */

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

static void not_found(hw_not_found *nf, const char *message, int at_edge, int line_count, int card, int small)
{
    memset(nf, 0, sizeof *nf);
    size_t n = strlen(message);
    if (n > sizeof nf->message - 1)
        n = sizeof nf->message - 1;
    memcpy(nf->message, message, n);
    nf->at_edge = at_edge;
    nf->line_count = line_count;
    nf->card = card;
    nf->small = small;
}

static void lines_found(hw_not_found *nf, int count, int at_edge, int card)
{
    char m[48];
    int n = 0, v = count < 0 ? 0 : count;
    char digits[12];
    do digits[n++] = (char)('0' + v % 10); while ((v /= 10) && n < 11);
    int at = 0;
    while (n)
        m[at++] = digits[--n];
    memcpy(m + at, " lines found", 13);
    not_found(nf, m, at_edge, count, card, 0);
}

enum { FOUND = 1, NOT_FOUND = 0 };   /* results of the steps of the search; < 0: error */

static int ids_append(hw_ids *v, int id)
{
    v->id[v->n++] = id;
    return 0;
}

static hw_ids ids_copy(hw_ctx *ctx, const hw_ids *src, int extra)
{
    hw_ids v = hw_ids_take(ctx, src->n + extra);
    if (v.n >= 0) {
        memcpy(v.id, src->id, (size_t)src->n * sizeof(int32_t));
        v.n = src->n;
    }
    return v;
}

static int contains(const hw_ids *v, int id)
{
    for (int i = 0; i < v->n; i++)
        if (v->id[i] == id)
            return 1;
    return 0;
}

/* the word boxes of a positive score */
static hw_ids found_words(hw_ctx *ctx, const hw_det *d)
{
    hw_ids v = hw_ids_take(ctx, d->words.n);
    if (v.n >= 0)
        for (int i = 0; i < d->words.n; i++)
            if (HW_BOX(ctx, d->words.id[i]).score > 0)
                v.id[v.n++] = d->words.id[i];
    return v;
}

static int card_of(const hw_ctx *ctx, const hw_det *d, double x, double y)
{
    return hw_det_card_of(d, x, y, ctx->s->kernel_shrink);
}

static hw_ids flatten(hw_ctx *ctx, const hw_cols *c)
{
    hw_ids v = hw_ids_take(ctx, hw_word_count(c));
    if (v.n >= 0)
        for (int i = 0; i < c->n; i++)
            for (int j = 0; j < c->col[i].n; j++)
                v.id[v.n++] = c->col[i].id[j];
    return v;
}

/* ---------- the detection: words too small, sides of a card cut by the frame, points on a card ---------- */

#ifdef HW_LEAN_SEARCH
static int too_small(hw_ctx *ctx, const hw_det *d)
{
    (void)ctx;
    return d->too_small;
}

int hw_det_too_small(hw_ctx *ctx, const hw_det *d)
#else
static int too_small(hw_ctx *ctx, const hw_det *d)
#endif
{
    const hw_settings *s = ctx->s;
    const hw_maps *mp = d->maps;
    size_t m = 0;
    for (int y = 0; y < d->mh; y++)
        for (int x = 0; x < d->mw; x++)
            m += (size_t)hw_maps_bit(mp, HW_MS_SMALL, y, x);
    if ((double)m < s->small_pixels)
        return 0;
    /* the heights where the word probability reaches small_word_probability */
    hw_arena a = hw_scratch(ctx);
    float *h = hw_take(&a, (m + 1) * sizeof(float)), *work = hw_take(&a, (m + 1) * sizeof(float));
    if (a.failed)
        return HW_FAIL;
    size_t k = 0;
    for (int y = 0; y < d->mh; y++)
        for (int x = 0; x < d->mw; x++)
            if (hw_maps_bit(mp, HW_MS_SMALL, y, x))
                h[k++] = hw_maps_value(mp, HW_MV_HEIGHT, y, x);
    float median;
    if (hw_median_f_np(h, m, work, &median))
        return 0;
    return (double)median * s->height_scale < s->small_height;
}

/* the sides of the photo (indices of frame) touched by the card; returns their count */
static int cut_sides(hw_ctx *ctx, const hw_det *d, int card, int *sides)
{
#ifdef HW_LEAN_SEARCH
    const hw_run *p = d->card_runs + (card ? d->card_ends[card - 1] : 0);
    const int np = d->card_ends[card] - (card ? d->card_ends[card - 1] : 0);
    intptr_t ymin = p[0].y, ymax = p[0].y, xmin = p[0].x0, xmax = p[0].x1;
    for (int i = 1; i < np; i++) {
        if (p[i].y < ymin) ymin = p[i].y;
        if (p[i].y > ymax) ymax = p[i].y;
        if (p[i].x0 < xmin) xmin = p[i].x0;
        if (p[i].x1 > xmax) xmax = p[i].x1;
    }
#else
    const hw_px *p = d->card_pixels + 2 * (size_t)(card ? d->card_ends[card - 1] : 0);
    const int np = d->card_ends[card] - (card ? d->card_ends[card - 1] : 0);
    intptr_t ymin = p[0], ymax = p[0], xmin = p[1], xmax = p[1];
    for (int i = 1; i < np; i++) {
        if (p[2 * i] < ymin) ymin = p[2 * i];
        if (p[2 * i] > ymax) ymax = p[2 * i];
        if (p[2 * i + 1] < xmin) xmin = p[2 * i + 1];
        if (p[2 * i + 1] > xmax) xmax = p[2 * i + 1];
    }
#endif
    /* the component of the card area holding this card kernel and no other */
    hw_arena a = hw_scratch(ctx);
    hw_px *px;
    int32_t *ends;
    const int count = hw_maps_components(d->maps, HW_MS_CARD, 1, &a, &a, &px, &ends);
    if (count < 0)
        return HW_FAIL;
    for (int k = 0; k < count; k++) {
        int only = 1, any = 0;
        const int b = k ? ends[k - 1] : 0;
        for (int i = b; i < ends[k] && only; i++) {
            const int l = hw_card_label(d, (int)px[2 * (size_t)i], (int)px[2 * (size_t)i + 1]);
            if (l && l != card + 1)
                only = 0;
            if (l == card + 1)
                any = 1;
        }
        if (only && any) {
            for (int i = b; i < ends[k]; i++) {
                const intptr_t y = px[2 * (size_t)i], x = px[2 * (size_t)i + 1];
                if (y < ymin) ymin = y;
                if (y > ymax) ymax = y;
                if (x < xmin) xmin = x;
                if (x > xmax) xmax = x;
            }
            break;
        }
    }
    const double extent[4] = {(double)-ymin, (double)(ymax + 1), (double)-xmin, (double)(xmax + 1)};
    int m = 0;
    for (int f = 0; f < d->frames; f++)
        if (extent[d->frame_side[f]] >= d->frame_at[f] - 1)
            sides[m++] = f;
    return m;
}

static int on_card(const hw_ctx *ctx, const hw_det *d, double x, double y, int card)
{
    if (card_of(ctx, d, x, y) == card)
        return 1;
    const int xi = (int)x, yi = (int)y;
    return 0 <= yi && yi < d->mh && 0 <= xi && xi < d->mw && hw_maps_bit(d->maps, HW_MS_CARD, yi, xi)
           && (card_of(ctx, d, x, y) == card || card_of(ctx, d, x, y) == -1);
}

/* ---------- documents: the word boxes and the numbers of each card, cards in order of first appearance ---------- */

#define MAX_DOCS 64

typedef struct {
    int n;
    int key[MAX_DOCS];
    hw_ids words[MAX_DOCS];
    int nkeys;                    /* numbers: their own list of cards */
    int nkey[MAX_DOCS];
    hw_ids numbers[MAX_DOCS];
} documents;

static int doc_index(const documents *docs, int key)
{
    for (int i = 0; i < docs->n; i++)
        if (docs->key[i] == key)
            return i;
    return -1;
}

static int number_index(const documents *docs, int key)
{
    for (int i = 0; i < docs->nkeys; i++)
        if (docs->nkey[i] == key)
            return i;
    return -1;
}

static int make_documents(hw_ctx *ctx, const hw_det *d, int merged, documents *docs)
{
    const hw_settings *s = ctx->s;
    memset(docs, 0, sizeof *docs);
    for (int i = 0; i < d->words.n; i++) {
        const int b = d->words.id[i];
        if (!(HW_BOX(ctx, b).score > 0))
            continue;
        double x, y;
        hw_box_center(&HW_BOX(ctx, b), &x, &y);
        const int g = card_of(ctx, d, x, y);
        int k = doc_index(docs, g);
        if (k < 0) {
            if (docs->n >= MAX_DOCS)
                return HW_FAIL;
            k = docs->n++;
            docs->key[k] = g;
            if ((docs->words[k] = hw_ids_take(ctx, d->words.n + 1)).n < 0)
                return HW_FAIL;
        }
        ids_append(&docs->words[k], b);
    }
    /* card kernels holding fewer than min_group_words words (or any, merged): their words are free */
    int stray[MAX_DOCS], ns = 0;
    for (int k = 0; k < docs->n; k++)
        if (docs->key[k] >= 0 && (docs->words[k].n < s->min_group_words || merged))
            stray[ns++] = docs->key[k];
    for (int t = 0; t < ns; t++) {
        int k = doc_index(docs, stray[t]);
        const hw_ids moved = docs->words[k];
        for (int j = k; j + 1 < docs->n; j++)
            docs->key[j] = docs->key[j + 1], docs->words[j] = docs->words[j + 1];
        docs->n--;
        int f = doc_index(docs, -1);
        if (f < 0) {
            f = docs->n++;
            docs->key[f] = -1;
            if ((docs->words[f] = hw_ids_take(ctx, d->words.n + 1)).n < 0)
                return HW_FAIL;
        }
        for (int j = 0; j < moved.n; j++)
            ids_append(&docs->words[f], moved.id[j]);
    }
    for (int i = 0; i < d->numbers.n; i++) {
        const int b = d->numbers.id[i];
        double x, y;
        hw_box_center(&HW_BOX(ctx, b), &x, &y);
        int g = card_of(ctx, d, x, y);
        for (int t = 0; t < ns; t++)
            if (stray[t] == g)
                g = -1;
        int k = number_index(docs, g);
        if (k < 0) {
            if (docs->nkeys >= MAX_DOCS)
                return HW_FAIL;
            k = docs->nkeys++;
            docs->nkey[k] = g;
            if ((docs->numbers[k] = hw_ids_take(ctx, d->numbers.n + 1)).n < 0)
                return HW_FAIL;
        }
        ids_append(&docs->numbers[k], b);
    }
    return 0;
}

static hw_ids numbers_of(hw_ctx *ctx, const documents *docs, int g)
{
    const int k = number_index(docs, g);
    if (k >= 0)
        return docs->numbers[k];
    return hw_ids_take(ctx, 0);
}

/* ---------- word count of each document, choice of the document ---------- */

typedef struct {
    int valid, whole, count, document;
    hw_cols columns;
} candidate;

static int count_document(hw_ctx *ctx, const hw_det *d, documents *docs, int g, int fill_slots, candidate *out)
{
    const hw_settings *s = ctx->s;
    const int k = doc_index(docs, g);
    hw_ids boxes = docs->words[k], copies;
    hw_cols columns;
    if (hw_copies(ctx, &boxes, &copies) || hw_group_boxes(ctx, &copies, &columns))
        return HW_FAIL;
    int n = hw_word_count(&columns);
    if (!hw_valid_count(ctx, n)) {
        /* boxes off the sheet, or much taller than the others */
        const double h = hw_median_height(ctx, &boxes);
        uint8_t *dark = hw_take(&ctx->search, (size_t)boxes.n + 1);
        if (!dark)
            return HW_FAIL;
        if (hw_off_sheet(ctx, d, &boxes, dark) < 0)
            return HW_FAIL;
        int ndark = 0;
        for (int i = 0; i < boxes.n; i++) {
            dark[i] |= HW_BOX(ctx, boxes.id[i]).h >= s->max_height_share * h;
            ndark += dark[i];
        }
        if (ndark && boxes.n - ndark >= s->min_group_words) {
            hw_ids kept = hw_ids_take(ctx, boxes.n);
            if (kept.n < 0)
                return HW_FAIL;
            for (int i = 0; i < boxes.n; i++)
                if (!dark[i])
                    ids_append(&kept, boxes.id[i]);
            boxes = docs->words[k] = kept;
            if (hw_copies(ctx, &boxes, &copies) || hw_group_boxes(ctx, &copies, &columns))
                return HW_FAIL;
            n = hw_word_count(&columns);
        }
    }
    if (!hw_valid_count(ctx, n)) {
        /* specks: kernels much smaller than the others */
        hw_arena a = hw_scratch(ctx);
        double *px = hw_take(&a, (size_t)(boxes.n + 1) * sizeof(double)), *work = hw_take(&a, (size_t)(2 * boxes.n + 2) * sizeof(double));
        if (a.failed)
            return HW_FAIL;
        for (int i = 0; i < boxes.n; i++)
            px[i] = (double)HW_BOX(ctx, boxes.id[i]).pixels;
        const double median = hw_median(px, boxes.n, work);
        int specks = 0;
        for (int i = 0; i < boxes.n; i++)
            specks += (double)HW_BOX(ctx, boxes.id[i]).pixels < s->speck * median;
        if (specks && boxes.n - specks >= s->min_group_words) {
            hw_ids kept = hw_ids_take(ctx, boxes.n);
            if (kept.n < 0)
                return HW_FAIL;
            for (int i = 0; i < boxes.n; i++)
                if ((double)HW_BOX(ctx, boxes.id[i]).pixels >= s->speck * median)
                    ids_append(&kept, boxes.id[i]);
            boxes = docs->words[k] = kept;
            if (hw_copies(ctx, &boxes, &copies) || hw_group_boxes(ctx, &copies, &columns))
                return HW_FAIL;
            n = hw_word_count(&columns);
        }
    }
    if (!hw_valid_count(ctx, n)) {
        /* boxes much lower than the others */
        const double h = hw_median_height(ctx, &boxes);
        hw_ids kept = hw_ids_take(ctx, boxes.n);
        if (kept.n < 0)
            return HW_FAIL;
        for (int i = 0; i < boxes.n; i++)
            if (HW_BOX(ctx, boxes.id[i]).h >= s->min_height_share * h)
                ids_append(&kept, boxes.id[i]);
        if (s->min_group_words <= kept.n && kept.n < boxes.n) {
            hw_cols other;
            if (hw_copies(ctx, &kept, &copies) || hw_group_boxes(ctx, &copies, &other))
                return HW_FAIL;
            if (hw_valid_count(ctx, hw_word_count(&other))) {
                docs->words[k] = kept;
                boxes = kept;
                columns = other;
                n = hw_word_count(&other);
            }
        }
    }
    const hw_ids numbers = numbers_of(ctx, docs, g);
    if (!hw_valid_count(ctx, n) && numbers.n >= s->min_anchor_numbers) {
        hw_anchored an;
        HW_TRIAL_MARK(slots);
        const int f = hw_anchored_slots(ctx, d, &boxes, &numbers, 1, fill_slots, &an);
        if (f < 0)
            return HW_FAIL;
        if (f && hw_valid_count(ctx, an.count))
            n = an.count;
        HW_TRIAL_BACK(slots);   /* only the count is read: the slots and their copies are not kept */
    }
    int cut = 0;
    if (g >= 0) {
        int sides[4];
        const int c = cut_sides(ctx, d, g, sides);
        if (c < 0)
            return HW_FAIL;
        cut = c > 0;
    }
    out->valid = hw_valid_count(ctx, n);
    out->whole = !cut;
    out->count = n;
    out->document = g;
    out->columns = columns;
    return 0;
}

static int candidate_after(const candidate *a, const candidate *b)   /* order: valid, whole, count, descending */
{
    if (a->valid != b->valid)
        return a->valid < b->valid;
    if (a->whole != b->whole)
        return a->whole < b->whole;
    return a->count < b->count;
}

/* the document to read: FOUND and the candidate read and the ambiguity, NOT_FOUND (nf set), < 0 on error */
static int choose_document(hw_ctx *ctx, const hw_det *d, documents *docs, int fill_slots, candidate *chosen,
                           int *ambiguous, hw_not_found *nf)
{
    const hw_settings *s = ctx->s;
    candidate cands[MAX_DOCS + 1];
    int nc = 0;
    const int initial = docs->n;
    int keys[MAX_DOCS];
    for (int k = 0; k < initial; k++)
        keys[k] = docs->key[k];
    for (int k = 0; k < initial; k++) {
        const int i = doc_index(docs, keys[k]);
        if (docs->words[i].n >= s->min_group_words)
            if (count_document(ctx, d, docs, keys[k], fill_slots, &cands[nc++]))
                return HW_FAIL;
    }
    int any_valid = 0;
    for (int i = 0; i < nc; i++)
        any_valid |= cands[i].valid;
    if (docs->n > 1 && !any_valid) {
        /* the card areas may be parts of one sheet: every word together */
        int total = 0;
        for (int k = 0; k < docs->n; k++)
            total += docs->words[k].n;
        if (docs->n >= MAX_DOCS)
            return HW_FAIL;
        const int a = docs->n++;
        docs->key[a] = s->all;
        if ((docs->words[a] = hw_ids_take(ctx, total)).n < 0)
            return HW_FAIL;
        for (int k = 0; k < a; k++)
            for (int j = 0; j < docs->words[k].n; j++)
                ids_append(&docs->words[a], docs->words[k].id[j]);
        int nk = number_index(docs, s->all);
        if (nk < 0) {
            nk = docs->nkeys++;
            docs->nkey[nk] = s->all;
        }
        docs->numbers[nk] = ids_copy(ctx, &d->numbers, 0);
        if (docs->numbers[nk].n < 0)
            return HW_FAIL;
        if (count_document(ctx, d, docs, s->all, fill_slots, &cands[nc++]))
            return HW_FAIL;
        if (cands[nc - 1].valid) {
            cands[0] = cands[nc - 1];
            nc = 1;
        }
    }
    if (!nc) {
        const int small = too_small(ctx, d);
        if (small < 0)
            return HW_FAIL;
        not_found(nf, small ? "words too small" : "no words found", 0, 0, 0, small);
        return NOT_FOUND;
    }
    /* stable sort, descending */
    for (int i = 1; i < nc; i++) {
        const candidate v = cands[i];
        int j = i - 1;
        while (j >= 0 && candidate_after(&cands[j], &v)) {
            cands[j + 1] = cands[j];
            j--;
        }
        cands[j + 1] = v;
    }
    *ambiguous = 0;
    for (int i = 1; i < nc; i++)
        *ambiguous |= cands[i].count >= s->min_other_words && cands[i].whole;
    *chosen = cands[0];
    return FOUND;
}

/* ---------- choice of the layout ---------- */

typedef struct {
    hw_cols columns;
    int count;
    int anchored;                 /* the slots anchored on the numbers (an) */
    hw_anchored an;
    hw_cols bridged_rows;
    int in_rows, leaves_out;
} layout;

static void layout_of(layout *l, hw_cols columns, int count)
{
    memset(l, 0, sizeof *l);
    l->columns = columns;
    l->count = count;
}

static int choose_layout(hw_ctx *ctx, const hw_det *d, const hw_ids *boxes, const hw_ids *numbers, hw_cols columns,
                         int g, int crossed, const hw_ids *found, layout *out)
{
    const hw_settings *s = ctx->s;
    const int count = hw_word_count(&columns);
    layout l;
    layout_of(&l, columns, count);
    int fill_slots = !crossed;
    if (numbers->n >= s->min_anchor_numbers) {
        fill_slots = !crossed && !hw_valid_count(ctx, count);
        hw_anchored an;
        HW_TRIAL_MARK(slots);
        const int f = hw_anchored_slots(ctx, d, boxes, numbers, 1, fill_slots, &an);
        if (f < 0)
            return HW_FAIL;
        if (f && hw_valid_count(ctx, an.count)
            && (!hw_valid_count(ctx, count) || an.count == count
                || (d->reassigned && an.count > count && count < numbers->n))) {
            layout_of(&l, an.columns, an.count);
            l.anchored = 1;
            l.an = an;
        } else {
            HW_TRIAL_BACK(slots);   /* slots not taken: not kept */
        }
    }
    if (l.anchored && !crossed) {
        /* slots that leave word boxes out: a layout of the lines with a larger valid count is read instead */
        hw_ids slots = flatten(ctx, &l.an.columns);
        if (slots.n < 0)
            return HW_FAIL;
        const double h = hw_median_height(ctx, boxes);
        int left = 0;
        for (int i = 0; i < boxes->n; i++) {
            const hw_obox *b = &HW_BOX(ctx, boxes->id[i]);
            if (!hw_covered(ctx, &slots, boxes->id[i]) && b->a1 - b->a0 >= s->anchor_left_out_length * h)
                left = 1;
        }
        if (left) {
            hw_cols bridged, rows, others[3];
            int no = 0;
            const int bc = hw_bridged_columns(ctx, boxes, &bridged, &rows);
            if (bc < 0)
                return HW_FAIL;
            if (bc)
                others[no++] = bridged;
            int gc = hw_grid_boxes(ctx, boxes, &others[no]);
            if (gc < 0)
                return HW_FAIL;
            if (gc)
                no++;
            int ac = hw_aligned_boxes(ctx, boxes, &others[no]);
            if (ac < 0)
                return HW_FAIL;
            if (ac)
                no++;
            int replaced = 0;
            for (int i = 0; i < no; i++) {
                const int n_other = hw_word_count(&others[i]);
                if (hw_valid_count(ctx, n_other) && n_other > l.count) {
                    layout_of(&l, others[i], n_other);
                    replaced = 1;
                    break;
                }
            }
            if (!replaced)
                l.leaves_out = 1;
        }
    }
    if (!l.anchored) {
        hw_cols grid;
        const int gc = hw_grid_boxes(ctx, boxes, &grid);
        if (gc < 0)
            return HW_FAIL;
        if (gc && hw_valid_count(ctx, hw_word_count(&grid))
            && (!hw_valid_count(ctx, l.count) || grid.n > l.columns.n))
            layout_of(&l, grid, hw_word_count(&grid));
    }
    if (!l.anchored && !hw_valid_count(ctx, l.count)) {
        hw_cols aligned;
        const int ac = hw_aligned_boxes(ctx, boxes, &aligned);
        if (ac < 0)
            return HW_FAIL;
        if (ac && hw_valid_count(ctx, hw_word_count(&aligned)))
            layout_of(&l, aligned, hw_word_count(&aligned));
    }
    if (!l.anchored && !crossed && hw_valid_count(ctx, l.count)) {
        const int dl = hw_double_lines(ctx, &l.columns, boxes);
        if (dl < 0)
            return HW_FAIL;
        if (dl) {
            /* the other layouts, each computed only if the previous one is not taken: slots of the numbers, a
               grid, aligned columns */
            for (int t = 0; t < 3; t++) {
                layout o;
                int have = 0;
                HW_TRIAL_MARK(other);
                if (t == 0) {
                    if (numbers->n < s->min_anchor_numbers)
                        continue;
                    hw_anchored an;
                    const int f = hw_anchored_slots(ctx, d, boxes, numbers, 1, fill_slots, &an);
                    if (f < 0)
                        return HW_FAIL;
                    if (f) {
                        layout_of(&o, an.columns, an.count);
                        o.anchored = 1;
                        o.an = an;
                        have = 1;
                    }
                } else {
                    hw_cols c;
                    const int f = t == 1 ? hw_grid_boxes(ctx, boxes, &c) : hw_aligned_boxes(ctx, boxes, &c);
                    if (f < 0)
                        return HW_FAIL;
                    if (f) {
                        layout_of(&o, c, hw_word_count(&c));
                        have = 1;
                    }
                }
                if (!have) {
                    HW_TRIAL_BACK(other);
                    continue;
                }
                const int n_other = hw_word_count(&o.columns);
                if (hw_valid_count(ctx, n_other) && n_other > l.count && o.columns.n > l.columns.n) {
                    const hw_anchored an = o.an;
                    const int anchored = o.anchored;
                    layout_of(&l, o.columns, n_other);
                    l.anchored = anchored;
                    l.an = an;
                    break;
                }
                HW_TRIAL_BACK(other);   /* a layout found but not taken: not kept */
            }
        }
    }
    if (!l.anchored && !crossed) {
        /* a title or a fingerprint written across the columns */
        hw_cols bridged, rows;
        HW_TRIAL_MARK(bridged);
        const int bc = hw_bridged_columns(ctx, boxes, &bridged, &rows);
        if (bc < 0)
            return HW_FAIL;
        if (bc && (!hw_valid_count(ctx, l.count) || bridged.n > l.columns.n)) {
            layout_of(&l, bridged, hw_word_count(&bridged));
            l.bridged_rows = rows;
        } else {
            HW_TRIAL_BACK(bridged);   /* not taken: not kept */
        }
    }
    if (g < 0 && !l.anchored && !hw_valid_count(ctx, l.count)) {
        for (int chained = 0; chained < 2; chained++) {
            hw_cols rows;
            HW_TRIAL_MARK(rows);
            const int rc = hw_row_words_boxes(ctx, boxes, chained, &rows);
            if (rc < 0)
                return HW_FAIL;
            if (rc && hw_valid_count(ctx, hw_word_count(&rows))) {
                const hw_cols bridged_rows = l.bridged_rows;
                layout_of(&l, rows, hw_word_count(&rows));
                l.bridged_rows = bridged_rows;
                l.in_rows = 1;
                break;
            }
            HW_TRIAL_BACK(rows);   /* not taken: not kept */
        }
    }
    if (g < 0 && !hw_valid_count(ctx, l.count) && l.columns.n > 1) {
        /* short columns mostly on the frame are text of another sheet */
        hw_cols kept;
        kept.col = hw_take(&ctx->search, (size_t)(l.columns.n + 1) * sizeof(hw_ids));
        kept.n = 0;
        if (!kept.col)
            return HW_FAIL;
        for (int i = 0; i < l.columns.n; i++) {
            const hw_ids *c = &l.columns.col[i];
            if (c->n < s->min_column_lines)
                continue;
            int touching = 0;
            for (int j = 0; j < c->n; j++) {
                double q[8];
                static const double plain[3] = {0.0, 0.5, 0.5};
                hw_box_quad(&HW_BOX(ctx, c->id[j]), plain, q);
                for (int v = 0; v < 4; v++)
                    hw_to_photo(d, q[2 * v], q[2 * v + 1], &q[2 * v], &q[2 * v + 1]);
                touching += hw_touches_frame(q, ctx->pw, ctx->ph, 8);
            }
            if (!(2 * touching < c->n))
                continue;
            kept.col[kept.n++] = *c;
        }
        if (kept.n && hw_valid_count(ctx, hw_word_count(&kept))) {
            l.columns = kept;
            l.count = hw_word_count(&kept);
        }
    }
    if (!hw_valid_count(ctx, l.count) && numbers->n) {
        /* columns too close for a corridor whose numbers were partly missed */
        hw_cols banded;
        HW_TRIAL_MARK(banded);
        const int f = hw_numbered_columns(ctx, found && found->n ? found : boxes, numbers, &banded);
        if (f < 0)
            return HW_FAIL;
        if (f && hw_valid_count(ctx, hw_word_count(&banded)))
            layout_of(&l, banded, hw_word_count(&banded));
        else
            HW_TRIAL_BACK(banded);   /* columns not taken: not kept */
    }
    *out = l;
    return 0;
}

/* ---------- document and layout, with or without the optional word boxes ---------- */

typedef struct {
    documents docs;
    candidate chosen;
    int ambiguous;
    layout l;
    hw_ids found;                 /* the boxes of the document before any was left out */
} arranged;

static int arrange(hw_ctx *ctx, const hw_det *d, int merged, int crossed, arranged *out, hw_not_found *nf)
{
    if (make_documents(ctx, d, merged, &out->docs))
        return HW_FAIL;
    /* the lists of word boxes before count_document replaces them */
    documents before = out->docs;
    const int r = choose_document(ctx, d, &out->docs, !crossed, &out->chosen, &out->ambiguous, nf);
    if (r <= 0)
        return r;
    const int g = out->chosen.document;
    const int k = doc_index(&out->docs, g), kb = doc_index(&before, g);
    out->found = kb >= 0 ? before.words[kb] : out->docs.words[k];
    const hw_ids numbers = numbers_of(ctx, &out->docs, g);
    if (choose_layout(ctx, d, &out->docs.words[k], &numbers, out->chosen.columns, g, crossed, &out->found, &out->l))
        return HW_FAIL;
    return FOUND;
}

/* a copy of the detection without the word boxes `boxes`, added to its set_aside */
static int without_words(hw_ctx *ctx, const hw_det *d, const hw_ids *boxes, hw_det *out)
{
    *out = *d;
    out->words = hw_ids_take(ctx, d->words.n);
    out->set_aside = ids_copy(ctx, &d->set_aside, boxes->n);
    if (out->words.n < 0 || out->set_aside.n < 0)
        return HW_FAIL;
    for (int i = 0; i < d->words.n; i++)
        if (!contains(boxes, d->words.id[i]))
            ids_append(&out->words, d->words.id[i]);
    for (int i = 0; i < boxes->n; i++)
        ids_append(&out->set_aside, boxes->id[i]);
    return 0;
}

static int with_optional_words(hw_ctx *ctx, hw_det *d, const hw_ids *optional, int merged, int crossed,
                               arranged *out, hw_not_found *nf)
{
    hw_det *kept = hw_take(&ctx->search, sizeof(hw_det));
    arranged *without = hw_take(&ctx->search, sizeof(arranged)), *other = hw_take(&ctx->search, sizeof(arranged));
    if (!kept || !without || !other || without_words(ctx, d, optional, kept))
        return HW_FAIL;
    const int w = arrange(ctx, kept, merged, crossed, without, nf);
    if (w < 0)
        return HW_FAIL;
    if (w == NOT_FOUND || !hw_valid_count(ctx, without->l.count)) {
        const int r = arrange(ctx, d, merged, crossed, out, nf);
        return r;   /* (the detection read is d) */
    }
    if (without->l.leaves_out) {
        hw_not_found ignored;
        const int o = arrange(ctx, d, merged, crossed, other, &ignored);
        if (o < 0)
            return HW_FAIL;
        if (o == FOUND && hw_valid_count(ctx, other->l.count) && other->l.count > without->l.count) {
            *out = *other;
            return FOUND;
        }
    }
    *d = *kept;
    *out = *without;
    return FOUND;
}

/* ---------- search of the words ---------- */

/* each number linked read once (number_probabilities); probabilities of the values 1..max_number */
typedef struct {
    int count;                    /* lines */
    int32_t *linked;              /* number box of each line, -1 */
    int nlinked;
    double **read;                /* once was_read: max_number values, or &NO_INK for a number without ink */
    uint8_t *was_read;
    int32_t *order_read;          /* lines in the order read */
    int nread;
} number_reader;

static double NO_INK;   /* marker of a number read without ink */

static int number_probabilities(hw_ctx *ctx, const hw_det *d, int box, double **out)
{
    const hw_settings *s = ctx->s;
    double q[8];
    hw_box_quad(&HW_BOX(ctx, box), s->number_crop_margins, q);
    for (int j = 0; j < 4; j++)
        hw_to_photo(d, q[2 * j], q[2 * j + 1], &q[2 * j], &q[2 * j + 1]);
    uint8_t *px;
    int rows, cols;
    const int c = hw_crop_reduced(ctx, 1, q, ctx->fill, &px, &rows, &cols);
    if (c)
        return c;
    hw_line_memo *m;
    const int found = hw_line_outputs(ctx, px, cols, rows, 0, &m);
    if (found < 0)
        return HW_FAIL;
    hw_give_back(&ctx->search, px, (size_t)rows * cols + 1);   /* the memo keeps its own copy */
    if (!found) {
        *out = &NO_INK;
        return 0;
    }
    /* the space merged into the blank, then the CTC of the digit strings of the values 1..max_number ("7" and "07") */
    hw_arena a = hw_scratch(ctx);
    const int classes = ctx->e->classes, frames = m->frames, max = s->max_number;
    float *lp = hw_take(&a, (size_t)HW_NUM_CLASSES * frames * sizeof(float));
    int32_t *labels = hw_take(&a, (size_t)(4 * max + 4) * sizeof(int32_t)), *lengths = hw_take(&a, (size_t)(2 * max + 2) * sizeof(int32_t));
    int32_t *values = hw_take(&a, (size_t)(2 * max + 2) * sizeof(int32_t));
    double *work = hw_take(&a, (size_t)(max + 10) * sizeof(double));
    double *p = hw_take(&ctx->search, (size_t)max * sizeof(double));
    if (a.failed || !p)
        return HW_FAIL;
    if (classes == HW_NUM_CLASSES)
        memcpy(lp, m->log_probs, (size_t)HW_NUM_CLASSES * frames * sizeof(float));
    else
        hw_merge_space(m->log_probs, classes, frames, lp);
    int n = 0;
    for (int v = 1; v <= max; v++) {
        /* below 10, both spellings, in lexicographic order: "0v", then "v" */
        if (v < 10) {
            labels[2 * n] = HW_FIRST_DIGIT, labels[2 * n + 1] = HW_FIRST_DIGIT + v, lengths[n] = 2, values[n++] = v - 1;
            labels[2 * n] = HW_FIRST_DIGIT + v, labels[2 * n + 1] = HW_FIRST_DIGIT + v, lengths[n] = 1, values[n++] = v - 1;
        } else {
            labels[2 * n] = HW_FIRST_DIGIT + v / 10, labels[2 * n + 1] = HW_FIRST_DIGIT + v % 10;
            lengths[n] = 2, values[n++] = v - 1;
        }
    }
    hw_number_ctc(lp, frames, n, labels, lengths, values, max, work, p);
    *out = p;
    return 0;
}

static int read_number(hw_ctx *ctx, const hw_det *d, number_reader *r, int k, double **out)
{
    if (!r->was_read[k]) {
        step(ctx, ctx->s->number_cost);
        stage(ctx, "numbers", r->nread + 1, r->nlinked);
        const int e = number_probabilities(ctx, d, r->linked[k], &r->read[k]);
        if (e)
            return e;
        r->was_read[k] = 1;
        r->order_read[r->nread++] = k;
    }
    *out = r->read[k];
    return 0;
}

/* the numbers read one by one until one order leads by order_margin, which is then the only order left */
static int read_order(hw_ctx *ctx, const hw_det *d, hw_orders *orders, number_reader *r)
{
    if (orders->n < 2 || !r->nlinked)
        return 0;
    /* the linked lines, those whose position differs between orders first, then by index */
    int32_t *keys = hw_take(&ctx->search, (size_t)(r->count + 1) * sizeof(int32_t));
    double **probabilities = hw_take(&ctx->search, (size_t)(r->count + 1) * sizeof(double *));
    int *lengths = hw_take(&ctx->search, (size_t)(r->count + 1) * sizeof(int));
    int32_t *position = hw_take(&ctx->search, (size_t)(3 * r->count + 1) * sizeof(int32_t));
    if (!keys || !probabilities || !lengths || !position)
        return HW_FAIL;
    for (int o = 0; o < orders->n; o++)
        for (int p = 0; p < r->count; p++)
            position[o * r->count + orders->order[o][p]] = p;
    int nk = 0;
    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k < r->count; k++) {
            if (r->linked[k] < 0)
                continue;
            int same = 1;
            for (int o = 1; o < orders->n; o++)
                same &= position[o * r->count + k] == position[k];
            if (same == pass)
                keys[nk++] = k;
        }
    for (int k = 0; k < r->count; k++)
        probabilities[k] = NULL, lengths[k] = ctx->s->max_number;
    for (int i = 0; i < nk; i++) {
        double *p;
        const int e = read_number(ctx, d, r, keys[i], &p);
        if (e)
            return e;
        if (p != &NO_INK)
            probabilities[keys[i]] = p;
        const int best = hw_order_by_numbers(ctx, orders, probabilities, lengths);
        if (best >= 0) {
            orders->order[0] = orders->order[best];
            orders->n = 1;
            return 0;
        }
    }
    return 0;
}

static int argmax(const double *p, int n)
{
    int best = 0;
    for (int i = 1; i < n; i++)
        if (p[i] > p[best])
            best = i;
    return best;
}

/* the sides of the card that reach the frame of the photo, and what they imply */
typedef struct {
    int after_n, after[4];
    int at_edge, first_number_needed, last_number_needed;
} cut_info;

static int cut_card(hw_ctx *ctx, const hw_det *d, int g, const hw_ids *lines, int count, cut_info *cut)
{
    const hw_settings *s = ctx->s;
    memset(cut, 0, sizeof *cut);
    if (g < 0)
        return 0;
    int sides[4];
    const int ns = cut_sides(ctx, d, g, sides);
    if (ns <= 0)
        return ns;
    static const int normal[4][2] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
    const double ux = HW_UX(&HW_BOX(ctx, lines->id[0])), uy = HW_UY(&HW_BOX(ctx, lines->id[0]));
    const double h = hw_median_height(ctx, lines);
    double longest = 0;
    for (int i = 0; i < s->seed_lengths_count; i++)
        if (s->seed_lengths[i] > longest)
            longest = s->seed_lengths[i];
    for (int t = 0; t < ns; t++) {
        const int f = sides[t];
        const double nx = normal[d->frame_side[f]][0], ny = normal[d->frame_side[f]][1];
        if (nx * ux + ny * uy > 0.5 || -nx * uy + ny * ux > 0.5) {
            double end = 0;
            int first = 1;
            static const double plain[3] = {0.0, 0.5, 0.5};
            for (int i = 0; i < lines->n; i++) {
                double q[8];
                hw_box_quad(&HW_BOX(ctx, lines->id[i]), plain, q);
                for (int v = 0; v < 4; v++) {
                    const double e = q[2 * v] * nx + q[2 * v + 1] * ny;
                    if (first || e > end)
                        end = e, first = 0;
                }
            }
            const double gap = (d->frame_at[f] - end) / h;
            if (gap < s->cut_after_gap && count < longest)
                cut->after[cut->after_n++] = nx * ux + ny * uy > 0.5 ? 0 : 1;
            int beyond = 0;
            const hw_ids *lists[2] = {&d->words, &d->numbers};
            for (int l = 0; l < 2 && !beyond; l++)
                for (int i = 0; i < lists[l]->n && !beyond; i++) {
                    const hw_obox *b = &HW_BOX(ctx, lists[l]->id[i]);
                    if (l == 0 && !(b->score > 0))
                        continue;
                    double x, y;
                    hw_box_center(b, &x, &y);
                    if (x * nx + y * ny > end + s->beyond_text * h && on_card(ctx, d, x, y, g))
                        beyond = 1;
                }
            if (beyond)
                cut->at_edge = 1;
            else
                cut->last_number_needed = 1;
        } else {
            cut->first_number_needed = 1;
        }
    }
    return 0;
}

/* ---------- line numbers beyond the text whose slot is hidden ---------- */

/* the pixel (x, y) of the photo, inside it; HW_ROW_SOURCE: from the rows of the source when the photo is not held
   (a failed source reads as zeros and is checked by the caller) */
static inline uint8_t photo_px(const hw_ctx *ctx, int x, int y)
{
#ifdef HW_ROW_SOURCE
    if (ctx->rows)
        return hw_rowsrc_row(ctx->rows, y)[x];
#endif
    return ctx->photo[(size_t)y * ctx->pw + x];
}

/* the gray of the photo at the point (u, v) of the frame of the text (along, across it) on the maps; -1 out of the
   photo */
static int text_gray(const hw_ctx *ctx, const hw_det *d, double ux, double uy, double u, double v)
{
    double x, y;
    hw_to_photo(d, u * ux - v * uy, u * uy + v * ux, &x, &y);
    if (!(x >= 0 && y >= 0 && x < ctx->pw && y < ctx->ph))
        return -1;
    return photo_px(ctx, (int)x, (int)y);
}

#define SLOT_ALONG 12
#define SLOT_ACROSS 3

/* 1 if the space for the word of a line number (along u0..u1, across v +- 0.3 h) is hidden: it leaves the photo, or
   its last third is of one flat gray (neither black nor white), the gray added outside the photo in a framed
   picture: the photo ends within the slot, whose word, if any, is cut there. Paper left empty is never of one flat
   gray: the noise of the camera varies it. */
static int slot_hidden(const hw_ctx *ctx, const hw_det *d, double ux, double uy, double u0, double u1, double v,
                       double h)
{
    int first = -1, flat = 1;
    for (int a = 0; a < SLOT_ALONG; a++)
        for (int c = 0; c < SLOT_ACROSS; c++) {
            const int g = text_gray(ctx, d, ux, uy, u0 + (a + 0.5) * (u1 - u0) / SLOT_ALONG,
                                    v + ((c + 0.5) / SLOT_ACROSS - 0.5) * 0.6 * h);
            if (g < 0)
                return 1;
            if (3 * a < 2 * SLOT_ALONG)
                continue;
            if (first < 0)
                first = g;
            flat &= g == first;
        }
    return flat && first > 0 && first < 255;
}

/* the number of line numbers beyond the text of `lines` (along it, farther than BEYOND_TEXT word heights after its
   end) and across its rows, on its card g (any card area without one), whose slot is hidden (slot_hidden): the words
   of a longer seed may be there, cut where the photo ends. A slot left empty on visible paper does not count. */
static int numbers_beyond(hw_ctx *ctx, const hw_det *d, int g, const hw_ids *lines)
{
    const hw_settings *s = ctx->s;
    const double ux = HW_UX(&HW_BOX(ctx, lines->id[0])), uy = HW_UY(&HW_BOX(ctx, lines->id[0]));
    const double h = hw_median_height(ctx, lines);
    double end = 0, v0 = 0, v1 = 0;
    static const double plain[3] = {0.0, 0.5, 0.5};
    for (int i = 0; i < lines->n; i++) {
        double q[8];
        hw_box_quad(&HW_BOX(ctx, lines->id[i]), plain, q);
        for (int k = 0; k < 4; k++) {
            const double u = q[2 * k] * ux + q[2 * k + 1] * uy, v = -q[2 * k] * uy + q[2 * k + 1] * ux;
            const int first = i == 0 && k == 0;
            if (first || u > end)
                end = u;
            if (first || v < v0)
                v0 = v;
            if (first || v > v1)
                v1 = v;
        }
    }
    int hidden = 0;
    for (int i = 0; i < d->numbers.n; i++) {
        const hw_obox *b = &HW_BOX(ctx, d->numbers.id[i]);
        double x, y;
        hw_box_center(b, &x, &y);
        const double u = x * ux + y * uy, v = -x * uy + y * ux, half = (b->a1 - b->a0) / 2;
        if (u <= end + s->beyond_text * h || v < v0 - 0.5 * h || v > v1 + 0.5 * h
            || (g >= 0 && !on_card(ctx, d, x, y, g)))
            continue;
        hidden += slot_hidden(ctx, d, ux, uy, u + half + 0.3 * h, u + half + s->hidden_slot_length * h, v, h);
    }
    return hidden;
}

/* the gray of a patch of one flat gray (5 x 5 pixels of the photo, neither black nor white) at the point (u, v) of
   the frame of the text, -1 if none: the gray outside the photo in a framed picture */
static int flat_gray_at(const hw_ctx *ctx, const hw_det *d, double ux, double uy, double u, double v)
{
    double x, y;
    hw_to_photo(d, u * ux - v * uy, u * uy + v * ux, &x, &y);
    const int xi = (int)x, yi = (int)y;
    if (!(x >= 2 && y >= 2 && xi + 2 < ctx->pw && yi + 2 < ctx->ph))
        return -1;
    const uint8_t g = photo_px(ctx, xi, yi);
    if (g == 0 || g == 255)
        return -1;
    for (int dy = -2; dy <= 2; dy++)
        for (int dx = -2; dx <= 2; dx++)
            if (photo_px(ctx, xi + dx, yi + dy) != g)
                return -1;
    return g;
}

/* 1 if, on at least PHOTO_EDGE_ROWS percent of the rows of `lines`, one and the same flat gray (flat_gray_at) lies
   within CUT_AFTER_GAP word heights after the text (side 1), or before it within CUT_AFTER_GAP word heights plus
   NUMBER_ROOM for the line numbers written before the words (side -1): the photo ends there inside the picture, the
   gray around it being added. A flat area of the photo itself (a printed graphic) varies from row to row and does
   not count; the frame of the picture is left to cut_card. */
static int photo_ends_beside_text(hw_ctx *ctx, const hw_det *d, const hw_ids *lines, int side)
{
    const hw_settings *s = ctx->s;
    const double ux = HW_UX(&HW_BOX(ctx, lines->id[0])), uy = HW_UY(&HW_BOX(ctx, lines->id[0]));
    const double h = hw_median_height(ctx, lines);
    double end = 0;
    static const double plain[3] = {0.0, 0.5, 0.5};
    for (int i = 0; i < lines->n; i++) {
        double q[8];
        hw_box_quad(&HW_BOX(ctx, lines->id[i]), plain, q);
        for (int k = 0; k < 4; k++) {
            const double u = side * (q[2 * k] * ux + q[2 * k + 1] * uy);
            if ((i == 0 && k == 0) || u > end)
                end = u;
        }
    }
    const double reach = s->cut_after_gap + (side < 0 ? s->number_room : 0.0);
    uint16_t rows[256] = {0};
    for (int i = 0; i < lines->n; i++) {
        double x, y;
        hw_box_center(&HW_BOX(ctx, lines->id[i]), &x, &y);
        const double v = -x * uy + y * ux;
        for (int a = 0; a < SLOT_ALONG; a++) {
            const int g = flat_gray_at(ctx, d, ux, uy,
                                       side * (end + 0.3 * h + (a + 0.5) * (reach - 0.3) * h / SLOT_ALONG), v);
            if (g >= 0) {
                rows[g]++;
                break;
            }
        }
    }
    int most = 0;
    for (int g = 0; g < 256; g++)
        if (rows[g] > most)
            most = rows[g];
    return 100 * most >= s->photo_edge_rows * lines->n;
}

/* the boxes of the fingerprint, code and other-text channels, as plain word boxes (copies) */
static hw_ids line_boxes(hw_ctx *ctx, const hw_det *d)
{
    int total = 0;
    for (int r = 0; r < HW_LINE_ROLES; r++)
        total += d->lines[r].n;
    hw_ids v = hw_ids_take(ctx, total);
    if (v.n < 0)
        return v;
    for (int r = 0; r < HW_LINE_ROLES; r++)
        for (int i = 0; i < d->lines[r].n; i++) {
            const int c = hw_box_copy(ctx, d->lines[r].id[i]);
            if (c < 0) {
                v.n = -1;
                return v;
            }
#ifdef HW_LEAN_SEARCH
            HW_BOX(ctx, c).on_line = 0;
#else
            memset(HW_BOX(ctx, c).cover, 0, sizeof HW_BOX(ctx, c).cover);
#endif
            v.id[v.n++] = c;
        }
    return v;
}

/* the word boxes set aside and the lines of the channels not lying on a word */
static hw_ids obstacles(hw_ctx *ctx, const hw_det *d)
{
    hw_ids words = found_words(ctx, d);
    int total = d->set_aside.n;
    for (int r = 0; r < HW_LINE_ROLES; r++)
        total += d->lines[r].n;
    hw_ids v = hw_ids_take(ctx, total);
    if (v.n < 0 || words.n < 0) {
        v.n = -1;
        return v;
    }
    for (int i = 0; i < d->set_aside.n; i++)
        v.id[v.n++] = d->set_aside.id[i];
    for (int r = 0; r < HW_LINE_ROLES; r++)
        for (int i = 0; i < d->lines[r].n; i++) {
            const hw_obox *o = &HW_BOX(ctx, d->lines[r].id[i]);
            int over = 0;
            for (int j = 0; j < words.n && !over; j++) {
                const hw_obox *w = &HW_BOX(ctx, words.id[j]);
                const double dc = w->c - o->c;
                const double lo = w->a0 > o->a0 ? w->a0 : o->a0, hi = w->a1 < o->a1 ? w->a1 : o->a1;
                over = (dc < 0 ? -dc : dc) < 0.5 * (w->h + o->h) && hi > lo;
            }
            if (!over)
                v.id[v.n++] = d->lines[r].id[i];
        }
    return v;
}

/*
 * The words on the photo of the context (crossed: the words crossed out; merged: no word kept on a card kernel):
 * FOUND and the layout, NOT_FOUND and the cause (nf), < 0 on error (HW_SINGULAR: a crop with a singular perspective).
 */
int hw_find_words(hw_ctx *ctx, int crossed, int merged, hw_layout *out, hw_not_found *nf)
{
    const hw_settings *s = ctx->s;
    hw_det *first;
    if (hw_detections(ctx, &first))
        return HW_FAIL;
    if (!first->reassigned)
        return HW_FAIL;   /* a detector without reassigned channels (Haller-1) is not supported */
#ifdef HW_LEAN_SEARCH
    /* board: the box copies of an earlier search are read by that search only: their slots go back */
    hw_boxes_back(ctx, ctx->det_boxes);
#endif
    stage(ctx, "lines", -1, -1);
    hw_det *d = hw_take(&ctx->search, sizeof(hw_det));
    if (!d)
        return HW_FAIL;
    *d = *first;
    /* a new search: the ink statistics, the crops tried and the fitted boxes are its own */
    ctx->stats = NULL;
    ctx->crops = NULL;
    ctx->fitted = NULL;
    ctx->search_gen = (uint16_t)(ctx->search_gen + 1 ? ctx->search_gen + 1 : 1);
    if (crossed) {
        /* without the words scribbled over and the numbers written against them */
        hw_ids words = found_words(ctx, d);
        uint8_t *flags = hw_take(&ctx->search, (size_t)words.n + 1);
        if (words.n < 0 || !flags)
            return HW_FAIL;
        const int n = hw_crossed_out(ctx, d, &words, flags);
        if (n < 0)
            return n;
        if (!n) {
            not_found(nf, "no word crossed out", 0, 0, 0, 0);
            return NOT_FOUND;
        }
        hw_ids scribbled = hw_ids_take(ctx, n);
        for (int i = 0; i < words.n; i++)
            if (flags[i])
                ids_append(&scribbled, words.id[i]);
        hw_ids w = hw_ids_take(ctx, d->words.n), nums = hw_ids_take(ctx, d->numbers.n);
        if (w.n < 0 || nums.n < 0)
            return HW_FAIL;
        for (int i = 0; i < d->words.n; i++)
            if (!contains(&scribbled, d->words.id[i]))
                ids_append(&w, d->words.id[i]);
        for (int i = 0; i < d->numbers.n; i++) {
            hw_ids one = {&d->numbers.id[i], 1};
            int against = 0;
            for (int j = 0; j < scribbled.n && !against; j++) {
                const int wide = hw_with_number(ctx, scribbled.id[j], &one, 0);
                if (wide < -1)
                    return HW_FAIL;
                against = wide >= 0;
            }
            if (!against)
                ids_append(&nums, d->numbers.id[i]);
        }
        d->words = w;
        d->numbers = nums;
    }
    /* word boxes seen by the fingerprint, code or other-text channels: left out only if a valid count remains */
    hw_ids optional = hw_ids_take(ctx, d->words.n);
    if (optional.n < 0)
        return HW_FAIL;
    for (int i = 0; i < d->words.n; i++) {
        const hw_obox *b = &HW_BOX(ctx, d->words.id[i]);
        for (int r = 0; r < HW_LINE_ROLES; r++)
#ifdef HW_LEAN_SEARCH
            if ((b->on_line >> r) & 1) {
#else
            if (b->cover[r] > s->cover_share) {
#endif
                ids_append(&optional, d->words.id[i]);
                break;
            }
    }
    {
        hw_arena a = hw_scratch(ctx);
        uint8_t *work = hw_take(&a, (size_t)((ctx->pw - 1) / 16 + 1) * ((ctx->ph - 1) / 16 + 1));
        if (!work)
            return HW_FAIL;
#ifdef HW_ROW_SOURCE
        if (ctx->rows) {
            ctx->fill = hw_reduced_median_src(ctx->rows, 16, work);
            if (ctx->fill < 0)
                return HW_FAIL;
        } else
#endif
        ctx->fill = hw_reduced_median(ctx->photo, ctx->pw, ctx->ph, 16, work);
    }
    arranged *ar = hw_take(&ctx->search, sizeof(arranged));
    if (!ar)
        return HW_FAIL;
    int r = optional.n ? with_optional_words(ctx, d, &optional, merged, crossed, ar, nf)
                       : arrange(ctx, d, merged, crossed, ar, nf);
    if (r <= 0)
        return r;
    if (d->reassigned && !hw_valid_count(ctx, ar->l.count)) {
        /* lines of the channels on no word box, tried as words: kept only if they give a valid count */
        hw_ids lb = line_boxes(ctx, d), words = found_words(ctx, d);
        if (lb.n < 0 || words.n < 0)
            return HW_FAIL;
        hw_ids lines = hw_ids_take(ctx, lb.n);
        for (int i = 0; i < lb.n; i++)
            if (!hw_covered(ctx, &words, lb.id[i]))
                ids_append(&lines, lb.id[i]);
        if (lines.n) {
            hw_det *more = hw_take(&ctx->search, sizeof(hw_det));
            arranged *other = hw_take(&ctx->search, sizeof(arranged));
            if (!more || !other)
                return HW_FAIL;
            *more = *d;
            more->words = ids_copy(ctx, &d->words, lines.n);
            if (more->words.n < 0)
                return HW_FAIL;
            for (int i = 0; i < lines.n; i++)
                ids_append(&more->words, lines.id[i]);
            hw_not_found ignored;
            const int o = arrange(ctx, more, merged, crossed, other, &ignored);
            if (o < 0)
                return HW_FAIL;
            if (o == FOUND && hw_valid_count(ctx, other->l.count)) {
                d = more;
                *ar = *other;
            }
        }
    }
    const int g = ar->chosen.document;
    const int dk = doc_index(&ar->docs, g);
    const hw_ids boxes = ar->docs.words[dk], numbers = numbers_of(ctx, &ar->docs, g);
    hw_cols columns = ar->l.columns;
    int count = ar->l.count;
    const int anchored = ar->l.anchored;
    hw_anchored *an = &ar->l.an;
    /* every line extended by the ink of its row, up to the boxes around it (slots found by the ink only are left) */
    {
        hw_ids words = found_words(ctx, d), obs = obstacles(ctx, d);
        if (words.n < 0 || obs.n < 0)
            return HW_FAIL;
        hw_ids around = hw_ids_take(ctx, words.n + d->numbers.n + hw_word_count(&columns) + obs.n);
        if (around.n < 0)
            return HW_FAIL;
        for (int i = 0; i < words.n; i++)
            ids_append(&around, words.id[i]);
        for (int i = 0; i < d->numbers.n; i++)
            ids_append(&around, d->numbers.id[i]);
        for (int i = 0; i < columns.n; i++)
            for (int j = 0; j < columns.col[i].n; j++)
                ids_append(&around, columns.col[i].id[j]);
        for (int i = 0; i < obs.n; i++)
            ids_append(&around, obs.id[i]);
        const int e = hw_ink_extend(ctx, d, &columns, &around, anchored ? an->synthetic : NULL, s->ink_gap);
        if (e)
            return e;
    }
    hw_fp_line found;
    memset(&found, 0, sizeof found);
    found.line = found.loose = found.other_line = -1;
    int code_line = -1;
    hw_crop *code_crop = NULL;
    if (g < 0 && !anchored && !hw_valid_count(ctx, count)) {
        /* a Word Check Code written below the last word: one of the last two lines of a column read as the code */
        hw_cols kept;
        const int c = hw_code_among_lines(ctx, d, &columns, count, &kept, &code_line, &code_crop);
        if (c < 0)
            return c;
        if (c) {
            columns = kept;
            count = hw_word_count(&columns);
        }
    }
    if (g < 0 && !anchored && !hw_valid_count(ctx, count)) {
        /* a line that may be a fingerprint written with the words */
        hw_cols rest;
        const int a = hw_among_lines(ctx, d, &columns, count, &boxes, &numbers, &rest, &found);
        if (a < 0)
            return a;
        if (a) {
            columns = rest;
            count = hw_word_count(&columns);
        } else {
            memset(&found, 0, sizeof found);
            found.line = found.loose = found.other_line = -1;
        }
    }
    int at_edge = 0;
    for (int i = 0; i < columns.n && !at_edge; i++) {
        const int e = hw_column_at_edge(ctx, &columns.col[i], d->mw, d->mh);
        if (e < 0)
            return HW_FAIL;
        at_edge = e;
    }
    for (int i = 0; i < columns.n && !at_edge; i++)
        for (int j = 0; j < columns.col[i].n && !at_edge; j++) {
            double q[8];
            static const double plain[3] = {0.0, 0.5, 0.5};
            hw_box_quad(&HW_BOX(ctx, columns.col[i].id[j]), plain, q);
            for (int v = 0; v < 4; v++)
                hw_to_photo(d, q[2 * v], q[2 * v + 1], &q[2 * v], &q[2 * v + 1]);
            at_edge = hw_touches_frame(q, ctx->pw, ctx->ph, 2);
        }
    if (!hw_valid_count(ctx, count)) {
        lines_found(nf, count, at_edge, g >= 0 && at_edge);
        return NOT_FOUND;
    }
    hw_ids lines = flatten(ctx, &columns);
    if (lines.n < 0)
        return HW_FAIL;
    if (!found.crop) {
        /* the fingerprint line from its channel, on the strict thresholds, then on the loose margin */
        if (hw_channel_fingerprint(ctx, d, g, &columns, 0, HW_LINE_FINGERPRINT, NULL, 0, 0, &found))
            return HW_FAIL;
        if (!found.crop) {
            /* the word boxes left out of the layout joined to the lines of the channel, on the strict thresholds, one
               crop each: a fingerprint whose digits were taken by the word channel, or seen by it only */
            const double (*one)[3] = (const double (*)[3])s->fingerprint_crops;
            if (hw_channel_fingerprint(ctx, d, g, &columns, 0, HW_LINE_FINGERPRINT, one, 1, 1, &found))
                return HW_FAIL;
        }
        if (!found.crop && d->cards) {
            /* on a card, the fingerprint under the Word Check Code may be seen by the other-text channel only */
            const double (*one)[3] = (const double (*)[3])s->fingerprint_crops;
            if (hw_channel_fingerprint(ctx, d, g, &columns, 0, HW_LINE_OTHER_TEXT, one, 1, 0, &found))
                return HW_FAIL;
        }
        if (!found.crop && hw_channel_fingerprint(ctx, d, g, &columns, 1, HW_LINE_FINGERPRINT, NULL, 0, 0, &found))
            return HW_FAIL;
    }
    /* lines kept out: the fingerprint (unless an optional line outside the rows), the second line, the code */
    hw_ids kept_out = hw_ids_take(ctx, 3);
    if (kept_out.n < 0)
        return HW_FAIL;
    if (found.line >= 0 && found.line != found.loose)
        ids_append(&kept_out, found.line);
    if (found.other_line >= 0)
        ids_append(&kept_out, found.other_line);
    if (code_line >= 0)
        ids_append(&kept_out, code_line);
    hw_ids taken = ids_copy(ctx, &lines, kept_out.n);
    if (taken.n < 0)
        return HW_FAIL;
    for (int i = 0; i < kept_out.n; i++)
        ids_append(&taken, kept_out.id[i]);
    /* word boxes left out of the reading */
    hw_ids left = hw_ids_take(ctx, d->words.n);
    if (left.n < 0)
        return HW_FAIL;
    for (int i = 0; i < d->words.n; i++)
        if (!hw_covered(ctx, &taken, d->words.id[i]))
            ids_append(&left, d->words.id[i]);
    /* numbers linked to the lines */
    number_reader nr;
    memset(&nr, 0, sizeof nr);
    nr.count = count;
    nr.linked = hw_take(&ctx->search, (size_t)(count + 1) * sizeof(int32_t));
    nr.read = hw_take(&ctx->search, (size_t)(count + 1) * sizeof(double *));
    nr.was_read = hw_take(&ctx->search, (size_t)count + 1);
    nr.order_read = hw_take(&ctx->search, (size_t)(count + 1) * sizeof(int32_t));
    if (!nr.linked || !nr.read || !nr.was_read || !nr.order_read)
        return HW_FAIL;
    for (int k = 0; k < count; k++)
        nr.linked[k] = -1, nr.was_read[k] = 0;
    if (anchored) {
        for (int k = 0; k < count; k++)
            nr.linked[k] = an->number_of[k];
        nr.nlinked = count;
    } else {
        int32_t *pairs;
        const int m = hw_link_numbers_boxes(ctx, d, &lines, &numbers, &pairs);
        if (m < 0)
            return HW_FAIL;
        for (int i = 0; i < m; i++)
            nr.linked[pairs[2 * i]] = pairs[2 * i + 1];
        nr.nlinked = m;
    }
    /* quads of the crops of each variant */
    const int variants = s->crop_variants_count;
    double *quads = hw_take(&ctx->search, (size_t)variants * count * 8 * sizeof(double));
    if (!quads)
        return HW_FAIL;
    for (int v = 0; v < variants; v++)
        for (int k = 0; k < count; k++) {
            double *q = quads + ((size_t)v * count + k) * 8;
            hw_box_quad(&HW_BOX(ctx, lines.id[k]), s->crop_variants[v], q);
            for (int j = 0; j < 4; j++)
                hw_to_photo(d, q[2 * j], q[2 * j + 1], &q[2 * j], &q[2 * j + 1]);
        }
    cut_info cut;
    if (cut_card(ctx, d, g, &lines, count, &cut))
        return HW_FAIL;
    at_edge = at_edge || cut.at_edge;
    if (!at_edge && s->numbers_beyond > 0) {
        /* line numbers beyond the text with hidden slots: a longer seed, cut where the card meets no frame */
        double longest = 0;
        for (int i = 0; i < s->seed_lengths_count; i++)
            if (s->seed_lengths[i] > longest)
                longest = s->seed_lengths[i];
        at_edge = count < longest && numbers_beyond(ctx, d, g, &lines) >= s->numbers_beyond;
    }
    int across = 0;
    for (int i = 0; i < cut.after_n; i++)
        across |= cut.after[i] == 0;
    if (g >= 0 && !across && cut.after_n < 4 && s->photo_edge_rows > 0 && !at_edge) {
        /* the photo ends just after the text of the card inside the picture: cut there, as by the frame */
        double longest = 0;
        for (int i = 0; i < s->seed_lengths_count; i++)
            if (s->seed_lengths[i] > longest)
                longest = s->seed_lengths[i];
        if (count < longest && photo_ends_beside_text(ctx, d, &lines, 1))
            cut.after[cut.after_n++] = 0;
        /* the photo ends just before the text: the first number read must be 1, as for a card cut by the frame there */
        if (!cut.first_number_needed && photo_ends_beside_text(ctx, d, &lines, -1))
            cut.first_number_needed = 1;
    }
#ifdef HW_ROW_SOURCE
    if (ctx->rows && ctx->rows->failed)   /* the checks above read pixels of the source */
        return HW_FAIL;
#endif
    /* the orders */
    hw_orders orders;
    if (anchored) {
        orders = an->orders;
    } else if (ar->l.in_rows) {
        orders.count = count;
        orders.n = 1;
        orders.order = hw_take(&ctx->search, 3 * sizeof(int32_t *));
        if (!orders.order || !(orders.order[0] = hw_take(&ctx->search, (size_t)(count + 1) * sizeof(int32_t))))
            return HW_FAIL;
        for (int i = 0; i < count; i++)
            orders.order[0][i] = i;
    } else if (hw_candidate_orders(ctx, &columns, &orders)) {
        return HW_FAIL;
    }
    if (cut.first_number_needed && !at_edge) {
        const int k = orders.order[0][0];
        double *p = &NO_INK;
        if (nr.linked[k] >= 0 && read_number(ctx, d, &nr, k, &p))
            return HW_FAIL;
        at_edge = p == &NO_INK || p[0] < 0.5;
    }
    const int orders_found = orders.n;
    if (read_order(ctx, d, &orders, &nr))
        return HW_FAIL;
    int incoherent = 0, checked = 0;
    if (nr.nread) {
        /* numbers read, sure of their value and linked by the link map, that contradict every order left */
#ifdef HW_LEAN_SEARCH
        /* board: the values and the link work are read only here: taken from the scratch part, not left in the
           search part under the layout */
        hw_arena scratch = hw_scratch(ctx);
        hw_arena *in = &scratch;
#else
        hw_arena *in = &ctx->search;
#endif
        int *values = hw_take(in, (size_t)(count + 1) * sizeof(int));
        float *work = hw_take(in, 2048 * sizeof(float));
        if (!values || !work)
            return HW_FAIL;
        for (int k = 0; k < count; k++)
            values[k] = 0;
        const hw_link_map *link = HW_DET_LINK(d);
        for (int i = 0; i < nr.nread; i++) {
            const int k = nr.order_read[i];
            const double *p = nr.read[k];
            if (p == &NO_INK)
                continue;
            const int v = argmax(p, s->max_number);
            const hw_obox *b = &HW_BOX(ctx, lines.id[k]), *n = &HW_BOX(ctx, nr.linked[k]);
            int linked;
            if (!s->link_channel) {
                const double nm = (n->a0 + n->a1) / 2, gapb = b->a0 - nm, gapa = nm - b->a1;
                linked = (gapb > gapa ? gapb : gapa) <= s->number_gap * (b->h > n->h ? b->h : n->h);
            } else {
                double nx, ny, bx, by;
                hw_box_center(n, &nx, &ny);
                if ((n->a0 + n->a1) / 2 < b->a0)
                    bx = b->a0 * HW_UX(b) - b->c * HW_UY(b), by = b->a0 * HW_UY(b) + b->c * HW_UX(b);   /* start of the box */
                else
                    hw_box_center(b, &bx, &by);
                linked = hw_link_score(link, d->mh, d->mw, nx, ny, bx, by, work)
                         >= s->link_threshold;
            }
            if (p[v] >= s->number_sure && linked)
                values[k] = v + 1, checked++;
        }
        incoherent = hw_numbers_contradict(&orders, values);
    }
    if (cut.last_number_needed && !at_edge) {
        const int last = orders.n == 1 ? orders.order[0][count - 1] : -1;
        double *p = &NO_INK;
        if (last >= 0 && nr.linked[last] >= 0 && read_number(ctx, d, &nr, last, &p))
            return HW_FAIL;
        at_edge = p == &NO_INK || s->max_number < count || p[count - 1] < 0.5;
    }
    /* the layout */
    memset(out, 0, sizeof *out);
    out->kind = g < 0 ? 0 : (count > 12 ? 2 : 1);
    out->count = count;
    out->variants = variants;
    out->orders = orders;
    out->orders_found = orders_found;
    out->quads = quads;
    out->complete = !(at_edge || ar->ambiguous);
    out->doubtful = hw_take(&ctx->search, (size_t)count + 1);
    out->lengths = hw_take(&ctx->search, (size_t)(count + 1) * sizeof(double));
    if (!out->doubtful || !out->lengths)
        return HW_FAIL;
    for (int k = 0; k < count; k++) {
        out->doubtful[k] = anchored ? an->synthetic[k] : 0;
        const hw_obox *b = &HW_BOX(ctx, lines.id[k]);
        out->lengths[k] = (b->ink == b->ink ? b->ink : b->a1 - b->a0) / b->h;
    }
    int err;
    out->fingerprint = hw_read_crop(ctx, d, found.crop, &err);
    if (err)
        return err;
    out->fingerprint_other = hw_read_crop(ctx, d, found.other_crop, &err);
    if (err)
        return err;
    out->hypothesis = found.hypothesis;
    out->optional = found.optional;
    out->single = found.optional && found.loose >= 0;
    if (found.hypothesis) {
        out->has_not_found = 1;
        lines_found(&out->not_found, count + 1, at_edge, 0);
    }
    out->left = left.n;
    out->left_out = hw_take(&ctx->search, (size_t)(5 * left.n + 1) * sizeof(double));
    if (!out->left_out)
        return HW_FAIL;
    for (int i = 0; i < left.n; i++) {
        const hw_obox *b = &HW_BOX(ctx, left.id[i]);
        double x, y;
        hw_box_center(b, &x, &y);
        out->left_out[5 * i] = b->score;
        out->left_out[5 * i + 1] = (b->a1 - b->a0) / b->h;
        out->left_out[5 * i + 2] = card_of(ctx, d, x, y) != g;
        hw_to_photo(d, x, y, &out->left_out[5 * i + 3], &out->left_out[5 * i + 4]);
    }
    out->numbers_linked = nr.nlinked;
    out->numbers_read = nr.nread;
    out->anchored = anchored;
    out->numbers_incoherent = incoherent;
    out->numbers_checked = checked;
    out->cut_after_n = cut.after_n;
    memcpy(out->cut_after, cut.after, sizeof cut.after);
    out->merged = merged;
    out->fill = ctx->fill;
    /* lines of the Word Check Code channel on the document, longest first, and their crops */
    const hw_ids *code = &d->lines[HW_LINE_CODE];
    hw_ids codes = hw_ids_take(ctx, code->n);
    if (codes.n < 0)
        return HW_FAIL;
    for (int i = 0; i < code->n; i++) {
        double x, y;
        hw_box_center(&HW_BOX(ctx, code->id[i]), &x, &y);
        if (hw_in_document(ctx, d, x, y, g))
            ids_append(&codes, code->id[i]);
    }
    hw_sort_longest_first(ctx, &codes);
    out->codes = codes.n;
    out->code_outlines = hw_take(&ctx->search, (size_t)(8 * codes.n + 1) * sizeof(double));
    out->code_crops = hw_take(&ctx->search, (size_t)(codes.n + 1) * sizeof(hw_crop *));
    if (!out->code_outlines || !out->code_crops)
        return HW_FAIL;
    static const double plain[3] = {0.0, 0.5, 0.5};
    for (int i = 0; i < codes.n; i++) {
        double *q = out->code_outlines + 8 * i;
        hw_box_quad(&HW_BOX(ctx, codes.id[i]), plain, q);
        for (int j = 0; j < 4; j++)
            hw_to_photo(d, q[2 * j], q[2 * j + 1], &q[2 * j], &q[2 * j + 1]);
        hw_crop *c = hw_fp_crop(ctx, d, codes.id[i], s->crop_variants[0], &err);
        if (!c)
            return err;
        c->box = -1;
        out->code_crops[i] = c;
    }
    if (code_crop) {
        /* the line of the list read as the code, cut again from its frame fitted to its ink */
        hw_crop *c = hw_read_crop(ctx, d, code_crop, &err);
        if (err)
            return err;
        out->codes = 1;
        out->code_crops[0] = c;
    }
    /* lines of the fingerprint and other-text channels left out of the reading, longest first */
    hw_ids more = hw_ids_take(ctx, d->lines[HW_LINE_FINGERPRINT].n + d->lines[HW_LINE_OTHER_TEXT].n);
    hw_ids removed_taken = ids_copy(ctx, &taken, 0);
    if (more.n < 0 || removed_taken.n < 0)
        return HW_FAIL;
    const int roles[2] = {HW_LINE_FINGERPRINT, HW_LINE_OTHER_TEXT};
    for (int t = 0; t < 2; t++)
        for (int i = 0; i < d->lines[roles[t]].n; i++) {
            const int b = d->lines[roles[t]].id[i];
            double x, y;
            hw_box_center(&HW_BOX(ctx, b), &x, &y);
            if (!hw_in_document(ctx, d, x, y, g) || hw_covered(ctx, &taken, b))
                continue;
            int holds = 0;
            for (int k = 0; k < lines.n && !holds; k++) {
                double wx, wy;
                hw_box_center(&HW_BOX(ctx, lines.id[k]), &wx, &wy);
                holds = hw_covers(&HW_BOX(ctx, b), wx, wy, 0.2, 0.6);
            }
            if (!holds)
                ids_append(&more, b);
        }
    hw_sort_longest_first(ctx, &more);
    out->codes_more = more.n;
    out->code_more = hw_take(&ctx->search, (size_t)(more.n + 1) * sizeof(hw_crop *));
    if (!out->code_more)
        return HW_FAIL;
    for (int i = 0; i < more.n; i++) {
        hw_crop *c = hw_fp_crop(ctx, d, more.id[i], s->crop_variants[0], &err);
        if (!c)
            return err;
        c->box = -1;
        out->code_more[i] = c;
    }
    /* words held by a card kernel (in this document or another one) */
    for (int k = 0; k < ar->docs.n; k++)
        out->cards_held |= ar->docs.key[k] >= 0;
    return FOUND;
}


