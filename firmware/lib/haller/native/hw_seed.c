/*
 * Reading of a seed on the photo of the context: the search and reading of the words, a second search without the
 * words that may be scribbled over, the guards of a valid seed, the check of the fingerprint line and the Word Check Code
 * below the words.
 */
#include "hw_read.h"
#ifdef HW_MEMORY_STATS
#include <stdio.h>
#endif

/* ---------- guards of a valid seed ---------- */

/* a handwritten word left out of the layout makes every word uncertain; else the seed must reach
   min_detector_seed_probability */
static int guard(hw_ctx *ctx, hw_seed_reading *r)
{
    const hw_settings *s = ctx->s;
    const hw_layout *l = r->layout;
    for (int i = 0; i < l->left; i++)
        if (l->left_out[5 * i] >= s->left_out_score && l->left_out[5 * i + 1] >= s->left_out_length) {
            r->disputed = 1;
            for (int k = 0; k < r->n; k++)
                r->doubtful[k] = 1;
            return hw_analyze(ctx, r->words, r->n, r->doubtful, r->min_seed_probability, &r->analysis);
        }
    if (s->min_detector_seed_probability > r->min_seed_probability)
        r->min_seed_probability = s->min_detector_seed_probability;
    return hw_analyze(ctx, r->words, r->n, r->doubtful, r->min_seed_probability, &r->analysis);
}

/* positions whose crop reads as no single word (digits after the first letter of the free reading) */
static int word_roles(hw_ctx *ctx, const hw_seed_reading *r, uint8_t *found)
{
    const hw_settings *s = ctx->s;
    const int classes = ctx->e->classes;
    for (int k = 0; k < r->n; k++) {
        found[k] = 0;
        hw_crop image;
        hw_word_crop_get(&r->words[k].image, &image);
        const hw_crop *c = &image;
#ifdef HW_RECUT_CROPS
        if (c->framed != 2 || !c->w || !c->h)
            continue;
        hw_line_memo *m;
        uint8_t *px;
        if (hw_recut(ctx, c, &px))
            return HW_FAIL;
        const int ink = hw_line_outputs(ctx, px, c->w, c->h, 0, &m);
        hw_recut_done(ctx, c, px);
#else
        if (!c->pixels || !c->w || !c->h)
            continue;
        hw_line_memo *m;
        const int ink = hw_line_outputs(ctx, c->pixels, c->w, c->h, 0, &m);
#endif
        if (ink < 0)
            return HW_FAIL;
        if (!ink)
            continue;
        /* the best class at each frame (space merged into the blank), repeats and blanks collapsed: the free reading */
        hw_arena a = hw_scratch(ctx);
        float *lp = hw_take(&a, (size_t)HW_NUM_CLASSES * m->frames * sizeof(float));
        int *text = hw_take(&a, (size_t)(m->frames + 1) * sizeof(int));
        if (a.failed)
            return HW_FAIL;
        if (classes == HW_NUM_CLASSES)
            memcpy(lp, m->log_probs, (size_t)HW_NUM_CLASSES * m->frames * sizeof(float));
        else
            hw_merge_space(m->log_probs, classes, m->frames, lp);
        int n = 0, previous = -1;
        for (int t = 0; t < m->frames; t++) {
            int best = 0;
            for (int cl = 1; cl < HW_NUM_CLASSES; cl++)
                if (lp[(size_t)cl * m->frames + t] > lp[(size_t)best * m->frames + t])
                    best = cl;
            if (best != previous && best > 0)
                text[n++] = best;
            previous = best;
        }
        int first_letter = -1, digits = 0;
        for (int i = 0; i < n && first_letter < 0; i++)
            if (text[i] < HW_FIRST_DIGIT)
                first_letter = i;
        if (first_letter >= 0)
            for (int i = first_letter; i < n; i++)
                digits += text[i] >= HW_FIRST_DIGIT;
        if (digits >= s->digit_words) {
            found[k] = 1;
        } else if (digits >= 1) {
            /* one digit after a letter: the crop read as a fingerprint against its best word (loose margin) */
#ifdef HW_RECUT_CROPS
            if (hw_recut(ctx, c, &px))
                return HW_FAIL;
            const int got = hw_line_outputs(ctx, px, c->w, c->h, 1, &m);
            hw_recut_done(ctx, c, px);
            if (got < 0)
                return HW_FAIL;
#else
            if (hw_line_outputs(ctx, c->pixels, c->w, c->h, 1, &m) < 0)
                return HW_FAIL;
#endif
            double margin, fit;
            if (hw_fp_margins(ctx, m, &margin, &fit))
                return HW_FAIL;
            double v = margin;
            if (fit + s->other_text_penalty < v)
                v = fit + s->other_text_penalty;
            found[k] = v >= s->loose_fingerprint_llr;
        }
    }
    return 0;
}

/* words of a valid seed that read as no single word become uncertain */
static int guard_roles(hw_ctx *ctx, hw_seed_reading *r)
{
    if (r->verified)
        return 0;
    uint8_t found[64];
    if (word_roles(ctx, r, found))
        return HW_FAIL;
    int more = 0;
    for (int k = 0; k < r->n; k++)
        if (found[k] && !r->doubtful[k])
            r->doubtful[k] = 1, more = 1;
    return more ? hw_analyze(ctx, r->words, r->n, r->doubtful, r->min_seed_probability, &r->analysis) : 0;
}

/* ---------- the Word Check Code: two parity symbols of the words, written as 6 letters below them ---------- */

static const char CODE_LETTERS[] = "GHJKMNPQRSTUWXYZ";

/* probability of one code (6 letter indices) under the reading of the code line (hw_fp_mixture, no shift) */
static int code_probability(hw_ctx *ctx, const hw_code_check *c, const int32_t *code, double *out)
{
    const hw_lattice_tables *t = hw_lattice(6);
    double score = 0.0;
    if (c->ll == c->ll && c->ll - c->ll == 0) {
        hw_arena a = hw_scratch(ctx);
        double *mask = hw_take(&a, 6 * 16 * sizeof(double));
        const size_t size = hw_fp_forward_work_size(c->memo->frames, 1, 6, t->count, t->longest);
        double *work = hw_take(&a, size + 8);
        if (a.failed)
            return HW_FAIL;
        for (int j = 0; j < 6; j++)
            for (int v = 0; v < 16; v++)
                mask[j * 16 + v] = code[j] == v;
        hw_fp_forward(c->memo->log_probs, ctx->e->classes, c->memo->frames, mask, 1, 6, t->count, t->longest,
                      t->labels, t->valid, t->differs, t->last, t->same_as_last, t->classes, work, &score);
    }
    const double none = 0.0;
    const int32_t nofp = 0;
    hw_fp_mixture(&score, 1, 6, c->ll, 0, &none, &none, &none, &nofp, 0.0, 0, out);
    return 0;
}

