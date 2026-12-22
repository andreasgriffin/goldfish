"""Generate the experimental 3.5-inch engine from the pinned vendored hw8.c.

No changes to the vendored tree or model. Exact anchors deliberately fail if
the upstream engine changes; the generated file is also used by the host tests.
"""
from pathlib import Path

FIRMWARE = Path(__file__).resolve().parent.parent
SOURCE = FIRMWARE / "lib/haller/native/int8/hw8.c"


def replace(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"Haller batch: unexpected upstream source near {old[:80]!r}")
    return text.replace(old, new, 1)


# Whole input/output tensors: keep the original DSP math and row layout, but
# both cores process the same output-channel block across their rows before
# proceeding. No activation or weights buffer is added.
FULL_LAYER = r'''
static int wide_block_channels(int C, int O)
{
    const int G = HW8_GROUP;
    int blk = HW8_WEIGHT_BLOCK / (9 * C * 2);
    blk = blk < G ? G : blk - blk % G;
    return blk > O ? O : blk;
}

/* Reconstruct the exact stored wide<G> layout from the original int8
 * weights. Each tap's channels are grouped by input branch (including the
 * upsampled skip), then quad/output, in c0,c2,c1,c3 order. The caller lends
 * already-free work memory; small buffers simply keep the flash path. */
static inline uint32_t pack_weight_pair(int8_t a, int8_t b)
{
    return (uint32_t)(uint16_t)(int16_t)a | ((uint32_t)(uint16_t)(int16_t)b << 16);
}

static const uint32_t *stage_weights(const hw8_layer *L, int ca, int cb, int ob, int oe,
                                     uint8_t *stage, size_t room)
{
    const int C = ca + cb, G = HW8_GROUP;
    const size_t bytes = (size_t)(oe - ob) * 9 * C * 2;
    const uint32_t *flash = L->ww + (size_t)ob * 9 * C / 2;
    if (!stage || room < bytes || !L->w) return flash;
    uint32_t *dst = (uint32_t *)stage;
    for (int o = ob; o < oe; o += G)
        for (int ky = 0; ky < 3; ky++)
            for (int branch = 0; branch < (cb ? 2 : 1); branch++) {
                const int from = branch ? ca : 0, to = branch ? C : ca;
                for (int kx = 0; kx < 3; kx++)
                    for (int c = from; c < to; c += 4)
                        for (int k = 0; k < G; k++) {
                            const int8_t *w = L->w + ((size_t)(o+k)*9 + ky*3 + kx)*C + c;
                            *dst++ = pack_weight_pair(w[0], w[2]);
                            *dst++ = pack_weight_pair(w[1], w[3]);
                        }
            }
    return (const uint32_t *)stage;
}

typedef struct {
    const hw8_layer *L;
    const uint32_t *weights;
    const uint8_t *a, *b;
    int h, w, ca, cb, ph, pw, dil;
    uint8_t *out;
    int rb, re, ob, oe;
} full_job;

HW8_HOT static void job_full(void *p)
{
    const full_job *j = p;
    for (int r = j->rb; r < j->re; r++) {
        const uint8_t *ra[4] = {NULL}, *rb[4] = {NULL};
        for (int k = 0; k < j->ph + 2; k++) {
            const int y = j->ph * r - 1 + k;
            if (y < 0 || y >= j->h)
                continue;
            ra[k] = j->a + (size_t)y * j->w * j->ca;
            if (j->b)
                rb[k] = j->b + (size_t)(y / 2) * (j->w / 2) * j->cb;
        }
        conv_pool_row_wide(j->L, j->ca, j->cb, j->w, j->ph, j->pw, j->dil, ra,
                          j->b ? rb : NULL, j->out + (size_t)r * (j->w / j->pw) * j->L->O,
                          0, j->w / j->pw, j->ob, j->oe, j->weights);
    }
}

/* a is h x w x ca; b, if present, is h/2 x w/2 x cb. All are disjoint. */
static void full_layer_wide(const hw8_layer *L, const uint8_t *a, const uint8_t *b,
                            int h, int w, int ca, int cb, int ph, int pw, int dil, uint8_t *out,
                            uint8_t *stage, size_t stage_n)
{
    const int blk = wide_block_channels(ca + cb, L->O), nr = h / ph;
    for (int ob = 0; ob < L->O; ob += blk) {
        const int oe = ob + blk < L->O ? ob + blk : L->O;
        const uint32_t *weights = stage_weights(L, ca, cb, ob, oe, stage, stage_n);
        full_job j = {L, weights, a, b, h, w, ca, cb, ph, pw, dil, out, 0, nr, ob, oe};
        if (!par_fn || nr < 2) {
            job_full(&j);
        } else {
            full_job k = j;
            j.re = k.rb = nr / 2;
            par_fn(par_ctx, job_full, &j, &k);
        }
    }
}

'''

