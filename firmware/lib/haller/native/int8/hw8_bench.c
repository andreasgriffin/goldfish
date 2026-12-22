/*
 * Bench build (make tools with -DHW8_BENCH and EXTRA_SOURCES="int8/hw8.c int8/hw8_bench.c"), also used by the
 * experimental device build (-DHW8_IN_PLACE: the microcontroller test program, not part of the SeedSigner
 * application): the engine's detector and reader replaced by the int8 networks of hw8.c, so that the whole reading
 * (harness, decoding, seed search, checks) runs on their outputs. HW8_SHIFT, HW8_STUDENT and HW8_HEIGHT_MUL are
 * bench only: an HW8_IN_PLACE build leaves them out.
 *   HW8_MODEL   path of the int8 weights blob (hw8_ref.py pack); unset: the engine's own networks, unless a blob was
 *               given in memory by hw8_bench_open (a device without files: both networks replaced, no other variable read)
 *   HW8_NETS    "det", "rdr" or "det,rdr" (default): the networks replaced
 *   HW8_SHIFT   "dx,dy": the second capture of the detector moved by (dx, dy) pixels against the first, borders
 *               repeated (simulates a page that moved between the two captures); default "0,0"; "rand:M": a shift
 *               drawn per picture (from its pixels) in [-M, M] on each axis; with any shift, the movement estimated
 *               from the two captures (hw8_motion.c) is printed on stderr: "MOTION dx dy estimated_dx estimated_dy"
 *   HW8_STUDENT path of an int8 student detector blob (hw8_ref.py pack-student, or widened): the detector replaced
 *               by the student, its quarter-resolution maps upsampled by 2 (hw8_upsample2)
 *   HW8_HEIGHT_MUL  factor of the student's height map (float32 product), applied before the engine's own height
 *               factor; default 1
 */
#include "hw8.h"
#include "hw8_bench.h"
#ifndef HW8_IN_PLACE
#include "hw8_motion.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int loaded, opened, use_det, use_rdr, shift_x, shift_y, shift_rand, use_student;
#ifdef HW8_IN_PLACE
/* a device build: no second capture is simulated, so no motion estimate (its state would take 8 KB of RAM) */
#define MOTION_ADD(pass, y, n, dst) ((void)0)
#define MOTION_INIT(height, width) ((void)0)
#define MOTION_SHIFT(ex, ey) (*(ex) = *(ey) = 0)
#else
static hw8_motion motion;
#define MOTION_ADD(pass, y, n, dst) hw8_motion_add(&motion, pass, y, n, dst)
#define MOTION_INIT(height, width) hw8_motion_init(&motion, height, width)
#define MOTION_SHIFT(ex, ey) hw8_motion_shift(&motion, 8, ex, ey)
#endif
#ifndef HW8_IN_PLACE   /* a device build has no student detector */
static hw8_student student;
#endif
static float height_mul = 1.0f;
static hw8_detector det;
static hw8_reader rdr;
static void *det_work;
static size_t det_work_size;

int hw8_bench_open(const void *blob, size_t size)
{
    if (hw8_open(blob, size, &det, &rdr))
        return -1;
    loaded = opened = use_det = use_rdr = 1;
    return 0;
}