/* reading of a crop as a code line (hw_read_code_line): 1 and the reading (c), 0 if not a code (c->llr set all the
   same), < 0 on error */
static int read_code(hw_ctx *ctx, hw_crop *crop, hw_code_check *c)
{
    memset(c, 0, sizeof *c);
    uint8_t *px;
    if (hw_crop_pixels(ctx, crop, &px))
        return HW_FAIL;
    const int r = hw_read_code_line(ctx, px, crop->w, crop->h, &c->llr, &c->ll, c->letters);
    if (r <= 0) {
        hw_crop_pixels_done(ctx, crop, px);
        return r;
    }
    hw_line_memo *m;
    const int got = hw_line_outputs(ctx, px, crop->w, crop->h, 0, &m);
    hw_crop_pixels_done(ctx, crop, px);
    if (got <= 0)
        return HW_FAIL;
#ifdef HW_LEAN_SEARCH
    c->memo = m;   /* board: read only by the check that follows at once (no crop is read in between) */
#else
    c->memo = hw_memo_keep(ctx, m);   /* kept for the check (the memo may be emptied meanwhile) */
    if (!c->memo)
        return HW_FAIL;
#endif
    c->crop = crop;
    /* the most probable letter at each position, written in two groups ("RGN KXR") */
    for (int j = 0, at = 0; j < 6; j++) {
        int best = 0;
        for (int v = 1; v < 16; v++)
            if (c->letters[j * 16 + v] > c->letters[j * 16 + best])
                best = v;
        c->code[j] = best;
        if (j == 3)
            c->text[at++] = ' ';
        c->text[at++] = CODE_LETTERS[best];
    }
    c->text[7] = 0;
    return 1;
}

/* the code read compared with the parity of the words (status 1 if its probability reaches code_match_probability,
   else 2), then, when it does not match, the correction of the words by the code read */
static int check_code(hw_ctx *ctx, hw_code_check *c, const int32_t *words, int n)
{
    int32_t parity[2], code[6];
    if (hw_cc_parity(words, n, 2, parity))
        return HW_FAIL;
    for (int g = 0; g < 2; g++)
        for (int i = 0; i < 3; i++)
            code[3 * g + i] = (parity[g] >> (8 - 4 * i)) & 15;
    if (code_probability(ctx, c, code, &c->match_probability))
        return HW_FAIL;
    memcpy(c->checked, words, (size_t)n * sizeof(int32_t));
    c->nchecked = n;
    c->status = c->match_probability >= ctx->s->code_match_probability ? 1 : 2;
    if (c->status == 1)
        return 0;
    /* the correction of the words by the code read (no erasure: both groups of the code were read) */
    int32_t symbols[2], out_sym[2];
    for (int g = 0; g < 2; g++)
        symbols[g] = c->code[3 * g] << 8 | c->code[3 * g + 1] << 4 | c->code[3 * g + 2];
    int npos = 0;
    const int found = hw_cc_decode(words, n, symbols, 2, NULL, 0, NULL, 0, c->suggestion, out_sym, c->positions, &npos);
    if (found < 0)
        return HW_FAIL;
    c->has_suggestion = found;
    c->npositions = npos;
    return 0;
}

/* 1 if the point lies in the convex quad (corners clockwise on the photo) */
static int inside(const double *q, double x, double y)
{
    for (int i = 0; i < 4; i++) {
        const double ax = q[2 * i], ay = q[2 * i + 1], bx = q[2 * ((i + 1) % 4)], by = q[2 * ((i + 1) % 4) + 1];
        if ((bx - ax) * (y - ay) - (by - ay) * (x - ax) < 0)
            return 0;
    }
    return 1;
}

static double fmin_(double a, double b)
{
    return a < b ? a : b;
}

static double norm(double x, double y)
{
    return __builtin_sqrt(x * x + y * y);
}

/* HW_RECUT_CROPS: the pixels of a crop just cut (quad and fill set) given back, cut again when read */
static void lean_crop(hw_ctx *ctx, hw_crop *c)
{
#ifdef HW_RECUT_CROPS
    hw_recut_done(ctx, c, c->pixels);
    c->pixels = NULL;
#else
    (void)ctx, (void)c;
#endif
}

/* the crops of the line below the last word read: the lines left out of the reading just below it, then the lines at
   code_line_steps line pitches below it (only where a word box was left out) */
