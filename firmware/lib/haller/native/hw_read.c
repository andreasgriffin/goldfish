/*
 * Context of the reading of a seed (hw_read.h): the outputs of the networks on a crop, kept once per crop for the
 * reading of a photo, and the reading of a line as a fingerprint or a Word Check Code.
 */
#include "hw_read.h"
#if defined(HW_DETECTOR_ORIENT) && defined(HW8_BENCH)
#include <stdlib.h>

#include "int8/hw8_bench.h"
#endif
#ifdef HW_MEMORY_STATS
#include <stdio.h>
#endif

/* ---------- tables of the CTC lattices of the fingerprint and of the Word Check Code ---------- */

#if !defined(HW_LEAN_SEARCH) || defined(HW_MEMORY_STATS)
/* class of the reader of a character a-z or 0-9 */
static int class_of(char c)
{
    return c >= 'a' && c <= 'z' ? 1 + (c - 'a') : HW_FIRST_DIGIT + (c - '0');
}

/* prefixes allowed before a fingerprint and before a Word Check Code, and the 16 symbols of each */
static const char *const FP_PREFIXES[] = {"", "fp", "xfp", "mfp", "fingerprint"};
static const char *const CODE_PREFIXES[] = {"", "code", "checkcode", "check", "cc", "mcc"};
static const char FP_SYMBOLS[] = "0123456789abcdef";
static const char CODE_SYMBOLS[] = "ghjkmnpqrstuwxyz";
#define FP_LENGTH 8
#define CODE_LENGTH 6

static void lattice_tables(hw_lattice_tables *t, const char *const *prefixes, int count, const char *symbols,
                           int length)
{
    memset(t, 0, sizeof *t);
    t->count = count;
    t->length = length;
    int longest = 1;
    for (int k = 0; k < count; k++) {
        const int n = (int)strlen(prefixes[k]);
        if (n > longest)
            longest = n;
    }
    t->longest = longest;
    for (int j = 0; j < 16; j++)
        t->classes[j] = class_of(symbols[j]);
    for (int k = 0; k < count; k++) {
        const char *p = prefixes[k];
        const int n = (int)strlen(p);
        for (int i = 0; i < n; i++) {
            t->labels[k * longest + i] = class_of(p[i]);
            t->valid[k * longest + i] = 1.0;
            t->differs[k * longest + i] = (i > 0 && p[i] != p[i - 1]) ? 1.0 : 0.0;
        }
        t->last[k] = n - 1;
        const int last = n - 1 > 0 ? n - 1 : 0;
        for (int j = 0; j < 16; j++)
            t->same_as_last[k * 16 + j] = n > 0 && t->classes[j] == t->labels[k * longest + last];
    }
}

#endif

#ifdef HW_LEAN_SEARCH
/* the tables as constant data (flash on a microcontroller); bench builds check them against lattice_tables */
#include "hw_lattice_data.h"
#ifdef HW_MEMORY_STATS
static int same_tables(const hw_lattice_tables *a, const hw_lattice_tables *b)
{
    return a->count == b->count && a->longest == b->longest && a->length == b->length
        && !memcmp(a->labels, b->labels, sizeof a->labels) && !memcmp(a->valid, b->valid, sizeof a->valid)
        && !memcmp(a->differs, b->differs, sizeof a->differs) && !memcmp(a->last, b->last, sizeof a->last)
        && !memcmp(a->same_as_last, b->same_as_last, sizeof a->same_as_last)
        && !memcmp(a->classes, b->classes, sizeof a->classes);
}
#endif

static void ensure_tables(void)
{
#ifdef HW_MEMORY_STATS
    static int checked;
    if (!checked) {
        static hw_lattice_tables t;
        lattice_tables(&t, FP_PREFIXES, 5, FP_SYMBOLS, FP_LENGTH);
        int same = same_tables(&t, &FP_TABLES);
        lattice_tables(&t, CODE_PREFIXES, 6, CODE_SYMBOLS, CODE_LENGTH);
        same &= same_tables(&t, &CODE_TABLES);
        lattice_tables(&t, FP_PREFIXES, 5, FP_SYMBOLS, FP_LENGTH - 1);
        same &= same_tables(&t, &FP7_TABLES);
        lattice_tables(&t, FP_PREFIXES, 5, FP_SYMBOLS, FP_LENGTH + 1);
        same &= same_tables(&t, &FP9_TABLES);
        fprintf(stderr, "LATTICETABLES %s\n", same ? "same" : "DIFFER");
        checked = 1;
    }
#endif
}
#else
static hw_lattice_tables FP_TABLES, CODE_TABLES, FP7_TABLES, FP9_TABLES;
static int tables_ready;

