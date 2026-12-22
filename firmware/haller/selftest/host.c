/*
 * Host build of the self test (selftest.h): prints the lines of the engine's hw8_selftest.
 *   selftest_host WEIGHTS.bin [height width [split]]
 * split: every split row runs as two jobs, one after the other, second half first (hw8_set_parallel); the hashes must
 * be those of the run without split.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "selftest.h"

static void two_jobs(void *ctx, void (*job)(void *), void *arg0, void *arg1)
{
    (void)ctx;
    job(arg1);
    job(arg0);
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return 2;
    const int H = argc > 3 ? atoi(argv[2]) : 384, W = argc > 3 ? atoi(argv[3]) : 480;
    if (argc > 4 && !strcmp(argv[4], "split"))
        hw8_set_parallel(two_jobs, NULL);
    FILE *f = fopen(argv[1], "rb");
    if (!f)
        return 2;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *blob = malloc((size_t)n);
    if (!blob || fread(blob, 1, (size_t)n, f) != (size_t)n)
        return 2;
    fclose(f);
    hw8_detector det;
    hw8_reader rdr;
    if (hw8_open(blob, (size_t)n, &det, &rdr))
        return 3;
    static uint32_t work[120 * 1024 / 4];
    haller_selftest_result r;
    const int e = haller_selftest(&det, &rdr, H, W, work, sizeof work, NULL, &r);
    if (e) {
        printf("self test failed (%d)\n", e);
        return 4;
    }
    printf("work %dx%d %zu bytes\n", W, H, r.detector_work);
    printf("detector %dx%d hash %016llx\n", W, H, (unsigned long long)r.detector_hash);
    printf("detector+reader hash %016llx\n", (unsigned long long)r.hash);
    return 0;
}