static int below_last_word(hw_ctx *ctx, const hw_seed_reading *r, hw_crop *out)
{
    const hw_settings *s = ctx->s;
    const hw_layout *l = r->layout;
    if (!l || !r->order || r->n < 2)
        return 0;
    const double *last = l->quads + 8 * r->order[r->n - 1], *before = l->quads + 8 * r->order[r->n - 2];
    double pitch[2];
    for (int d = 0; d < 2; d++) {
        const double ml = ((((0.0 + last[d]) + last[2 + d]) + last[4 + d]) + last[6 + d]) / 4;
        const double mb = ((((0.0 + before[d]) + before[2 + d]) + before[4 + d]) + before[6 + d]) / 4;
        pitch[d] = ml - mb;
    }
    const double height = (norm(last[6] - last[0], last[7] - last[1]) + norm(last[4] - last[2], last[5] - last[3])) / 2;
    if (height < 1)
        return 0;
    const double ap = pitch[0] < 0 ? -pitch[0] : pitch[0];
    if (!(0.8 * height < pitch[1] && pitch[1] < 4 * height && ap < 2 * height))
        pitch[0] = 0.0, pitch[1] = 1.8 * height;
    const double len = norm(last[2] - last[0], last[3] - last[1]);
    const double scale = 1e-6 > len ? 1e-6 : len;
    const double along[2] = {(last[2] - last[0]) / scale, (last[3] - last[1]) / scale};
    double width = len;
    if (s->code_line_width * height > width)
        width = s->code_line_width * height;
    int n = 0;
    /* the lines left out of the reading just below the last word (0.5 to 3.5 heights below, beside it), nearest
       first: a crop of each, centered on it */
    const double down_len = norm(last[6] - last[0], last[7] - last[1]);
    const double down[2] = {(last[6] - last[0]) / (down_len > 1e-6 ? down_len : 1e-6),
                            (last[7] - last[1]) / (down_len > 1e-6 ? down_len : 1e-6)};
    const double centre[2] = {(last[0] + last[2] + last[4] + last[6]) / 4, (last[1] + last[3] + last[5] + last[7]) / 4};
    int near[2] = {-1, -1};
    double gap[2] = {0.0, 0.0};
    for (int i = 0; i < l->left; i++) {
        const double vx = l->left_out[5 * i + 3] - centre[0], vy = l->left_out[5 * i + 4] - centre[1];
        const double dd = vx * down[0] + vy * down[1], lat = vx * along[0] + vy * along[1];
        if (dd < 0.5 * height || dd > 3.5 * height || (lat < 0 ? -lat : lat) > len / 2 + s->code_line_width * height)
            continue;
        for (int k = 0; k < 2; k++)
            if (near[k] < 0 || dd < gap[k]) {
                if (k == 0)
                    near[1] = near[0], gap[1] = gap[0];
                near[k] = i, gap[k] = dd;
                break;
            }
    }
    for (int k = 0; k < 2 && near[k] >= 0; k++) {
        const int i = near[k];
        const double length = l->left_out[5 * i + 1] > 2.0 ? l->left_out[5 * i + 1] : 2.0;
        const double half = (length + 1.2) * height / 2, up = 0.75 * height;
        const double cx = l->left_out[5 * i + 3], cy = l->left_out[5 * i + 4];
        double q[8] = {cx - half * along[0] - up * down[0], cy - half * along[1] - up * down[1],
                       cx + half * along[0] - up * down[0], cy + half * along[1] - up * down[1],
                       cx + half * along[0] + up * down[0], cy + half * along[1] + up * down[1],
                       cx - half * along[0] + up * down[0], cy - half * along[1] + up * down[1]};
        int outside = 0;
        for (int j = 0; j < 4; j++)
            outside |= q[2 * j] < 0 || q[2 * j + 1] < 0 || q[2 * j] > ctx->pw || q[2 * j + 1] > ctx->ph;
        if (outside)
            continue;
        if (hw_crop_reduced(ctx, 1, q, l->fill, &out[n].pixels, &out[n].h, &out[n].w))
            return HW_FAIL;
        out[n].framed = 1;
        memcpy(out[n].quad, q, sizeof q);
        out[n].fill = l->fill;
        lean_crop(ctx, &out[n]);
        out[n++].box = -1;
    }
    const double tl[2] = {last[0] - 0.3 * height * along[0], last[1] - 0.3 * height * along[1]};
    const double reach = width + 0.6 * height;
    const double quad[8] = {tl[0], tl[1], tl[0] + reach * along[0], tl[1] + reach * along[1],
                            tl[0] + reach * along[0] + (last[6] - last[0]), tl[1] + reach * along[1] + (last[7] - last[1]),
                            last[6], last[7]};
    for (int st = 0; st < s->code_line_steps_count; st++) {
        double q[8];
        for (int j = 0; j < 4; j++)
            q[2 * j] = quad[2 * j] + s->code_line_steps[st] * pitch[0],
            q[2 * j + 1] = quad[2 * j + 1] + s->code_line_steps[st] * pitch[1];
        const double gx = 0.25 * (q[6] - q[0]), gy = 0.25 * (q[7] - q[1]);
        const double sign[4] = {-1, -1, 1, 1};
        for (int j = 0; j < 4; j++)
            q[2 * j] += sign[j] * gx, q[2 * j + 1] += sign[j] * gy;
        double xmin = q[0], xmax = q[0], ymin = q[1], ymax = q[1];
        for (int j = 1; j < 4; j++) {
            if (q[2 * j] < xmin) xmin = q[2 * j];
            if (q[2 * j] > xmax) xmax = q[2 * j];
            if (q[2 * j + 1] < ymin) ymin = q[2 * j + 1];
            if (q[2 * j + 1] > ymax) ymax = q[2 * j + 1];
        }
        if (xmin < 0 || ymin < 0 || xmax > ctx->pw || ymax > ctx->ph)
            continue;
        int any = 0;
        for (int i = 0; i < l->left && !any; i++)
            any = inside(q, l->left_out[5 * i + 3], l->left_out[5 * i + 4]);
        if (!any)
            continue;
        if (hw_crop_reduced(ctx, 1, q, l->fill, &out[n].pixels, &out[n].h, &out[n].w))
            return HW_FAIL;
        out[n].framed = 1;
        memcpy(out[n].quad, q, sizeof q);
        out[n].fill = l->fill;
        lean_crop(ctx, &out[n]);
        out[n++].box = -1;
    }
    return n;
}

/*
 * The crop c widened along its line by `before` and `after` heights of the crop (its frame on the photo, kept within
 * the photo): 1 and the crop in *out, 0 when the photo leaves no room on either side, < 0 on error.
 */
static int widened(hw_ctx *ctx, const hw_crop *c, double before, double after, int fill, hw_crop *out)
{
    if (c->framed != 1)   /* (2: a word crop kept as its quad, HW_RECUT_CROPS: not framed) */
        return 0;
    const double *q = c->quad;
    const double len = norm(q[2] - q[0], q[3] - q[1]);
    const double height = (norm(q[6] - q[0], q[7] - q[1]) + norm(q[4] - q[2], q[5] - q[3])) / 2;
    if (len < 1 || height < 1)
        return 0;
    const double u[2] = {(q[2] - q[0]) / len, (q[3] - q[1]) / len};
    /* the largest share of the widening on each side that keeps the corners of that side within the photo */
    double share[2] = {1.0, 1.0};
    const double grow[2] = {before * height, after * height};
    for (int side = 0; side < 2; side++) {
        const int corners[2][2] = {{0, 3}, {1, 2}};   /* top left and bottom left, top right and bottom right */
        const double sign = side ? 1.0 : -1.0;
        for (int k = 0; k < 2; k++) {
            const int j = corners[side][k];
            for (int d = 0; d < 2; d++) {
                const double step = sign * grow[side] * u[d], limit = d ? ctx->ph : ctx->pw;
                if (step < 0 && q[2 * j + d] + step < 0)
                    share[side] = fmin_(share[side], q[2 * j + d] / -step);
                if (step > 0 && q[2 * j + d] + step > limit)
                    share[side] = fmin_(share[side], (limit - q[2 * j + d]) / step);
            }
        }
        if (share[side] < 0)
            share[side] = 0;
    }
    const double b = grow[0] * share[0], a = grow[1] * share[1];
    if (b < 0.25 * grow[0] && a < 0.25 * grow[1])
        return 0;
    double w[8];
    memcpy(w, q, sizeof w);
    w[0] -= b * u[0], w[1] -= b * u[1], w[6] -= b * u[0], w[7] -= b * u[1];
    w[2] += a * u[0], w[3] += a * u[1], w[4] += a * u[0], w[5] += a * u[1];
    if (hw_crop_reduced(ctx, 1, w, fill, &out->pixels, &out->h, &out->w))
        return HW_FAIL;
    out->box = -1;
    out->framed = 1;
    memcpy(out->quad, w, sizeof w);
    out->fill = fill;
    lean_crop(ctx, out);
    memcpy(out->margins, c->margins, sizeof out->margins);
    return 1;
}

/* the readings of the code lines tried: the most likely one of the lines as found (best) and of the widened lines
   (wide), and the first on which the code of the seed matches */
typedef struct {
    hw_code_check *best, *wide, *match;
    int compared;                 /* readings compared with the seed */
} code_choice;

/*
 * Reads `crop` as the line of the Word Check Code and compares the code read with the seed: 1 if read as a code, 0 if not,
 * < 0 on error; *llr is the llr of the line. A reading on which the code of the seed reaches code_match_probability
 * becomes ch->match; otherwise the reading of highest llr is kept in ch->best.
 */