static void ensure_tables(void)
{
    if (!tables_ready) {
        lattice_tables(&FP_TABLES, FP_PREFIXES, 5, FP_SYMBOLS, FP_LENGTH);
        lattice_tables(&CODE_TABLES, CODE_PREFIXES, 6, CODE_SYMBOLS, CODE_LENGTH);
        lattice_tables(&FP7_TABLES, FP_PREFIXES, 5, FP_SYMBOLS, FP_LENGTH - 1);
        lattice_tables(&FP9_TABLES, FP_PREFIXES, 5, FP_SYMBOLS, FP_LENGTH + 1);
        tables_ready = 1;
    }
}

#endif

/* the tables of the fingerprint lattice of `length` digits (7, 8 or 9), or of the Word Check Code (length 6) */
const hw_lattice_tables *hw_lattice(int length)
{
    ensure_tables();
    return length == 6 ? &CODE_TABLES : length == 7 ? &FP7_TABLES : length == 9 ? &FP9_TABLES : &FP_TABLES;
}

/* ---------- context ---------- */

int hw_ctx_init(hw_ctx *ctx, const hw_settings *s, const hw_engine *e, void *buffer, size_t size, void *search,
                size_t search_size, void *scratch, size_t scratch_size)
{
    memset(ctx, 0, sizeof *ctx);
    ctx->s = s;
    ctx->e = e;
    ctx->base = buffer;
    ctx->size = size;
    ctx->search_base = search;
    ctx->search_size = search_size;
    ctx->scratch = scratch;
    ctx->scratch_size = scratch_size;
    ensure_tables();
    hw_ctx_clear(ctx);
    if (!ctx->memo || hw_ctx_photo(ctx, NULL, 0, 0))
        return -1;
    return 0;
}

int hw_ctx_photo(hw_ctx *ctx, const uint8_t *photo, int pw, int ph)
{
    ctx->search = hw_arena_of(ctx->search_base, ctx->search_size);
    ctx->search.high = ctx->marks ? &ctx->marks->search : NULL;
    ctx->photo = photo;
#ifdef HW_ROW_SOURCE
    ctx->rows = NULL;
#endif
    ctx->pw = pw;
    ctx->ph = ph;
    ctx->det = NULL;
    ctx->nreduced = 0;
    ctx->stats = NULL;
    ctx->crops = NULL;
    ctx->ncrops = 0;
    ctx->crop_capacity = 0;
    ctx->fitted = NULL;
    ctx->search_gen = 1;
    ctx->analysis_whole = 0;
#ifdef HW_LEAN_SEARCH
    ctx->analysis_keep = 0;
#endif
    ctx->tried_lines = 0;
    ctx->fill = 0;
    ctx->nboxes = 0;
    ctx->det_boxes = 0;
    ctx->box_capacity = HW_BOX_CAPACITY;
#ifdef HW_LEAN_SEARCH
    ctx->ndirs = 0;
    /* box 0 in the last slot of the search part; the slots are taken from the arena's end by hw_box_new */
    if (!ctx->search_base || ctx->search_size < sizeof(hw_obox))
        return -1;
    ctx->boxes = (hw_obox *)(ctx->search_base + (ctx->search_size / 8 * 8) - sizeof(hw_obox));
    ctx->search.left = (size_t)((uint8_t *)ctx->boxes + sizeof(hw_obox) - ctx->search.next);
    return 0;
#else
    ctx->boxes = hw_take(&ctx->search, HW_BOX_CAPACITY * sizeof(hw_obox));
    return ctx->boxes ? 0 : -1;
#endif
}

#ifdef HW_ROW_SOURCE
int hw_ctx_rows(hw_ctx *ctx, hw_rowsrc *src)
{
    if (!src || hw_ctx_photo(ctx, NULL, src->w, src->h))
        return -1;
    ctx->rows = src;
    return 0;
}
#endif

void hw_ctx_clear(hw_ctx *ctx)
{
    ctx->arena = hw_arena_of(ctx->base, ctx->size);
    ctx->arena.high = ctx->marks ? &ctx->marks->memo : NULL;
    ctx->memo = hw_take(&ctx->arena, HW_LINE_MEMOS * sizeof(hw_line_memo));
    ctx->memos = 0;
}

