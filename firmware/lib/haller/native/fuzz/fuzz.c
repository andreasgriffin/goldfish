/*
 * Fuzzing targets of the harness in C : each target turns arbitrary bytes into valid
 * arguments of the functions of harness.c (sizes and values bounded as the Python callers bound them) and calls them.
 * Built with -fsanitize=address,undefined, a memory error or an undefined behaviour stops the run.
 *
 *   libFuzzer (clang):  make -C .. fuzz       then  ./fuzz_<target> [-max_total_time=N] [corpus]
 *   without libFuzzer:  make -C .. fuzz-gcc   then  ./fuzz_<target>_run N   (N pseudo-random inputs, seed fixed)
 *
 * Target chosen at compile time: -DHW_FUZZ_WORD, -DHW_FUZZ_READER, -DHW_FUZZ_CROP, -DHW_FUZZ_INK, -DHW_FUZZ_ANALYSIS,
 * -DHW_FUZZ_BOX, -DHW_FUZZ_DETECTOR, -DHW_FUZZ_LINE, -DHW_FUZZ_SEARCH, -DHW_FUZZ_HALLER, -DHW_FUZZ_MODEL (the last two
 * read the weights blob named by the environment variable HW_FUZZ_BLOB).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../handwriting.h"
#include "../harness.h"
#include "../hw_math.h"
#include "../hw_read.h"
#include "../tools/hw_inject.h"

/* ---------- reading of the input bytes ---------- */

typedef struct {
    const uint8_t *p;
    size_t n;
} input;

static uint32_t take_u32(input *in)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        v = v << 8 | (in->n ? *in->p : 0);
        if (in->n) {
            in->p++;
            in->n--;
        }
    }
    return v;
}

static __attribute__((unused)) int take_int(input *in, int lo, int hi)   /* in [lo, hi] */
{
    return lo + (int)(take_u32(in) % (uint32_t)(hi - lo + 1));
}

static __attribute__((unused)) double take_real(input *in, double lo, double hi)
{
    return lo + (hi - lo) * (take_u32(in) / 4294967295.0);
}

static __attribute__((unused)) uint8_t take_byte(input *in)
{
    return (uint8_t)take_u32(in);
}

/* ---------- targets ---------- */

#ifdef HW_FUZZ_WORD
/* locate_word, Image.reduce on a line of 1 to 420 rows and 1 to 1 400 columns */
static void run(input *in)
{
    const int h = take_int(in, 1, 420), w = take_int(in, 1, 1400), base = take_int(in, 0, 255),
              spread = take_int(in, 0, 255);
    uint8_t *gray = malloc((size_t)w * h);
    for (size_t i = 0; i < (size_t)w * h; i++)
        gray[i] = in->n ? (uint8_t)(base + (take_byte(in) % (spread + 1)) * (i % 3 ? 1 : -1)) : (uint8_t)base;
    hw_word_settings s = {32, 256, 64, take_int(in, 0, 3) ? 3.0 : -1.0, 1.6};
    const size_t size = hw_word_work_size(w, h, &s);
    void *work = malloc(size);
    uint8_t *out = malloc(32 * 256);
    int box[4];
    hw_locate_word(gray, w, h, &s, work, size, out, box);
    const int f = take_int(in, 1, 9);
    uint8_t *small = malloc((size_t)((w - 1) / f + 1) * ((h - 1) / f + 1));
    hw_reduce_l(gray, w, h, f, small);
    free(small);
    free(out);
    free(work);
    free(gray);
}
#endif

#ifdef HW_FUZZ_READER
/* decoder.merge_space, combine_forms, number_probabilities, fingerprint.digit_posteriors, forward,
   numbers CTC, on outputs of 0 to 200 frames whose values may be -inf */

/* tables of fingerprint.Lattice for the prefixes "", "fp", "xfp", "mfp", "fingerprint" */
static const char *const PREFIXES[] = {"", "fp", "xfp", "mfp", "fingerprint"};
enum { COUNT = 5, LONGEST = 11 };

static void lattice_tables(int32_t *labels, double *valid, double *differs, int32_t *last, uint8_t *same,
                           int32_t *hexes)
{
    static const char *const hex = "0123456789abcdef";
    for (int c = 0; c < 16; c++)
        hexes[c] = c < 10 ? HW_FIRST_DIGIT + c : 1 + (hex[c] - 'a');
    for (int k = 0; k < COUNT; k++) {
        const char *p = PREFIXES[k];
        const int n = (int)strlen(p);
        for (int i = 0; i < LONGEST; i++) {
            labels[k * LONGEST + i] = i < n ? 1 + (p[i] - 'a') : 0;
            valid[k * LONGEST + i] = i < n;
            differs[k * LONGEST + i] = i < n && i > 0 && p[i] != p[i - 1];
        }
        last[k] = n - 1;
        for (int c = 0; c < 16; c++)
            same[k * 16 + c] = n > 0 && hexes[c] == labels[k * LONGEST + n - 1];
    }
}

