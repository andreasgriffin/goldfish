/*
 * Verification of a seed by its master key fingerprint: the reading of the fingerprint line (8 hexadecimal digits) and
 * its check against the most probable valid seeds of the pool, within the budget of the photo.
 */
#include "hw_read.h"

/* ---------- reading of a fingerprint line ---------- */

/* the outputs of a crop read as `length` digits (hw_digit_posteriors): log-likelihood and (length x 16)
   probabilities */
static int posteriors_in(hw_ctx *ctx, hw_arena a, const hw_line_memo *m, int length, double *ll, double *digits)
{
    const hw_lattice_tables *t = hw_lattice(length);
    const size_t size = hw_digit_posteriors_work_size(m->frames, length, t->count, t->longest);
    double *work = hw_take(&a, size + 8);
    if (!work)
        return HW_FAIL;
    hw_digit_posteriors(m->log_probs, ctx->e->classes, m->frames, length, t->count, t->longest, t->labels, t->valid,
                        t->differs, t->last, t->same_as_last, t->classes, work, ll, digits);
    return 0;
}

static int posteriors(hw_ctx *ctx, const hw_line_memo *m, int length, double *ll, double *digits)
{
    return posteriors_in(ctx, hw_scratch(ctx), m, length, ll, digits);
}

#ifdef HW_LEAN_SEARCH
/* board: the reading of a crop as a fingerprint without its digit probabilities; those of 8 digits are added to sum
   (set by the first reading of the line: the sum in turn of the mean of the readings) */
static int fp_reading(hw_ctx *ctx, const hw_line_memo *m, int part, hw_fp_reading *r, double *sum, int first)
{
    r->hash = m->hash;
    r->part = part;
    hw_arena a = hw_scratch(ctx);
    double *digits = hw_take(&a, 9 * 16 * sizeof(double));
    if (!digits)
        return HW_FAIL;
    if (posteriors_in(ctx, a, m, 8, &r->ll, digits))
        return HW_FAIL;
    for (int j = 0; j < 8 * 16; j++)
        sum[j] = first ? digits[j] : sum[j] + digits[j];
    r->shifts = ctx->s->shifts;
    r->ll7 = r->ll9 = -__builtin_inf();
    if (r->shifts && (posteriors_in(ctx, a, m, 7, &r->ll7, digits) || posteriors_in(ctx, a, m, 9, &r->ll9, digits)))
        return HW_FAIL;
    return 0;
}
#else
static int fp_reading(hw_ctx *ctx, const hw_line_memo *m, hw_fp_reading *r)
{
    /* kept after the other crops of the line are read (the memo may be emptied meanwhile) */
    r->memo = m = hw_memo_keep(ctx, m);
    if (!m)
        return HW_FAIL;
    if (posteriors(ctx, m, 8, &r->ll, r->digits))
        return HW_FAIL;
    r->shifts = ctx->s->shifts;
    r->ll7 = r->ll9 = -__builtin_inf();
    memset(r->digits7, 0, sizeof r->digits7);
    memset(r->digits9, 0, sizeof r->digits9);
    if (r->shifts && (posteriors(ctx, m, 7, &r->ll7, r->digits7) || posteriors(ctx, m, 9, &r->ll9, r->digits9)))
        return HW_FAIL;
    return 0;
}
#endif

#ifdef HW_LEAN_SEARCH
/* board: the outputs of a reading of the check, found in the memo or read again from the crop of its line key */
static int fp_outputs(hw_ctx *ctx, const hw_line_key *key, const hw_fp_reading *r, const hw_line_memo **out)
{
    const int i = r->part;
    hw_crop crop;
    memset(&crop, 0, sizeof crop);
    crop.box = -1;
    int top = 0;
    if (key->pixels[i]) {
        crop.pixels = (uint8_t *)key->pixels[i];
        crop.w = key->w[i];
        crop.h = key->h[i];
    } else {
#ifdef HW_RECUT_CROPS
        memcpy(crop.quad, key->quad[i], sizeof crop.quad);
        crop.fill = key->fill[i];
        crop.framed = 2;
        hw_crop_size(crop.quad, &crop.w, &crop.h);
        top = key->top[i];
#else
        return HW_FAIL;
#endif
    }
    return hw_memo_again(ctx, r->hash, key->w[i], key->h[i], &crop, top, out);
}
#endif

