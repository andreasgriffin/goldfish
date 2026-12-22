// Haller-2 Lite is the only handwriting recognizer. Its logits are decoded
// against Goldfish's BIP39 word list, with an optional caller word filter.
#pragma GCC optimize("O2")
#include "word_reader.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "seed_create.h"
#include "seedqr.h"
extern "C" {
#include "hw8.h"
}
extern "C" const uint8_t hw8_weights[], hw8_weights_end[];

static int16_t *buf_a, *buf_b;
static bool a_lent;
static hw8_reader haller_reader;
static bool haller_reader_checked, haller_reader_opened;
static void haller_parallel(void *, void (*job)(void *), void *a, void *b) { platform_parallel(job, a, b); }

__attribute__((weak)) void platform_parallel(void (*fn)(void *), void *a, void *b) {
    fn(a);
    fn(b);
}

static bool haller_open_reader() {
    if (!haller_reader_checked) {
        haller_reader_checked = true;
        haller_reader_opened = hw8_open(hw8_weights, (size_t)(hw8_weights_end - hw8_weights), nullptr,
                                        &haller_reader) == HW8_OK && haller_reader.classes == 38 &&
                                  hw8_reader_frames(WR_W) == WR_T;
        if (haller_reader_opened) hw8_set_parallel(haller_parallel, nullptr);
    }
    return haller_reader_opened;
}

static int64_t floor_div(int64_t n, int64_t d) {
    int64_t q = n / d;
    return (n % d != 0 && n < 0) ? q - 1 : q;
}

static int kth(const uint16_t *hist, int k) {
    for (int v = 0, seen = 0; v < 256; v++)
        if ((seen += hist[v]) > k) return v;
    return 255;
}

#define NO_SCORE -1e30f
#define CLASS_DIGIT0 27       // 1-26 A-Z, 27-36 0-9

// A word's score is the best path of its letters through the
// log-probabilities, with an optional row number in front (any digits, '.'
// or ')', or nothing): the same as Lexicon.scores(viterbi=True) in
// handwriting/train_words.py. A word of more than 4 letters also scores as
// its first 4 (BIP-39 words are unique in them), and keeps the better.
//
// Speed: the path of a word's first d letters is the same for every word that
// starts with them, so the words are walked as a tree of prefixes (the list
// is in alphabetical order), each prefix adding its letter's two states (the
// letter, then a blank) over all WR_T steps. A prefix whose best possible
// ending can't reach the second best word so far is not followed: no word
// under it could change the result. The likeliest letters are followed first
// so that bar rises early. Each score is the same float sum as a word scored
// on its own, so the result doesn't depend on the order (ties go to the
// lower index, as in list order).
#define MAX_DEPTH 8   // the longest BIP-39 word
#define SLACK 0.05f   // float rounding of a bound's sum against the path's own

struct Child { int lo, hi; float ub; };   // a next letter: its words [lo, hi), their bound

// Lives in buf_a (free once the log-probabilities are out): no RAM of its own,
// and the walk's recursion keeps its lists of next letters here, not on the stack.
struct Decoder {
    const float *logp;
    bool (*allowed)(int);
    float g[WR_T];            // g[t]: the best row-number path up to step t-1, summed step by step
    float rest[WR_T + 1];     // rest[t]: the best any path can still gain from step t on
    float let[MAX_DEPTH + 1][WR_T], blank[MAX_DEPTH + 1][WR_T];   // a prefix's two states, per step
    Child kids[MAX_DEPTH + 1][26];
    float best, second;
    int word;
    // the `want` best words, best first (want >= 2), and the bar a prefix must
    // reach to be followed: the want-th best score so far
    int want, nk;
    int topw[2];
    float tops[2];
    float cut;
};


// The states of the prefix of depth d (letter cls, 1-26) from those of its parent.
static void extend(Decoder *dc, int d, int cls, bool skip) {
    const float *lp = dc->logp;
    float *A = dc->let[d], *B = dc->blank[d];
    const float *pb = dc->blank[d - 1], *pl = dc->let[d - 1];
    A[0] = d == 1 ? lp[cls] : NO_SCORE;
    B[0] = NO_SCORE;
    for (int t = 1; t < WR_T; t++) {
        const float *row = lp + t * WR_C;
        float v = A[t - 1];
        if (pb[t - 1] > v) v = pb[t - 1];
        if (skip && pl[t - 1] > v) v = pl[t - 1];
        if (d == 1 && dc->g[t] > v) v = dc->g[t];   // from the row number into the word
        A[t] = v + row[cls];
        float u = B[t - 1];
        if (A[t - 1] > u) u = A[t - 1];
        B[t] = u + row[0];
    }
}