static void mark(hw_arena *a, uint8_t **high)
{
    a->high = high;
    if (a->next > *high)
        *high = a->next;
}

void hw_ctx_marks(hw_ctx *ctx, hw_marks *marks)
{
    ctx->marks = marks;
    mark(&ctx->arena, &marks->memo);
    mark(&ctx->search, &marks->search);
}

void hw_ctx_callbacks(hw_ctx *ctx, void (*step)(void *, double), void (*stage)(void *, const char *, int, int),
                      void *user)
{
    ctx->step = step;
    ctx->stage = stage;
    ctx->user = user;
}

/* ---------- outputs of the networks on a crop ---------- */

uint64_t hw_crop_hash(const uint8_t *p, int w, int h)
{
    uint64_t x = 1469598103934665603ULL;
    const uint32_t dims[2] = {(uint32_t)w, (uint32_t)h};
    const uint8_t *d = (const uint8_t *)dims;
    for (size_t i = 0; i < sizeof dims; i++)
        x = (x ^ d[i]) * 1099511628211ULL;
    const size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; i++)
        x = (x ^ p[i]) * 1099511628211ULL;
    return x;
}

/* scores of the dictionary words on log_probs, each the best of its full and abbreviated forms (hw_combine_forms) */
static int word_scores(hw_ctx *ctx, const float *lp, int frames, float *out)
{
    const hw_engine *e = ctx->e;
    const hw_settings *s = ctx->s;
    hw_arena a = hw_scratch(ctx);
    const int n = e->words;
    float *raw = hw_take(&a, (size_t)(n + e->abbreviated) * sizeof(float));
#ifdef HW_LEAN_SEARCH
    /* board: the forms and leads taken once the decoder is done, in place of its work */
    uint8_t *after_raw = a.next;
    float *shortf = NULL, *lead = NULL;
#else
    float *shortf = hw_take(&a, (size_t)n * sizeof(float));
    float *lead = hw_take(&a, (size_t)n * sizeof(float));
#endif
    void *work = hw_take(&a, hw_decoder_work_size(e->trie) + 8);
    if (a.failed)
        return -1;
    const float *in = lp;
    int classes = e->classes;
    if (!s->space_grammar && classes != HW_NUM_CLASSES) {
        float *merged = hw_take(&a, (size_t)HW_NUM_CLASSES * frames * sizeof(float));
        if (!merged)
            return -1;
        hw_merge_space(lp, classes, frames, merged);
        in = merged;
        classes = HW_NUM_CLASSES;
    }
    if (classes == HW_NUM_CLASSES)
        hw_word_scores(e->trie, in, frames, e->beam, work, raw);
    else
        hw_word_scores_classes(e->trie, in, classes, frames, e->beam, work, raw);
#ifdef HW_LEAN_SEARCH
    hw_rewind(&a, after_raw);
    shortf = hw_take(&a, (size_t)n * sizeof(float));
    lead = hw_take(&a, (size_t)n * sizeof(float));
    if (a.failed)
        return -1;
#endif
    for (int i = 0; i < n; i++)
        shortf[i] = -__builtin_inff();
    for (int k = 0; k < e->abbreviated; k++)
        shortf[e->abbreviable[k]] = raw[n + k];
    hw_combine_forms(raw, shortf, n, (float)s->abbreviation_penalty, s->abbreviations, out, lead);
    return 0;
}

hw_line_memo *hw_memo_find(hw_ctx *ctx, const uint8_t *pixels, int w, int h, uint64_t hash)
{
    const size_t n = (size_t)w * (size_t)h;
    for (int i = 0; i < ctx->memos; i++) {
        hw_line_memo *m = &ctx->memo[i];
        if (m->hash == hash && m->w == w && m->h == h
            && (!m->pixels || !memcmp(m->pixels, pixels, n)))
            return m;
    }
    return NULL;
}

/* a new entry of the memo for the crop; copy 0: pixels are not copied, but the entry remains findable by its
   64-bit crop hash and dimensions (an entry too large for the empty memo can still serve later reads of that crop) */