static int try_code(hw_ctx *ctx, hw_seed_reading *r, hw_crop *crop, int wide, code_choice *ch, double *llr)
{
    hw_code_check c;
    if (ch->compared >= ctx->s->code_max_compared) {
        *llr = -__builtin_inf();
        return 0;
    }
    const int f = read_code(ctx, crop, &c);
    if (f < 0)
        return HW_FAIL;
    *llr = c.llr;
    if (!f)
        return 0;
    if (check_code(ctx, &c, r->analysis.mnemonic, r->n))
        return HW_FAIL;
#ifdef HW_LEAN_SEARCH
    c.memo = NULL;   /* a memo entry, not kept: never read after the check */
#endif
    ch->compared++;
    if (c.status == 1) {
        if (!(ch->match = hw_take(&ctx->search, sizeof c)))
            return HW_FAIL;
        *ch->match = c;
    } else {
        hw_code_check **kept = wide ? &ch->wide : &ch->best;
        if (!*kept || c.llr > (*kept)->llr) {
            if (!*kept && !(*kept = hw_take(&ctx->search, sizeof c)))
                return HW_FAIL;
            **kept = c;
        }
    }
    return 1;
}

/*
 * The line of the Word Check Code read and compared with the seed (verification mode). Lines tried, until the code of the
 * seed matches on one of them: the lines of the code channel; for a seed verified by its fingerprint (the only one
 * whose check may be skipped; the other lines cost a reading each), then (none read as a code) the lines of the other
 * channels left out of the reading, then, widened along their line (a letter or a group of three cut off by the frame
 * of the line), those read as a code or nearly so (llr >= code_widen_llr); then the lines below the last word and,
 * for a verified seed, their widened crops. At most code_max_compared readings are compared with the seed: the code
 * of a wrong seed has as many chances to match. Without a match, the reading of highest llr among the lines as found
 * is kept, else among the widened lines, compared with the seed.
 */
static int attach_check_code(hw_ctx *ctx, hw_seed_reading *r)
{
    const hw_settings *s = ctx->s;
    code_choice ch = {NULL, NULL, NULL, 0};
    hw_crop **lists[2] = {r->code_crops, r->layout ? r->layout->code_more : NULL};
    const int counts[2] = {r->ncode_crops, r->layout ? r->layout->codes_more : 0};
    const int fill = r->layout ? r->layout->fill : ctx->fill;
    /* the lines read, to be widened */
    const int most = counts[0] + counts[1];
    hw_crop **near = hw_take(&ctx->search, (size_t)(most + 1) * sizeof(hw_crop *));
    int *read_as = hw_take(&ctx->search, (size_t)(most + 1) * sizeof(int));
    if (!near || !read_as)
        return HW_FAIL;
    int nnear = 0;
    r->code_traces = 0;
    for (int t = 0; t < 2 && !ch.best && !ch.match && (t == 0 || r->verified); t++)
        for (int i = 0; i < counts[t] && !ch.match; i++) {
            double llr;
            const int f = try_code(ctx, r, lists[t][i], 0, &ch, &llr);
            if (f < 0)
                return HW_FAIL;
            r->code_traces += !f && llr >= 0.0;
            if (f || llr >= s->code_widen_llr) {
                read_as[nnear] = f;
                near[nnear++] = lists[t][i];
            }
        }
    /* the widened crops: on both sides by code_widen_both (a line read as a code: a letter cut off), and on each side
       by code_widen_side (a line not read as a code: a group of three letters left out) */
    const double sides[3][2] = {{s->code_widen_both, s->code_widen_both}, {s->code_widen_side, 0.0},
                                {0.0, s->code_widen_side}};
    for (int i = 0; i < nnear && r->verified && !ch.match; i++)
        for (int v = 0; v < 3 && !ch.match; v++) {
            if ((sides[v][0] <= 0 && sides[v][1] <= 0) || (read_as[i] && v > 0))
                continue;
            hw_crop *crop = hw_take(&ctx->search, sizeof(hw_crop));
            if (!crop)
                return HW_FAIL;
            const int made = widened(ctx, near[i], sides[v][0], sides[v][1], fill, crop);
            if (made < 0)
                return HW_FAIL;
            double llr;
            if (made && try_code(ctx, r, crop, 1, &ch, &llr) < 0)
                return HW_FAIL;
        }
    if (!ch.match) {
        hw_crop below[10];   /* 2 left-out lines and at most 8 steps */
        const int n = below_last_word(ctx, r, below);
        if (n < 0)
            return HW_FAIL;
        for (int i = 0; i < n && !ch.match; i++) {
            hw_crop *crop = hw_take(&ctx->search, sizeof(hw_crop));
            if (!crop)
                return HW_FAIL;
            *crop = below[i];
            double llr;
            const int f = try_code(ctx, r, crop, 0, &ch, &llr);
            if (f < 0)
                return HW_FAIL;
            r->code_traces += !f && llr >= 0.0;
            for (int v = 0; v < 3 && r->verified && (f || llr >= s->code_widen_llr) && !ch.match; v++) {
                if ((sides[v][0] <= 0 && sides[v][1] <= 0) || (f && v > 0))
                    continue;
                hw_crop *wide = hw_take(&ctx->search, sizeof(hw_crop));
                if (!wide)
                    return HW_FAIL;
                const int made = widened(ctx, crop, sides[v][0], sides[v][1], fill, wide);
                if (made < 0)
                    return HW_FAIL;
                if (made && try_code(ctx, r, wide, 1, &ch, &llr) < 0)
                    return HW_FAIL;
            }
        }
    }
    r->code = ch.match ? ch.match : ch.best ? ch.best : ch.wide;
    return 0;
}

/* the second fingerprint line that reads as a code becomes a code line */
static int set_aside_code_lines(hw_ctx *ctx, hw_seed_reading *r)
{
    const hw_layout *l = r->layout;
    const int n = l->codes + 1;
    r->code_crops = hw_take(&ctx->search, (size_t)n * sizeof(hw_crop *));
    if (!r->code_crops)
        return HW_FAIL;
    r->ncode_crops = 0;
    for (int i = 0; i < l->codes; i++)
        r->code_crops[r->ncode_crops++] = l->code_crops[i];
    if (r->fingerprint_other) {
        hw_code_check c;
        const int f = read_code(ctx, r->fingerprint_other, &c);
        if (f < 0)
            return HW_FAIL;
        if (f) {
            r->code_crops[r->ncode_crops++] = r->fingerprint_other;
            r->fingerprint_other = NULL;
        }
    }
    return 0;
}

