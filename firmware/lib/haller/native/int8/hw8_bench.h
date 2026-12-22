/* Bench build only: the engine's networks replaced by the int8 networks (hw8_bench.c). Each function returns 0 when
 * the replacement is off (the engine then runs its own network). */
#ifndef HW8_BENCH_H
#define HW8_BENCH_H
#include <stddef.h>
#include <stdint.h>
int hw8_bench_detector_maps(const uint8_t *img, int height, int width, float *out);
/* the same, the rows of the picture asked from rows(ctx, pass, y, n, dst) (the type of hw8_rows_fn) */
int hw8_bench_detector_maps_rows(int (*rows)(void *, int, int, int, uint8_t *), void *ctx, int height, int width,
                                 float *out);
/* a device build (HW8_IN_PLACE): the detector run in the work area reserved by the engine (`work_size` bytes, 4-byte
   aligned), each row of each map given to maps(mctx, row, channel, values) as it is computed (the type of
   hw8_maps_fn), so that no float map is kept. 1, 0 when the int8 detector is off, -1 when the area is too small or
   the run fails */
int hw8_bench_detector_run_rows(int (*rows)(void *, int, int, int, uint8_t *), void *ctx, int height, int width,
                                void (*maps)(void *, int, int, const float *), void *mctx, void *work,
                                size_t work_size);
/* the student's height map (map `channel` of n values) times HW8_HEIGHT_MUL; 0 when off */
int hw8_bench_height_mul(float *maps, int channel, size_t n);
/* bytes of work of the int8 detector (or student) for this input; 0 when off */
size_t hw8_bench_detector_work(int height, int width);
/* returns the frames (0 when off); `work`: the reader's work area given by the engine (`work_size` bytes, 4-byte
   aligned), or NULL for a buffer of the bench's own; -1 when the area given is too small or the run fails */
int hw8_bench_reader_logits(const uint8_t *img, int width, float *out, void *work, size_t work_size);
/* The int8 weights blob given in memory (flash on a microcontroller), read in place, in place of HW8_MODEL: both
   networks replaced. 0, or -1 if it is not an int8 weights blob. Call before the first reading. */
int hw8_bench_open(const void *blob, size_t size);
/* work of the int8 reader on a strip of `width` columns (0 without an int8 blob) */
size_t hw8_bench_reader_work(int width);
#endif
