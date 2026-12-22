"""Compare the actual cached detector rows against streaming resampling."""
import subprocess

import hw8_input_cache

HARNESS = r"""
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "hw_search.c"

static int requests;
static int read_rows(void *user, int y0, int y1, uint8_t *out)
{
    const int w = *(const int *)user;
    requests += y1 - y0;
    for (int y = y0; y < y1; y++)
        for (int x = 0; x < w; x++)
            *out++ = (uint8_t)(x * 29u + y * 37u + (x ^ y) * 13u);
    return 0;
}
static void test(int pw, int ph, int width, int height, int w, int h)
{
    enum { ROOM = 118784 };
    uint8_t *search = malloc(ROOM);
    uint8_t *memo = malloc(70 * 1024);
    uint8_t *band = malloc((size_t)pw * 32);
    void *work = malloc(hw_resample_stream_size(pw, ph, w, h, 0));
    void *temp = malloc(hw_resample_stream_temp_size(pw, ph, w, h, 0));
    assert(search && memo && band && work && temp);
    hw_ctx ctx = {0};
    hw_engine engine = {0};
    hw_settings settings = {0};
    ctx.e = &engine;
    ctx.s = &settings;
    ctx.search = hw_arena_of(search, ROOM);
    uint8_t *high = search;
    ctx.search.high = &high;
    const size_t maps = hw_maps_size(height / 2, width / 2, HW_MAPS_CAPACITY(height / 2, width / 2));
    const size_t bytes = ((size_t)w * h + 7) & ~(size_t)7;

    /* One byte short after alignment: no cache, no failed permanent arena,
       and no high-water mark change. */
    ctx.search.left = maps + bytes - 1;
    assert(!detector_input_cache(&ctx, width, height, w, h));
    assert(!ctx.search.failed && ctx.search.next == search && high == search);
    ctx.search.left = ROOM;
    uint8_t *memo_high = memo;
    ctx.arena = hw_arena_of(memo, 70 * 1024);
    ctx.arena.high = &memo_high;
    const int fits_search = maps + bytes <= ROOM;
    uint8_t *cache = detector_input_cache(&ctx, width, height, w, h);
    if (fits_search)
        assert(cache == search + maps && high == cache + bytes && memo_high == memo);
    else
        assert(cache == memo && memo_high == cache + bytes && high == search);
    assert(ctx.search.next == search && ctx.search.left == ROOM);
    assert(ctx.arena.next == memo && ctx.arena.left == 70 * 1024);
    /* A second temporary (e3) must not overlap the first, whether the
       input used the map-store tail or the memo tail. */
    const size_t e3_n = 44352;
    uint8_t *e3 = detector_temp(&ctx, width, height, e3_n, cache, bytes);
    assert(e3 == (fits_search ? memo : search + maps));
    assert(ctx.search.next == search && ctx.arena.next == memo);


    hw_rowsrc rows;
    assert(!hw_rowsrc_init(&rows, read_rows, &pw, pw, ph, band, (size_t)pw * 32));
    input_rows src = {0};
    src.w = w; src.h = h; src.width = width;
    src.ox = (width - w) / 2; src.oy = (height - h) / 2;
    src.cached = cache;
    assert(!hw_resample_stream_init(&src.rs, NULL, pw, ph, pw, w, h, 0, work, temp));
    src.rs.src = &rows;
    size_t count[256] = {0};
    requests = 0;
    for (int y = 0; y < h; y++) {
        assert(!hw_resample_stream_row(&src.rs, y, cache + (size_t)y * w));
        for (int x = 0; x < w; x++) count[cache[(size_t)y * w + x]]++;
    }
    assert(!rows.failed);
    src.fill = median_of_counts(count, (size_t)w * h);
    const int initial = requests;
    assert(initial >= ph);

    /* This is the real map-store allocation. It must end at/before the
       borrowed cache, leaving the populated input bytes untouched. */
    assert(hw_maps_new(&ctx.search, &ctx, height / 2, width / 2, HW_MAPS_CAPACITY(height / 2, width / 2)));
    assert(!fits_search || ctx.search.next <= cache);
    uint8_t saved[288 * 7], streamed[288 * 7];
    input_rows old = src;
    old.cached = NULL;
    for (int pass = 1; pass <= 2; pass++) {
        for (int y = 0; y < height; y += 7) {
            const int n = height - y < 7 ? height - y : 7;
            const int before = requests;
            assert(!input_row(&src, pass, y, n, saved));
            assert(requests == before);
            assert(!input_row(&old, pass, y, n, streamed));
            assert(!memcmp(saved, streamed, (size_t)width * n));
        }
    }
    assert(!rows.failed && requests > initial * 2);
    free(temp); free(work); free(band); free(memo); free(search);
}
int main(void)
{
    test(480, 360, 288, 224, 288, 216);
    test(360, 480, 224, 288, 216, 288);
    test(480, 180, 288, 224, 288, 108);
    return 0;
}
"""


def test_input_cache(tmp_path):
    generated = hw8_input_cache.generate(tmp_path / "hw_search.c")
    harness = tmp_path / "cache_test.c"
    harness.write_text(HARNESS)
    native = hw8_input_cache.SOURCE.parent
    exe = tmp_path / "cache_test"
    subprocess.run([
        "cc", "-O2", "-std=c99", "-ffp-contract=off", "-ffunction-sections", "-fdata-sections",
        "-DHW8_BENCH", "-DHW8_IN_PLACE", "-DHW_STREAM_INPUT", "-DHW_DETECTOR_ORIENT",
        "-DHW_LEAN_RESAMPLE", "-DHW_LEAN_SEARCH", "-DHW_LINK_Q", "-DHW_ROW_SOURCE",
        "-DHW_MAPS_VALUES=5120", "-DHW_BOX_CAPACITY=2048",
        "-I", str(generated.parent), "-I", str(native), str(harness),
        str(native / "handwriting.c"), str(native / "hw_maps.c"),
        "-Wl,--gc-sections", "-lm", "-o", str(exe),
    ], check=True)
    subprocess.run([str(exe)], check=True)