// The best any word under the prefix of depth d can score.
static float bound(const Decoder *dc, int d) {
    float ub = NO_SCORE;
    for (int t = 0; t < WR_T; t++) {
        float v = dc->let[d][t] > dc->blank[d][t] ? dc->let[d][t] : dc->blank[d][t];
        if (v + dc->rest[t + 1] > ub) ub = v + dc->rest[t + 1];
    }
    return ub;
}

static float ending(const Decoder *dc, int d) {
    float a = dc->blank[d][WR_T - 1], b = dc->let[d][WR_T - 1];
    return a > b ? a : b;
}

static inline bool ahead(float sa, int wa, float sb, int wb) { return sa > sb || (sa == sb && wa < wb); }

// Keeps the `want` best words, best first (ties: lower index first, as in list order).
static void offer(Decoder *dc, int w, float sc) {
    if (dc->nk == dc->want && !ahead(sc, w, dc->tops[dc->want - 1], dc->topw[dc->want - 1])) return;
    int i = dc->nk < dc->want ? dc->nk++ : dc->want - 1;
    while (i > 0 && ahead(sc, w, dc->tops[i - 1], dc->topw[i - 1])) {
        dc->tops[i] = dc->tops[i - 1];
        dc->topw[i] = dc->topw[i - 1];
        i--;
    }
    dc->tops[i] = sc;
    dc->topw[i] = w;
    dc->best = dc->tops[0];
    dc->word = dc->topw[0];
    dc->second = dc->nk > 1 ? dc->tops[1] : NO_SCORE;
    dc->cut = dc->nk == dc->want ? dc->tops[dc->want - 1] : NO_SCORE;
}

// Words [lo, hi) of the list share their first d letters, whose states are in
// dc at depth d; sc4: their 4-letter score once d >= 4 (one word is left by then).
static void walk(Decoder *dc, int lo, int hi, int d, float sc4) {
    if (d == 4) sc4 = ending(dc, 4);
    if (d >= 1 && (d < 4 || sc4 + SLACK < dc->cut) && bound(dc, d) + SLACK < dc->cut) return;
    if (dc->allowed) {
        int w = lo;
        while (w < hi && !dc->allowed(w)) w++;
        if (w == hi) return;
    }
    // the word that ends here (in the list before the longer ones)
    if (d >= 1 && (int)strlen(seed_word(lo)) == d) {
        if (!dc->allowed || dc->allowed(lo)) {
            float sc = ending(dc, d);
            if (d > 4 && sc4 > sc) sc = sc4;
            offer(dc, lo, sc);
        }
        lo++;
    }
    // the next letters, likeliest first
    Child *kids = dc->kids[d];
    int n = 0;
    for (int w = lo; w < hi;) {
        char c = seed_word(w)[d];
        int e = w + 1;
        while (e < hi && seed_word(e)[d] == c) e++;
        kids[n++] = {w, e, 0};
        w = e;
    }
    if (n > 1) {
        for (int k = 0; k < n; k++) {
            int cls = seed_word(kids[k].lo)[d] - 'a' + 1;
            extend(dc, d + 1, cls, d >= 1 && seed_word(kids[k].lo)[d] != seed_word(kids[k].lo)[d - 1]);
            kids[k].ub = bound(dc, d + 1);
        }
        for (int i = 1; i < n; i++)   // insertion sort, highest bound first
            for (int j = i; j > 0 && kids[j].ub > kids[j - 1].ub; j--) {
                Child tmp = kids[j];
                kids[j] = kids[j - 1];
                kids[j - 1] = tmp;
            }
    }
    for (int k = 0; k < n; k++) {
        if (n > 1 && kids[k].ub + SLACK < dc->cut && (d < 4 || sc4 + SLACK < dc->cut)) break;   // sorted: none after either
        const char *s = seed_word(kids[k].lo);
        extend(dc, d + 1, s[d] - 'a' + 1, d >= 1 && s[d] != s[d - 1]);
        walk(dc, kids[k].lo, kids[k].hi, d + 1, sc4);
    }
}