static void run(input *in)
{
    const int frames = take_int(in, 0, 200), classes = take_int(in, 0, 1) ? HW_MAX_CLASSES : HW_NUM_CLASSES;
    float *lp = malloc(sizeof(float) * (size_t)classes * (frames + 1));
    for (size_t i = 0; i < (size_t)classes * frames; i++) {
        const uint32_t v = take_u32(in);
        lp[i] = v % 97 == 0 ? -__builtin_inff() : -(float)(v % 100000) / 256.0f;
    }
    float *merged = malloc(sizeof(float) * HW_NUM_CLASSES * (frames + 1));
    hw_merge_space(lp, classes, frames, merged);
    float full[64], shortf[64], out[64], lead[64];
    for (int i = 0; i < 64; i++) {
        full[i] = -(float)take_int(in, 0, 100000) / 64.0f;
        shortf[i] = take_int(in, 0, 2) ? -(float)take_int(in, 0, 100000) / 64.0f : -__builtin_inff();
    }
    hw_combine_forms(full, shortf, 64, (float)take_real(in, 0, 20), take_int(in, 0, 1), out, lead);
    if (frames) {
        const int count = take_int(in, 1, 24);
        double *work = malloc(hw_number_work_size(frames, count)), probabilities[24];
        hw_number_probabilities(lp, classes, frames, count, work, probabilities);
        free(work);
    }
    int32_t labels[COUNT * LONGEST], last[COUNT], hexes[16];
    double valid[COUNT * LONGEST], differs[COUNT * LONGEST];
    uint8_t same[COUNT * 16];
    lattice_tables(labels, valid, differs, last, same, hexes);
    const int length = take_int(in, 1, 9);
    double *work = malloc(hw_digit_posteriors_work_size(frames, length, COUNT, LONGEST));
    double ll, posterior[9 * 16];
    hw_digit_posteriors(lp, classes, frames, length, COUNT, LONGEST, labels, valid, differs, last, same, hexes, work,
                        &ll, posterior);
    free(work);
    const int batch = take_int(in, 1, 8);
    double *mask = malloc(sizeof(double) * batch * 8 * 16), totals[8];
    for (int i = 0; i < batch * 8 * 16; i++)
        mask[i] = take_int(in, 0, 3) == 0;
    work = malloc(hw_fp_forward_work_size(frames, batch, 8, COUNT, LONGEST));
    hw_fp_forward(lp, classes, frames, mask, batch, 8, COUNT, LONGEST, labels, valid, differs, last, same, hexes, work,
                  totals);
    free(work);
    free(mask);
    if (frames) {
        int32_t pairs[2 * 40], lengths[40], values[40];
        for (int i = 0; i < 40; i++) {
            pairs[2 * i] = HW_FIRST_DIGIT + take_int(in, 0, 9);
            pairs[2 * i + 1] = HW_FIRST_DIGIT + take_int(in, 0, 9);
            lengths[i] = take_int(in, 1, 2);
            values[i] = take_int(in, 0, 23);
        }
        double numbers[24], nwork[24 + 10];
        hw_number_ctc(merged, frames, 40, pairs, lengths, values, 24, nwork, numbers);
    }
    free(merged);
    free(lp);
}
#endif

#ifdef HW_FUZZ_CROP
/* boxes.rectified_crop: any quad (even degenerate or outside the photo) of a photo of 1 to 300 x 300 pixels */
static void run(input *in)
{
    const int w = take_int(in, 1, 300), h = take_int(in, 1, 300);
    uint8_t *photo = malloc((size_t)w * h);
    for (size_t i = 0; i < (size_t)w * h; i++)
        photo[i] = in->n ? take_byte(in) : (uint8_t)i;
    double quad[8];
    for (int i = 0; i < 8; i++)
        quad[i] = take_real(in, -400, 700);
    int cw, ch, size[2];
    hw_crop_size(quad, &cw, &ch);
    if ((long long)cw * ch <= 4 * 1024 * 1024) {
        uint8_t *out = malloc((size_t)cw * ch);
        hw_rectified_crop(photo, w, h, quad, take_int(in, 0, 255), cw * ch, out, size);
        /* the same crop on the photo reduced lazily by a factor of 1 to 9 */
        const int f = take_int(in, 1, 9), rw = (w - 1) / f + 1, rh = (h - 1) / f + 1;
        uint8_t *cache = malloc((size_t)rw * rh), *known = calloc((size_t)rw * rh, 1);
        hw_rectified_crop_reduced(photo, w, h, f, quad, take_int(in, 0, 255), cw * ch, out, size, cache, known);
        free(known);
        free(cache);
        free(out);
    }
    free(photo);
}
#endif

#ifdef HW_FUZZ_INK
/* ink.InkReach.columns on a strip of 1 to 80 rows and 1 to 900 columns */
static void run(input *in)
{
    const int rows = take_int(in, 1, 80), width = take_int(in, 1, 900);
    uint8_t *strip = malloc((size_t)rows * width);
    for (size_t i = 0; i < (size_t)rows * width; i++)
        strip[i] = in->n ? take_byte(in) : (uint8_t)(i * 7);
    hw_ink_settings s = {0.5, take_real(in, 0, 60), 2.0, 0.95, 0.15, 0.5};
    const size_t size = hw_ink_work_size(rows, width);
    void *work = malloc(size);
    uint8_t *inked = malloc(width), *dark = malloc(width);
    double *middle = malloc(sizeof(double) * width);
    const int top = take_int(in, -5, rows + 5), bottom = take_int(in, -5, rows + 5);
    const int c0 = take_int(in, -5, width + 5), c1 = take_int(in, -5, width + 5);
    hw_ink_columns(strip, rows, width, top, bottom, c0, c1, &s, work, size, inked, dark, middle);
    int reach[2];
    const int first = take_int(in, 0, width - 1);
    hw_follow_strokes(inked, dark, width, first, take_int(in, first, width - 1), take_real(in, -1, 50), reach);
    uint8_t *reduced = malloc((size_t)rows * width);
    hw_reduced_median(strip, width, rows, take_int(in, 1, 20), reduced);
    free(reduced);
    free(middle);
    free(dark);
    free(inked);
    free(work);
    free(strip);
}
#endif

#ifdef HW_FUZZ_ANALYSIS
/* checksum.Analysis: 1 to 27 positions (valid: 3 to 24 by 3), 1 to 40 readings each, words of the list or not, any
   scores (infinities and NaN included), any settings; then every accessor of the state */