static int new_memo(hw_ctx *ctx, const uint8_t *pixels, int w, int h, uint64_t hash, int copy, hw_line_memo **out)
{
    const hw_engine *e = ctx->e;
    if (ctx->memos >= HW_LINE_MEMOS)
        return -1;
    hw_line_memo m;
    memset(&m, 0, sizeof m);
    m.hash = hash;
    m.w = w;
    m.h = h;
    if (copy) {
        uint8_t *kept = hw_take(&ctx->arena, (size_t)w * (size_t)h);
        if (!kept)
            return -1;
        memcpy(kept, pixels, (size_t)w * (size_t)h);
        m.pixels = kept;
    }
    /* the ink map of the word */
    hw_arena a = hw_scratch(ctx);
    const size_t wsize = hw_word_work_size(w, h, &e->word);
#ifdef HW_MEMORY_STATS
    fprintf(stderr, "WORDWORK %d %d %zu\n", w, h, wsize);
#endif
    void *work = hw_take(&a, wsize);
    uint8_t *ink = hw_take(&a, (size_t)e->word.input_height * e->word.max_input_width);
    if (a.failed)
        return -1;
    int box[4];
    const int width = hw_locate_word(pixels, w, h, &e->word, work, wsize, ink, box);
    if (width < 0)
        return -1;
    if (width > 0 && !e->net)
        return -1;   /* (an engine without a reader: the fuzzing targets give the outputs, tools/hw_inject.c) */
    if (width > 0) {
        m.ink_width = width;
        const int frames = width / 4 > 1 ? width / 4 : 1;
        m.log_probs = hw_take(&ctx->arena, (size_t)e->classes * frames * sizeof(float));
        if (!m.log_probs)
            return -1;
        /* The normalized ink is transient input, not memo state. Keep it in a temporary arena allocation while the
           reader reuses the scratch workspace, then give it back after inference. */
        uint8_t *after_logits = ctx->arena.next;
        const size_t ink_size = (size_t)e->word.input_height * width;
        uint8_t *input = hw_take(&ctx->arena, ink_size);
        if (!input)
            return -1;
        memcpy(input, ink, ink_size);
        hw_arena b = hw_scratch(ctx);
#if defined(HW_DETECTOR_ORIENT) && defined(HW8_BENCH)
        /* board bench build: the scratch part holds the work of the int8 reader, as on the board; the reader of the
           bench (int8 or int16) runs in its own buffer */
        static void *own;   /* bench only: kept between calls, grown when needed */
        static size_t own_size;
        const size_t nsize = hw8_bench_reader_work(width) + 8;
        void *nwork = hw_take(&b, nsize);
#ifdef HW8_IN_PLACE
        /* a device build: the int8 reader runs in that work (0: no int8 reader, the engine's own below) */
        m.frames = nwork ? hw8_bench_reader_logits(input, width, m.log_probs, nwork, nsize) : -1;
        if (m.frames < 0)
            return -1;
        if (m.frames == 0) {
#endif
        const size_t need = hw_network_work_size(e->net, width) + 8;
        if (need > own_size) {
            free(own);
            own = malloc(need);
            own_size = own ? need : 0;
        }
        if (!nwork || !own)
            return -1;
        m.frames = hw_network_logits(e->net, input, width, own, m.log_probs);
#ifdef HW8_IN_PLACE
        }
#endif
#else
        void *nwork = hw_take(&b, hw_network_work_size(e->net, width) + 8);
        if (!nwork)
            return -1;
        m.frames = hw_network_logits(e->net, input, width, nwork, m.log_probs);
#endif
        if (m.frames != frames)
            return -1;
        hw_rewind(&ctx->arena, after_logits);   /* keep log_probs; the input ink is no longer needed */
#ifdef HW_MEMORY_STATS
        ctx->reader_runs++;   /* bench: the reader's runs and their columns (the time the memo saves) */
        ctx->reader_columns += width;
#endif
        if (e->classes == HW_NUM_CLASSES)
            hw_log_softmax(m.log_probs, frames);
        else
            hw_log_softmax_classes(m.log_probs, e->classes, frames);
    }
    ctx->memo[ctx->memos] = m;
    *out = &ctx->memo[ctx->memos++];
    return 0;
}

