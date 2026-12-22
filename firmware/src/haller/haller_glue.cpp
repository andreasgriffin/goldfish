// Haller-2 lite in the signer: the engine on blocks lent by the signer. See haller_glue.h.
#include "haller_glue.h"
#ifndef HW_UNPACKED
#error "The int8 signer must not allocate packed copies of the legacy int16 model."
#endif
#include <stdlib.h>
#include <string.h>
#ifdef SIM_X11
#include <stdio.h>
#ifdef HALLER_LAYER_PROFILE
#include <chrono>
#include <assert.h>
#endif
#elif defined(HALLER_LAYER_PROFILE)
#include <pico/time.h>
#endif
#include <wally_bip32.h>
#include <wally_bip39.h>
#include <wally_core.h>
extern "C" {
#include "int8/hw8_bench.h"
#include "int8/hw8.h"
// the weights, in flash, read in place (weights.S): the engine's blob, and its 8-bit networks for this build
extern const uint8_t haller_model_blob[], haller_model_blob_end[];
extern const uint8_t haller_int8_blob[], haller_int8_blob_end[];
}
#include "../app/seedqr.h"   // secure_zero
#include "../app/word_reader.h"   // platform_parallel (board's second-core worker)

__attribute__((weak)) void platform_haller_progress(const haller_progress *) {}
__attribute__((weak)) void platform_haller_wait_progress(unsigned) {}

// The whole-page reader does not initialize the legacy word reader (which
// also registers a parallel callback). Register our own equivalent hook on
// every reading so the detector and reader use both cores from the first scan.
static unsigned split_jobs;
#ifdef HALLER_LAYER_PROFILE
struct DetectorProfile {
    HallerUse *use;
    uint64_t started[2][HW8_PROFILE_SLOTS];
#ifdef SIM_X11
    // Count completed events rather than relying on host clock resolution.
    unsigned completed[2][HW8_PROFILE_SLOTS];
#endif
};

static uint64_t detector_profile_now_us() {
#ifdef SIM_X11
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
#else
    return time_us_64();
#endif
}

static void detector_profile_event(void *ctx, int pass, int slot, int begin) {
    DetectorProfile *p = (DetectorProfile *)ctx;
    if (!p || pass < 1 || pass > 2 || slot < 0 || slot >= HW8_PROFILE_SLOTS)
        return;
    const int pi = pass - 1;
    const uint64_t now = detector_profile_now_us();
    if (begin) {
        p->started[pi][slot] = now;
    } else {
        p->use->detector_us[pi][slot] += (uint32_t)(now - p->started[pi][slot]);
        p->started[pi][slot] = 0;
#ifdef SIM_X11
        ++p->completed[pi][slot];
#endif
    }
}

#ifdef SIM_X11
static void check_detector_profile(const DetectorProfile &p) {
    for (int i = 0; i < 9; ++i)
        assert(p.completed[0][i] > 0);
    const int required_pass2[] = {0, 1, 9, 10, 11, HW8_PROFILE_HEAD};
    for (int slot : required_pass2)
        assert(p.completed[1][slot] > 0);
    // With an immutable photo and enough cache, Pass 2 reuses e3 and the
    // already-needed e1 rows. Otherwise both of these stages are recomputed.
    // A successful page may include more than one detector run.
    assert((p.completed[1][2] == 0) == (p.completed[1][HW8_PROFILE_E1_SKIP] == 0));
    assert(p.completed[0][HW8_PROFILE_ROWS] > 0);
    assert(p.completed[1][HW8_PROFILE_ROWS] > 0);
}
#endif
#endif
#ifdef SIM_X11
// GNU linker wrapping counts actual reader calls without changing the
// vendored engine or allocating extra storage on the physical signer.
static unsigned reader_runs, reader_columns, reader_stage_runs[10];
static int reader_stage = HALLER_STAGE_LOAD;
static haller_progress_fn reader_progress;
static void *reader_progress_user;
static void haller_count_progress(const haller_progress *p, void *) {
    reader_stage = (int)p->stage;
    if (reader_progress) reader_progress(p, reader_progress_user);
}
extern "C" int __real_hw8_bench_reader_logits(const uint8_t *, int, float *, void *, size_t);
extern "C" int __wrap_hw8_bench_reader_logits(const uint8_t *img, int width, float *out, void *work, size_t size) {
    ++reader_runs;
    reader_columns += (unsigned)width;
    if (reader_stage >= 0 && reader_stage < 10) ++reader_stage_runs[reader_stage];
    return __real_hw8_bench_reader_logits(img, width, out, work, size);
}
#endif
static void haller_parallel(void *, void (*job)(void *), void *a, void *b) {
    ++split_jobs;
    platform_parallel(job, a, b);
}

static size_t up16(size_t n) { return (n + 15) & ~(size_t)15; }