static void run(input *in)
{
    const int n = take_int(in, 0, 9) ? 3 * take_int(in, 1, 8) : take_int(in, 1, 27), stride = take_int(in, 1, 40);
    int32_t *counts = malloc(sizeof(int32_t) * n), *ids = malloc(sizeof(int32_t) * n * stride);
    double *scores = malloc(sizeof(double) * n * stride);
    for (int k = 0; k < n; k++)
        counts[k] = take_int(in, take_int(in, 0, 30) ? 1 : 0, stride);
    for (int i = 0; i < n * stride; i++) {
        ids[i] = take_int(in, 0, 15) ? take_int(in, 0, 2047) : take_int(in, 0, 15) ? take_int(in, 0, 40) : 2048 + take_int(in, 0, 5);
        const int kind = take_int(in, 0, 63);
        scores[i] = kind == 0 ? 1.0 / 0.0 : kind == 1 ? -1.0 / 0.0 : kind == 2 ? 0.0 / 0.0 : kind < 10 ? 0.0
                  : take_real(in, -60, 20);
    }
    hw_analysis_settings s = {take_int(in, 1, 16), take_int(in, 1, 600), take_int(in, 0, 1), take_real(in, 0, 0.2),
                              take_real(in, 0, 30), take_real(in, 0, 1), take_real(in, 0, 1), take_real(in, 0, 1)};
    const int nd = take_int(in, 0, n);
    int32_t *doubtful = malloc(sizeof(int32_t) * (nd + 1));
    for (int i = 0; i < nd; i++)
        doubtful[i] = take_int(in, 0, n - 1);
    const size_t size = hw_analysis_size(n, stride, s.max_readings, s.width) - (take_int(in, 0, 20) ? 0 : 8);
    void *state = malloc(size + 1);
    if (hw_analysis_run(state, size, n, stride, counts, ids, scores, &s, doubtful, nd) == 0) {
        /* the state made compact (hw_analysis_compact), held in a block of its exact size: every accessor
           gives the same bytes on both */
        void *copy = malloc(size + 1);
        memcpy(copy, state, size);
        const size_t kept = hw_analysis_compact(copy);
        if (kept > size)
            abort();
        void *compact = malloc(kept);
        memcpy(compact, copy, kept);
        free(copy);
        void *both[2] = {state, compact};
        int32_t *mnemonic[2], position[2], others[2][8], marked[2], cu[2], cv[2], co[2], *out[2], *seeds[2];
        double confidence[2], *q[2], *logp[2], wp[2];
        const int count = take_int(in, -2, 8);
        int words[64], options[64];
        for (int k = 0; k <= n + 1 && k < 64; k++)
            words[k] = take_int(in, -1, 2060), options[k] = take_int(in, -3, 50);
        for (int c = 0; c < 2; c++) {
            mnemonic[c] = calloc((size_t)n, sizeof(int32_t));
            q[c] = calloc((size_t)stride + 1, sizeof(double));
            logp[c] = calloc(8, sizeof(double));
            out[c] = calloc((size_t)stride + 1, sizeof(int32_t));
            seeds[c] = calloc((size_t)8 * n, sizeof(int32_t));
        }
#define SAME(a, b, bytes) do { if (memcmp((a), (b), (bytes))) abort(); } while (0)
        for (int c = 0; c < 2; c++)
            hw_analysis_result(both[c], mnemonic[c], &confidence[c], &marked[c]);
        SAME(mnemonic[0], mnemonic[1], sizeof(int32_t) * n);
        SAME(&confidence[0], &confidence[1], sizeof(double));
        SAME(&marked[0], &marked[1], sizeof(int32_t));
        for (int i = -1; i <= marked[0]; i++) {
            for (int c = 0; c < 2; c++) {
                memset(others[c], 0, sizeof others[c]);
                position[c] = -1;
                cu[c] = hw_analysis_uncertain(both[c], i, &position[c], others[c]);
            }
            SAME(&cu[0], &cu[1], sizeof(int32_t));
            SAME(&position[0], &position[1], sizeof(int32_t));
            SAME(others[0], others[1], sizeof others[0]);
        }
        for (int c = 0; c < 2; c++)
            cv[c] = hw_analysis_valid(both[c], count, logp[c], seeds[c]);
        SAME(&cv[0], &cv[1], sizeof(int32_t));
        SAME(logp[0], logp[1], sizeof(double) * 8);
        SAME(seeds[0], seeds[1], sizeof(int32_t) * 8 * n);
        for (int k = -1; k <= n && k + 1 < 64; k++) {
            for (int c = 0; c < 2; c++)
                wp[c] = hw_analysis_word_probability(both[c], k, words[k + 1]);
            SAME(&wp[0], &wp[1], sizeof(double));
            for (int c = 0; c < 2; c++) {
                memset(out[c], 0, sizeof(int32_t) * (stride + 1));
                memset(q[c], 0, sizeof(double) * (stride + 1));
                co[c] = hw_analysis_options(both[c], k, options[k + 1], out[c], q[c]);
            }
            SAME(&co[0], &co[1], sizeof(int32_t));
            SAME(out[0], out[1], sizeof(int32_t) * (stride + 1));
            SAME(q[0], q[1], sizeof(double) * (stride + 1));
        }
#undef SAME
        for (int c = 0; c < 2; c++) {
            free(seeds[c]);
            free(out[c]);
            free(logp[c]);
            free(q[c]);
            free(mnemonic[c]);
        }
        free(compact);
    }
    free(state);
    free(doubtful);
    free(scores);
    free(ids);
    free(counts);
}
#endif