#ifdef HW_LEAN_SEARCH
/* ---------- compaction of the search part after an attempt (board) ----------

   An attempt leaves in the search part the objects of its searches (detection copies, number readings, crops tried,
   word readings, analyses of every order and layout). The later stages read only the seed readings kept, the pool of
   the attempt, and the pending checks and compared lines of the budget. hw_keep finds every object these reach in
   [mark, top) of the search part (first pass), moves them down to mark in the order of their addresses with their
   alignment kept, rewrites the pointers that lead into the region (second pass, before the move) and gives the rest
   back. The analyses' states are not kept (no later stage reads them: they are made again by hw_analyze); a reading
   keeps its mnemonic. When its tables do not fit the scratch part, nothing is moved. With HW_KEEP_POISON (debug), the
   objects are copied above top and the region they came from is filled with 0xA5: a pointer left out reads garbage. */

enum { K_CROP, K_MEMO, K_FPCHECK, K_KEY, K_LAYOUT, K_ENTRY, K_POOL, K_PENDING, K_CODE, K_WORDS, K_READING, K_BUDGET,
       K_KINDS };
/* arrays of pointers reached from several objects (a crop list shared by a reading and its pending check, a word array
   shared by the entries of a pool), recorded in `seen` with the number of their elements already followed */
enum { K_CROP_LIST = K_KINDS, K_WORD_ARRAY };

typedef struct {
    const uint8_t *start;
    size_t bytes;
    const uint8_t *to;            /* second pass: the new address of start */
} keep_span;

typedef struct {
    const void *at;
    int type;
    int n;                        /* arrays: the elements followed so far */
} keep_seen;

typedef struct {
    hw_ctx *ctx;
    const uint8_t *lo, *hi;       /* the region compacted */
    int pass;                     /* 0: spans found, 1: pointers rewritten */
    keep_span *spans;
    int nspans, cap;
    keep_seen *seen;
    int nseen, seen_cap;
    int failed;
#ifdef HW_MEMORY_STATS
    long kind_bytes[K_KINDS];     /* bench: bytes of the spans of each kind of object (before merging) */
#endif
} keeper;


static int keep_in(const keeper *K, const void *p)
{
    return p && (const uint8_t *)p >= K->lo && (const uint8_t *)p < K->hi;
}

/* first pass: the bytes [p, p + bytes) are kept (outside the region: nothing) */
static void keep_span_of(keeper *K, const void *p, size_t bytes)
{
    if (K->pass || !keep_in(K, p) || !bytes)
        return;
    if (K->nspans == K->cap) {
        K->failed = 1;
        return;
    }
    K->spans[K->nspans].start = p;
    K->spans[K->nspans++].bytes = bytes;
}

/* keep_span_of, the bytes counted for the kind of object `kind` in bench builds */
static void keep_span_k(keeper *K, int kind, const void *p, size_t bytes)
{
#ifdef HW_MEMORY_STATS
    if (!K->pass && keep_in(K, p) && bytes)
        K->kind_bytes[kind] += (long)bytes;
#endif
    (void)kind;
    keep_span_of(K, p, bytes);
}

/* 1 the first time the object (p, type) is met in this pass: its fields are to be followed */
static int keep_first(keeper *K, const void *p, int type)
{
    if (!p || K->failed)
        return 0;
    for (int i = 0; i < K->nseen; i++)
        if (K->seen[i].at == p && K->seen[i].type == type)
            return 0;
    if (K->nseen == K->seen_cap) {
        K->failed = 1;
        return 0;
    }
    K->seen[K->nseen].at = p;
    K->seen[K->nseen].n = 0;
    K->seen[K->nseen++].type = type;
    return 1;
}

/* the first element of the array (p, type) of n elements not followed yet in this pass (n: all followed). An array
   reached twice has its pointers rewritten once: a pointer rewritten again would be moved by its own offset. */
static int keep_from(keeper *K, const void *p, int type, int n)
{
    if (!p || K->failed)
        return n;
    for (int i = 0; i < K->nseen; i++)
        if (K->seen[i].at == p && K->seen[i].type == type) {
            const int from = K->seen[i].n < n ? K->seen[i].n : n;
            if (n > K->seen[i].n)
                K->seen[i].n = n;
            return from;
        }
    if (K->nseen == K->seen_cap) {
        K->failed = 1;
        return n;
    }
    K->seen[K->nseen].at = p;
    K->seen[K->nseen].type = type;
    K->seen[K->nseen++].n = n;
    return 0;
}

/* second pass: the new address of p (p itself outside the region) */
static void *keep_map(const keeper *K, const void *p)
{
    if (!keep_in(K, p))
        return (void *)p;
    const uint8_t *q = p;
    int a = 0, b = K->nspans - 1;
    while (a <= b) {
        const int m = (a + b) / 2;
        if (q < K->spans[m].start)
            b = m - 1;
        else if (q >= K->spans[m].start + K->spans[m].bytes)
            a = m + 1;
        else
            return (void *)(K->spans[m].to + (q - K->spans[m].start));
    }
    return (void *)p;   /* not kept: never read again */
}

#define KEEP_FIX(field) \
    do { \
        if (K->pass) { \
            void *moved_ = keep_map(K, (field)); \
            memcpy(&(field), &moved_, sizeof moved_); \
        } \
    } while (0)

static void keep_crop(keeper *K, hw_crop *c)
{
    if (!keep_first(K, c, K_CROP))
        return;
    keep_span_k(K, K_CROP, c, sizeof *c);
    keep_span_k(K, K_CROP, c->pixels, (size_t)c->w * c->h);
    KEEP_FIX(c->pixels);
}

static void keep_crop_list(keeper *K, hw_crop **list, int n)
{
    if (!list)
        return;
    keep_span_k(K, K_CROP, list, (size_t)(n > 0 ? n : 1) * sizeof(hw_crop *));
    for (int i = keep_from(K, list, K_CROP_LIST, n); i < n; i++) {
        keep_crop(K, list[i]);
        KEEP_FIX(list[i]);
    }
}

static void keep_key(keeper *K, const hw_line_key *ck)
{
    hw_line_key *k = (hw_line_key *)ck;
    if (!keep_first(K, k, K_KEY))
        return;
    keep_span_k(K, K_KEY, k, sizeof *k);
    for (int i = 0; i < k->n; i++) {
        keep_span_k(K, K_KEY, k->pixels[i], (size_t)k->w[i] * k->h[i]);
        KEEP_FIX(k->pixels[i]);
    }
}

static void keep_fpcheck(keeper *K, hw_fp_check *c)
{
    if (!keep_first(K, c, K_FPCHECK))
        return;
    keep_span_k(K, K_FPCHECK, c, HW_FP_CHECK_SIZE(c->n));
    /* the readings keep no outputs: they are found again from the crops of the line key */
    keep_key(K, c->key);
    KEEP_FIX(c->key);
}

