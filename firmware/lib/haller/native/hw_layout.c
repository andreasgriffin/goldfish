/*
 * Layout of the boxes of the context: lines, columns and grids, computed by the functions of harness.c on arrays
 * of their fields.
 */
#include "hw_read.h"

/* ---------- fields of the boxes for the functions of harness.c ---------- */

typedef struct {
    double *a0, *a1, *c, *h;
    int64_t *px, *before;
} fields;

/* the fields of the boxes `ids` (n of them, capacity cap), from the scratch arena `a` */
static int gather(hw_ctx *ctx, hw_arena *a, const int32_t *ids, int n, int cap, fields *f)
{
    f->a0 = hw_take(a, (size_t)(cap + 1) * sizeof(double));
    f->a1 = hw_take(a, (size_t)(cap + 1) * sizeof(double));
    f->c = hw_take(a, (size_t)(cap + 1) * sizeof(double));
    f->h = hw_take(a, (size_t)(cap + 1) * sizeof(double));
    f->px = hw_take(a, (size_t)(cap + 1) * sizeof(int64_t));
    f->before = hw_take(a, (size_t)(cap + 1) * sizeof(int64_t));
    if (a->failed)
        return HW_FAIL;
    for (int i = 0; i < n; i++) {
        const hw_obox *b = &HW_BOX(ctx, ids[i]);
        f->a0[i] = b->a0, f->a1[i] = b->a1, f->c[i] = b->c, f->h[i] = b->h;
        f->px[i] = f->before[i] = b->pixels;
    }
    return 0;
}

/* the boxes that took others in (their pixel count changed) get the fields the merges gave them */
static void scatter(hw_ctx *ctx, const int32_t *ids, int n, const fields *f)
{
    for (int i = 0; i < n; i++)
        if (f->px[i] != f->before[i]) {
            hw_obox *b = &HW_BOX(ctx, ids[i]);
            b->a0 = f->a0[i], b->a1 = f->a1[i], b->c = f->c[i], b->h = f->h[i], b->pixels = f->px[i];
        }
}

/* a trial of the layout dropped: the search part and the box table cut back to where they were before it (mark, n
   boxes), when nothing kept refers to what the trial made. Board only (HW_LEAN_SEARCH): on the desktop the box table
   has a fixed place and the search objects are given back with the search. Poison builds overwrite what is given
   back. */
#ifdef HW_LEAN_SEARCH
void hw_trial_back(hw_ctx *ctx, uint8_t *mark, int n)
{
#ifdef HW_KEEP_POISON
    if (mark && !ctx->search.failed && mark <= ctx->search.next)
        memset(mark, 0xA5, (size_t)(ctx->search.next - mark));
    for (int b = n; b < ctx->nboxes; b++)
        memset(&HW_BOX(ctx, b), 0xA5, sizeof(hw_obox));
#endif
    hw_rewind(&ctx->search, mark);
    hw_boxes_back(ctx, n);
}
#define TRIAL_START uint8_t *const trial_mark = ctx->search.next; const int trial_boxes = ctx->nboxes
#define TRIAL_BACK() hw_trial_back(ctx, trial_mark, trial_boxes)
#else
#define TRIAL_START
#define TRIAL_BACK() ((void)0)
#endif

/* copies of the boxes, in a new list */
int (hw_copies)(hw_ctx *ctx, const hw_ids *boxes, hw_ids *out)
{
    *out = hw_ids_take(ctx, boxes->n);
    if (out->n < 0)
        return HW_FAIL;
    for (int i = 0; i < boxes->n; i++) {
        const int c = hw_box_copy(ctx, boxes->id[i]);
        if (c < 0)
            return HW_FAIL;
        out->id[out->n++] = c;
    }
    return 0;
}