// The two best BIP39 words into words/scores, best first; returns how many.
static int decode_top(const float *logp, bool (*allowed)(int), int want, int *words, float *scores) {
    Decoder &dc = *(Decoder *)buf_a;
    dc.logp = logp;
    dc.allowed = allowed;
    float g = 0;
    for (int t = 0; t < WR_T; t++) {
        const float *lp = logp + t * WR_C;
        float v = lp[0];
        for (int c = CLASS_DIGIT0; c < WR_C; c++) if (lp[c] > v) v = lp[c];
        if (t == 0) g = v;
        else { dc.g[t] = g; g += v; }
    }
    dc.rest[WR_T] = 0;
    for (int t = WR_T - 1; t >= 0; t--) {
        const float *lp = logp + t * WR_C;
        float v = lp[0];
        for (int c = 1; c < WR_C; c++) if (lp[c] > v) v = lp[c];
        dc.rest[t] = dc.rest[t + 1] + v;
    }
    // depth 0: the blank before the word, after an optional row number
    dc.blank[0][0] = logp[0];
    dc.let[0][0] = NO_SCORE;
    for (int t = 1; t < WR_T; t++) {
        float v = dc.blank[0][t - 1];
        if (dc.g[t] > v) v = dc.g[t];
        dc.blank[0][t] = v + logp[t * WR_C];
        dc.let[0][t] = NO_SCORE;
    }
    dc.best = dc.second = dc.cut = NO_SCORE;
    dc.word = -1;
    dc.want = want;
    dc.nk = 0;
    walk(&dc, 0, 2048, 0, 0);
    int n = dc.nk;
    for (int i = 0; i < n; i++) words[i] = dc.topw[i], scores[i] = dc.tops[i];
    secure_zero(&dc, sizeof(dc));
    return n;
}

static constexpr size_t DECODER_OFFSET = (sizeof(Decoder) + 3) & ~(size_t)3;
static constexpr size_t BUF_A_BYTES = DECODER_OFFSET + WR_H * WR_W + sizeof(float) * 38 * WR_T;
static constexpr size_t BUF_B_BYTES = 56 * 1024;
static_assert(BUF_A_BYTES <= WR_LEND_BYTES, "WR_LEND_BYTES too small for Haller input and decoder");

bool word_reader_init(void *lend) {
    if (buf_a && buf_b) return true;
    word_reader_free();
    buf_b = (int16_t *)malloc(BUF_B_BYTES);
    a_lent = lend != nullptr;
    buf_a = a_lent ? (int16_t *)lend : (int16_t *)malloc(BUF_A_BYTES);
    if (!buf_a || !buf_b || !word_reader_haller_available()) {
        word_reader_free();
        return false;
    }
    return true;
}

void word_reader_free() {
    if (buf_a) { secure_zero(buf_a, BUF_A_BYTES); if (!a_lent) free(buf_a); }
    if (buf_b) { secure_zero(buf_b, BUF_B_BYTES); free(buf_b); }
    buf_a = buf_b = nullptr;
    a_lent = false;
}

bool word_reader_holds(const void *lend) { return a_lent && buf_a == lend; }


// Haller consumes an ink map (0 paper, 255 ink). Goldfish's cropper gives a
// 32x192 grayscale strip; map it with the same robust paper/ink percentiles as
// the original reader, scaled to the int8 model's 8-bit input.
static void haller_ink_strip(const uint8_t *gray, uint8_t *ink) {
    static uint16_t hist[256];
    const int n = WR_H * WR_W;
    memset(hist, 0, sizeof(hist));
    for (int i = 0; i < n; i++) hist[255 - gray[i]]++;
    const int64_t paper2 = kth(hist, n / 2 - 1) + kth(hist, n / 2);
    const int64_t lo = kth(hist, 6081), hi = kth(hist, 6082);
    int64_t top200 = 2 * (lo * 100 + 57 * (hi - lo)) - 100 * paper2;
    if (top200 < 16 * 200) top200 = 16 * 200;
    for (int i = 0; i < n; i++) {
        const int64_t inverted = 255 - gray[i];
        const int64_t num = (2 * inverted - paper2) * 100 * 4096;
        int64_t q = floor_div(2 * num + top200, 2 * top200);
        if (q < 0) q = 0;
        if (q > 4096) q = 4096;
        ink[i] = (uint8_t)((q * 255 + 2048) / 4096);
    }
    secure_zero(hist, sizeof(hist));
}

