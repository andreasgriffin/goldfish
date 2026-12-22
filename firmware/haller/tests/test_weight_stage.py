"""Every staged int8 block must reconstruct the pinned wide weights exactly."""
import subprocess

import hw8_batch

HARNESS = r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Include the actual generated implementation to exercise its private packer. */
#include "hw8.c"

static void check_layer(const hw8_layer *L, int ca, int cb)
{
    const int C = ca + cb, blk = wide_block_channels(C, L->O);
    assert(L->ww && L->w && C == L->C);
    for (int ob = 0; ob < L->O; ob += blk) {
        const int oe = ob + blk < L->O ? ob + blk : L->O;
        const size_t bytes = (size_t)(oe-ob)*9*C*2;
        const uint32_t *flash = L->ww + (size_t)ob*9*C/2;
        uint8_t *room = malloc(bytes+16);
        assert(room);
        memset(room, 0xa5, bytes+16);
        assert(stage_weights(L, ca, cb, ob, oe, room, bytes-1) == flash);
        for (size_t i=0; i<bytes+16; i++) assert(room[i] == 0xa5);
        assert(stage_weights(L, ca, cb, ob, oe, room, bytes) == (uint32_t *)room);
        assert(!memcmp(room, flash, bytes));
        for (size_t i=bytes; i<bytes+16; i++) assert(room[i] == 0xa5);
        free(room);
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f);
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    rewind(f);
    void *blob = malloc((size_t)n);
    assert(blob && n > 0 && fread(blob, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    hw8_detector d;
    hw8_reader r;
    assert(!hw8_open(blob, (size_t)n, &d, &r));
    for (int i = 1; i < HW8_DETECTOR_LAYERS; i++) {
        const int ca = d.channels[LAYERS[i].a];
        const int cb = LAYERS[i].b >= 0 ? d.channels[LAYERS[i].b] : 0;
        check_layer(&d.l[i], ca, cb);
    }
    check_layer(&r.l[2], r.c2, 0);
    check_layer(&r.l[3], r.c3, 0);
    free(blob);
    return 0;
}
"""


def test_staged_weights(tmp_path, weights_dir):
    generated = hw8_batch.generate(tmp_path / "hw8.c")
    harness = tmp_path / "stage_test.c"
    harness.write_text(HARNESS)
    exe = tmp_path / "stage_test"
    subprocess.run([
        "cc", "-O2", "-std=c99", "-ffp-contract=off", "-Wall", "-Wextra", "-Werror",
        "-DHW8_GROUP=2", "-I", str(generated.parent), "-I", str(hw8_batch.SOURCE.parent),
        str(harness), "-o", str(exe),
    ], check=True)
    subprocess.run([str(exe), str(weights_dir / "haller-2-board.bin")], check=True)