#if defined(HW_MEMORY_STATS) && defined(HW_LEAN_SEARCH)
int hw_copies_noted(hw_ctx *ctx, const hw_ids *boxes, hw_ids *out, const char *file, int line)
{
    const int done = (hw_copies)(ctx, boxes, out);
    if (!done)
        for (int i = 0; i < out->n; i++)
            hw_stat_box_site(out->id[i], file, line);
    return done;
}
#endif

int hw_word_count(const hw_cols *cols)
{
    int n = 0;
    for (int i = 0; i < cols->n; i++)
        n += cols->col[i].n;
    return n;
}

/* 1 if n is one of the seed lengths (seed_lengths); with words_only: n is words_only, or words_only + 1 (the last
   word of the seed written too, left out of the result) */
int hw_valid_count(const hw_ctx *ctx, int n)
{
    if (ctx->words_only)
        return n == ctx->words_only || n == ctx->words_only + 1;
    for (int i = 0; i < ctx->s->seed_lengths_count; i++)
        if ((double)n == ctx->s->seed_lengths[i])
            return 1;
    return 0;
}

/* columns of `count` lists from the search arena */
static int cols_take(hw_ctx *ctx, int count, hw_cols *out)
{
    out->col = hw_take(&ctx->search, (size_t)(count + 1) * sizeof(hw_ids));
    out->n = 0;
    return out->col ? 0 : -1;
}

/* ---------- lines, rows and grids ---------- */

/* the columns of lines of the boxes (hw_group_lines), the boxes merged in place */
int hw_group_boxes(hw_ctx *ctx, const hw_ids *boxes, hw_cols *out)
{
    const hw_settings *s = ctx->s;
    const int n = boxes->n;
    out->n = 0;
    out->col = NULL;
    if (!n)
        return cols_take(ctx, 0, out);
    hw_arena a = hw_scratch(ctx);
    fields f;
    int32_t *heads = hw_take(&a, ((size_t)n * n + 1) * sizeof(int32_t)), *lengths = hw_take(&a, (size_t)n * sizeof(int32_t));
    const size_t wsize = (size_t)n * 32 + 64;
    void *work = hw_take(&a, wsize);
    if (a.failed || gather(ctx, &a, boxes->id, n, n, &f))
        return HW_FAIL;
    const int count = hw_group_lines(n, f.a0, f.a1, f.c, f.h, f.px, s->column_gap, s->same_word, s->same_line,
                                            heads, lengths, work, wsize);
    if (count < 0)
        return HW_FAIL;
    scatter(ctx, boxes->id, n, &f);
    if (cols_take(ctx, count, out))
        return HW_FAIL;
    int at = 0;
    for (int k = 0; k < count; k++) {
        hw_ids col = hw_ids_take(ctx, lengths[k]);
        if (col.n < 0)
            return HW_FAIL;
        for (int i = 0; i < lengths[k]; i++)
            col.id[col.n++] = boxes->id[heads[at + i]];
        at += lengths[k];
        out->col[out->n++] = col;
    }
    return 0;
}

static int compare_c(const void *x, const void *y, const void *context)
{
    const hw_ctx *ctx = context;
    const double a = HW_BOX(ctx, *(const int32_t *)x).c, b = HW_BOX(ctx, *(const int32_t *)y).c;
    return a < b ? -1 : (b < a ? 1 : 0);
}

static int compare_a0(const void *x, const void *y, const void *context)
{
    const hw_ctx *ctx = context;
    const double a = HW_BOX(ctx, *(const int32_t *)x).a0, b = HW_BOX(ctx, *(const int32_t *)y).a0;
    return a < b ? -1 : (b < a ? 1 : 0);
}

/* stable sort of the ids by the center c of their box, or by a0 */
void hw_sort_ids(hw_ctx *ctx, hw_ids *ids, int by_a0)
{
    hw_arena a = hw_scratch(ctx);
    int32_t *tmp = hw_take(&a, (size_t)(ids->n + 1) * sizeof(int32_t));
    hw_stable_sort(ids->id, (size_t)ids->n, sizeof(int32_t), by_a0 ? compare_a0 : compare_c, ctx, tmp);
}

