/*
 * Test program of the int8 networks for a Cortex-M33 under QEMU (and the same program on a host, for the reference).
 * Reads a list of jobs (file "jobs.txt" in the working directory, one per line):
 *   det H W PICTURE.pgm [DX DY]   detector, two passes; the second capture moved by (DX, DY) pixels
 *   stu H W PICTURE.pgm           student detector (one pass), if the weights have one
 *   rdr W STRIP.raw               reader on an ink strip of 32 x W bytes
 * and prints, per job, an FNV-1a hash of every output bit. On the M33 the weights are in flash (weights.S) and every
 * buffer comes from a heap capped as on the board (link.ld); the heap peak, the stack used and any overflow are
 * printed at the end.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hw8.h"

#if defined(HW8_M33)
extern const uint8_t hw8_weights[], hw8_weights_end[];
extern size_t m33_heap_peak, m33_heap_failed;
size_t m33_stack_used(void);
size_t m33_heap_size(void);
#endif

static uint64_t hash;
static void mix(const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        hash = (hash ^ b[i]) * 1099511628211ull;
}

typedef struct {
    FILE *f;
    long data;           /* offset of the pixels in the PGM */
    int w, h, dx, dy;
    int mw;              /* columns of a row of maps */
    uint8_t *row;        /* one row of the file */
} cam;

/* picture rows read from the file when the detector asks for them (nothing held but one row) */
static int cam_rows(void *ctx, int pass, int y, int n, uint8_t *dst)
{
    cam *c = ctx;
    for (int k = 0; k < n; k++) {
        int ys = y + k - (pass == 2 ? c->dy : 0);
        ys = ys < 0 ? 0 : ys >= c->h ? c->h - 1 : ys;
        if (fseek(c->f, c->data + (long)ys * c->w, SEEK_SET) || fread(c->row, 1, (size_t)c->w, c->f) != (size_t)c->w)
            return 1;
        uint8_t *d = dst + (size_t)k * c->w;
        const int dx = pass == 2 ? c->dx : 0;
        for (int x = 0; x < c->w; x++) {
            int xs = x - dx;
            d[x] = c->row[xs < 0 ? 0 : xs >= c->w ? c->w - 1 : xs];
        }
    }
    return 0;
}

static void on_maps(void *ctx, int row, int channel, const float *v)
{
    (void)row, (void)channel;
    mix(v, sizeof(float) * (size_t)((const cam *)ctx)->mw);
}

static int open_pgm(cam *c, const char *path, int w, int h)
{
    c->f = fopen(path, "rb");
    if (!c->f)
        return 1;
    int pw, ph, mx;
    if (fscanf(c->f, "P5 %d %d %d", &pw, &ph, &mx) != 3 || pw != w || ph != h)
        return 1;
    fgetc(c->f);
    c->data = ftell(c->f);
    c->w = w, c->h = h;
    c->row = malloc((size_t)w);
    return c->row == NULL;
}

#ifdef HW8_M33_HALF
/* instruction count of one core of two: of the two jobs of each split row, run only job HW8_M33_HALF (0 or 1); the
 * other half of the outputs is not computed, so the hashes differ from the reference (counts only) */
static void one_half(void *ctx, void (*job)(void *), void *arg0, void *arg1)
{
    (void)ctx;
    job(HW8_M33_HALF ? arg1 : arg0);
}
#endif