# The minimum-work planner is unchanged for callers with no extra room.
# The detector can select a strip plan at run time when more caller-owned
# scratch is available. Each plan tracks the precise ring lifetimes, including
# the e1 skip copy and the two distinct input captures.
PASS2_STRIPS = r'''
typedef struct {
    const hw8_layer *L;
    const uint32_t *weights;
    const tensor *A, *B, *T;
    int first, last, ob, oe;
} strip_job;

static void job_strip(void *p)
{
    const strip_job *j = p;
    const tensor *A = j->A, *B = j->B, *T = j->T;
    for (int r = j->first; r < j->last; r++) {
        const uint8_t *ra[3] = {NULL}, *rb[3] = {NULL};
        for (int k = 0; k < 3; k++) {
            const int y = r - 1 + k;
            if (y < 0 || y >= A->rows) continue;
            ra[k] = A->buf + (size_t)(y % A->ring) * row_bytes(A);
            rb[k] = B->buf + (size_t)((y / 2) % B->ring) * row_bytes(B);
        }
        conv_pool_row_wide(j->L, A->ch, B->ch, A->cols, 1, 1, 1, ra, rb,
                          T->buf + (size_t)(r % T->ring) * row_bytes(T), 0, T->cols, j->ob, j->oe, j->weights);
    }
}

/* Decode a contiguous strip. First bring up the inputs (including lookahead
 * in the previous decoder strip); then use a barrier between weight blocks.
 * The dry run tracks every input row's lifetime before any memory is used. */
static void decoder_strip(run *R, int ti, int first, int last)
{
    const layer_desc *D = &R->desc[ti - 1];
    const hw8_layer *L = &R->lay[ti - 1];
    const int ai = ti == D1 && !R->e3 ? E1S : D->a + 1, bi = D->b + 1;
    tensor *A = &R->t[ai], *B = &R->t[bi], *T = &R->t[ti];
    const int hi = last + 1 < A->rows ? last + 1 : A->rows - 1;
    produce(R, ai, hi);
    produce(R, bi, hi / 2);
    if (R->failed) return;
    const int lo = first > 0 ? first - 1 : 0;
    for (int y = lo; y <= hi; y++) {
        ring_row(R, A, y);
        ring_row(R, B, y / 2);
    }
    const int n = last - first + 1;
    R->macs += (long long)n * A->cols * L->O * 9 * (A->ch + B->ch);
    if (R->plan) {
        if (T->need < n) T->need = n;
        return;
    }
    if (R->failed || T->ring < n) {
        R->failed = HW8_ERR_SIZE;
        return;
    }
    PROFILE_MARK(2, ti - 1, 1);
    const int blk = wide_block_channels(A->ch + B->ch, L->O);
    for (int ob = 0; ob < L->O; ob += blk) {
        const int oe = ob + blk < L->O ? ob + blk : L->O;
        const uint32_t *weights = stage_weights(L, A->ch, B->ch, ob, oe, R->stage, R->stage_n);
        strip_job j = {L, weights, A, B, T, first, last + 1, ob, oe};
        if (!par_fn || n < 2) {
            job_strip(&j);
        } else {
            strip_job k = j;
            j.last = k.first = first + n / 2;
            par_fn(par_ctx, job_strip, &j, &k);
        }
    }
    PROFILE_MARK(2, ti - 1, 0);
}
'''