/* rows of the boxes across the document (hw_rows_across), top to bottom; the boxes themselves, not copies */
int hw_rows_boxes(hw_ctx *ctx, const hw_ids *boxes, double h, hw_cols *out)
{
    hw_ids ordered = hw_ids_take(ctx, boxes->n);
    if (ordered.n < 0)
        return HW_FAIL;
    memcpy(ordered.id, boxes->id, (size_t)boxes->n * sizeof(int32_t));
    ordered.n = boxes->n;
    hw_sort_ids(ctx, &ordered, 0);
    out->n = 0;
    if (!ordered.n)
        return cols_take(ctx, 0, out);
    hw_arena a = hw_scratch(ctx);
    double *c = hw_take(&a, (size_t)ordered.n * sizeof(double)), *bh = hw_take(&a, (size_t)ordered.n * sizeof(double));
    int32_t *row = hw_take(&a, (size_t)ordered.n * sizeof(int32_t));
    if (a.failed)
        return HW_FAIL;
    for (int i = 0; i < ordered.n; i++)
        c[i] = HW_BOX(ctx, ordered.id[i]).c, bh[i] = HW_BOX(ctx, ordered.id[i]).h;
    const int count = hw_rows_across(c, bh, ordered.n, h, ctx->s->same_line, row);
    if (cols_take(ctx, count, out))
        return HW_FAIL;
    for (int r = 0; r < count; r++) {
        int len = 0;
        for (int i = 0; i < ordered.n; i++)
            len += row[i] == r;
        out->col[r] = hw_ids_take(ctx, len);
        if (out->col[r].n < 0)
            return HW_FAIL;
    }
    out->n = count;
    for (int i = 0; i < ordered.n; i++)
        out->col[row[i]].id[out->col[row[i]].n++] = ordered.id[i];
    return 0;
}

/* number of pieces of a row sorted along the text, split at gaps wider than grid_word_gap heights */
int hw_piece_count(const hw_ctx *ctx, const hw_ids *row, double h)
{
    int n = 1;
    for (int i = 1; i < row->n; i++)
        n += HW_BOX(ctx, row->id[i]).a0 - HW_BOX(ctx, row->id[i - 1]).a1 > ctx->s->grid_word_gap * h;
    return n;
}

/* the columns of a grid of cells (cells[r * m + j], -1 past the end) of the records `objects` */
static int grid_cols(hw_ctx *ctx, const int32_t *cells, int rows, int m, const int32_t *objects, hw_cols *out)
{
    if (cols_take(ctx, m, out))
        return HW_FAIL;
    for (int j = 0; j < m; j++) {
        hw_ids col = hw_ids_take(ctx, rows);
        if (col.n < 0)
            return HW_FAIL;
        for (int r = 0; r < rows; r++)
            if (cells[r * m + j] >= 0)
                col.id[col.n++] = objects[cells[r * m + j]];
        out->col[out->n++] = col;
    }
    return 0;
}

/* columns of a grid of words (hw_grid_columns): 1 and the columns (of copies), 0 for no grid, -1 on error */
int hw_grid_boxes(hw_ctx *ctx, const hw_ids *boxes, hw_cols *out)
{
    const hw_settings *s = ctx->s;
    if (boxes->n < 4)
        return 0;
    TRIAL_START;
    hw_ids copies;
    if (hw_copies(ctx, boxes, &copies))
        return HW_FAIL;
    const int n = copies.n;
    hw_arena a = hw_scratch(ctx);
    fields f;
    int32_t *cells = hw_take(&a, ((size_t)n * n + 1) * sizeof(int32_t)), rows;
    const size_t wsize = (size_t)n * 56 + 128;
    void *work = hw_take(&a, wsize);
    if (a.failed || gather(ctx, &a, copies.id, n, n, &f))
        return HW_FAIL;
    const int m = hw_grid_columns(n, f.a0, f.a1, f.c, f.h, f.px, s->grid_word_gap, s->min_grid_rows_share,
                                         s->same_line, cells, &rows, work, wsize);
    if (m <= 0) {
        if (!m)
            TRIAL_BACK();   /* no grid: the copies are not kept */
        return m;
    }
    scatter(ctx, copies.id, n, &f);
    return grid_cols(ctx, cells, rows, m, copies.id, out) ? -1 : 1;
}