#ifdef HW_FUZZ_BOX
/* boxes.Box: kernels of 0 to 3 000 pixels, some outside the maps, on float32 or float64 maps of any values */
static void run(input *in)
{
    const int h = take_int(in, 1, 200), w = take_int(in, 1, 300), n = take_int(in, 0, 3000);
    const int pd = take_int(in, 0, 1), hd = take_int(in, 0, 1);
    double *prob = malloc(sizeof(double) * h * w), *height = malloc(sizeof(double) * h * w);
    for (int i = 0; i < h * w; i++) {
        const int kind = in->n ? take_int(in, 0, 63) : 10;
        const double v = kind == 0 ? 0.0 / 0.0 : kind == 1 ? 1.0 / 0.0 : take_real(in, -1e6, 1e6);
        if (pd)
            prob[i] = v;
        else
            ((float *)prob)[i] = (float)take_real(in, -10, 10);
        if (hd)
            height[i] = v;
        else
            ((float *)height)[i] = (float)take_real(in, -10, 100);
    }
    int64_t *pixels = malloc(sizeof(int64_t) * 2 * (n + 1));
    for (int i = 0; i < n; i++) {
        pixels[2 * i] = take_int(in, take_int(in, 0, 500) ? 0 : -2, take_int(in, 0, 500) ? h - 1 : h + 2);
        pixels[2 * i + 1] = take_int(in, 0, w - 1);
    }
    const double angle = take_real(in, -4, 4);
    const size_t size = hw_box_work_size(n);
    void *work = malloc(size + 8);
    double out[5];
    hw_box_init(pixels, n, prob, pd, height, hd, h, w, 1.0 - angle * angle / 2, angle, take_real(in, 0, 16), work,
                size, out);
    free(work);
    free(pixels);
    free(height);
    free(prob);
}
#endif

#ifdef HW_FUZZ_DETECTOR
/* detector.components, principal_angle (moments) and boxes.sigmoid on masks and maps of 1 to 200 x 200 */
static void run(input *in)
{
    const int h = take_int(in, 1, 200), w = take_int(in, 1, 200), share = take_int(in, 0, 255);
    const size_t n = (size_t)h * w;
    uint8_t *mask = malloc(n);
    float *z = malloc(sizeof(float) * n), *zo = malloc(sizeof(float) * n);
    double *d = malloc(sizeof(double) * n);
    for (size_t i = 0; i < n; i++) {
        mask[i] = in->n ? take_byte(in) < share : (uint8_t)(i % 3 == 0);
        const int kind = take_int(in, 0, 63);
        d[i] = kind == 0 ? 0.0 / 0.0 : kind == 1 ? 1.0 / 0.0 : kind == 2 ? -1.0 / 0.0 : take_real(in, -1e4, 1e4);
        z[i] = (float)d[i];
    }
    int32_t *labels = malloc(sizeof(int32_t) * n), *work = malloc(sizeof(int32_t) * (n + 1));
    int32_t *ends = malloc(sizeof(int32_t) * (n + 2));
    hw_px *pixels = malloc(sizeof(hw_px) * 2 * n);
    const int count = hw_component_pixels(mask, h, w, labels, work, pixels, ends);
    /* the components of the store of the maps (runs) are those of hw_component_pixels, pixel for pixel */
    {
        hw_maps m;
        memset(&m, 0, sizeof m);
        m.mh = h;
        m.mw = w;
        m.wpr = (w + 31) / 32;
        m.mask = calloc((size_t)HW_MS_MASKS * h * m.wpr, sizeof(uint32_t));
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                if (mask[(size_t)y * w + x])
                    m.mask[(size_t)y * m.wpr + (x >> 5)] |= 1u << (x & 31);
        const size_t size = 64 * n + 4096;
        void *buffer = malloc(size);
        hw_arena a = hw_arena_of(buffer, size);
        hw_px *px;
        int32_t *en;
        const int c2 = hw_maps_components(&m, 0, 1, &a, &a, &px, &en);
        if (c2 != count)
            abort();
        for (int k = 0; k < count; k++)
            if (en[k] != ends[k + 1])
                abort();
        for (int i = 0; count && i < 2 * ends[count]; i++)
            if (px[i] != pixels[i])
                abort();
        free(buffer);
        free(m.mask);
    }
    double *mwork = malloc(sizeof(double) * 3 * (n + 1)), moments[3];
    for (int k = 1; k <= count; k++)
        hw_principal_moments(pixels + 2 * (size_t)ends[k - 1], ends[k] - ends[k - 1], mwork,
                             moments);
    hw_sigmoid_f(z, n, zo);
    /* detection: shares of the kernels on the mask, card centers and cards of points, link scores, median */
    if (count > 0) {
        double *cover = malloc(sizeof(double) * count), *centers = malloc(sizeof(double) * 2 * count);
        hw_kernel_cover(pixels, ends + 1, count, mask, w, cover);
        hw_card_centers(pixels, ends + 1, count, centers);
        for (int i = 0; i < 20; i++)
            hw_card_of(take_real(in, -1e4, 1e4), take_real(in, -50, 250), count, centers, labels, mask, h, w,
                       take_real(in, 0, 1));
        free(centers);
        free(cover);
    }
    float *lwork = malloc(sizeof(float) * 2000);
    for (int i = 0; i < 10; i++) {
        const double ax = take_real(in, -300, 300), ay = take_real(in, -300, 300);
        const double bx = ax + take_real(in, -700, 700), by = ay + take_real(in, -700, 700);
        hw_link_score(z, h, w, ax, ay, bx, by, lwork);
    }
    free(lwork);
    double *mwork2 = malloc(sizeof(double) * 1000);   /* hw_median: 2 * n doubles of work */
    hw_median(d, (int)(n < 500 ? n : 500), mwork2);
    /* checkcode: parity, decoding with erasures on any indices; free reading */
    {
        int32_t idx[64], sym[8], er[4], pe[2], oi[64], os_[8], op[8], npos;
        const int nw = take_int(in, 1, 64), r = take_int(in, 1, 8);
        for (int i = 0; i < nw; i++) idx[i] = take_int(in, 0, take_int(in, 0, 9) ? 2047 : 4095);
        for (int j = 0; j < r; j++) sym[j] = take_int(in, 0, 4095);
        const int ne = take_int(in, 0, 4), npe = take_int(in, 0, 2);
        for (int i = 0; i < ne; i++) er[i] = take_int(in, 0, nw - 1);
        for (int i = 0; i < npe; i++) pe[i] = take_int(in, 0, r - 1);
        hw_cc_parity(idx, nw, r, sym);
        for (int j = 0; j < r; j++) sym[j] ^= take_int(in, 0, 3) ? 0 : take_int(in, 1, 4095);
        hw_cc_decode(idx, nw, sym, r, er, ne, pe, npe, oi, os_, op, &npos);
        float *fw = malloc(sizeof(float) * (n + 1));
        if (n >= 38)
            hw_free_reading(z, 38, (int)(n / 38), fw);
        free(fw);
    }
    /* numbers.py: boxes as rows of 6 doubles taken from the values */
    {
        const int nb = (int)(n / 6 < 60 ? n / 6 : 60), nl = nb / 2, nn = nb - nl;
        if (nl > 0 && nn > 0) {
            double *lb = malloc(sizeof(double) * 6 * nl), *nbx = malloc(sizeof(double) * 6 * nn);
            for (int i = 0; i < 6 * nl; i++) lb[i] = take_real(in, -50, 250);
            for (int i = 0; i < 6 * nn; i++) nbx[i] = take_real(in, -50, 250);
            for (int i = 0; i < nl; i++) lb[6 * i + 4] = 1.0, lb[6 * i + 5] = 0.0;
            for (int i = 0; i < nn; i++) nbx[6 * i + 4] = 1.0, nbx[6 * i + 5] = 0.0;
            hw_numbers_before(lb, nl, nbx, nn, 0.55);
            const size_t ws = (size_t)48 * nl * nn + nl + nn + 16448 + 64;
            void *lw = malloc(ws);
            int32_t *pairs = malloc(sizeof(int32_t) * 2 * (nl * nn + 1));
            hw_link_numbers(lb, nl, nbx, nn, z, h, w, take_int(in, 0, 1), 0.3, 3.0, 0.55, pairs, lw, ws);
            int64_t *pxs = malloc(sizeof(int64_t) * nl), *opx = malloc(sizeof(int64_t) * nl * (nn + 1));
            for (int i = 0; i < nl; i++) pxs[i] = take_int(in, 1, 500);
            int32_t *src = malloc(sizeof(int32_t) * nl * (nn + 1)), *tmp2 = malloc(sizeof(int32_t) * (nn + 1));
            double *spans = malloc(sizeof(double) * 2 * nl * (nn + 1));
            hw_split_at_numbers(lb, pxs, nl, nbx, nn, 0.55, src, spans, opx, tmp2);
            free(spans); free(tmp2); free(src); free(opx); free(pxs); free(pairs); free(lw); free(nbx); free(lb);
        }
    }
    free(mwork2);
    /* numbers.anchored_slots: up to 60 words and 40 numbers taken from the values above */
    const int nw = (int)(n < 240 ? n / 4 : 60), nn = (int)(n < 160 ? n / 4 : 40);
    double tol[2] = {take_real(in, 0, 2), take_real(in, 0, 4)};
    double *gap = malloc(sizeof(double) * (nw * nn + 1));
    uint8_t *on = malloc(2 * (size_t)nw * nn + 1);
    hw_line_matrix(d, nw, d + 4 * nw, nn < (int)((n - 4 * nw) / 4) ? nn : (int)((n - 4 * nw) / 4), d, take_real(in, -1, 1),
                   take_real(in, -50, 50), tol, 2, gap, on);
    free(on);
    free(gap);
    /* hw_atan2 and hw_hypot on the values of the maps and on any bits (subnormals, NaN, infinities) */
    volatile double sink = 0;
    for (size_t i = 0; i + 1 < n && i < 2000; i += 2) {
        uint64_t u = take_u32(in);
        u = u << 32 | take_u32(in);
        double any;
        memcpy(&any, &u, sizeof any);
        sink += hw_atan2(d[i], d[i + 1]) + hw_hypot(d[i], d[i + 1]) + hw_atan2(any, d[i]) + hw_hypot(any, d[i + 1])
            + hw_sin(any) + hw_cos(any) + hw_sin(d[i]) + hw_cos(d[i + 1]);
    }
    (void)sink;
    int32_t *row = malloc(sizeof(int32_t) * (n + 1));
    hw_rows_across(d, d + n / 2, (int)(n / 2), take_real(in, 0, 20), take_real(in, 0, 2), row);
    free(row);
    free(mwork);
    free(pixels);
    free(ends);
    free(work);
    free(labels);
    free(d);
    free(zo);
    free(z);
    free(mask);
}
#endif