int hw_line_outputs(hw_ctx *ctx, const uint8_t *pixels, int w, int h, int scores, hw_line_memo **out)
{
    if (w <= 0 || h <= 0 || !pixels || !ctx->memo)
        return -1;
    const uint64_t hash = hw_crop_hash(pixels, w, h);
    hw_line_memo *m = hw_memo_find(ctx, pixels, w, h, hash);
    if (!m && new_memo(ctx, pixels, w, h, hash, !ctx->memo_bare, &m)) {
        /* the memo is a cache: emptied when memory is exhausted, then the crop is read again. If its pixels do not
           fit, keep the outputs as a bare entry; later requests can still find it by hash and dimensions. */
        hw_ctx_clear(ctx);
        if (new_memo(ctx, pixels, w, h, hash, 1, &m)) {
            hw_ctx_clear(ctx);
            if (new_memo(ctx, pixels, w, h, hash, 0, &m))
                return -1;
        }
    }
    *out = m;
    if (!m->ink_width)
        return 0;
    if (scores && !m->scores) {
        float *sc = hw_take(&ctx->arena, (size_t)ctx->e->words * sizeof(float));
        if (!sc) {
            /* memory exhausted: the memo emptied, the crop computed again with its scores (without its pixels kept
               if it does not fit otherwise) */
            for (int copy = 1; copy >= 0 && !sc; copy--) {
                hw_ctx_clear(ctx);
                if (new_memo(ctx, pixels, w, h, hash, copy, &m))
                    continue;
                *out = m;
                if (!m->ink_width)
                    return 0;
                sc = hw_take(&ctx->arena, (size_t)ctx->e->words * sizeof(float));
            }
            if (!sc)
                return -1;
        }
        if (word_scores(ctx, m->log_probs, m->frames, sc))
            return -1;
        m->scores = sc;
    }
    return 1;
}

/*
 * A copy of the outputs of a memo entry in the objects of the photo, for a reading that keeps them after other crops
 * are read: the memo is a cache, emptied when exhausted, and its entries then hold other crops.
 */
const hw_line_memo *hw_memo_keep(hw_ctx *ctx, const hw_line_memo *m)
{
    hw_line_memo *k = hw_take(&ctx->search, sizeof *k);
    float *lp = hw_take(&ctx->search, (size_t)ctx->e->classes * m->frames * sizeof(float) + 1);
    if (!k || !lp)
        return NULL;
    memset(k, 0, sizeof *k);
    k->hash = m->hash;
    k->w = m->w;
    k->h = m->h;
    k->ink_width = m->ink_width;
    k->frames = m->frames;
    memcpy(lp, m->log_probs, (size_t)ctx->e->classes * m->frames * sizeof(float));
    k->log_probs = lp;
    return k;
}

#ifdef HW_LEAN_SEARCH
int hw_memo_again(hw_ctx *ctx, uint64_t hash, int w, int h, const hw_crop *crop, int top, const hw_line_memo **out)
{
    /* by hash and size: an entry kept without its pixels is found too (its outputs are those of the crop) */
    for (int i = 0; i < ctx->memos; i++) {
        const hw_line_memo *m = &ctx->memo[i];
        if (m->hash == hash && m->w == w && m->h == h && m->ink_width) {
            *out = m;
            return 0;
        }
    }
    uint8_t *px;
    if (hw_crop_pixels(ctx, crop, &px))
        return HW_FAIL;
    hw_line_memo *m;
    const int found = hw_line_outputs(ctx, px + (size_t)top * crop->w, w, h, 0, &m);
    hw_crop_pixels_done(ctx, crop, px);
    if (found <= 0 || m->hash != hash)
        return HW_FAIL;   /* not the crop read before */
    *out = m;
    return 0;
}
#endif

/* ---------- lattices on a memo entry ---------- */

/* the log-probabilities with the space merged into the blank (hw_merge_space), taken from `a` */
static const float *merged_space(hw_ctx *ctx, hw_arena *a, const hw_line_memo *m)
{
    if (ctx->e->classes == HW_NUM_CLASSES)
        return m->log_probs;
    float *out = hw_take(a, (size_t)HW_NUM_CLASSES * m->frames * sizeof(float));
    if (out)
        hw_merge_space(m->log_probs, ctx->e->classes, m->frames, out);
    return out;
}

/* hw_free_reading of the log-probabilities with the space merged into the blank */
static int free_reading_of(hw_ctx *ctx, const hw_line_memo *m, double *out)
{
    hw_arena a = hw_scratch(ctx);
    const float *lp = merged_space(ctx, &a, m);
    float *work = hw_take(&a, (size_t)(m->frames + 1) * sizeof(float));
    if (!lp || !work)
        return -1;
    *out = hw_free_reading(lp, HW_NUM_CLASSES, m->frames, work);
    return 0;
}