/* aligned columns (hw_aligned_columns): 1 and the columns (copies and pieces cut), 0 for none, -1 on error */
int hw_aligned_boxes(hw_ctx *ctx, const hw_ids *boxes, hw_cols *out)
{
    const hw_settings *s = ctx->s;
    if (boxes->n < 4)
        return 0;
    TRIAL_START;
    hw_ids copies;
    if (hw_copies(ctx, boxes, &copies))
        return HW_FAIL;
    const int n = copies.n;
    fields f;
    int32_t *origin, *cells;
    int32_t rows, records;
    int m;
#ifdef HW_LEAN_GRID
    /* board: a first run with room for 4 n + 8 records, and the full capacity only when it runs out (-1: the same
       run again, on fields gathered again); the cells (rows x columns <= capacity, as the run's own cell array) in
       capacity values instead of n x capacity */
    for (int full = 0; full < 2; full++) {
        const int cap = full ? n * (n + 2) + 8 : 4 * n + 8;
        hw_arena a = hw_scratch(ctx);
        origin = hw_take(&a, (size_t)cap * sizeof(int32_t));
        cells = hw_take(&a, ((size_t)cap + 1) * sizeof(int32_t));
        const size_t wsize = (size_t)cap * 96 + (size_t)n * 16 + 256;
        void *work = hw_take(&a, wsize);
        if (a.failed || gather(ctx, &a, copies.id, n, cap, &f))
            return HW_FAIL;
        m = hw_aligned_columns(n, cap, f.a0, f.a1, f.c, f.h, f.px, origin, s->piece_gap, s->alignment,
                               s->min_grid_rows_share, s->min_cut_length, s->min_word_length, s->same_line, cells,
                               &rows, &records, work, wsize);
        if (m >= 0)
            break;
    }
#else
    const int cap = n * (n + 2) + 8;
    hw_arena a = hw_scratch(ctx);
    origin = hw_take(&a, (size_t)cap * sizeof(int32_t));
    cells = hw_take(&a, ((size_t)n * cap + 1) * sizeof(int32_t));
    const size_t wsize = (size_t)cap * 96 + (size_t)n * 16 + 256;
    void *work = hw_take(&a, wsize);
    if (a.failed || gather(ctx, &a, copies.id, n, cap, &f))
        return HW_FAIL;
    m = hw_aligned_columns(n, cap, f.a0, f.a1, f.c, f.h, f.px, origin, s->piece_gap, s->alignment,
                           s->min_grid_rows_share, s->min_cut_length, s->min_word_length, s->same_line, cells,
                           &rows, &records, work, wsize);
#endif
    if (m <= 0) {
        if (!m)
            TRIAL_BACK();   /* no aligned columns: the copies are not kept */
        return m;
    }
    /* the boxes, then the pieces cut (copies of the box they come from, with their own fields) */
    int32_t *objects = hw_take(&ctx->search, (size_t)(records + 1) * sizeof(int32_t));
    if (!objects)
        return HW_FAIL;
    for (int r = 0; r < records; r++) {
        if (r < n) {
            objects[r] = copies.id[r];
            if (f.px[r] == f.before[r])
                continue;
        } else {
            objects[r] = hw_box_copy(ctx, copies.id[origin[r]]);
            if (objects[r] < 0)
                return HW_FAIL;
        }
        hw_obox *b = &HW_BOX(ctx, objects[r]);
        b->a0 = f.a0[r], b->a1 = f.a1[r], b->c = f.c[r], b->h = f.h[r], b->pixels = f.px[r];
    }
    return grid_cols(ctx, cells, rows, m, objects, out) ? -1 : 1;
}

