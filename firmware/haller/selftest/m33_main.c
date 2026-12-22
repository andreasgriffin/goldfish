/*
 * Cortex-M33 build of the self test (selftest.h), run under QEMU (machine mps2-an505) with semihosting: the weights
 * in flash read in place, 120 KB of work in SRAM, the memory map of the RP2350 (lib/haller/native/int8/m33/link.ld).
 * Runs the board picture size and the engine's default size, each in one job and split in two jobs (second half
 * first), and prints the lines of the host build; run_qemu.sh compares them with expected.txt.
 */
#include <stdio.h>

#include "selftest.h"

extern const uint8_t hw8_weights[], hw8_weights_end[];
extern size_t m33_heap_peak, m33_heap_failed;
size_t m33_stack_used(void);

static void two_jobs(void *ctx, void (*job)(void *), void *arg0, void *arg1)
{
    (void)ctx;
    job(arg1);
    job(arg0);
}

static uint32_t work[120 * 1024 / 4];

int main(void)
{
    hw8_detector det;
    hw8_reader rdr;
    if (hw8_open(hw8_weights, (size_t)(hw8_weights_end - hw8_weights), &det, &rdr)) {
        printf("weights: invalid blob\n");
        return 3;
    }
    static const int sizes[2][2] = {{224, 288}, {384, 480}};
    for (int split = 0; split < 2; split++) {
        hw8_set_parallel(split ? two_jobs : NULL, NULL);
        for (int k = 0; k < 2; k++) {
            haller_selftest_result r;
            const int H = sizes[k][0], W = sizes[k][1];
            const int e = haller_selftest(&det, &rdr, H, W, work, sizeof work, NULL, &r);
            if (e) {
                printf("self test failed (%d)\n", e);
                return 4;
            }
            printf("%s\n", split ? "split" : "one job");
            printf("work %dx%d %u bytes\n", W, H, (unsigned)r.detector_work);
            /* newlib-nano's printf has no long long: each hash in two 32-bit halves */
            printf("detector %dx%d hash %08lx%08lx\n", W, H, (unsigned long)(r.detector_hash >> 32),
                   (unsigned long)(uint32_t)r.detector_hash);
            printf("detector+reader hash %08lx%08lx\n", (unsigned long)(r.hash >> 32), (unsigned long)(uint32_t)r.hash);
        }
    }
    printf("stack %u bytes, heap %u bytes\n", (unsigned)m33_stack_used(), (unsigned)(m33_heap_peak + m33_heap_failed));
    return 0;
}