int main(void)
{
#ifdef HW8_M33_HALF
    hw8_set_parallel(one_half, NULL);
#endif
    const uint8_t *blob;
    size_t size;
#if defined(HW8_M33)
    blob = hw8_weights;
    size = (size_t)(hw8_weights_end - hw8_weights);
#else
    FILE *wf = fopen("weights.bin", "rb");
    if (!wf)
        return 2;
    fseek(wf, 0, SEEK_END);
    size = (size_t)ftell(wf);
    fseek(wf, 0, SEEK_SET);
    uint8_t *b = malloc(size);
    if (!b || fread(b, 1, size, wf) != size)
        return 2;
    fclose(wf);
    blob = b;
#endif
    hw8_detector det;
    hw8_reader rdr;
    hw8_student stu;
    const int have_det = hw8_open(blob, size, &det, NULL) == HW8_OK;
    const int have_rdr = hw8_open(blob, size, NULL, &rdr) == HW8_OK;
    const int have_stu = hw8_open_student(blob, size, &stu) == HW8_OK;
    FILE *jobs = fopen("jobs.txt", "r");
    if (!jobs) {
        printf("no jobs.txt\n");
        return 2;
    }
    char kind[8], path[200];
    int failures = 0;
    while (fscanf(jobs, "%7s", kind) == 1) {
        hash = 1469598103934665603ull;
        int e = -9;
        if (!strcmp(kind, "det") || !strcmp(kind, "stu")) {
            int h, w, dx = 0, dy = 0;
            char line[64] = "";
            if (fscanf(jobs, "%d %d %199s", &h, &w, path) != 3)
                break;
            if (fgets(line, sizeof line, jobs))
                sscanf(line, "%d %d", &dx, &dy);
            cam c = {0};
            if (open_pgm(&c, path, w, h)) {
                printf("%s %s: cannot read\n", kind, path);
                failures++;
                continue;
            }
            c.dx = dx, c.dy = dy;
            const int is_det = kind[0] == 'd';
            size_t n = 0;
            if (is_det && have_det)
                n = hw8_detector_work_size(&det, h, w, NULL);
            else if (!is_det && have_stu)
                n = hw8_student_work_size(&stu, h, w, NULL);
            void *work = n ? malloc(n) : NULL;
            c.mw = is_det ? w / 2 : w / 4;
            if (work)
                e = is_det ? hw8_detector_run(&det, h, w, cam_rows, on_maps, &c, work, n)
                           : hw8_student_run(&stu, h, w, cam_rows, on_maps, &c, work, n);
            printf("%s %s %d %d: %s work %u hash %08lx%08lx\n", kind, path, dx, dy, e ? "FAILED" : "ok", (unsigned)n,
                   (unsigned long)(hash >> 32), (unsigned long)(hash & 0xffffffffu));
            free(work);
            free(c.row);
            fclose(c.f);
        } else if (!strcmp(kind, "rdr")) {
            int w;
            if (fscanf(jobs, "%d %199s", &w, path) != 2)
                break;
            uint8_t *strip = malloc((size_t)HW8_STRIP_HEIGHT * w);
            FILE *f = fopen(path, "rb");
            const size_t n = have_rdr ? hw8_reader_work_size(&rdr, w) : 0;
            static void *work;   /* one area for every strip, sized for the widest strip (256 columns) */
            if (!work && have_rdr)
                work = malloc(hw8_reader_work_size(&rdr, 256));
            float *out = malloc(sizeof(float) * (size_t)(have_rdr ? rdr.classes : 1) * hw8_reader_frames(w));
            if (strip && f && work && out && fread(strip, 1, (size_t)HW8_STRIP_HEIGHT * w, f) == (size_t)HW8_STRIP_HEIGHT * w) {
                const int T = hw8_reader_logits(&rdr, strip, w, work, n, out);
                e = T > 0 ? 0 : T;
                if (T > 0)
                    mix(out, sizeof(float) * (size_t)rdr.classes * T);
            }
            printf("rdr %s: %s work %u hash %08lx%08lx\n", path, e ? "FAILED" : "ok", (unsigned)n,
                   (unsigned long)(hash >> 32), (unsigned long)(hash & 0xffffffffu));
            if (f)
                fclose(f);
            free(strip), free(out);
        } else {
            break;
        }
        failures += e != 0;
    }
    fclose(jobs);
#if defined(HW8_M33)
    printf("memory: heap peak %u of %u, heap refused %u, stack used %u\n", (unsigned)m33_heap_peak,
           (unsigned)m33_heap_size(), (unsigned)m33_heap_failed, (unsigned)m33_stack_used());
#endif
    printf("failures %d\n", failures);
    return failures ? 1 : 0;
}
