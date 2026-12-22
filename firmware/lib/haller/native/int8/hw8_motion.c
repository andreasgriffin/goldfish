/* Movement of the page between the two captures (hw8_motion.h). */
#include "hw8_motion.h"

#include <string.h>

int hw8_motion_init(hw8_motion *m, int height, int width)
{
    if (height < 1 || width < 1 || height > HW8_MOTION_MAX_SIDE || width > HW8_MOTION_MAX_SIDE)
        return -1;
    memset(m, 0, sizeof *m);
    m->height = height;
    m->width = width;
    return 0;
}

void hw8_motion_add(hw8_motion *m, int pass, int y, int n, const uint8_t *rows)
{
    const int p = pass == 2;
    for (int k = 0; k < n; k++) {
        if (y + k < 0 || y + k >= m->height)
            continue;
        const uint8_t *r = rows + (size_t)k * m->width;
        int32_t sum = 0;
        for (int x = 0; x < m->width; x++) {
            sum += r[x];
            m->cols[p][x] += r[x];
        }
        m->rows[p][y + k] = sum;
    }
}

/* the shift d of b against a (b[i + d] ~ a[i]) within +-max minimizing the mean absolute difference over the
   overlap, the profiles first made zero-mean so that a change of exposure does not count; ties: the smallest |d| */
static int best_shift(const int32_t *a, const int32_t *b, int n, int max)
{
    int64_t ma = 0, mb = 0;
    for (int i = 0; i < n; i++)
        ma += a[i], mb += b[i];
    int best = 0;
    int64_t best_num = -1, best_den = 1;
    for (int t = 0; t <= 2 * max; t++) {
        const int d = (t + 1) / 2 * (t % 2 ? 1 : -1);   /* 0, 1, -1, 2, -2, ... */
        int64_t num = 0;
        int den = 0;
        for (int i = 0; i < n; i++) {
            const int j = i + d;
            if (j < 0 || j >= n)
                continue;
            const int64_t v = ((int64_t)a[i] * n - ma) - ((int64_t)b[j] * n - mb);
            num += v < 0 ? -v : v;
            den++;
        }
        if (den < n / 2)
            continue;
        /* num / den < best_num / best_den */
        if (best_num < 0 || num * best_den < best_num * den) {
            best_num = num;
            best_den = den;
            best = d;
        }
    }
    return best;
}

void hw8_motion_shift(const hw8_motion *m, int max, int *dx, int *dy)
{
    *dx = best_shift(m->cols[0], m->cols[1], m->width, max);
    *dy = best_shift(m->rows[0], m->rows[1], m->height, max);
}