#ifdef HW_FUZZ_LINE
/* hw_read.c: memo of the crops (lookups, memory exhausted), Decoder.scores, fingerprint margins (line_llr) and the
   reading of a Word Check Code, on outputs of the reader given for random crops (tools/hw_inject.c) and a dictionary of 1 to
   40 random words of 1 to 8 letters with their abbreviated forms */
static void run(input *in)
{
    static hw_settings s;
    s.other_text_penalty = 38.0;
    s.code_min_length = take_real(in, 0.0, 3.0);
    s.code_llr = take_real(in, -50.0, 20.0);
    s.code_other_text_penalty = 25.0;
    s.abbreviation_penalty = 9.0;
    s.abbreviations = take_int(in, 0, 1);
    s.space_grammar = take_int(in, 0, 1);
    /* dictionary: a prefix tree of the words then of their abbreviated forms (first 4 letters of longer words) */
    const int words = take_int(in, 1, 40);
    char text[80][9];
    int len[80], count = 0, abbreviable[40], abbreviated = 0;
    for (int k = 0; k < words; k++) {
        len[count] = take_int(in, 1, 8);
        for (int i = 0; i < len[count]; i++)
            text[count][i] = (char)('a' + take_int(in, 0, 25));
        count++;
    }
    for (int k = 0; k < words; k++)
        if (len[k] > 4) {
            memcpy(text[count], text[k], 4);
            len[count++] = 4;
            abbreviable[abbreviated++] = k;
        }
    int32_t parent[1 + 80 * 8], ends[80];
    int16_t letter[1 + 80 * 8];
    int nodes = 1;
    parent[0] = 0;
    letter[0] = 0;
    for (int k = 0; k < count; k++) {
        int node = 0;
        for (int i = 0; i < len[k]; i++) {
            int found = -1;
            for (int j = 1; j < nodes; j++)
                if (parent[j] == node && letter[j] == 1 + (text[k][i] - 'a'))
                    found = j;
            if (found < 0) {
                parent[nodes] = node;
                letter[nodes] = (int16_t)(1 + (text[k][i] - 'a'));
                found = nodes++;
            }
            node = found;
        }
        ends[k] = node;
    }
    hw_trie trie = {nodes, count, parent, letter, ends};
    hw_engine e;
    memset(&e, 0, sizeof e);
    e.classes = take_int(in, 0, 1) ? HW_MAX_CLASSES : HW_NUM_CLASSES;
    e.trie = &trie;
    e.words = words;
    e.abbreviable = abbreviable;
    e.abbreviated = abbreviated;
    e.beam = 30.0f;
    e.word.input_height = HW_INPUT_HEIGHT;
    e.word.max_input_width = 256;
    e.word.working_height = 64;
    e.word.rule_text_heights = 3.0;
    e.word.rule_crop_heights = 1.6;
    const size_t size = (size_t)take_int(in, 1 << 12, 1 << 20), scratch = 1 << 20;
    const size_t search = 8 << 20;
    uint8_t *buffer = malloc(size), *work = malloc(scratch), *objects = malloc(search);
    hw_ctx ctx;
    if (!hw_ctx_init(&ctx, &s, &e, buffer, size, objects, search, work, scratch)) {
        const int crops = take_int(in, 1, 12);
        uint8_t pixels[12][4];
        for (int c = 0; c < crops; c++) {
            for (int i = 0; i < 4; i++)
                pixels[c][i] = (uint8_t)take_int(in, 0, 3);
            const int frames = take_int(in, 1, 64), ink = take_int(in, 0, 3) ? 4 * frames : 0;
            float *lp = malloc(sizeof(float) * (size_t)e.classes * frames);
            for (int i = 0; i < e.classes * frames; i++) {
                const uint32_t v = take_u32(in);
                lp[i] = v % 97 == 0 ? -__builtin_inff() : -(float)(v % 100000) / 256.0f;
            }
            hw_inject_line(&ctx, pixels[c], 2, 2, ink, frames, lp);
            free(lp);
        }
        for (int c = 0; c < crops; c++) {
            double llr, ll, letters[6 * 16];
            hw_line_memo *m;
            hw_line_outputs(&ctx, pixels[c], 2, 2, 1, &m);
            /* crops never given: read by the network, absent here (the memo must refuse them cleanly) */
            if (take_int(in, 0, 1))
                hw_read_code_line(&ctx, pixels[c], 2, 2, &llr, &ll, letters);
            else
                hw_line_llr(&ctx, pixels[c], 2, 2, &llr);
        }
    }
    free(buffer);
    free(work);
    free(objects);
}
#endif