/* rows of words (hw_row_words): 1 and the rows of words (copies), 0 for none, -1 on error */
int hw_row_words_boxes(hw_ctx *ctx, const hw_ids *boxes, int chained, hw_cols *out)
{
    const hw_settings *s = ctx->s;
    if (boxes->n < s->min_row_words)
        return 0;
    TRIAL_START;
    hw_ids copies;
    if (hw_copies(ctx, boxes, &copies))
        return HW_FAIL;
    const int n = copies.n;
    hw_arena a = hw_scratch(ctx);
    fields f;
    int32_t *words = hw_take(&a, (size_t)(n + 1) * sizeof(int32_t)), *lengths = hw_take(&a, (size_t)(n + 1) * sizeof(int32_t));
    const size_t wsize = (size_t)4 * n * n + (size_t)64 * n + 256;
    void *work = hw_take(&a, wsize);
    if (a.failed || gather(ctx, &a, copies.id, n, n, &f))
        return HW_FAIL;
    const int rows = hw_row_words(n, f.a0, f.a1, f.c, f.h, f.px, chained, s->min_row_words,
                                         s->min_row_word_length, s->grid_word_gap, s->same_line, words, lengths, work, wsize);
    if (rows <= 0) {
        if (!rows)
            TRIAL_BACK();   /* no rows: the copies are not kept */
        return rows;
    }
    scatter(ctx, copies.id, n, &f);
    if (cols_take(ctx, rows, out))
        return HW_FAIL;
    int at = 0;
    for (int r = 0; r < rows; r++) {
        hw_ids row = hw_ids_take(ctx, lengths[r]);
        if (row.n < 0)
            return HW_FAIL;
        for (int i = 0; i < lengths[r]; i++)
            row.id[row.n++] = copies.id[words[at + i]];
        at += lengths[r];
        out->col[out->n++] = row;
    }
    return 1;
}

/* one line covering the boxes of the row: a copy of the first, merged with the others */
int hw_merged_line(hw_ctx *ctx, const hw_ids *row)
{
    const int line = hw_box_copy(ctx, row->id[0]);
    if (line < 0)
        return HW_FAIL;
    hw_obox *l = &HW_BOX(ctx, line);
    for (int i = 1; i < row->n; i++) {
        const hw_obox *o = &HW_BOX(ctx, row->id[i]);
        /* each bound replaced only by a value strictly beyond it (on equal values the first box is kept) */
        if (o->a0 < l->a0)
            l->a0 = o->a0;
        if (o->a1 > l->a1)
            l->a1 = o->a1;
        const int64_t n = l->pixels + o->pixels;
        l->c = (l->c * (double)l->pixels + o->c * (double)o->pixels) / (double)n;
        if (o->h > l->h)
            l->h = o->h;
        l->pixels = n;
    }
    return line;
}

/* 1 and the columns of a valid word count (lines, a grid, or aligned columns, in that order), 0 for none */
int hw_word_columns(hw_ctx *ctx, const hw_ids *boxes, hw_cols *out)
{
    hw_ids copies;
    if (hw_copies(ctx, boxes, &copies) || hw_group_boxes(ctx, &copies, out))
        return HW_FAIL;
    if (hw_valid_count(ctx, hw_word_count(out)))
        return 1;
    /* (both are computed before either is tested, so that the boxes they copy are allocated in this order) */
    hw_cols grid, aligned;
    const int g = hw_grid_boxes(ctx, boxes, &grid), al = hw_aligned_boxes(ctx, boxes, &aligned);
    if (g < 0 || al < 0)
        return HW_FAIL;
    if (g && hw_valid_count(ctx, hw_word_count(&grid))) {
        *out = grid;
        return 1;
    }
    if (al && hw_valid_count(ctx, hw_word_count(&aligned))) {
        *out = aligned;
        return 1;
    }
    return 0;
}