static HallerBlock aligned(HallerBlock b) {
    uintptr_t p = (uintptr_t)b.p, a = (p + 15) & ~(uintptr_t)15;
    if (!b.p || b.n < a - p + 16) return {nullptr, 0};
    return {(uint8_t *)a, (b.n - (a - p)) & ~(size_t)15};
}

static size_t model_bytes() {
    return haller_model_memory_size(haller_model_blob, (size_t)(haller_model_blob_end - haller_model_blob));
}

size_t haller_small_bytes() { return up16(model_bytes()) + up16(haller_ctx_memory_size()); }

// The BIP32 fingerprint of a mnemonic, no passphrase: what the engine compares with the one written on the page.
static int fingerprint(const char *mnemonic, size_t length, uint8_t out[4], void *) {
    char words[24 * 9];
    if (length >= sizeof(words)) return -1;
    memcpy(words, mnemonic, length);
    words[length] = 0;
    uint8_t seed[BIP39_SEED_LEN_512];
    ext_key key;
    int ok = bip39_mnemonic_to_seed512(words, nullptr, seed, sizeof(seed)) == WALLY_OK &&
             bip32_key_from_seed(seed, sizeof(seed), BIP32_VER_MAIN_PRIVATE, 0, &key) == WALLY_OK &&
             bip32_key_get_fingerprint(&key, out, 4) == WALLY_OK;
    secure_zero(words, sizeof(words));
    secure_zero(seed, sizeof(seed));
    secure_zero(&key, sizeof(key));
    return ok ? 0 : -1;
}

// What a reading wrote in a block cleared before it: up to its last byte that isn't zero (a byte written as zero at
// the very end is missed: a few bytes at most).
static size_t used_from_start(const uint8_t *p, size_t n) {
    while (n && !p[n - 1]) n--;
    return n;
}
// The search block fills from both ends (the objects up, the box table down): all of it but its longest zero run.
static size_t used_both_ends(const uint8_t *p, size_t n) {
    size_t best = 0, run = 0;
    for (size_t i = 0; i < n; i++) {
        run = p[i] ? 0 : run + 1;
        if (run > best) best = run;
    }
    return n - best;
}