#if defined(HW_FUZZ_HALLER) || defined(HW_FUZZ_MODEL) || defined(HW_FUZZ_SEARCH)
#include <stdio.h>
#include "../haller.h"
#include "../haller_internal.h"

#define MODEL_MEMORY (8u << 20)

/* the weights blob HWB1 named by HW_FUZZ_BLOB (resources/haller/haller-2.bin), read once, 16-byte aligned */
static uint8_t *blob_bytes(size_t *size)
{
    static uint8_t *blob;
    static size_t length;
    if (!blob) {
        const char *path = getenv("HW_FUZZ_BLOB");
        FILE *f = path ? fopen(path, "rb") : NULL;
        if (!f) {
            fprintf(stderr, "HW_FUZZ_BLOB: no weights blob\n");
            exit(2);
        }
        fseek(f, 0, SEEK_END);
        length = (size_t)ftell(f);
        fseek(f, 0, SEEK_SET);
        if (posix_memalign((void **)&blob, 16, (length + 15) / 16 * 16) || fread(blob, 1, length, f) != length)
            exit(2);
        fclose(f);
    }
    *size = length;
    return blob;
}

/* the model of the blob, opened once */
static const haller_model *open_model(void)
{
    static const haller_model *model;
    if (!model) {
        size_t size;
        uint8_t *blob = blob_bytes(&size);
        void *storage;   /* the model and its weights reordered for the scalar path (HW_GENERIC) */
        if (posix_memalign(&storage, 16, MODEL_MEMORY))
            exit(2);
        haller_model *m;
        const int error = haller_model_open(&m, blob, size, storage, MODEL_MEMORY);
        if (error) {
            fprintf(stderr, "haller_model_open: %s\n", haller_error_text(error));
            exit(2);
        }
        model = m;
    }
    return model;
}
#endif

#if defined(HW_FUZZ_SEARCH) && defined(HW_ROW_SOURCE)
typedef struct { const uint8_t *photo; int pw; } fuzz_rows;
static int fuzz_rows_fn(void *user, int y0, int y1, uint8_t *out)
{
    const fuzz_rows *f = user;
    memcpy(out, f->photo + (size_t)y0 * f->pw, (size_t)(y1 - y0) * f->pw);
    return 0;
}
#endif

#ifdef HW_FUZZ_SEARCH
/* find_words (hw_words.c and the modules it calls) on random maps of a reassigned detector given in place of its
   network (tools/hw_inject.c) and a random photo of 64 to 900 x 64 to 1 200 pixels, the lines read by the reader of
   the blob; first search, crossed out, merged */
