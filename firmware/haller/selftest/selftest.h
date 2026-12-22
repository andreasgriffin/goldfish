/*
 * Self test of the int8 Haller-2 networks (lib/haller/native/int8/hw8.h), shared by the host, QEMU and board builds.
 * The detector reads a pseudo-random picture of height x width (two captures, the second moved by one pixel), row by
 * row from a callback that regenerates each row: nothing but the detector's own work area is held, as with a camera
 * delivering rows. Then the reader runs on 20 pseudo-random ink strips. Every output bit goes into an FNV-1a hash.
 * The pictures and strips are those of hw8_selftest.c in the engine, so the hashes are the same as its own.
 */
#ifndef HALLER_SELFTEST_H
#define HALLER_SELFTEST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {   /* also around hw8.h, which has no C++ guard of its own */
#endif

#include "hw8.h"

#define HALLER_SELFTEST_MAX_WIDTH 480
#define HALLER_SELFTEST_MAX_HEIGHT 384

typedef struct {
    size_t detector_work;     /* bytes of work the detector needed */
    uint64_t detector_hash;   /* hash after the detector */
    uint64_t hash;            /* hash after the detector and the 20 strips */
    int64_t detector_us;      /* times, when a clock is given (now_us), else 0 */
    int64_t reader_us;
} haller_selftest_result;

/* Runs the test with `work` (at least the detector's work size, and the reader's for strips up to 248 columns).
 * now_us may be NULL. Returns 0, or a negative HW8_ERR_* code (or -10 when the work area is too small). */
int haller_selftest(const hw8_detector *det, const hw8_reader *rdr, int height, int width, void *work,
                    size_t work_size, int64_t (*now_us)(void), haller_selftest_result *res);

#ifdef __cplusplus
}
#endif

#endif