/* log-likelihood of the line read as a prefix and any `length` symbols (hw_fp_forward, every mask at 1) */
static int every_string(hw_ctx *ctx, const hw_line_memo *m, const hw_lattice_tables *t, double *out)
{
    hw_arena a = hw_scratch(ctx);
    double *mask = hw_take(&a, (size_t)t->length * 16 * sizeof(double));
    const size_t size = hw_fp_forward_work_size(m->frames, 1, t->length, t->count, t->longest);
    double *work = hw_take(&a, size + 8);
    if (a.failed)
        return -1;
    for (int i = 0; i < t->length * 16; i++)
        mask[i] = 1.0;
    hw_fp_forward(m->log_probs, ctx->e->classes, m->frames, mask, 1, t->length, t->count, t->longest, t->labels,
                  t->valid, t->differs, t->last, t->same_as_last, t->classes, work, out);
    return 0;
}

/* the highest score, in float32 (no NaN among the scores of the decoder) */
static double max_score(const float *scores, int n)
{
    float best = scores[0];
    for (int i = 1; i < n; i++)
        if (scores[i] > best)
            best = scores[i];
    return (double)best;
}

int hw_fp_margins(hw_ctx *ctx, const hw_line_memo *m, double *margin, double *fit)
{
    double hexadecimal, free;
    if (every_string(ctx, m, &FP_TABLES, &hexadecimal) || free_reading_of(ctx, m, &free))
        return -1;
    *margin = hexadecimal - max_score(m->scores, ctx->e->words);
    *fit = hexadecimal - free;
    return 0;
}

int hw_line_llr(hw_ctx *ctx, const uint8_t *pixels, int w, int h, double *llr)
{
    hw_line_memo *m;
    const int found = hw_line_outputs(ctx, pixels, w, h, 1, &m);
    if (found <= 0)
        return found;
    double margin, fit;
    if (hw_fp_margins(ctx, m, &margin, &fit))
        return -1;
    /* min(margin, fit + other_text_penalty), margin kept on a tie */
    double r = margin;
    const double other = fit + ctx->s->other_text_penalty;
    if (other < r)
        r = other;
    *llr = r;
    return 1;
}

int hw_read_code_line(hw_ctx *ctx, const uint8_t *pixels, int w, int h, double *llr, double *log_likelihood,
                      double *letters)
{
    const hw_settings *s = ctx->s;
    hw_line_memo *m;
    const int found = hw_line_outputs(ctx, pixels, w, h, 1, &m);
    if (found < 0)
        return -1;
    if (!found || (double)m->ink_width < s->code_min_length * (double)ctx->e->word.input_height) {
        *llr = -__builtin_inf();
        return 0;
    }
    /* posteriors of the letters of the code */
    hw_arena a = hw_scratch(ctx);
    const hw_lattice_tables *t = &CODE_TABLES;
    const size_t size = hw_digit_posteriors_work_size(m->frames, t->length, t->count, t->longest);
    double *work = hw_take(&a, size + 8);
    if (!work)
        return -1;
    double ll;
    hw_digit_posteriors(m->log_probs, ctx->e->classes, m->frames, t->length, t->count, t->longest, t->labels,
                        t->valid, t->differs, t->last, t->same_as_last, t->classes, work, &ll, letters);
    /* margin against the dictionary words, fit against the free reading */
    double free;
    if (free_reading_of(ctx, m, &free))
        return -1;
    const double margin = ll - max_score(m->scores, ctx->e->words), fit = ll - free;
    double bound = margin;
    if (fit + s->code_other_text_penalty < bound)
        bound = fit + s->code_other_text_penalty;
    *log_likelihood = ll;
    if (bound < s->code_llr) {
        /* not a code whatever its fingerprint reading: the bound is returned */
        *llr = bound;
        return 0;
    }
    double hexadecimal;
    if (every_string(ctx, m, &FP_TABLES, &hexadecimal))
        return -1;
    /* min(margin, fit + code_other_text_penalty, log_likelihood - hexadecimal), the first kept on a tie */
    double r = margin;
    if (fit + s->code_other_text_penalty < r)
        r = fit + s->code_other_text_penalty;
    if (ll - hexadecimal < r)
        r = ll - hexadecimal;
    *llr = r;
    return r >= s->code_llr;
}