static void run(input *in)
{
    hw_engine e = open_model()->engine;
    const int pw = take_int(in, 64, 900), ph = take_int(in, 64, 1200);
    uint8_t *photo = malloc((size_t)pw * ph);
    const int base = take_int(in, 150, 250);
    for (size_t i = 0; i < (size_t)pw * ph; i++)
        photo[i] = (uint8_t)base;
    for (int k = take_int(in, 0, 60); k > 0; k--) {   /* strokes */
        const int x = take_int(in, 0, pw - 1), y = take_int(in, 0, ph - 1), len = take_int(in, 1, 200);
        const int t = take_int(in, 1, 6), ink = take_int(in, 0, 120);
        for (int dy = 0; dy < t && y + dy < ph; dy++)
            for (int dx = 0; dx < len && x + dx < pw; dx++)
                photo[(size_t)(y + dy) * pw + x + dx] = (uint8_t)ink;
    }
    const int mh = HW_DETECTOR_HEIGHT / 2, mw = HW_DETECTOR_WIDTH / 2;
    float *maps = malloc(sizeof(float) * HW_DETECTOR_OUTPUTS * mh * mw);
    for (size_t i = 0; i < (size_t)HW_DETECTOR_OUTPUTS * mh * mw; i++)
        maps[i] = -6.0f;
    for (int i = 0; i < mh * mw; i++)
        maps[7 * mh * mw + i] = 2.0f;   /* height of the boxes */
    /* rows of word kernels (channel 0), numbers before them (1), some lines of the other channels, cards */
    const int rows = take_int(in, 0, 26), cols = take_int(in, 1, 3);
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++) {
            if (!take_int(in, 0, 7))
                continue;
            const int y = 8 + r * take_int(in, 5, 8) % (mh - 10), x0 = 6 + c * (mw / cols) + take_int(in, 0, 4);
            const int len = take_int(in, 4, mw / cols - 8), ch = take_int(in, 0, 9) == 0 ? 3 + take_int(in, 0, 2) : 0;
            for (int x = x0; x < x0 + len && x < mw; x++)
                for (int dy = -1; dy <= 1; dy++)
                    if (y + dy >= 0 && y + dy < mh)
                        maps[(size_t)ch * mh * mw + (size_t)(y + dy) * mw + x] = (float)take_int(in, -2, 8);
            if (take_int(in, 0, 1) && x0 >= 5)
                for (int x = x0 - 5; x < x0 - 2; x++)
                    maps[(size_t)1 * mh * mw + (size_t)y * mw + x] = 4.0f;
            if (take_int(in, 0, 3) == 0)
                for (int x = x0 - 5; x < x0 + 2 && x < mw; x++)
                    if (x >= 0)
                        maps[(size_t)9 * mh * mw + (size_t)y * mw + x] = 3.0f;
        }
    for (int k = take_int(in, 0, 2); k > 0; k--) {   /* a card area and its kernel */
        const int x0 = take_int(in, 0, mw / 2), y0 = take_int(in, 0, mh / 2), w = take_int(in, 10, mw / 2);
        const int h = take_int(in, 10, mh / 2);
        for (int y = y0; y < y0 + h && y < mh; y++)
            for (int x = x0; x < x0 + w && x < mw; x++) {
                maps[(size_t)2 * mh * mw + (size_t)y * mw + x] = 3.0f;
                if (y > y0 + 2 && y < y0 + h - 2 && x > x0 + 2 && x < x0 + w - 2)
                    maps[(size_t)8 * mh * mw + (size_t)y * mw + x] = 3.0f;
            }
    }
    const size_t memo = 1 << 20, objects = 24 << 20, scratch = 8 << 20;
    uint8_t *mbuf = malloc(memo), *obuf = malloc(objects), *sbuf = malloc(scratch);
    hw_ctx ctx;
#ifdef HW_ROW_SOURCE
    /* the photo read through a row source, in a band of 16 to 64 rows of its own (out of bounds caught by ASan) */
    const int band_rows = 16 * take_int(in, 1, 4);
    uint8_t *band = malloc((size_t)band_rows * pw);
    fuzz_rows fr = {photo, pw};
    hw_rowsrc src;
    if (!hw_ctx_init(&ctx, &hw_settings_default, &e, mbuf, memo, obuf, objects, sbuf, scratch)
        && !hw_rowsrc_init(&src, fuzz_rows_fn, &fr, pw, ph, band, (size_t)band_rows * pw)
        && !hw_ctx_rows(&ctx, &src) && !hw_inject_maps(&ctx, maps)) {
#else
    if (!hw_ctx_init(&ctx, &hw_settings_default, &e, mbuf, memo, obuf, objects, sbuf, scratch)
        && !hw_ctx_photo(&ctx, photo, pw, ph) && !hw_inject_maps(&ctx, maps)) {
#endif
        hw_layout l;
        hw_not_found nf;
        const int what = take_int(in, 0, 2);
        hw_find_words(&ctx, what == 1, what == 2, &l, &nf);
    }
#ifdef HW_ROW_SOURCE
    free(band);
#endif
    free(maps);
    free(photo);
    free(mbuf);
    free(obuf);
    free(sbuf);
}
#endif

#ifdef HW_FUZZ_HALLER
/* the progress: a fraction in [0, 1] that never goes back, a word of the dictionary */
static void on_progress(const haller_progress *p, void *user)
{
    float *last = user;
    if (!(p->fraction >= *last && p->fraction <= 1.0f) || (p->word >= 0 && p->word_read >= 2048
                                                            && p->word_read != HALLER_NO_WORD))
        abort();
    *last = p->fraction;
}

/* the fingerprint function of the host, for the fuzzing only: FNV-1a of the mnemonic (no cryptography needed to reach
   every path of the reading; a seed is "verified" when the 8 digits read happen to match) */
static int host_fingerprint(const char *mnemonic, size_t length, uint8_t out[4], void *user)
{
    (void)user;
    uint32_t x = 2166136261u;
    for (size_t i = 0; i < length; i++)
        x = (x ^ (uint8_t)mnemonic[i]) * 16777619u;
    for (int i = 0; i < 4; i++)
        out[i] = (uint8_t)(x >> (24 - 8 * i));
    return 0;
}