static void keep_words(keeper *K, const hw_word_reading *cw, int n)
{
    hw_word_reading *w = (hw_word_reading *)cw;
    if (!w)
        return;
    keep_span_k(K, K_WORDS, w, (size_t)(n > 0 ? n : 1) * sizeof *w);
    for (int k = keep_from(K, w, K_WORD_ARRAY, n); k < n; k++) {
#ifdef HW_WORD_CROP_QUAD
        keep_span_k(K, K_CROP, w[k].image.quad, 8 * sizeof(double));   /* within the layout's quads */
        KEEP_FIX(w[k].image.quad);
#else
        keep_crop(K, &w[k].image);
#endif
    }
}

static void keep_layout(keeper *K, const hw_layout *cl)
{
    hw_layout *l = (hw_layout *)cl;
    if (!keep_first(K, l, K_LAYOUT))
        return;
    keep_span_k(K, K_LAYOUT, l, sizeof *l);
    if (l->orders.order) {
        keep_span_k(K, K_LAYOUT, l->orders.order, (size_t)(l->orders.n > 0 ? l->orders.n : 1) * sizeof(int32_t *));
        for (int i = 0; i < l->orders.n; i++) {
            keep_span_k(K, K_LAYOUT, l->orders.order[i], (size_t)(l->orders.count > 0 ? l->orders.count : 1) * sizeof(int32_t));
            KEEP_FIX(l->orders.order[i]);
        }
    }
    KEEP_FIX(l->orders.order);
    keep_span_k(K, K_LAYOUT, l->quads, (size_t)l->variants * l->count * 8 * sizeof(double));
    KEEP_FIX(l->quads);
    keep_span_k(K, K_LAYOUT, l->doubtful, (size_t)l->count + 1);
    KEEP_FIX(l->doubtful);
    keep_span_k(K, K_LAYOUT, l->lengths, (size_t)(l->count + 1) * sizeof(double));
    KEEP_FIX(l->lengths);
    keep_span_k(K, K_LAYOUT, l->left_out, (size_t)(5 * l->left + 1) * sizeof(double));
    KEEP_FIX(l->left_out);
    keep_span_k(K, K_LAYOUT, l->code_outlines, (size_t)(8 * l->codes + 1) * sizeof(double));
    KEEP_FIX(l->code_outlines);
    keep_crop_list(K, l->code_crops, l->codes);
    KEEP_FIX(l->code_crops);
    keep_crop_list(K, l->code_more, l->codes_more);
    KEEP_FIX(l->code_more);
    keep_crop(K, l->fingerprint);
    KEEP_FIX(l->fingerprint);
    keep_crop(K, l->fingerprint_other);
    KEEP_FIX(l->fingerprint_other);
}

static void keep_entry(keeper *K, const hw_pool_entry *ce)
{
    hw_pool_entry *e = (hw_pool_entry *)ce;
    if (!keep_first(K, e, K_ENTRY))
        return;
    keep_span_k(K, K_ENTRY, e, sizeof *e);
    int most = 0;
    for (int k = 0; k < e->count; k++)
        if (e->order[k] + 1 > most)
            most = e->order[k] + 1;
    keep_span_k(K, K_ENTRY, e->seed, (size_t)(e->count > 0 ? e->count : 1) * sizeof(int32_t));
    keep_span_k(K, K_ENTRY, e->order, (size_t)(e->count > 0 ? e->count : 1) * sizeof(int32_t));
    keep_words(K, e->words, most);
    KEEP_FIX(e->seed);
    KEEP_FIX(e->order);
    KEEP_FIX(e->words);
}

static void keep_pool(keeper *K, hw_pool *p)
{
    if (!keep_first(K, p, K_POOL))
        return;
    keep_span_k(K, K_POOL, p, sizeof *p);
    for (int i = 0; i < p->n; i++)
        keep_entry(K, &p->entry[i]);
}

static void keep_code(keeper *K, hw_code_check *c)
{
    if (!keep_first(K, c, K_CODE))
        return;
    keep_span_k(K, K_CODE, c, sizeof *c);   /* c->memo is NULL: read only by the check made with the reading */
    keep_crop(K, c->crop);
    KEEP_FIX(c->crop);
}

static void keep_pending(keeper *K, hw_pending *p)
{
    if (!keep_first(K, p, K_PENDING))
        return;
    keep_span_k(K, K_PENDING, p, sizeof *p);
    keep_fpcheck(K, p->check);
    KEEP_FIX(p->check);
    keep_key(K, p->line);
    KEEP_FIX(p->line);
    for (int i = 0; i < p->ncandidates; i++) {
        keep_entry(K, p->candidates[i]);
        KEEP_FIX(p->candidates[i]);
    }
    int n = p->ncandidates ? p->candidates[0]->count : 0;
    if (p->layout && p->layout->count > n)
        n = p->layout->count;
    keep_span_k(K, K_PENDING, p->order, (size_t)(n > 0 ? n : 1) * sizeof(int32_t));
    KEEP_FIX(p->order);
    keep_crop(K, p->fingerprint);
    KEEP_FIX(p->fingerprint);
    keep_crop(K, p->fingerprint_other);
    KEEP_FIX(p->fingerprint_other);
    keep_layout(K, p->layout);
    KEEP_FIX(p->layout);
    keep_crop_list(K, p->code_crops, p->ncode_crops);
    KEEP_FIX(p->code_crops);
}

static void keep_reading(keeper *K, hw_seed_reading *r)
{
    const int n = r->n;
    keep_words(K, r->words, n);
    KEEP_FIX(r->words);
    keep_span_k(K, K_READING, r->doubtful, (size_t)(n > 0 ? n : 1));
    KEEP_FIX(r->doubtful);
    keep_span_k(K, K_READING, r->order, (size_t)(n > 0 ? n : 1) * sizeof(int32_t));
    KEEP_FIX(r->order);
    keep_span_k(K, K_READING, r->analysis.mnemonic, (size_t)(n > 0 ? n : 1) * sizeof(int32_t));
    KEEP_FIX(r->analysis.mnemonic);
    if (K->pass && keep_in(K, r->analysis.state))
        r->analysis.state = NULL;   /* not read again: made again by hw_analyze */
    keep_crop(K, r->fingerprint);
    KEEP_FIX(r->fingerprint);
    keep_crop(K, r->fingerprint_other);
    KEEP_FIX(r->fingerprint_other);
    keep_fpcheck(K, r->check);
    KEEP_FIX(r->check);
    keep_layout(K, r->layout);
    KEEP_FIX(r->layout);
    keep_crop_list(K, r->code_crops, r->ncode_crops);
    KEEP_FIX(r->code_crops);
    keep_code(K, r->code);
    KEEP_FIX(r->code);
}

static void keep_budget(keeper *K, hw_budget *b)
{
    if (!b)
        return;
    for (int i = 0; i < b->npending; i++) {
        keep_pending(K, b->pending[i]);
        KEEP_FIX(b->pending[i]);
    }
    for (int i = 0; i < b->ncompared; i++) {
        keep_span_k(K, K_BUDGET, b->compared[i].seed, (size_t)(b->compared[i].n > 0 ? b->compared[i].n : 1) * sizeof(int32_t));
        KEEP_FIX(b->compared[i].seed);
        keep_key(K, b->compared[i].line);
        KEEP_FIX(b->compared[i].line);
    }
}