# If all required intermediate tensors fit inside the selected work area,
# reuse its ring storage for staged Pass 1.
# Otherwise run the original streaming pass 1 (including portable weights).
STAGED_PASS1 = r'''
static size_t tensor_bytes(const tensor *t)
{
    return align4((size_t)t->rows * row_bytes(t));
}

/* All six later layers use the existing widened row kernel, in block-major
 * order. The kept d4 is outside the shared work region, as in the old plan. */
static void batch_layer(run *R, int ti)
{
    const layer_desc *D = &R->desc[ti - 1];
    tensor *A = &R->t[D->a + 1], *B = D->b < 0 ? NULL : &R->t[D->b + 1], *T = &R->t[ti];
    const int p = D->pool ? 2 : 1;
    PROFILE_MARK(1, ti - 1, 1);
    full_layer_wide(&R->lay[ti - 1], A->buf, B ? B->buf : NULL, A->rows, A->cols, A->ch,
                    B ? B->ch : 0, p, p, D->dil, T->buf, R->stage, R->stage_n);
    PROFILE_MARK(1, ti - 1, 0);
    T->ring = T->rows;
    T->hi = T->rows - 1;
}

/* Return 0 for an unsupported shape or insufficient shared room, before
 * touching any state. The normal streaming pass remains available unchanged. */
static int batch_pass1(run *R, const hw8_det_sizes *s, uint8_t *area)
{
    enum { E4 = 4, E5, E6, E7, E8 };
    const size_t room = s->total - s->kept - s->temp - s->maps_row;
    const size_t n4 = tensor_bytes(&R->t[E4]), n5 = tensor_bytes(&R->t[E5]),
                 n6 = tensor_bytes(&R->t[E6]), n7 = tensor_bytes(&R->t[E7]),
                 n8 = tensor_bytes(&R->t[E8]);
    size_t early = n4;
    for (int t = 0; t < E4; t++)
        early += align4((size_t)s->rows[0][t] * row_bytes(&R->t[t]));
    if (early > room || n4 + n5 > room || n5 + n6 > room || n6 + n7 + n8 > room)
        return 0;
    for (int ti = E5; ti <= D4; ti++) {
        const layer_desc *D = &R->desc[ti - 1];
        const tensor *A = &R->t[D->a + 1], *B = D->b < 0 ? NULL : &R->t[D->b + 1];
        if (!R->lay[ti - 1].ww || A->ch % 4 || (B && (B->ch % 4 ||
                B->rows * 2 != A->rows || B->cols * 2 != A->cols)))
            return 0;
    }

    start_pass(R, 1);
    R->t[E4].buf = area;
    R->t[E4].ring = R->t[E4].rows;
    uint8_t *p = area + n4;
    for (int t = 0; t < E4; t++) {
        if (t == 3 && R->e3) {
            R->t[t].ring = R->t[t].rows;
            R->t[t].buf = R->e3;
            continue;
        }
        R->t[t].ring = s->rows[0][t];
        R->t[t].buf = p;
        p += align4((size_t)R->t[t].ring * row_bytes(&R->t[t]));
    }
    produce(R, E4, R->t[E4].rows - 1);
    if (R->failed)
        return 1;

    /* e4/e6 share the low end, e5 then e7/e8 share the high end. Keep e6
     * until d4 has consumed both it and e8. No overlap between live tensors. */
    R->t[E5].buf = area + room - n5;
    batch_layer(R, E5);
    R->t[E6].buf = area;
    batch_layer(R, E6);
    R->t[E7].buf = area + room - n7;
    batch_layer(R, E7);
    R->t[E8].buf = area + room - n7 - n8;
    batch_layer(R, E8);
    batch_layer(R, D4);
    return 1;
}

'''


# Reuse external encoder activations only on an explicitly immutable source.
# The standard two-capture API always passes NULL; its behavior is unchanged.
SAME_INPUT_API = r'''
size_t hw8_detector_e3_size(const hw8_detector *det, int height, int width)
{
    if (!det || height <= 0 || width <= 0 || height % 32 || width % 32 ||
        det->channels[2] <= 0 || det->channels[2] > MAX_O)
        return 0;
    const size_t rows = (size_t)height / 8, cols = (size_t)width / 8, ch = (size_t)det->channels[2];
    if (rows > SIZE_MAX / cols || rows * cols > SIZE_MAX / ch) return 0;
    return rows * cols * ch;
}

int hw8_detector_run_same_input(const hw8_detector *det, int height, int width, hw8_rows_fn rows,
                               hw8_maps_fn maps, void *ctx, void *work, size_t work_size,
                               void *cache, size_t cache_size)
{
    const size_t need = hw8_detector_e3_size(det, height, width);
    const uintptr_t cp = (uintptr_t)cache, wp = (uintptr_t)work;
    const int disjoint = cp <= wp ? need <= wp - cp : work_size <= cp - wp;
    uint8_t *e3 = need && cache && !(cp & 3) && cache_size >= need && disjoint ? cache : NULL;
    return detector_run(det, height, width, rows, maps, ctx, work, work_size, e3);
}

int hw8_detector_run(const hw8_detector *det, int height, int width, hw8_rows_fn rows,
                     hw8_maps_fn maps, void *ctx, void *work, size_t work_size)
{
    return detector_run(det, height, width, rows, maps, ctx, work, work_size, NULL);
}

'''


