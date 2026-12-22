/*
 * Same-bits test across targets: runs the int8 detector and reader on pseudo-random pictures and strips (fixed
 * generator) and prints a hash of every output bit. The host build and a build for the device (or an emulator of its
 * instruction set) must print the same lines.
 *   hw8_selftest WEIGHTS.bin [height width [split]]
 * split: the rows are split between two jobs (hw8_set_parallel), run one after the other, second half first; the
 * hashes must be those of the run without split.
 */
#include "hw8.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t state = 12345;
static uint32_t next(void)
{
    state = state * 1664525u + 1013904223u;
    return state >> 8;
}

static uint64_t hash = 1469598103934665603ull;
static void mix(const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        hash = (hash ^ b[i]) * 1099511628211ull;
}

typedef struct { const uint8_t *pic[2]; int width; } ctx_t;
static int rows(void *ctx, int pass, int y, int n, uint8_t *dst)
{
    const ctx_t *c = ctx;
    memcpy(dst, c->pic[pass - 1] + (size_t)y * c->width, (size_t)n * c->width);
    return 0;
}
static void maps(void *ctx, int row, int channel, const float *v)
{
    (void)ctx, (void)row, (void)channel;
    mix(v, sizeof(float) * (size_t)((const ctx_t *)ctx)->width / 2);
}

static void two_jobs(void *ctx, void (*job)(void *), void *arg0, void *arg1)
{
    ++*(long *)ctx;
    job(arg1);
    job(arg0);
}

int main(int argc, char **argv)
{
    static long splits;
    if (argc > 4 && !strcmp(argv[4], "split"))
        hw8_set_parallel(two_jobs, &splits);
    if (argc < 2)
        return 2;
    const int H = argc > 3 ? atoi(argv[2]) : 384, W = argc > 3 ? atoi(argv[3]) : 480;
    FILE *f = fopen(argv[1], "rb");
    if (!f)
        return 2;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *blob = malloc((size_t)n);
    if (fread(blob, 1, (size_t)n, f) != (size_t)n)
        return 2;
    fclose(f);
    hw8_detector det;
    hw8_reader rdr;
    if (hw8_open(blob, (size_t)n, &det, &rdr))
        return 3;
    uint8_t *pic = malloc((size_t)H * W), *pic2 = malloc((size_t)H * W);
    for (int i = 0; i < H * W; i++)
        pic[i] = (uint8_t)(next() % 7 == 0 ? 120 + next() % 136 : 30 + next() % 30);
    for (int y = 0; y < H; y++)   /* second capture: moved by one pixel to the right */
        for (int x = 0; x < W; x++)
            pic2[y * W + x] = pic[y * W + (x > 0 ? x - 1 : 0)];
    hw8_det_sizes s;
    const size_t ws = hw8_detector_work_size(&det, H, W, &s);
    void *work = malloc(ws);
    ctx_t c = {{pic, pic2}, W};
    if (hw8_detector_run(&det, H, W, rows, maps, &c, work, ws))
        return 4;
    printf("detector %dx%d work %zu hash %016llx\n", W, H, ws, (unsigned long long)hash);
    for (int k = 0; k < 20; k++) {
        const int width = 8 + (int)(next() % 240);
        uint8_t *strip = malloc((size_t)HW8_STRIP_HEIGHT * width);
        for (int i = 0; i < HW8_STRIP_HEIGHT * width; i++)
            strip[i] = (uint8_t)(next() % 3 == 0 ? next() % 256 : next() % 40);
        const size_t rs = hw8_reader_work_size(&rdr, width);
        void *rw = malloc(rs);
        float *out = malloc(sizeof(float) * (size_t)rdr.classes * hw8_reader_frames(width));
        const int T = hw8_reader_logits(&rdr, strip, width, rw, rs, out);
        if (T <= 0)
            return 5;
        mix(out, sizeof(float) * (size_t)rdr.classes * T);
        free(strip), free(rw), free(out);
    }
    printf("detector+reader hash %016llx\n", (unsigned long long)hash);
    return 0;
}