/* probabilities of `count` fingerprints (8 digits 0-15 each) under one reading of the line (hw_fp_mixture; the scores
   are 0 when the log-likelihood of the line is not finite) */
#ifdef HW_LEAN_SEARCH
static int fp_probabilities(hw_ctx *ctx, const hw_line_key *key, const hw_fp_reading *r, const int32_t *fps, int count,
                            double *out)
{
    /* the outputs first: reading the crop again takes the scratch part */
    const hw_line_memo *m;
    if (fp_outputs(ctx, key, r, &m))
        return HW_FAIL;
#else
static int fp_probabilities(hw_ctx *ctx, const hw_fp_reading *r, const int32_t *fps, int count, double *out)
{
    const hw_line_memo *m = r->memo;
#endif
    const hw_lattice_tables *t = hw_lattice(8);
    hw_arena a = hw_scratch(ctx);
    double *scores = hw_take(&a, (size_t)(count + 1) * sizeof(double));
#ifdef HW_LEAN_SEARCH
    /* board: the probabilities of 7 and 9 digits computed again from the outputs kept (0 without shifts) */
    double *digits7 = hw_take(&a, 7 * 16 * sizeof(double)), *digits9 = hw_take(&a, 9 * 16 * sizeof(double));
    if (a.failed)
        return HW_FAIL;
    memset(digits7, 0, 7 * 16 * sizeof(double));
    memset(digits9, 0, 9 * 16 * sizeof(double));
    if (r->shifts) {
        double ll;
        if (posteriors_in(ctx, a, m, 7, &ll, digits7) || posteriors_in(ctx, a, m, 9, &ll, digits9))
            return HW_FAIL;
    }
#else
    const double *digits7 = r->digits7, *digits9 = r->digits9;
#endif
    double *mask = hw_take(&a, (size_t)count * 8 * 16 * sizeof(double) + 8);
    if (a.failed)
        return HW_FAIL;
    if (r->ll == r->ll && r->ll - r->ll == 0) {   /* finite */
        for (int b = 0; b < count; b++)
            for (int j = 0; j < 8; j++)
                for (int v = 0; v < 16; v++)
                    mask[(b * 8 + j) * 16 + v] = fps[b * 8 + j] == v;
        const size_t size = hw_fp_forward_work_size(m->frames, count, 8, t->count, t->longest);
        double *work = hw_take(&a, size + 8);
        if (!work)
            return HW_FAIL;
        hw_fp_forward(m->log_probs, ctx->e->classes, m->frames, mask, count, 8, t->count, t->longest,
                      t->labels, t->valid, t->differs, t->last, t->same_as_last, t->classes, work, scores);
    } else {
        for (int b = 0; b < count; b++)
            scores[b] = 0.0;
    }
    const double shift_ll[2] = {r->ll7, r->ll9};
    hw_fp_mixture(scores, count, 8, r->ll, r->shifts, shift_ll, digits7, digits9, fps, ctx->s->shift_prior,
                  ctx->s->compensated_sum, out);
    return 0;
}

/* probabilities of `count` fingerprints: the mean over the readings of the line */
static int check_probabilities(hw_ctx *ctx, const hw_fp_check *c, const int32_t *fps, int count, double *out)
{
    double per[HW_FP_READINGS][HW_MAX_GROUP];
    if (count > HW_MAX_GROUP)
        return HW_FAIL;
    for (int i = 0; i < c->n; i++)
#ifdef HW_LEAN_SEARCH
        if (fp_probabilities(ctx, c->key, &c->readings[i], fps, count, per[i]))
#else
        if (fp_probabilities(ctx, &c->readings[i], fps, count, per[i]))
#endif
            return HW_FAIL;
    for (int b = 0; b < count; b++) {
        double x[HW_FP_READINGS];
        for (int i = 0; i < c->n; i++)
            x[i] = per[i][b];
        out[b] = hw_sum_np(x, (size_t)c->n) / c->n;   /* pairwise sum, as np.mean */
    }
    return 0;
}

/* ---------- fingerprint of a seed ---------- */

static const char HEX[] = "0123456789abcdef";

/* master key fingerprint of a seed: 8 hexadecimal digits (values 0-15 in fp) */
static int seed_fingerprint(hw_ctx *ctx, const int32_t *seed, int n, int32_t *fp)
{
    char mnemonic[24 * 9 + 1];
    int at = 0;
    for (int k = 0; k < n; k++) {
        const char *w = hw_bip39_words[seed[k]];
        if (k)
            mnemonic[at++] = ' ';
        for (int i = 0; w[i]; i++)
            mnemonic[at++] = w[i];
    }
    uint8_t out[4];
    /* computed by the host: the library holds no cryptography */
    const int status = ctx->fingerprint(mnemonic, (size_t)at, out, ctx->fingerprint_user);
    hw_wipe(mnemonic, sizeof mnemonic);
    if (status) {
        ctx->host_failed = 1;
        return HW_FAIL;
    }
    for (int i = 0; i < 4; i++)
        fp[2 * i] = out[i] >> 4, fp[2 * i + 1] = out[i] & 15;
    return 0;
}

/* ---------- the check of the line ---------- */

/* the fingerprints of n seeds compared with the line: the index of the first seed whose probability reaches
   min_match_probability, -1 if none, < -1 on error */
static int match_fingerprints(hw_ctx *ctx, hw_fp_check *c, const hw_pool_entry *const *group, int n, int offset,
                              int total)
{
    int32_t fps[HW_MAX_GROUP * 8];
    double p[HW_MAX_GROUP];
    if (n > HW_MAX_GROUP)
        return -2;
    for (int i = 0; i < n; i++) {
        if (ctx->stage)
            ctx->stage(ctx->user, "fp_check", offset + i + 1, total ? total : n);
        if (seed_fingerprint(ctx, group[i]->seed, group[i]->count, fps + 8 * i))
            return -2;
        if (ctx->step)
            ctx->step(ctx->user, ctx->s->fingerprint_cost);
    }
    c->checked += n;
    if (check_probabilities(ctx, c, fps, n, p))
        return -2;
    for (int i = 0; i < n; i++) {
        if (p[i] > c->match_probability)
            c->match_probability = p[i];
        if (p[i] >= ctx->s->min_match_probability) {
            for (int j = 0; j < 8; j++)
                c->matched[j] = HEX[fps[8 * i + j]];
            c->matched[8] = 0;
            c->rank = c->checked - n + i;
            return i;
        }
    }
    return -1;
}

/* two crops are one line (the key of a line in the budget: sizes and bytes of every crop) */
static int same_line(const hw_line_key *a, const hw_line_key *b)
{
    if (a->n != b->n)
        return 0;
    for (int i = 0; i < a->n; i++) {
        if (a->w[i] != b->w[i] || a->h[i] != b->h[i])
            return 0;
#ifdef HW_RECUT_CROPS
        if (!a->pixels[i] || !b->pixels[i]) {
            if (a->pixels[i] || b->pixels[i] || a->fill[i] != b->fill[i] || a->top[i] != b->top[i]
                || memcmp(a->quad[i], b->quad[i], sizeof a->quad[i]))
                return 0;
            continue;
        }
#endif
        if (memcmp(a->pixels[i], b->pixels[i], (size_t)a->w[i] * a->h[i]))
            return 0;
    }
    return 1;
}

static int same_seed(const int32_t *a, const int32_t *b, int n)
{
    return !memcmp(a, b, (size_t)n * sizeof(int32_t));
}

static int compared(const hw_budget *budget, const int32_t *seed, int n, const hw_line_key *line)
{
    for (int i = 0; i < budget->ncompared; i++)
        if (budget->compared[i].n == n && same_seed(budget->compared[i].seed, seed, n)
            && same_line(budget->compared[i].line, line))
            return 1;
    return 0;
}

static int add_compared(hw_budget *budget, const int32_t *seed, int n, const hw_line_key *line)
{
    if (budget->ncompared >= HW_COMPARED)
        return HW_FAIL;
    budget->compared[budget->ncompared].seed = seed;
    budget->compared[budget->ncompared].n = n;
    budget->compared[budget->ncompared++].line = line;
    return 0;
}

/* distinct seeds of the pool by rank, in pool order within a rank */
static int candidates_of(const hw_pool *pool, const hw_pool_entry **out)
{
    int m = 0;
    for (int rank = 0; rank < 64; rank++)
        for (int i = 0; i < pool->n; i++) {
            const hw_pool_entry *e = &pool->entry[i];
            if (e->rank != rank)
                continue;
            int seen = 0;
            for (int j = 0; j < m && !seen; j++)
                seen = out[j]->count == e->count && same_seed(out[j]->seed, e->seed, e->count);
            if (!seen)
                out[m++] = e;
        }
    return m;
}

/* the reading of the verified seed: one candidate per word, every word certain */
static int verified_reading(hw_ctx *ctx, const hw_pending *p, const hw_pool_entry *e, hw_seed_reading *out)
{
    const int n = e->count;
    memset(out, 0, sizeof *out);
    out->n = n;
    out->words = hw_take(&ctx->search, (size_t)n * sizeof(hw_word_reading));
    out->doubtful = hw_take(&ctx->search, (size_t)n);
    if (!out->words || !out->doubtful)
        return HW_FAIL;
    for (int k = 0; k < n; k++) {
        const hw_word_reading *w = &e->words[e->order[k]];
        hw_word_reading *v = &out->words[k];
        memset(v, 0, sizeof *v);
        v->ink = w->ink;
        v->n = 1;
        v->word[0] = e->seed[k];
        v->score[0] = 0.0;
        v->image = w->image;
        for (int j = 0; j < w->nabbreviated; j++)
            if (w->abbreviated[j] == e->seed[k])
                v->abbreviated[v->nabbreviated++] = e->seed[k];
        out->doubtful[k] = 0;
    }
    out->order = p->order;
    out->min_seed_probability = p->min_seed_probability;
    out->numbered = p->numbered;
    out->verified = 1;
    out->check = p->check;
    out->fingerprint = p->fingerprint;
    out->fingerprint_other = p->fingerprint_other;
    out->layout = p->layout;
    out->code_crops = p->code_crops;
    out->ncode_crops = p->ncode_crops;
    return hw_analyze(ctx, out->words, n, out->doubtful, out->min_seed_probability, &out->analysis);
}

#ifdef HW_RECUT_CROPS
/* board: the crops of a line read as the fingerprint as parts of the line's crop (from, its first row top, h rows):
   the crop and, with trim, the crop without fingerprint_trim of its height at the top, then at the bottom; returns
   their number. No copy: the rows are read from the crop's pixels (cut again when it keeps none). */
static int line_parts(hw_ctx *ctx, const hw_crop *c, int trim, hw_crop *out, const hw_crop **from, int *top)
{
    const int h = c->h;
    const long long cut = trim ? hw_round_half_even(ctx->s->fingerprint_trim * h) : 0;
    out[0] = *c;
    from[0] = c;
    top[0] = 0;
    if (!cut)
        return 1;
    for (int t = 0; t < 2; t++) {
        const int rows = h - (int)cut;
        out[1 + t] = *c;
        out[1 + t].h = rows > 0 ? rows : 0;
        out[1 + t].box = -1;
        out[1 + t].framed = 0;
        from[1 + t] = c;
        top[1 + t] = t || rows <= 0 ? 0 : (int)cut;
    }
    return 3;
}
#else
/* the crops of a line read as the fingerprint: the crop and, with trim, the crop without fingerprint_trim of its
   height at the top, then at the bottom; returns their number */
static int line_crops(hw_ctx *ctx, const hw_crop *c, int trim, hw_crop *out)
{
    const int w = c->w, h = c->h;
    const long long cut = trim ? hw_round_half_even(ctx->s->fingerprint_trim * h) : 0;
    out[0] = *c;
    if (!cut)
        return 1;
    for (int t = 0; t < 2; t++) {
        const int rows = h - (int)cut, top = t ? 0 : (int)cut;
        uint8_t *px = hw_take(&ctx->search, (size_t)w * (rows > 0 ? rows : 1));
        if (!px)
            return HW_FAIL;
        if (rows > 0)
            memcpy(px, c->pixels + (size_t)top * w, (size_t)w * rows);
        out[1 + t].pixels = px;
        out[1 + t].w = w;
        out[1 + t].h = rows > 0 ? rows : 0;
        out[1 + t].box = -1;
        out[1 + t].framed = 0;
    }
    return 3;
}
#endif

/*
 * Check of the fingerprint line of a reading against the seeds of the pool: the reading verified by a seed (a new
 * reading in *out), or `reading` itself with every word uncertain (its check in reading->check). now: number of seeds
 * compared at once, < 0 for no limit but the budget; with now >= 0 the other seeds wait in budget->pending.
 */
int hw_check_fingerprint(hw_ctx *ctx, hw_seed_reading *reading, const hw_pool *pool, int trim, hw_budget *budget,
                         int now, hw_seed_reading *out)
{
    if (ctx->stage)
        ctx->stage(ctx->user, "fp_read", -1, -1);
    hw_crop crops[6];
    int nc = 0;
    const hw_crop *lines[2] = {reading->fingerprint, reading->fingerprint_other};
#ifdef HW_RECUT_CROPS
    const hw_crop *from[6];
    int top[6];
#endif
    for (int i = 0; i < 2; i++) {
        if (!lines[i])
            continue;
#ifdef HW_RECUT_CROPS
        const int m = line_parts(ctx, lines[i], trim, crops + nc, from + nc, top + nc);
#else
        const int m = line_crops(ctx, lines[i], trim, crops + nc);
#endif
        if (m < 0)
            return HW_FAIL;
        nc += m;
    }
    hw_fp_check *c = hw_take(&ctx->search, HW_FP_CHECK_SIZE(nc));
    hw_line_key *key = hw_take(&ctx->search, sizeof(hw_line_key));
    if (!c || !key)
        return HW_FAIL;
    memset(c, 0, HW_FP_CHECK_SIZE(nc));
#ifdef HW_LEAN_SEARCH
    c->key = key;
#endif
    key->n = nc;
    for (int i = 0; i < nc; i++) {
        key->w[i] = crops[i].w, key->h[i] = crops[i].h, key->pixels[i] = crops[i].pixels;
#ifdef HW_RECUT_CROPS
        key->pixels[i] = from[i]->pixels ? from[i]->pixels + (size_t)top[i] * crops[i].w : NULL;
        memcpy(key->quad[i], from[i]->quad, sizeof key->quad[i]);
        key->fill[i] = from[i]->fill;
        key->top[i] = top[i];
#endif
        if (!crops[i].w || !crops[i].h)
            continue;
        hw_line_memo *m;
#ifdef HW_RECUT_CROPS
        uint8_t *px;
        if (hw_crop_pixels(ctx, from[i], &px))
            return HW_FAIL;
        const int found = hw_line_outputs(ctx, px + (size_t)top[i] * crops[i].w, crops[i].w, crops[i].h, 0, &m);
        hw_crop_pixels_done(ctx, from[i], px);
#else
        const int found = hw_line_outputs(ctx, crops[i].pixels, crops[i].w, crops[i].h, 0, &m);
#endif
        if (found < 0)
            return HW_FAIL;
#ifdef HW_LEAN_SEARCH
        if (found && fp_reading(ctx, m, i, &c->readings[c->n], c->digits, c->n == 0))
            return HW_FAIL;
        c->n += found != 0;
#else
        if (found && fp_reading(ctx, m, &c->readings[c->n++]))
            return HW_FAIL;
#endif
    }
    *out = *reading;
    if (!c->n)
        return 0;
    /* the mean digits of the readings (summed in turn, as np.mean along the first axis) and the text */
#ifdef HW_LEAN_SEARCH
    for (int j = 0; j < 8 * 16; j++)
        c->digits[j] = c->digits[j] / c->n;   /* summed in turn by fp_reading */
#else
    for (int j = 0; j < 8 * 16; j++) {
        double sum = c->readings[0].digits[j];
        for (int i = 1; i < c->n; i++)
            sum += c->readings[i].digits[j];
        c->digits[j] = sum / c->n;
    }
#endif
    for (int j = 0; j < 8; j++) {
        int best = 0;
        for (int v = 1; v < 16; v++)
            if (c->digits[j * 16 + v] > c->digits[j * 16 + best])
                best = v;
        c->text[j] = HEX[best];
    }
    c->text[8] = 0;
    c->rank = -1;
    /* candidates of the pool not compared with this line yet, within the budget */
    const hw_pool_entry *cand[HW_POOL];
    int m = 0;
    {
        const hw_pool_entry *all[HW_POOL];
        const int na = candidates_of(pool, all);
        for (int i = 0; i < na; i++)
            if (!compared(budget, all[i]->seed, all[i]->count, key))
                cand[m++] = all[i];
    }
    int count = m < budget->left ? m : budget->left;
    if (now >= 0 && now < count)
        count = now;
    budget->left -= count;
    for (int i = 0; i < count; i++)
        if (add_compared(budget, cand[i]->seed, cand[i]->count, key))
            return HW_FAIL;
    hw_pending *p = hw_take(&ctx->search, sizeof(hw_pending));
    if (!p)
        return HW_FAIL;
    p->check = c;
    p->line = key;
    p->ncandidates = 0;
    for (int i = count; i < m; i++)
        p->candidates[p->ncandidates++] = cand[i];
    p->order = reading->order;
    p->min_seed_probability = reading->min_seed_probability;
    p->numbered = reading->numbered;
    p->fingerprint = reading->fingerprint;
    p->fingerprint_other = reading->fingerprint_other;
    p->layout = reading->layout;
    p->code_crops = reading->code_crops;
    p->ncode_crops = reading->ncode_crops;
    if (ctx->expect)
        ctx->expect(ctx->user, count * ctx->s->fingerprint_cost);
    /* the chosen seed first, then the others together */
    const hw_pool_entry *matched = NULL;
    for (int g = 0; g < 2 && !matched; g++) {
        const int from = g ? 1 : 0, len = g ? count - 1 : (count ? 1 : 0);
        if (len <= 0)
            continue;
        const int i = match_fingerprints(ctx, c, cand + from, len, from, count);
        if (i < -1)
            return HW_FAIL;
        if (i >= 0)
            matched = cand[from + i];
    }
    if (matched) {
        c->status = HW_FP_VERIFIED;
        return verified_reading(ctx, p, matched, out);
    }
    if (now >= 0 && p->ncandidates && budget->left && budget->npending < HW_PENDING)
        budget->pending[budget->npending++] = p;
    c->status = HW_FP_MISMATCH;
    for (int k = 0; k < out->n; k++)
        out->doubtful[k] = 1;
    out->check = c;
    return hw_analyze(ctx, out->words, out->n, out->doubtful, out->min_seed_probability, &out->analysis);
}

/* the pending seeds of every line compared, most probable first, within the budget: 1 and the reading verified by a
   pending candidate, 0 if none */
int hw_resolve_fingerprints(hw_ctx *ctx, hw_budget *budget, hw_seed_reading *out)
{
    typedef struct {
        double minus_log_p;
        int n, j;
        hw_pending *pending;
        const hw_pool_entry *e;
    } entry;
    /* the entries in the objects of the photo, at their number (on the stack: 39 KB at the most) */
    int total = 0;
    for (int n = 0; n < budget->npending; n++)
        total += budget->pending[n]->ncandidates;
    entry *entries = hw_take(&ctx->search, (size_t)(total + 1) * sizeof(entry));
    entry *chosen = hw_take(&ctx->search, (size_t)(total + 1) * sizeof(entry));
    const hw_pool_entry **group = hw_take(&ctx->search, (size_t)(total + 1) * sizeof(hw_pool_entry *));
    int *where = hw_take(&ctx->search, (size_t)(total + 1) * sizeof(int));
    if (!entries || !chosen || !group || !where)
        return HW_FAIL;
    int ne = 0;
    for (int n = 0; n < budget->npending; n++)
        for (int j = 0; j < budget->pending[n]->ncandidates; j++) {
            const hw_pool_entry *e = budget->pending[n]->candidates[j];
            entries[ne].minus_log_p = -e->log_p;
            entries[ne].n = n, entries[ne].j = j, entries[ne].pending = budget->pending[n], entries[ne++].e = e;
        }
    if (budget->npending > 1)
        for (int i = 1; i < ne; i++) {   /* sorted by (-log_p, n, j), stable */
            const entry v = entries[i];
            int k = i - 1;
            while (k >= 0 && (entries[k].minus_log_p > v.minus_log_p
                              || (entries[k].minus_log_p == v.minus_log_p
                                  && (entries[k].n > v.n || (entries[k].n == v.n && entries[k].j > v.j))))) {
                entries[k + 1] = entries[k];
                k--;
            }
            entries[k + 1] = v;
        }
    int nchosen = 0;
    for (int i = 0; i < ne; i++)
        if (!compared(budget, entries[i].e->seed, entries[i].e->count, entries[i].pending->line)
            && nchosen < budget->left) {
            if (add_compared(budget, entries[i].e->seed, entries[i].e->count, entries[i].pending->line))
                return HW_FAIL;
            chosen[nchosen++] = entries[i];
        }
    budget->left -= nchosen;
    budget->npending = 0;
    if (!nchosen)
        return 0;
    if (ctx->expect)
        ctx->expect(ctx->user, nchosen * ctx->s->fingerprint_cost);
    int first = -1;
    for (int i = 0; i < nchosen; i++) {
        /* each pending check once, in the order of its first entry */
        int seen = 0;
        for (int k = 0; k < i && !seen; k++)
            seen = chosen[k].pending == chosen[i].pending;
        if (seen)
            continue;
        int ng = 0;
        for (int k = 0; k < nchosen; k++)
            if (chosen[k].pending == chosen[i].pending)
                where[ng] = k, group[ng++] = chosen[k].e;
        const int found = match_fingerprints(ctx, chosen[i].pending->check, group, ng, 0, 0);
        if (found < -1)
            return HW_FAIL;
        if (found >= 0 && (first < 0 || where[found] < first))
            first = where[found];
    }
    if (first < 0)
        return 0;
    chosen[first].pending->check->status = HW_FP_VERIFIED;
    if (verified_reading(ctx, chosen[first].pending, chosen[first].e, out))
        return HW_FAIL;
    return 1;
}