/*
 * haller.h end to end (detector, search, reading, fingerprint and Word Check Code, haller_confirm, haller_choices,
 * haller_word_image) with the weights of HW_FUZZ_BLOB. Input: width and height (2 bytes each, 16 to 1 024), extra
 * stride (1 byte), 8 bytes for the corrections, then the gray pixels row by row (the input repeated when short, so
 * that a seed corpus of pages scaled down keeps its content: fuzz/corpus_haller.py).
 */
static void run(input *in)
{
    const haller_model *model = open_model();
    const int w = 16 + (int)((in->n > 1 ? (in->p[0] << 8 | in->p[1]) : 0) % 1009);
    const int h = 16 + (int)((in->n > 3 ? (in->p[2] << 8 | in->p[3]) : 0) % 1009);
    const int stride = w + (in->n > 4 ? in->p[4] % 4 : 0);
    uint8_t control[8] = {0};
    for (int i = 0; i < 8; i++)
        control[i] = in->n > (size_t)(5 + i) ? in->p[5 + i] : 0;
    const uint8_t *pixels = in->n > 13 ? in->p + 13 : NULL;
    const size_t np = in->n > 13 ? in->n - 13 : 0;
    uint8_t *gray = malloc((size_t)stride * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < stride; x++) {
            const size_t i = (size_t)y * w + (x < w ? x : 0);
            gray[(size_t)y * stride + x] = x < w ? (np ? pixels[i % np] : 200) : 0x5a;
        }
    const size_t need = haller_memory_size(w, h);
    uint8_t *memory = malloc(need);
    haller_ctx *ctx;
    static haller_result r, c;
    float last = 0.0f;
    const int ready = !haller_init(&ctx, model, memory, need);
    if (ready)
        haller_set_fingerprint(ctx, host_fingerprint, NULL);
    if (ready && !haller_read(ctx, gray, w, h, stride, on_progress, &last, &r)) {
        if (getenv("HW_FUZZ_VERBOSE"))   /* what the input reaches: status, words, fingerprint line, code line */
            fprintf(stderr, "%dx%d status %d count %d fingerprint %d code %d\n", w, h, r.status, r.count,
                    r.fingerprint, r.check_code);
        if (r.count > 0) {
            const int position = control[0] % r.count;
            haller_choice choice[8];
            const int k = haller_choices(ctx, &r, position, choice, 1 + control[1] % 8);
            /* a word of the candidates, of the choices or any word */
            uint16_t word = (uint16_t)((control[2] << 8 | control[3]) % 2048);
            if (control[4] % 3 == 0 && r.words[position].candidates)
                word = r.words[position].candidate[control[5] % r.words[position].candidates];
            else if (control[4] % 3 == 1 && k > 0)
                word = choice[control[5] % k].word;
            if (!haller_confirm(ctx, &r, position, word, &c)) {
                const int other = control[6] % r.count;
                haller_confirm(ctx, &c, other, c.words[other].word, &c);   /* in == out */
                if (r.status != HALLER_VERIFIED && c.status == HALLER_VERIFIED)
                    abort();   /* the contract: never VERIFIED from a reading that was not */
            }
            const int ow = 8 + control[7] % 200, oh = 8 + control[7] % 60;
            uint8_t *image = malloc((size_t)ow * oh);
            haller_word_image(gray, w, h, stride, &r.words[position], image, ow, oh);
            free(image);
        }
        haller_wipe(ctx);
    }
    free(memory);
    free(gray);
}
#endif

#ifdef HW_FUZZ_MODEL
/* haller_model_open on a blob: the input overwrites a window of the true blob (offset: its first 4 bytes), so that the
   table of the entries, their names, offsets and sizes are mutated; a model opened is then initialized */
static void run(input *in)
{
    size_t size;
    const uint8_t *blob = blob_bytes(&size);
    static uint8_t *copy;
    if (!copy && posix_memalign((void **)&copy, 16, (size + 15) / 16 * 16))
        exit(2);
    memcpy(copy, blob, size);
    const uint32_t at = take_u32(in) % 4096;   /* the header and the table of the entries */
    const size_t cut = take_int(in, 0, 7) == 0 ? (size_t)take_u32(in) % size : size;
    for (size_t i = 0; i < in->n && at + i < size; i++)
        copy[at + i] = in->p[i];
    static void *storage;
    if (!storage && posix_memalign(&storage, 16, MODEL_MEMORY))
        exit(2);
    haller_model *m;
    if (!haller_model_open(&m, copy, cut, storage, MODEL_MEMORY)) {
        void *memory = malloc(haller_memory_size(64, 64));
        haller_ctx *ctx;
        if (!haller_init(&ctx, m, memory, haller_memory_size(64, 64)))
            haller_wipe(ctx);
        free(memory);
    }
}
#endif

/* ---------- entry points ---------- */

#ifdef HW_FUZZ_STANDALONE
#include <stdio.h>
/* N inputs of pseudo-random bytes (xorshift, fixed seed), of 0 to 64 KB */
int main(int argc, char **argv)
{
    const long n = argc > 1 ? atol(argv[1]) : 1000;
    uint64_t s = argc > 2 ? strtoull(argv[2], NULL, 10) : 88172645463325252ull;
    uint8_t *buffer = malloc(1 << 16);
    for (long k = 0; k < n; k++) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        const size_t size = (size_t)(s % (1 << 16));
        for (size_t i = 0; i < size; i++) {
            s ^= s << 13; s ^= s >> 7; s ^= s << 17;
            buffer[i] = (uint8_t)(s >> 32);
        }
        input in = {buffer, size};
        run(&in);
    }
    free(buffer);
    printf("%ld entries\n", n);
    return 0;
}
#else
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    input in = {data, size};
    run(&in);
    return 0;
}
#endif