static void keep_walk(keeper *K, hw_seed_reading **readings, int nr, hw_layout **layout, hw_pool **pool,
                      hw_budget *budget)
{
    K->nseen = 0;
    if (layout && *layout) {
        keep_layout(K, *layout);
        KEEP_FIX(*layout);
    }
    for (int i = 0; i < nr; i++)
        keep_reading(K, readings[i]);
    if (pool && *pool) {
        keep_pool(K, *pool);
        KEEP_FIX(*pool);
    }
    keep_budget(K, budget);
}

static int span_order(const void *x, const void *y, const void *context)
{
    (void)context;
    const uint8_t *a = ((const keep_span *)x)->start, *b = ((const keep_span *)y)->start;
    return a < b ? -1 : a > b;
}

#define KEEP_DOWN(p) ((uintptr_t)(p) & ~(uintptr_t)7)
#define KEEP_UP(p) (((uintptr_t)(p) + 7) & ~(uintptr_t)7)

/*
 * The search part from mark on reduced to what the readings, the layout and the pool (*layout, *pool, moved with
 * them; or NULL) and the budget reach (see above). Returns 0, also when nothing is moved (tables too large for the scratch part).
 */
static int hw_keep(hw_ctx *ctx, uint8_t *mark, hw_seed_reading **readings, int nr, hw_layout **layout, hw_pool **pool,
                   hw_budget *budget)
{
    uint8_t *top = ctx->search.next;
    if (ctx->search.failed || !mark || mark >= top)
        return 0;
    hw_arena a = hw_scratch(ctx);
#ifdef HW_MEMORY_STATS
    keeper K = {ctx, mark, top, 0, NULL, 0, 512, NULL, 0, 384, 0, {0}};
#else
    keeper K = {ctx, mark, top, 0, NULL, 0, 512, NULL, 0, 384, 0};
#endif
    K.spans = hw_take(&a, (size_t)K.cap * sizeof(keep_span));
    K.seen = hw_take(&a, (size_t)K.seen_cap * sizeof(keep_seen));
    keep_span *tmp = hw_take(&a, (size_t)K.cap * sizeof(keep_span));
    if (a.failed)
        return 0;
    /* the root structures are rewritten only once the first pass has succeeded */
    keep_walk(&K, readings, nr, layout, pool, budget);
    if (K.failed) {
#ifdef HW_MEMORY_STATS
        fprintf(stderr, "KEEP overflow %d %d\n", K.nspans, K.nseen);
#endif
        return 0;
    }
#ifdef HW_MEMORY_STATS
    const int found = K.nspans, objects = K.nseen;
#endif
    /* spans in address order, merged where they share an aligned word of 8 bytes */
    hw_stable_sort(K.spans, (size_t)K.nspans, sizeof(keep_span), span_order, NULL, tmp);
    int m = 0;
    for (int i = 0; i < K.nspans; i++) {
        if (m && KEEP_UP(K.spans[m - 1].start + K.spans[m - 1].bytes) > KEEP_DOWN(K.spans[i].start)) {
            const uint8_t *end = K.spans[i].start + K.spans[i].bytes;
            if (end > K.spans[m - 1].start + K.spans[m - 1].bytes)
                K.spans[m - 1].bytes = (size_t)(end - K.spans[m - 1].start);
            continue;
        }
        K.spans[m++] = K.spans[i];
    }
    K.nspans = m;
    /* new addresses: in order, each at its offset within its word of 8 bytes */
    size_t total = 0;
    for (int i = 0; i < m; i++) {
        total = KEEP_UP(total) + ((uintptr_t)K.spans[i].start & 7);
        K.spans[i].to = (const uint8_t *)(uintptr_t)total;   /* relative for now */
        total += K.spans[i].bytes;
    }
    total = KEEP_UP(total);
#ifdef HW_KEEP_POISON
    uint8_t *dest = hw_take(&ctx->search, total + 8);
    if (!dest)
        return HW_FAIL;
#else
    uint8_t *dest = mark;
#endif
    for (int i = 0; i < m; i++)
        K.spans[i].to = dest + (uintptr_t)K.spans[i].to;
    K.pass = 1;
    keep_walk(&K, readings, nr, layout, pool, budget);
    if (K.failed)
        return HW_FAIL;   /* cannot happen: the same walk as the first pass */
#ifdef HW_KEEP_POISON
    for (int i = 0; i < m; i++)
        memcpy((uint8_t *)K.spans[i].to, K.spans[i].start, K.spans[i].bytes);
    memset(mark, 0xA5, (size_t)(top - mark));
#else
    for (int i = 0; i < m; i++)
        memmove((uint8_t *)K.spans[i].to, K.spans[i].start, K.spans[i].bytes);
    hw_rewind(&ctx->search, mark + total);
#ifdef HW_MEMORY_STATS
    if (ctx->search.high)
        hw_stat_take(ctx->search.high, mark, total, __FILE__, __LINE__);
    fprintf(stderr, "KEEP %d %d %d %ld %ld\n", found, m, objects, (long)(top - mark), (long)total);
    fprintf(stderr, "KEEPKINDS");   /* crop memo fpcheck key layout entry pool pending code words reading budget */
    for (int k = 0; k < K_KINDS; k++)
        fprintf(stderr, " %ld", K.kind_bytes[k]);
    fprintf(stderr, "\n");
#endif
#endif
    /* the tables of the last search point into the region: a later search makes its own */
    ctx->stats = NULL;
    ctx->crops = NULL;
    ctx->ncrops = 0;
    ctx->fitted = NULL;
    ctx->search_gen = (uint16_t)(ctx->search_gen + 1 ? ctx->search_gen + 1 : 1);
    return 0;
}
#endif

/* ---------- reading of a seed ---------- */

/* the words found (hw_find_words) and read; 1, 0 and nf when no words are found, < 0 on error */
static int search_and_read(hw_ctx *ctx, int crossed, int merged, hw_seed_reading *out, hw_pool *pool,
                           hw_not_found *nf)
{
#ifdef HW_LEAN_SEARCH
    uint8_t *start = ctx->search.next;
#endif
    hw_layout *l = hw_take(&ctx->search, sizeof(hw_layout));
    if (!l)
        return HW_FAIL;
    if (ctx->event)
        ctx->event(ctx->user, HW_EVENT_ATTEMPT, NULL,
                   merged ? HW_ATTEMPT_LIST : crossed ? HW_ATTEMPT_CROSSED : HW_ATTEMPT_FIRST, NULL);
    const int f = hw_find_words(ctx, crossed, merged, l, nf);
    if (f <= 0)
        return f;
#ifdef HW_LEAN_SEARCH
    /* board: the objects of the search given back, the layout kept (nothing later reads the detection's copy, the
       boxes' statistics, the number readings) */
    if (hw_keep(ctx, start, NULL, 0, &l, NULL, NULL))
        return HW_FAIL;
#endif
    if (ctx->event)
        ctx->event(ctx->user, HW_EVENT_DOCUMENT, l, -1, NULL);
    if (ctx->expect)
        ctx->expect(ctx->user, l->count * ctx->s->word_cost);
    if (hw_read_layout(ctx, l, ctx->s->min_seed_probability, out, pool, NULL))
        return HW_FAIL;
    int any = 0;
    for (int k = 0; k < l->count; k++)
        any |= l->doubtful[k];
    if (any) {
        /* words found only on the word map are never certain */
        for (int p = 0; p < out->n; p++)
            if (l->orders.n > 1 || l->doubtful[out->order[p]])
                out->doubtful[p] = 1;
        if (hw_analyze(ctx, out->words, out->n, out->doubtful, out->min_seed_probability, &out->analysis))
            return HW_FAIL;
    }
    return 1;
}