/* 1 if the spans leave no gap of column_gap heights inside the corridor (c0, c1); spans sorted in place */
static int span_compare(const void *x, const void *y, const void *context)
{
    (void)context;
    const double *a = x, *b = y;
    if (a[0] != b[0])
        return a[0] < b[0] ? -1 : 1;
    return a[1] < b[1] ? -1 : (b[1] < a[1] ? 1 : 0);
}

int hw_closes(hw_ctx *ctx, double *spans, int n, double c0, double c1, double h)
{
    hw_arena a = hw_scratch(ctx);
    double *tmp = hw_take(&a, (size_t)(2 * n + 2) * sizeof(double));
    if (!tmp)
        return HW_FAIL;
    hw_stable_sort(spans, (size_t)n, 2 * sizeof(double), span_compare, NULL, tmp);
    double edge = c0, widest = 0.0;
    for (int i = 0; i < n; i++) {
        const double a0 = spans[2 * i], a1 = spans[2 * i + 1];
        if (a1 <= c0 || a0 >= c1)
            continue;
        if (a0 - edge > widest)
            widest = a0 - edge;
        if (a1 > edge)
            edge = a1;
    }
    if (c1 - edge > widest)
        widest = c1 - edge;
    return widest < ctx->s->column_gap * h;
}

/*
 * Columns found once one or two rows that bridge the corridors between them are left out (the first, the last,
 * the first two, the last two, or the first and the last): 1 and (columns, rows left out), 0 for none, -1 on error.
 */
int hw_bridged_columns(hw_ctx *ctx, const hw_ids *boxes, hw_cols *columns, hw_cols *removed_rows)
{
    if (boxes->n < ctx->s->min_group_words + 1)
        return 0;
    const double h = hw_median_height(ctx, boxes);
    hw_cols rows;
    if (hw_rows_boxes(ctx, boxes, h, &rows))
        return HW_FAIL;
    const int n = rows.n;
    const int sets[5][2] = {{0, -1}, {n - 1, -1}, {0, 1}, {n - 2, n - 1}, {0, n - 1}};
    TRIAL_START;
    for (int t = 0; t < 5; t++) {
        if (t)
            TRIAL_BACK();   /* the trial before found nothing (it would have returned): nothing of it is kept */
        const int k = sets[t][1] == -1 ? 1 : 2;
        const int distinct = k == 1 || sets[t][0] != sets[t][1] ? k : 1;
        if (n - distinct < 2 || distinct < k)
            continue;
        hw_ids body = hw_ids_take(ctx, boxes->n);
        if (body.n < 0)
            return HW_FAIL;
        for (int i = 0; i < n; i++)
            if (i != sets[t][0] && (k == 1 || i != sets[t][1]))
                for (int j = 0; j < rows.col[i].n; j++)
                    body.id[body.n++] = rows.col[i].id[j];
        hw_ids copies;
        hw_cols cols;
        if (hw_copies(ctx, &body, &copies) || hw_group_boxes(ctx, &copies, &cols))
            return HW_FAIL;
        if (cols.n < 2 || !hw_valid_count(ctx, hw_word_count(&cols))) {
            const int g = hw_grid_boxes(ctx, &body, &cols);
            if (g < 0)
                return HW_FAIL;
            if (!g || !hw_valid_count(ctx, hw_word_count(&cols)))
                continue;
        }
        double *corridors = hw_take(&ctx->search, (size_t)(2 * cols.n + 2) * sizeof(double));
        if (!corridors)
            return HW_FAIL;
        int open = 1;
        for (int i = 0; i + 1 < cols.n; i++) {
            double hi = 0, lo = 0;
            for (int j = 0; j < cols.col[i].n; j++)
                if (!j || HW_BOX(ctx, cols.col[i].id[j]).a1 > hi)
                    hi = HW_BOX(ctx, cols.col[i].id[j]).a1;
            for (int j = 0; j < cols.col[i + 1].n; j++)
                if (!j || HW_BOX(ctx, cols.col[i + 1].id[j]).a0 < lo)
                    lo = HW_BOX(ctx, cols.col[i + 1].id[j]).a0;
            corridors[2 * i] = hi;
            corridors[2 * i + 1] = lo;
            if (lo <= hi)
                open = 0;
        }
        if (!open)
            continue;
        /* the rows left out overlap a corridor, and close one of them */
        int overlap = 0, total = 0;
        for (int r = 0; r < k; r++)
            total += rows.col[sets[t][r]].n;
        double *spans = hw_take(&ctx->search, (size_t)(2 * total + 2) * sizeof(double));
        if (!spans)
            return HW_FAIL;
        int m = 0;
        for (int r = 0; r < k; r++) {
            const hw_ids *row = &rows.col[sets[t][r]];
            for (int j = 0; j < row->n; j++) {
                const hw_obox *b = &HW_BOX(ctx, row->id[j]);
                spans[2 * m] = b->a0;
                spans[2 * m + 1] = b->a1;
                m++;
                for (int i = 0; i + 1 < cols.n; i++)
                    if (b->a0 < corridors[2 * i + 1] && b->a1 > corridors[2 * i])
                        overlap = 1;
            }
        }
        if (!overlap)
            continue;
        int closed = 0;
        for (int i = 0; i + 1 < cols.n && !closed; i++) {
            double *copy = hw_take(&ctx->search, (size_t)(2 * m + 2) * sizeof(double));
            if (!copy)
                return HW_FAIL;
            memcpy(copy, spans, (size_t)(2 * m) * sizeof(double));
            const int c = hw_closes(ctx, copy, m, corridors[2 * i], corridors[2 * i + 1], h);
            if (c < 0)
                return HW_FAIL;
            closed = c;
        }
        if (closed) {
            *columns = cols;
            if (cols_take(ctx, k, removed_rows))
                return HW_FAIL;
            for (int r = 0; r < k; r++)
                removed_rows->col[removed_rows->n++] = rows.col[sets[t][r]];
            return 1;
        }
    }
    return 0;
}

