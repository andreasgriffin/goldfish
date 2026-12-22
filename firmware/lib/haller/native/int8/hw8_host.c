/*
 * Host entry points of the int8 networks (tests and benches, never on a device): the two captures of the detector are
 * given as whole pictures, the maps are collected whole.
 */
#include "hw8.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const uint8_t *pic[2];
    int width;
    float *maps;
    int mw, mh;
} host_ctx;

static int host_rows(void *ctx, int pass, int y, int n, uint8_t *dst)
{
    const host_ctx *c = ctx;
    memcpy(dst, c->pic[pass - 1] + (size_t)y * c->width, (size_t)n * c->width);
    return 0;
}

static void host_maps(void *ctx, int row, int channel, const float *values)
{
    const host_ctx *c = ctx;
    memcpy(c->maps + ((size_t)channel * c->mh + row) * c->mw, values, sizeof(float) * c->mw);
}

/* Maps (11 x height/2 x width/2, channel-major) of a picture captured twice (second: NULL for the same picture).
 * sizes: optional. Returns HW8_OK or HW8_ERR_*. */
int hw8_host_detector(const void *blob, size_t size, int height, int width, const uint8_t *pic1,
                      const uint8_t *pic2, float *maps, hw8_det_sizes *sizes)
{
    hw8_detector det;
    int e = hw8_open(blob, size, &det, NULL);
    if (e)
        return e;
    hw8_det_sizes s;
    const size_t n = hw8_detector_work_size(&det, height, width, &s);
    if (!n)
        return HW8_ERR_SIZE;
    if (sizes)
        *sizes = s;
    if (!maps)
        return HW8_OK;
    void *work = malloc(n);
    if (!work)
        return HW8_ERR_SIZE;
    host_ctx c = {{pic1, pic2 ? pic2 : pic1}, width, maps, width / 2, height / 2};
    e = hw8_detector_run(&det, height, width, host_rows, host_maps, &c, work, n);
    free(work);
    return e;
}

/* Logits of the reader (classes x frames) of a strip of HW8_STRIP_HEIGHT x width; returns the frames or HW8_ERR_*.
 * work_bytes: optional, the work size. */
int hw8_host_reader(const void *blob, size_t size, const uint8_t *strip, int width, float *out, size_t *work_bytes)
{
    hw8_reader r;
    int e = hw8_open(blob, size, NULL, &r);
    if (e)
        return e;
    const size_t n = hw8_reader_work_size(&r, width);
    if (work_bytes)
        *work_bytes = n;
    if (!out)
        return r.classes;
    void *work = malloc(n);
    if (!work)
        return HW8_ERR_SIZE;
    e = hw8_reader_logits(&r, strip, width, work, n, out);
    free(work);
    return e;
}

static void host_student_maps(void *ctx, int row, int channel, const float *values)
{
    const host_ctx *c = ctx;
    memcpy(c->maps + ((size_t)channel * c->mh + row) * c->mw, values, sizeof(float) * c->mw);
}

/* Maps (11 x height/4 x width/4) of the student detector of a blob with S8.* entries; sizes optional. */
int hw8_host_student(const void *blob, size_t size, int height, int width, const uint8_t *pic, float *maps,
                     hw8_det_sizes *sizes)
{
    hw8_student st;
    int e = hw8_open_student(blob, size, &st);
    if (e)
        return e;
    hw8_det_sizes s;
    const size_t n = hw8_student_work_size(&st, height, width, &s);
    if (!n)
        return HW8_ERR_SIZE;
    if (sizes)
        *sizes = s;
    if (!maps)
        return HW8_OK;
    void *work = malloc(n);
    if (!work)
        return HW8_ERR_SIZE;
    host_ctx c = {{pic, pic}, width, maps, width / 4, height / 4};
    e = hw8_student_run(&st, height, width, host_rows, host_student_maps, &c, work, n);
    free(work);
    return e;
}