static int mark_disputed(hw_ctx *ctx, hw_seed_reading *r)
{
    r->disputed = 1;
    for (int k = 0; k < r->n; k++)
        r->doubtful[k] = 1;
    return hw_analyze(ctx, r->words, r->n, r->doubtful, r->min_seed_probability, &r->analysis);
}

/* one attempt of the reading of a seed (crossed: without the words that may be scribbled over): 1 and the reading,
   0 and nf, < 0 on error */
static int attempt(hw_ctx *ctx, int crossed, hw_budget *budget, hw_seed_reading *out, hw_not_found *nf)
{
    const hw_settings *s = ctx->s;
#ifdef HW_LEAN_SEARCH
    uint8_t *start = ctx->search.next;
#endif
    hw_pool *pool = hw_take(&ctx->search, sizeof(hw_pool));
    if (!pool)
        return HW_FAIL;
    pool->n = 0;
    int f = search_and_read(ctx, crossed, 0, out, pool, nf);
    if (f < 0)
        return f;
    if (f && !crossed && out->layout->numbers_incoherent) {
        if (!out->layout->cards_held) {
            out->numbers_incoherent = 1;
            if (mark_disputed(ctx, out))
                return HW_FAIL;
        } else {
            /* read again as one list with the words of every document */
#ifdef HW_LEAN_SEARCH
            if (hw_keep(ctx, start, &out, 1, NULL, &pool, budget))
                return HW_FAIL;
#endif
            hw_seed_reading other;
            hw_pool *merged = hw_take(&ctx->search, sizeof(hw_pool));
            hw_not_found ignored;
            if (!merged)
                return HW_FAIL;
            merged->n = 0;
            const int g = search_and_read(ctx, 0, 1, &other, merged, &ignored);
            if (g < 0)
                return g;
            if (g && !other.layout->numbers_incoherent && other.layout->numbers_checked >= s->min_numbers_read) {
                *out = other;
                pool = merged;
            } else {
                out->numbers_incoherent = 1;
                if (mark_disputed(ctx, out))
                    return HW_FAIL;
            }
        }
    }
    if (!f)
        return 0;
#ifdef HW_LEAN_SEARCH
    /* board: the objects of the searches given back, the reading and its pool kept */
    if (hw_keep(ctx, start, &out, 1, NULL, &pool, budget))
        return HW_FAIL;
#endif
    if (s->check_code && set_aside_code_lines(ctx, out))
        return HW_FAIL;
    if (out->analysis.status == 2) {
        if (ctx->stage)
            ctx->stage(ctx->user, "guard", -1, -1);
        if (guard(ctx, out))
            return HW_FAIL;
    }
    if (out->fingerprint && !ctx->words_only) {   /* the words of no seed have no fingerprint */
        hw_seed_reading checked;
        const int now = crossed ? 0 : s->first_search_checks;
        if (hw_check_fingerprint(ctx, out, pool, !out->layout->single, budget, now, &checked))
            return HW_FAIL;
        *out = checked;
    }
    return 1;
}

/* 1 if reading a ranks above b: verified, then status, then confidence of the seed */
static int better(const hw_seed_reading *a, int have_a, const hw_seed_reading *b, int have_b)
{
    if (!have_a)
        return 0;
    if (!have_b)
        return 1;
    if (a->verified != b->verified)
        return a->verified > b->verified;
    if (a->analysis.status != b->analysis.status)
        return a->analysis.status > b->analysis.status;
    return a->analysis.confidence > b->analysis.confidence;
}

/*
 * Reading of a seed on the photo of the context (its detection made by the first search): 1 and the reading, 0
 * and the cause when no words are found, < 0 on error.
 */
int hw_read_seed(hw_ctx *ctx, hw_seed_reading *out, hw_not_found *nf)
{
    const hw_settings *s = ctx->s;
#ifdef HW_LEAN_SEARCH
    /* board: the detection first, below what the attempts give back */
    hw_det *detection;
    if (hw_detections(ctx, &detection))
        return HW_FAIL;
#endif
    hw_budget *budget = hw_take(&ctx->search, sizeof(hw_budget));
    if (!budget)
        return HW_FAIL;
    memset(budget, 0, sizeof *budget);
    budget->left = s->fingerprint_candidates;
#ifdef HW_LEAN_SEARCH
    uint8_t *start = ctx->search.next;
#endif
    hw_seed_reading reading, other;
#ifdef HW_LEAN_SEARCH
    hw_seed_reading *kept = &reading;
#endif
    int have = attempt(ctx, 0, budget, &reading, nf);
    if (have < 0)
        return have;
#ifdef HW_LEAN_SEARCH
    /* board: after each attempt, only the reading kept and the budget's pending checks stay */
    if (hw_keep(ctx, start, &kept, have, NULL, NULL, budget))
        return HW_FAIL;
#endif
    if (!(have && (reading.verified || reading.analysis.status == 2))) {
        /* a second search without the words that may be scribbled over */
        hw_not_found ignored;
        const int o = attempt(ctx, 1, budget, &other, &ignored);
        if (o < 0)
            return o;
        if (better(&other, o, &reading, have)) {
            reading = other;
            have = 1;
        }
#ifdef HW_LEAN_SEARCH
        if (hw_keep(ctx, start, &kept, have, NULL, NULL, budget))
            return HW_FAIL;
#endif
    }
    hw_seed_reading verified;
    const int v = hw_resolve_fingerprints(ctx, budget, &verified);
    if (v < 0)
        return HW_FAIL;
    if (v) {
        reading = verified;
        have = 1;
    }
    if (have && !reading.verified && reading.analysis.status == 2 && guard_roles(ctx, &reading))
        return HW_FAIL;
    if (have && s->check_code && !ctx->words_only) {
        if (ctx->stage)
            ctx->stage(ctx->user, "code", -1, -1);
        if (attach_check_code(ctx, &reading))
            return HW_FAIL;
    }
    if (!have)
        return 0;
    *out = reading;
    return 1;
}