/* 1 if, in a column of at least min_column_lines lines, double_lines_share of the lines hold two words apart */
int hw_double_lines(hw_ctx *ctx, const hw_cols *columns, const hw_ids *boxes)
{
    const hw_settings *s = ctx->s;
    if (!boxes->n)
        return 0;
    const double h = hw_median_height(ctx, boxes);
    hw_ids pieces = hw_ids_take(ctx, boxes->n);
    if (pieces.n < 0)
        return HW_FAIL;
    for (int ci = 0; ci < columns->n; ci++) {
        const hw_ids *column = &columns->col[ci];
        if (column->n < s->min_column_lines)
            continue;
        int doubled = 0;
        for (int li = 0; li < column->n; li++) {
            const hw_obox *line = &HW_BOX(ctx, column->id[li]);
            pieces.n = 0;
            for (int i = 0; i < boxes->n; i++) {
                double x, y;
                hw_box_center(&HW_BOX(ctx, boxes->id[i]), &x, &y);
                if (hw_covers(line, x, y, 0.2, 0.6))
                    pieces.id[pieces.n++] = boxes->id[i];
            }
            hw_sort_ids(ctx, &pieces, 1);
            double reach = -__builtin_inf();
            for (int i = 0; i < pieces.n; i++) {
                const hw_obox *b = &HW_BOX(ctx, pieces.id[i]);
                if (reach > -__builtin_inf() && b->a0 - reach > s->double_lines_gap * h) {
                    doubled++;
                    break;
                }
                if (b->a1 > reach)
                    reach = b->a1;
            }
        }
        if (doubled >= s->double_lines_share * column->n)
            return 1;
    }
    return 0;
}