int haller_page_read(const HallerPicture &pic, void *small, HallerBlock memo, HallerBlock search,
                     HallerBlock scratch, haller_progress_fn progress, void *user, haller_result *r, HallerUse *use) {
    memset(use, 0, sizeof(*use));
    static bool int8_open;
    if (!int8_open) {   // the 8-bit networks, once: their arrays in flash
        if (hw8_bench_open(haller_int8_blob, (size_t)(haller_int8_blob_end - haller_int8_blob))) return HALLER_ERR_MODEL;
        int8_open = true;
    }
    split_jobs = 0;
#ifdef SIM_X11
    reader_runs = reader_columns = 0;
    memset(reader_stage_runs, 0, sizeof(reader_stage_runs));
    reader_stage = HALLER_STAGE_LOAD;
    reader_progress = progress;
    reader_progress_user = user;
#endif
    hw8_set_parallel(haller_parallel, nullptr);
    memo = aligned(memo);
    search = aligned(search);
    scratch = aligned(scratch);
    use->memo_n = memo.n;
    use->search_n = search.n;
    use->scratch_n = scratch.n;
    if (!small || ((uintptr_t)small & 15) || !memo.p || !search.p) return HALLER_ERR_ARGUMENT;
    if (!scratch.p || scratch.n < HALLER_SCRATCH_BYTES) {
        use->memory_step = "scratch workspace";
        return HALLER_ERR_MEMORY;
    }
    uint8_t *model_mem = (uint8_t *)small, *ctx_mem = model_mem + up16(model_bytes());
    haller_model *model;
    int err = haller_model_open(&model, haller_model_blob, (size_t)(haller_model_blob_end - haller_model_blob),
                                model_mem, model_bytes());
    if (err < 0) {
        if (err == HALLER_ERR_MEMORY) use->memory_step = "model initialization";
        return err;
    }
    memset(scratch.p, 0, scratch.n);   // cleared first, so that what the reading used can be measured after it
    memset(memo.p, 0, memo.n);
    memset(search.p, 0, search.n);
    haller_ctx *ctx;
    err = haller_init_parts(&ctx, model, ctx_mem, haller_ctx_memory_size(), memo.p, memo.n, scratch.p, scratch.n,
                            search.p, search.n);
    if (err == HALLER_ERR_MEMORY) use->memory_step = "context initialization";
    if (err == HALLER_OK) {
        haller_set_fingerprint(ctx, fingerprint, nullptr);
#ifdef HALLER_LAYER_PROFILE
        DetectorProfile detector_profile = {};
        detector_profile.use = use;
        hw8_set_profile(detector_profile_event, &detector_profile);
#endif
#ifdef SIM_X11
        const haller_progress_fn report_progress = progress ? haller_count_progress : nullptr;
#else
        const haller_progress_fn report_progress = progress;
#endif
        err = pic.pixels ? haller_read(ctx, pic.pixels, pic.w, pic.h, pic.w, report_progress, user, r)
              : pic.rows ? haller_read_rows(ctx, pic.rows, pic.rows_user, pic.w, pic.h, pic.band.p, pic.band.n,
                                            report_progress, user, r)
                         : HALLER_ERR_ARGUMENT;
#ifdef HALLER_LAYER_PROFILE
        hw8_set_profile(nullptr, nullptr);
#ifdef SIM_X11
        if (err == HALLER_OK && r->count > 0)
            check_detector_profile(detector_profile);
#endif
#endif
#ifdef SIM_X11
        reader_progress = nullptr;
        reader_progress_user = nullptr;
#endif
        if (err == HALLER_ERR_MEMORY) use->memory_step = "reading setup";
        use->memo = used_from_start(memo.p, memo.n);
        use->scratch = used_from_start(scratch.p, scratch.n);
        use->search = used_both_ends(search.p, search.n);
        haller_wipe(ctx);
    }
    use->memo_n = memo.n, use->scratch_n = scratch.n, use->search_n = search.n;
    use->parallel_jobs = split_jobs;
#ifdef SIM_X11
    use->reader_runs = reader_runs;
    use->reader_columns = reader_columns;
    fprintf(stderr, "haller: reader stages load/find/closer/lines/numbers/order/words/reread/fingerprint/code "
                    "%u/%u/%u/%u/%u/%u/%u/%u/%u/%u\n",
            reader_stage_runs[0], reader_stage_runs[1], reader_stage_runs[2], reader_stage_runs[3],
            reader_stage_runs[4], reader_stage_runs[5], reader_stage_runs[6], reader_stage_runs[7],
            reader_stage_runs[8], reader_stage_runs[9]);
#ifdef HALLER_LAYER_PROFILE
    const int pass2_slots[8] = {0, 1, 2, HW8_PROFILE_E1_SKIP, 9, 10, 11, HW8_PROFILE_HEAD};
    fprintf(stderr, "haller: detector us p1");
    for (int i = 0; i < 9; i++)
        fprintf(stderr, " %u", (unsigned)use->detector_us[0][i]);
    fprintf(stderr, " p2");
    for (int i = 0; i < 8; i++)
        fprintf(stderr, " %u", (unsigned)use->detector_us[1][pass2_slots[i]]);
    fprintf(stderr, " rows %u/%u\n", (unsigned)use->detector_us[0][HW8_PROFILE_ROWS],
            (unsigned)use->detector_us[1][HW8_PROFILE_ROWS]);
#endif
#endif
    secure_zero(scratch.p, scratch.n);   // all of it, also what haller_wipe did not mark
    secure_zero(memo.p, memo.n);
    secure_zero(search.p, search.n);
    secure_zero(ctx_mem, haller_ctx_memory_size());
    return err;
}

bool haller_page_word_image(const HallerPicture &pic, const haller_result *r, int k, uint8_t *out, int ow, int oh,
                            HallerBlock work) {
    if (k < 0 || k >= r->count) return false;
    if (pic.pixels) return haller_word_image(pic.pixels, pic.w, pic.h, pic.w, &r->words[k], out, ow, oh) == HALLER_OK;
    // from a source: the rows the word's outline spans (and a row more for the interpolation), in groups of 16 as the
    // engine asks for them, centered on the word when work holds fewer
    haller_word word = r->words[k];
    float top = word.outline[0].y, bottom = top;
    for (const haller_point &p : word.outline) top = p.y < top ? p.y : top, bottom = p.y > bottom ? p.y : bottom;
    const int room = pic.w > 0 ? int(work.n / (size_t)pic.w) / 16 * 16 : 0;
    if (!pic.rows || room < 16) return false;
    int y0 = (int(top) - 1) / 16 * 16, y1 = int(bottom) + 2;
    if (y0 < 0) y0 = 0;
    if (y1 > pic.h) y1 = pic.h;
    if (y1 - y0 > room) y0 = ((int(top + bottom) / 2 - room / 2) / 16) * 16, y0 = y0 < 0 ? 0 : y0, y1 = y0 + room;
    if (y1 > pic.h) y1 = pic.h;
    if (y1 <= y0) return false;
    bool ok = pic.rows(pic.rows_user, y0, y1, work.p) == 0;
    for (haller_point &p : word.outline) p.y -= float(y0);
    ok = ok && haller_word_image(work.p, pic.w, y1 - y0, pic.w, &word, out, ow, oh) == HALLER_OK;
    secure_zero(work.p, work.n);
    secure_zero(&word, sizeof(word));
    return ok;
}
