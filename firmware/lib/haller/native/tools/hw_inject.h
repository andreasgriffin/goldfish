/* hw_inject.h: the networks replaced by given outputs, for the fuzzing targets (tools/hw_inject.c). */
#ifndef HW_INJECT_H
#define HW_INJECT_H
#include "../hw_read.h"

int hw_inject_maps(hw_ctx *ctx, const float *maps);
int hw_inject_line(hw_ctx *ctx, const uint8_t *pixels, int w, int h, int ink_width, int frames, const float *log_probs);

#endif
