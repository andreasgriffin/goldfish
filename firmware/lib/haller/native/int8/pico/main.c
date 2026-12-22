/*
 * RP2350 test program of the int8 networks (hw8.h): the detector on a 480 x 384 picture generated as hw8_selftest
 * does (two captures, the second moved by one pixel), then 20 ink strips; prints the same hashes as hw8_selftest on a
 * host, the work sizes and the time of each step. The picture is generated row by row when the detector asks for it:
 * nothing but the detector's own work area is held, as with a camera delivering rows. The test runs on one core, then
 * on both (hw8_set_parallel with the multicore FIFO): same hashes, two times.
 */
#include <stdio.h>
#include <string.h>

#include "hw8.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"
#include "pico/time.h"

extern const uint8_t hw8_weights[], hw8_weights_end[];

#define PW 480
#define PH 384
/* one work area, used by the detector then by the reader (about 85 KB for the widest strip of this test) */
static uint32_t work[120 * 1024 / 4];
#define det_work work
#define rdr_work work

static uint32_t state;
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

/* the picture of hw8_selftest, row y regenerated from the generator's state at the start of the row */
static uint32_t row_state[PH];
static void picture_row(int y, uint8_t *dst)
{
    uint32_t saved = state;
    state = row_state[y];
    for (int x = 0; x < PW; x++)
        dst[x] = (uint8_t)(next() % 7 == 0 ? 120 + next() % 136 : 30 + next() % 30);
    state = saved;
}

static int rows(void *ctx, int pass, int y, int n, uint8_t *dst)
{
    (void)ctx;
    for (int k = 0; k < n; k++) {
        uint8_t *r = dst + (size_t)k * PW;
        picture_row(y + k, r);
        if (pass == 2) {   /* second capture: moved by one pixel to the right */
            memmove(r + 1, r, PW - 1);
        }
    }
    return 0;
}

static void maps(void *ctx, int row, int channel, const float *v)
{
    (void)ctx, (void)row, (void)channel;
    mix(v, sizeof(float) * PW / 2);
}

/* core 1: runs the jobs given through the FIFO (function, argument), answers when each is done */
static void core1_main(void)
{
    for (;;) {
        void (*job)(void *) = (void (*)(void *))multicore_fifo_pop_blocking();
        void *arg = (void *)multicore_fifo_pop_blocking();
        job(arg);
        multicore_fifo_push_blocking(1);
    }
}

static void two_cores(void *ctx, void (*job)(void *), void *arg0, void *arg1)
{
    (void)ctx;
    multicore_fifo_push_blocking((uint32_t)job);
    multicore_fifo_push_blocking((uint32_t)arg1);
    job(arg0);
    (void)multicore_fifo_pop_blocking();
}

static hw8_detector det;
static hw8_reader rdr;
static int test(const char *label);

int main(void)
{
    stdio_init_all();
    sleep_ms(2000);
    if (hw8_open(hw8_weights, (size_t)(hw8_weights_end - hw8_weights), &det, &rdr)) {
        printf("weights: invalid blob\n");
        return 1;
    }
    multicore_launch_core1(core1_main);
    if (test("one core"))
        return 1;
    hw8_set_parallel(two_cores, NULL);
    if (test("two cores"))
        return 1;
    for (;;)
        sleep_ms(1000);
}

static int test(const char *label)
{
    hash = 1469598103934665603ull;
    printf("%s\n", label);
    /* generator states at the start of each row, as hw8_selftest draws the whole picture in order */
    state = 12345;
    for (int y = 0; y < PH; y++) {
        row_state[y] = state;
        for (int x = 0; x < PW; x++)
            if (next() % 7 == 0)
                next();
            else
                next();
    }
    const uint32_t after_picture = state;
    hw8_det_sizes s;
    const size_t ws = hw8_detector_work_size(&det, PH, PW, &s);
    if (ws > sizeof det_work) {
        printf("detector: work %u bytes, %u available\n", (unsigned)ws, (unsigned)sizeof det_work);
        return 1;
    }
    absolute_time_t t0 = get_absolute_time();
    if (hw8_detector_run(&det, PH, PW, rows, maps, NULL, det_work, sizeof det_work)) {
        printf("detector failed\n");
        return 1;
    }
    const int64_t det_us = absolute_time_diff_us(t0, get_absolute_time());
    printf("detector %dx%d work %u hash %016llx time %lld ms\n", PW, PH, (unsigned)ws, (unsigned long long)hash,
           (long long)(det_us / 1000));
    state = after_picture;
    int64_t rdr_us = 0;
    static uint8_t strip[HW8_STRIP_HEIGHT * 256];
    static float out[64 * 64];
    for (int k = 0; k < 20; k++) {
        const int width = 8 + (int)(next() % 240);
        for (int i = 0; i < HW8_STRIP_HEIGHT * width; i++)
            strip[i] = (uint8_t)(next() % 3 == 0 ? next() % 256 : next() % 40);
        t0 = get_absolute_time();
        const int T = hw8_reader_logits(&rdr, strip, width, rdr_work, sizeof rdr_work, out);
        rdr_us += absolute_time_diff_us(t0, get_absolute_time());
        if (T <= 0) {
            printf("reader failed (%d)\n", T);
            return 1;
        }
        mix(out, sizeof(float) * (size_t)rdr.classes * T);
    }
    printf("detector+reader hash %016llx reader time %lld ms (20 strips)\n", (unsigned long long)hash,
           (long long)(rdr_us / 1000));
    return 0;
}
