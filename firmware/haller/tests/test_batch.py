"""Test the actual generated 3.5-inch engine with the pinned release weights.

The two detector captures in selftest.c deliberately differ. Their hashes
must remain identical to the original engine; caching e3 across passes would
break that contract. Check that the fast path actually runs at 288x224 and
that the larger canvas and portable weights use the streaming fallback.
"""
import subprocess
from pathlib import Path

import pytest

import hw8_batch

SELFTEST = Path(__file__).resolve().parents[1] / "selftest"
EXPECTED = (SELFTEST / "expected.txt").read_text().splitlines()

HARNESS = r"""
#include <assert.h>
#include <pthread.h>
#include "hw8.h"
#define main original_main
#include "host.c"
#undef main

static unsigned e5_events, d_events[3];
static int minimum_work;
extern int __real_hw8_detector_run(const hw8_detector *, int, int, hw8_rows_fn, hw8_maps_fn, void *, void *, size_t);
int __wrap_hw8_detector_run(const hw8_detector *det, int h, int w, hw8_rows_fn rows,
                           hw8_maps_fn maps, void *ctx, void *work, size_t room)
{
    /* Exercise two real capacities rather than the self-test's large arena.
       Detect any write beyond the capacity passed to the optimized engine. */
    size_t cap = hw8_detector_work_size(det, h, w, NULL);
    if (!minimum_work && h == 224 && w == 288 && det->l[9].ww)
        cap = 75008;
    assert(room >= cap + 16);
    memset((uint8_t *)work + cap, 0xa5, 16);
    int rc = __real_hw8_detector_run(det, h, w, rows, maps, ctx, work, cap);
    for (int i = 0; i < 16; i++) assert(((uint8_t *)work)[cap+i] == 0xa5);
    return rc;
}
static void profile(void *ctx, int pass, int slot, int begin)
{
    (void)ctx;
    if (pass == 1 && slot == 4 && begin)
        e5_events++;
    if (pass == 2 && slot >= 9 && slot <= 11 && begin)
        d_events[slot - 9]++;
}
struct worker {
    void (*fn)(void *);
    void *arg;
};
static void *worker_entry(void *p)
{
    struct worker *w = p;
    w->fn(w->arg);
    return NULL;
}
static void threaded(void *ctx, void (*fn)(void *), void *a, void *b)
{
    (void)ctx;
    struct worker w = {fn, a};
    pthread_t t;
    if (pthread_create(&t, NULL, worker_entry, &w))
        abort();
    fn(b);
    if (pthread_join(t, NULL))
        abort();
}
int main(int argc, char **argv)
{
    hw8_set_profile(profile, NULL);
    minimum_work = argc > 4 && !strcmp(argv[4], "minimum");
    if (argc > 4 && !strcmp(argv[4], "threaded"))
        hw8_set_parallel(threaded, NULL);
    int rc = original_main(argc, argv);
    printf("pass 1 e5 jobs %u\n", e5_events);
    printf("pass 2 decoder strips %u/%u/%u\n", d_events[0], d_events[1], d_events[2]);
    return rc;
}
"""


@pytest.fixture(scope="module")
def binary(tmp_path_factory):
    tmp = tmp_path_factory.mktemp("batch")
    generated = hw8_batch.generate(tmp / "hw8.c")
    harness = tmp / "harness.c"
    harness.write_text(HARNESS)
    exe = tmp / "test_batch"
    subprocess.run([
        "cc", "-O2", "-ffp-contract=off", "-std=c99", "-Wall", "-Wextra", "-Werror",
        "-DHW8_GROUP=2", "-DHALLER_LAYER_PROFILE", "-pthread",
        "-I", str(SELFTEST), "-I", str(hw8_batch.SOURCE.parent),
        str(harness), str(SELFTEST / "selftest.c"), str(generated),
        "-Wl,--wrap=hw8_detector_run", "-o", str(exe),
    ], check=True)
    return exe


@pytest.mark.parametrize("height,width,offset,events,work", [
    (224, 288, 0, 1, 61216),
    (384, 480, 2, 24, 114736),
])
@pytest.mark.parametrize("mode", ["single", "split", "threaded", "minimum"])
def test_board_batch(binary, weights_dir, height, width, offset, events, work, mode):
    out = subprocess.check_output([
        str(binary), str(weights_dir / "haller-2-board.bin"), str(height), str(width), mode
    ], text=True).splitlines()
    assert [line for line in out if "hash" in line] == EXPECTED[offset:offset + 2]
    assert f"pass 1 e5 jobs {events}" in out
    assert f"work {width}x{height} {work} bytes" in out
    if height == 224:
        expected = "28/56/112" if mode == "minimum" else "28/28/56"
    else:
        expected = "48/96/192"
    assert f"pass 2 decoder strips {expected}" in out


def test_portable_fallback(binary, weights_dir):
    out = subprocess.check_output([
        str(binary), str(weights_dir / "haller-2-int8.bin"), "224", "288", "single"
    ], text=True).splitlines()
    assert [line for line in out if "hash" in line] == EXPECTED[:2]
    assert "pass 1 e5 jobs 14" in out
    assert "pass 2 decoder strips 28/56/112" in out