static_assert(BUF_A_BYTES >= DECODER_OFFSET + WR_H * WR_W + sizeof(float) * 38 * WR_T,
              "Haller input and logits must fit beside the CTC decoder in the lent buffer");

bool word_reader_haller_read(const uint8_t *strip, bool (*allowed)(int), WordResult *out) {
    out->word = -1;
    out->margin = 0;
    if (!buf_a || !buf_b || !haller_open_reader()) return false;
    const size_t work_size = hw8_reader_work_size(&haller_reader, WR_W);
    if (!work_size || work_size > BUF_B_BYTES) return false;

    uint8_t *scratch = (uint8_t *)buf_a + ((sizeof(Decoder) + 3) & ~(size_t)3);
    uint8_t *ink = scratch;
    float *logits = (float *)(scratch + WR_H * WR_W);
    haller_ink_strip(strip, ink);
    // The int8 network has a non-zero language prior even for an entirely
    // blank crop. Never let that prior turn empty paper into a BIP39 word.
    bool has_ink = false;
    for (int i = 0; i < WR_H * WR_W; i++)
        if (ink[i]) { has_ink = true; break; }
    if (!has_ink) {
        secure_zero(ink, WR_H * WR_W);
        return false;
    }
    const int frames = hw8_reader_logits(&haller_reader, ink, WR_W, buf_b, BUF_B_BYTES, logits);
    if (frames != WR_T) {
        secure_zero(ink, WR_H * WR_W);
        secure_zero(logits, sizeof(float) * 38 * WR_T);
        return false;
    }

    // hw8 returns class-major raw logits (38 classes x 48 frames (blank, letters, digits, space)). Convert to
    // the time-major log-softmax 39-class layout of Goldfish's BIP39 CTC
    // decoder. Haller has no '.' or ')' classes, so those remain impossible.
    float *logp = (float *)buf_b;
    for (int t = 0; t < WR_T; t++) {
        float mx = logits[t];
        for (int c = 1; c < 38; c++) if (logits[c * WR_T + t] > mx) mx = logits[c * WR_T + t];
        if (!isfinite(mx)) {
            secure_zero(ink, WR_H * WR_W);
            secure_zero(logits, sizeof(float) * 38 * WR_T);
            return false;
        }
        float sum = 0;
        for (int c = 0; c < 38; c++) sum += expf(logits[c * WR_T + t] - mx);
        const float lse = mx + logf(sum);
        const float blank = logits[t] - lse;
        const float space = logits[37 * WR_T + t] - lse;
        const float blank_max = blank > space ? blank : space;
        logp[t * WR_C] = blank_max + logf(expf(blank - blank_max) + expf(space - blank_max));
        for (int c = 1; c < 37; c++) logp[t * WR_C + c] = logits[c * WR_T + t] - lse;
        // Goldfish's decoder has no separate space class; merge Haller's
        // multitask space probability into CTC blank as Haller does for words.
    }

    int words[2];
    float scores[2];
    const int count = decode_top(logp, allowed, 2, words, scores);
    if (count > 0) {
        out->word = words[0];
        out->margin = scores[0] - (count > 1 ? scores[1] : NO_SCORE);
    }
    secure_zero(logp, sizeof(float) * WR_T * WR_C);
    secure_zero(ink, WR_H * WR_W);
    secure_zero(logits, sizeof(float) * 38 * WR_T);
    return out->word >= 0 && out->margin >= WR_MIN_MARGIN;
}

bool word_reader_haller_available() {
    if (!haller_open_reader()) return false;
    const size_t n = hw8_reader_work_size(&haller_reader, WR_W);
    return n && n <= BUF_B_BYTES;
}
bool word_reader_read(const uint8_t *strip, bool (*allowed)(int), WordResult *out) {
    out->word = -1;
    out->margin = 0;
    if (!buf_a || !buf_b || !word_reader_haller_available()) return false;
    return word_reader_haller_read(strip, allowed, out);
}
