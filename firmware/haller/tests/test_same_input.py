"""Exact map equality for the explicitly same-photo e3 fast path.

The regular two-capture detector remains covered by test_batch.py's shifted
second capture. Here every float is compared against the ordinary API, not
against a new reference hash.
"""
import subprocess

import hw8_batch

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "hw8.h"

size_t hw8_detector_e3_size(const hw8_detector *, int, int);
int hw8_detector_run_same_input(const hw8_detector *, int, int, hw8_rows_fn, hw8_maps_fn,
                                void *, void *, size_t, void *, size_t);

static int height = 224, width = 288, compare;
static float *expected;
static unsigned events[2][HW8_PROFILE_SLOTS];
static void profile(void *ctx, int pass, int slot, int begin)
{
    (void)ctx;
    if (begin) events[pass - 1][slot]++;
}
static int stable_rows(void *ctx, int pass, int y, int n, uint8_t *out)
{
    (void)ctx; (void)pass;
    for (int r = 0; r < n; r++)
        for (int x = 0; x < width; x++)
            *out++ = (uint8_t)(x * 29u + (y+r) * 37u + (x^(y+r)) * 13u);
    return 0;
}
static void maps(void *ctx, int y, int c, const float *v)
{
    (void)ctx;
    float *p = expected + ((size_t)y * HW8_DETECTOR_OUTPUTS + c) * (width/2);
    if (compare) assert(!memcmp(p, v, (size_t)width/2 * sizeof(float)));
    else memcpy(p, v, (size_t)width/2 * sizeof(float));
}
typedef struct { void (*fn)(void *); void *arg; } thread_job;
static void *worker(void *p)
{
    thread_job *j = p;
    j->fn(j->arg);
    return NULL;
}
static void threaded(void *ctx, void (*fn)(void *), void *a, void *b)
{
    (void)ctx;
    thread_job j = {fn, a};
    pthread_t t;
    assert(!pthread_create(&t, NULL, worker, &j));
    fn(b);
    assert(!pthread_join(t, NULL));
}
static void test(const hw8_detector *d, size_t cap, int cache_ok, int threads)
{
    const size_t n = hw8_detector_e3_size(d, height, width);
    assert(n == 44352);
    uint8_t *cache = malloc(n + 16), *work = malloc(cap + 16);
    assert(cache && work);
    memset(cache+n, 0xaa, 16);
    memset(work+cap, 0x55, 16);
    hw8_set_parallel(threads ? threaded : NULL, NULL);
    hw8_set_profile(profile, NULL);
    memset(events, 0, sizeof events);
    compare = 1;
    assert(!hw8_detector_run_same_input(d, height, width, stable_rows, maps, NULL,
                                       work, cap, cache, cache_ok ? n : n-1));
    for (int i = 0; i < 16; i++) {
        assert(cache[n+i] == 0xaa);
        assert(work[cap+i] == 0x55);
    }
    if (cache_ok) {
        assert(!events[1][2]);
        assert(!events[1][HW8_PROFILE_E1_SKIP]);
        if (cap == 75008 && height == 224 && d->l[9].ww) {
            assert(events[1][9] == 14 && events[1][10] == 28 && events[1][11] == 56);
        }
    } else {
        assert(events[1][2] == (unsigned)height / 8 &&
               events[1][HW8_PROFILE_E1_SKIP] == (unsigned)height / 2);
    }
    free(work);
    free(cache);
}
int main(int argc, char **argv)
{
    assert(argc == 4);
    height = atoi(argv[2]); width = atoi(argv[3]);
    FILE *f = fopen(argv[1], "rb");
    assert(f);
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    assert(n > 0);
    rewind(f);
    void *blob = malloc((size_t)n);
    assert(blob && fread(blob, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    hw8_detector d;
    assert(!hw8_open(blob, (size_t)n, &d, NULL));
    const size_t cap = hw8_detector_work_size(&d, height, width, NULL);
    void *work = malloc(cap);
    expected = malloc((size_t)height/2 * (width/2) * HW8_DETECTOR_OUTPUTS * sizeof(float));
    assert(work && expected);
    assert(!hw8_detector_run(&d, height, width, stable_rows, maps, NULL, work, cap));
    free(work);
    test(&d, cap, 1, 0);
    test(&d, 75008, 1, 1);
    test(&d, cap, 0, 0);
    free(expected);
    free(blob);
    return 0;
}
"""


def test_same_input(tmp_path, weights_dir):
    generated = hw8_batch.generate(tmp_path / "hw8.c")
    harness = tmp_path / "same_input.c"
    harness.write_text(HARNESS)
    exe = tmp_path / "same_input"
    subprocess.run([
        "cc", "-O2", "-std=c99", "-ffp-contract=off", "-Wall", "-Wextra", "-Werror",
        "-DHW8_GROUP=2", "-DHALLER_LAYER_PROFILE", "-pthread",
        "-I", str(hw8_batch.SOURCE.parent), str(harness), str(generated), "-o", str(exe),
    ], check=True)
    for weights, h, w in (("haller-2-board.bin", "224", "288"),
                            ("haller-2-board.bin", "288", "224"),
                            ("haller-2-int8.bin", "224", "288")):
        subprocess.run([str(exe), str(weights_dir / weights), h, w], check=True)