static void load(void)
{
    if (loaded)
        return;
    loaded = 1;
#ifndef HW8_IN_PLACE
    const char *sp = getenv("HW8_STUDENT");
    if (sp && *sp) {
        FILE *g = fopen(sp, "rb");
        long m = 0;
        void *sb = NULL;
        if (g) {
            fseek(g, 0, SEEK_END);
            m = ftell(g);
            fseek(g, 0, SEEK_SET);
            sb = malloc((size_t)m);
            if (sb && fread(sb, 1, (size_t)m, g) != (size_t)m)
                sb = NULL;
            fclose(g);
        }
        if (!sb || hw8_open_student(sb, (size_t)m, &student)) {
            fprintf(stderr, "hw8_bench: %s is not a student blob\n", sp);
            exit(2);
        }
        use_student = 1;
        const char *hm = getenv("HW8_HEIGHT_MUL");
        if (hm && *hm)
            height_mul = (float)atof(hm);
    }
#endif
    const char *path = getenv("HW8_MODEL");
    if (!path || !*path)
        return;
    FILE *f = fopen(path, "rb");
    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *blob = malloc((size_t)n);   /* aligned for any type, as hw8_open needs */
    if (!blob || fread(blob, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        return;
    }
    fclose(f);
    if (hw8_open(blob, (size_t)n, &det, &rdr)) {
        fprintf(stderr, "hw8_bench: %s is not an int8 weights blob\n", path);
        exit(2);
    }
    opened = 1;
    const char *nets = getenv("HW8_NETS");
    use_det = !nets || strstr(nets, "det") != NULL;
    use_rdr = !nets || strstr(nets, "rdr") != NULL;
#ifndef HW8_IN_PLACE   /* a device build simulates no second capture */
    const char *s = getenv("HW8_SHIFT");
    if (s && sscanf(s, "rand:%d", &shift_rand) == 1)
        shift_x = shift_y = 0;
    else if (s && sscanf(s, "%d,%d", &shift_x, &shift_y) != 2)
        shift_x = shift_y = 0;
#endif
}

typedef struct {
    const uint8_t *img;
    int width, height, mw, mh;
    float *out;
} bench_ctx;

static int bench_rows(void *ctx, int pass, int y, int n, uint8_t *dst)
{
    const bench_ctx *c = ctx;
    for (int k = 0; k < n; k++) {
        if (pass == 1 || (!shift_x && !shift_y)) {
            memcpy(dst + (size_t)k * c->width, c->img + (size_t)(y + k) * c->width, (size_t)c->width);
            continue;
        }
        int ys = y + k - shift_y;
        ys = ys < 0 ? 0 : ys >= c->height ? c->height - 1 : ys;
        for (int x = 0; x < c->width; x++) {
            int xs = x - shift_x;
            xs = xs < 0 ? 0 : xs >= c->width ? c->width - 1 : xs;
            dst[(size_t)k * c->width + x] = c->img[(size_t)ys * c->width + xs];
        }
    }
    if (shift_x || shift_y || shift_rand)
        MOTION_ADD(pass, y, n, dst);
    return 0;
}

static void bench_maps(void *ctx, int row, int channel, const float *values)
{
    const bench_ctx *c = ctx;
    memcpy(c->out + ((size_t)channel * c->mh + row) * c->mw, values, sizeof(float) * (size_t)c->mw);
}

#ifndef HW8_IN_PLACE
/* the student's maps at a quarter of the input, upsampled into the engine's maps at half of it */
static int student_maps(const uint8_t *img, int height, int width, float *out)
{
    const size_t n = hw8_student_work_size(&student, height, width, NULL);
    const int qh = height / 4, qw = width / 4;
    float *quarter = malloc((size_t)HW8_DETECTOR_OUTPUTS * qh * qw * sizeof(float));
    void *work = malloc(n ? n : 1);
    bench_ctx c = {img, width, height, qw, qh, quarter};
    if (!n || !quarter || !work || hw8_student_run(&student, height, width, bench_rows, bench_maps, &c, work, n)) {
        fprintf(stderr, "hw8_bench: student failed\n");
        exit(2);
    }
    for (int o = 0; o < HW8_DETECTOR_OUTPUTS; o++)
        hw8_upsample2(quarter + (size_t)o * qh * qw, qh, qw, out + (size_t)o * (height / 2) * (width / 2));
    free(quarter);
    free(work);
    return 1;
}
#endif

int hw8_bench_height_mul(float *maps, int channel, size_t n)
{
    if (!use_student || height_mul == 1.0f)
        return 0;
    for (size_t i = 0; i < n; i++)
        maps[(size_t)channel * n + i] = maps[(size_t)channel * n + i] * height_mul;
    return 1;
}

size_t hw8_bench_detector_work(int height, int width)
{
    load();
#ifndef HW8_IN_PLACE
    if (use_student)
        return hw8_student_work_size(&student, height, width, NULL);
#endif
    return use_det ? hw8_detector_work_size(&det, height, width, NULL) : 0;
}

int hw8_bench_detector_maps(const uint8_t *img, int height, int width, float *out)
{
    load();
#ifndef HW8_IN_PLACE
    if (use_student)
        return student_maps(img, height, width, out);
#endif
    if (!use_det)
        return 0;
    const size_t n = hw8_detector_work_size(&det, height, width, NULL);
    if (!n)
        return 0;
    if (n > det_work_size) {
        free(det_work);
        det_work = malloc(n);
        det_work_size = det_work ? n : 0;
    }
    bench_ctx c = {img, width, height, width / 2, height / 2, out};
    const int sx = shift_x, sy = shift_y;
    if (shift_rand) {   /* a shift drawn from the pixels of the picture (FNV-1a), in [-M, M] on each axis */
        uint32_t h = 2166136261u;
        for (size_t i = 0; i < (size_t)width * height; i += 7)
            h = (h ^ img[i]) * 16777619u;
        shift_x = (int)(h % (uint32_t)(2 * shift_rand + 1)) - shift_rand;
        shift_y = (int)((h / 977u) % (uint32_t)(2 * shift_rand + 1)) - shift_rand;
    }
    if (shift_x || shift_y || shift_rand)
        MOTION_INIT(height, width);
    if (!det_work || hw8_detector_run(&det, height, width, bench_rows, bench_maps, &c, det_work, det_work_size)) {
        fprintf(stderr, "hw8_bench: detector failed\n");
        exit(2);
    }
    if (shift_x || shift_y || shift_rand) {
        int ex, ey;
        MOTION_SHIFT(&ex, &ey);
        fprintf(stderr, "MOTION %d %d %d %d\n", shift_x, shift_y, ex, ey);
    }
    if (shift_rand)
        shift_x = sx, shift_y = sy;
    return 1;
}

/* the same run with the rows of the picture given by a callback (board: the detector input made from the photo row
   by row); no second-capture shift on this path */
typedef struct {
    bench_ctx c;   /* first: bench_maps reads it */
    hw8_rows_fn rows;
    void *rows_ctx;
} rows_ctx;

static int forward_rows(void *ctx, int pass, int y, int n, uint8_t *dst)
{
    const rows_ctx *r = ctx;
    return r->rows(r->rows_ctx, pass, y, n, dst);
}

/* the rows and the maps of a device build, each callback with its own context (the run has one for both) */
typedef struct {
    hw8_rows_fn rows;
    void *rows_ctx;
    hw8_maps_fn maps;
    void *maps_ctx;
} device_ctx;

static int device_rows(void *ctx, int pass, int y, int n, uint8_t *dst)
{
    const device_ctx *c = ctx;
    return c->rows(c->rows_ctx, pass, y, n, dst);
}

static void device_maps(void *ctx, int row, int channel, const float *values)
{
    const device_ctx *c = ctx;
    c->maps(c->maps_ctx, row, channel, values);
}

int hw8_bench_detector_run_rows(hw8_rows_fn rows, void *ctx, int height, int width, hw8_maps_fn maps, void *mctx,
                                void *work, size_t work_size)
{
    load();
    if (use_student || !use_det)
        return 0;
    if (shift_x || shift_y || shift_rand)
        return -1;   /* no second-capture shift on this path */
    const size_t need = hw8_detector_work_size(&det, height, width, NULL);
    device_ctx c = {rows, ctx, maps, mctx};
    if (!need || !work || work_size < need
        || hw8_detector_run(&det, height, width, device_rows, device_maps, &c, work, work_size))
        return -1;
    return 1;
}

int hw8_bench_detector_maps_rows(hw8_rows_fn rows, void *ctx, int height, int width, float *out)
{
    load();
    if (use_student || !use_det)
        return 0;
    if (shift_x || shift_y || shift_rand) {
        fprintf(stderr, "hw8_bench: no second-capture shift with rows from a callback\n");
        exit(2);
    }
    const size_t n = hw8_detector_work_size(&det, height, width, NULL);
    if (!n)
        return 0;
    if (n > det_work_size) {
        free(det_work);
        det_work = malloc(n);
        det_work_size = det_work ? n : 0;
    }
    rows_ctx r = {{NULL, width, height, width / 2, height / 2, out}, rows, ctx};
    if (!det_work || hw8_detector_run(&det, height, width, forward_rows, bench_maps, &r, det_work, det_work_size)) {
        fprintf(stderr, "hw8_bench: detector failed\n");
        exit(2);
    }
    return 1;
}

size_t hw8_bench_reader_work(int width)
{
    load();
    return opened ? hw8_reader_work_size(&rdr, width) : 0;
}

int hw8_bench_reader_logits(const uint8_t *img, int width, float *out, void *work, size_t work_size)
{
    load();
    if (!use_rdr)
        return 0;
    if (work) {   /* the area the engine reserved for it */
        if (work_size < hw8_reader_work_size(&rdr, width))
            return -1;
        const int frames = hw8_reader_logits(&rdr, img, width, work, work_size, out);
        return frames > 0 ? frames : -1;
    }
    const size_t n = hw8_reader_work_size(&rdr, width);
    void *own = malloc(n);
    const int T = own ? hw8_reader_logits(&rdr, img, width, own, n, out) : HW8_ERR_SIZE;
    free(own);
    if (T <= 0) {
        fprintf(stderr, "hw8_bench: reader failed\n");
        exit(2);
    }
    return T;
}