def render(text):
    # Retain the original successful inner-kernel SRAM A/B placement.
    # Full HW8_HOT placement exceeds the application/core heap budget.
    text = replace(text, "HW8_HOT static void wide_2xg(",
                   'HW8_HOT __attribute__((section(".time_critical.hw8_inner"), noinline, noclone)) '
                   "static void wide_2xg(")
    text = replace(text,
        "const uint8_t *const *ra, const uint8_t *const *rb, uint8_t *out, int xb, int xe)\n{\n"
        "    const int O = L->O, C = ca + cb, wout = win / pw, G = HW8_GROUP;",
        "const uint8_t *const *ra, const uint8_t *const *rb, uint8_t *out, int xb, int xe, int ob, int oe, const uint32_t *weights)\n{\n"
        "    const int O = L->O, C = ca + cb, wout = win / pw, G = HW8_GROUP;")
    text = replace(text,
        "    seg sg[2][18];\n    int n[2];\n    for (int o0 = 0; o0 < O; o0 += blk) {\n"
        "        const int o1 = o0 + blk < O ? o0 + blk : O;",
        "    seg sg[2][18];\n    int n[2];\n    for (int o0 = ob; o0 < oe; o0 += blk) {\n"
        "        const int o1 = o0 + blk < oe ? o0 + blk : oe;")
    text = replace(text,
        "j->dil, j->ra, j->rb, j->out, j->xb, j->xe);",
        "j->dil, j->ra, j->rb, j->out, j->xb, j->xe, 0, j->L->O, j->L->ww);")
    text = replace(text, "const uint32_t *w = L->ww + (size_t)(o / G) * gw;",
                   "const uint32_t *w = weights + (size_t)((o - ob) / G) * gw;")
    text = replace(text, "/* ---------- detector, streamed in two passes ---------- */",
                   FULL_LAYER + "/* ---------- detector, streamed in two passes ---------- */")
    text = replace(text, "    int pass, plan, failed;\n    hw8_rows_fn rows;",
                   "    int pass, plan, failed;\n    int strips[3];\n    uint8_t *e3, *stage;\n    size_t stage_n;\n    hw8_rows_fn rows;")
    text = replace(text, "/* computes the rows of tensor ti up to `upto` (those it does not have yet) */",
                   PASS2_STRIPS + "\n/* computes the rows of tensor ti up to `upto` (those it does not have yet) */")
    text = replace(text,
        "        const int r = T->hi + 1;\n        if (ti == 0) {",
        "        const int r = T->hi + 1;\n"
        "        if (!R->student && R->pass == 2 && ti > D4 && ti <= D1 && R->strips[ti - D4 - 1] > 1) {\n"
        "            int last = r + R->strips[ti - D4 - 1] - 1;\n"
        "            if (last >= T->rows) last = T->rows - 1;\n"
        "            decoder_strip(R, ti, r, last);\n"
        "            T->hi = last;\n"
        "            continue;\n"
        "        }\n        if (ti == 0) {")
    text = replace(text,
        "static int plan(run *R, const hw8_detector *det, int height, int width, hw8_det_sizes *s)",
        "static int plan(run *R, const hw8_detector *det, int height, int width, hw8_det_sizes *s, const int *strips, uint8_t *e3)")
    text = replace(text, "    memset(s, 0, sizeof *s);\n    R->plan = 1;\n    R->macs = 0;",
                   "    memset(s, 0, sizeof *s);\n"
                   "    if (strips) memcpy(R->strips, strips, sizeof R->strips);\n"
                   "    R->e3 = e3;\n"
                   "    R->plan = 1;\n    R->macs = 0;")
    text = replace(text, "    if (plan(&R, det, height, width, &s))",
                   "    if (plan(&R, det, height, width, &s, NULL, NULL))")
    text = replace(text, "    int e = plan(&R, det, height, width, &s);",
                   "    int e = plan(&R, det, height, width, &s, NULL, e3);")
    text = replace(text,
        "    uint8_t *w = work;\n    R.t[D4].buf = w;",
        "    /* Minimum work remains sufficient. Try larger strips only when\n"
        "       every decoder has widened weights and a dry run fits. */\n"
        "    if (work_size > s.total && det->l[9].ww && det->l[10].ww && det->l[11].ww) {\n"
        "        static const int candidates[][3] = {{4,8,16}, {2,4,8}, {2,2,2}, {2,1,2}, {2,1,1},\n"
        "                                             {1,2,4}, {1,2,2}, {1,2,1}, {1,1,4}, {1,1,3}, {1,1,2}};\n"
        "        const int *best = NULL;\n"
        "        uint64_t lowest = UINT64_MAX;\n"
        "        for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {\n"
        "            if (plan(&R, det, height, width, &s, candidates[i], e3) || s.total > work_size) continue;\n"
        "            uint64_t cost = 0;\n"
        "            for (int j = 0; j < 3; j++) {\n"
        "                const int n = candidates[i][j], nr = R.t[D4 + 1 + j].rows;\n"
        "                const hw8_layer *L = &det->l[9+j];\n"
        "                cost += (uint64_t)((nr + n - 1) / n) * L->O * L->C * 18;\n"
        "            }\n"
        "            if (cost < lowest) { lowest = cost; best = candidates[i]; }\n"
        "        }\n"
        "        if (plan(&R, det, height, width, &s, best, e3)) return HW8_ERR_SIZE;\n"
        "    }\n"
        "    R.stage = (uint8_t *)work + s.total;\n"
        "    R.stage_n = work_size - s.total;\n"
        "    uint8_t *w = work;\n    R.t[D4].buf = w;")
    text = replace(text,
        "if (!R->student && R->pass == 2 && ai == 1 + 0 && ti == D1)",
        "if (!R->student && R->pass == 2 && !R->e3 && ai == 1 + 0 && ti == D1)")
    text = replace(text, "if (pass == 2 && t == D4)",
                   "if (pass == 2 && (t == D4 || (t == 3 && R->e3)))")
    text = replace(text, "    R->t[D4].hi = R->t[D4].rows - 1;\n    for (int r",
                   "    R->t[D4].hi = R->t[D4].rows - 1;\n"
                   "    if (R->e3) R->t[3].hi = R->t[3].rows - 1;\n    for (int r")
    for p in range(2):
        text = replace(text,
            f"s->rows[{p}][t] = t == D4 ? R->t[t].rows : R->t[t].need;",
            f"s->rows[{p}][t] = t == D4 ? R->t[t].rows : t == 3 && R->e3 ? 0 : R->t[t].need;")
    text = replace(text, "        if (t == D4)\n            continue;\n        R->t[t].ring",
                   "        if (t == D4)\n            continue;\n"
                   "        if (t == 3 && R->e3) {\n"
                   "            R->t[t].ring = R->t[t].rows;\n"
                   "            R->t[t].buf = R->e3;\n"
                   "            continue;\n"
                   "        }\n        R->t[t].ring")
    text = replace(text,
        "int hw8_detector_run(const hw8_detector *det, int height, int width, hw8_rows_fn rows, hw8_maps_fn maps, void *ctx,\n"
        "                     void *work, size_t work_size)",
        STAGED_PASS1 +
        "static int detector_run(const hw8_detector *det, int height, int width, hw8_rows_fn rows, hw8_maps_fn maps, void *ctx,\n"
        "                        void *work, size_t work_size, uint8_t *e3)")
    text = replace(text, "    place_rings(&R, &s, 1, w);\n    pass2(&R, maps, ctx, row);",
                   "    if (e3 && R.t[3].hi != R.t[3].rows - 1) return HW8_ERR_SIZE;\n"
                   "    place_rings(&R, &s, 1, w);\n    pass2(&R, maps, ctx, row);")
    text = replace(text, "/* ---------- student detector (one pass) ---------- */",
                   SAME_INPUT_API + "/* ---------- student detector (one pass) ---------- */")
    text = replace(text, "    place_rings(&R, &s, 0, w);\n    pass1(&R);",
                   "    if (!batch_pass1(&R, &s, w)) {\n        place_rings(&R, &s, 0, w);\n        pass1(&R);\n    }")
    text = replace(text,
        "    const uint8_t *ra[4];\n    for (int r = 0; r < h / ph; r++) {",
        "    if (L->ww && c % 4 == 0 && ph <= 2 && pw <= 2 && (pw == 1 || w % 2 == 0)) {\n"
        "        full_layer_wide(L, in, NULL, h, w, c, 0, ph, pw, 1, out, NULL, 0);\n"
        "        return;\n    }\n"
        "    const uint8_t *ra[4];\n    for (int r = 0; r < h / ph; r++) {")
    return text


def generate(destination):
    text = render(SOURCE.read_text(encoding="utf-8"))
    destination.parent.mkdir(parents=True, exist_ok=True)
    if not destination.exists() or destination.read_text(encoding="utf-8") != text:
        destination.write_text(text, encoding="utf-8")
    return destination


if __name__ == "__main__":
    import sys
    generate(Path(sys.argv[1]))
