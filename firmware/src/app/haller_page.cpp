#include "word_reader.h"

extern "C" void haller_parallel_bridge(void *ctx, void (*job)(void *), void *a, void *b) {
    (void)ctx;
    platform_parallel(job, a, b);
}
