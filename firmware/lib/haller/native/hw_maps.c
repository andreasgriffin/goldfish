/* The output maps of the detector kept in the form the decoding reads, filled row by row (hw_maps_row) as the
 * detector produces them: bit masks, the probabilities and heights at the pixels the decoding reads, the link map.
 * The decoding gives the same results as on the whole float maps (same values, same order). */
#include "hw_read.h"

static int words_per_row(int mw) { return (mw + 31) / 32; }

/* the place of the link map: the map, or (HW_LINK_CODED) the larger of the map and its coded form, which is
   written over it after the decoding */
static size_t link_bytes(int mh, int mw)
{
    const size_t raw = (size_t)mh * mw * sizeof(hw_link_t);
#ifdef HW_LINK_CODED
    const size_t coded = HW_LINK_CODE_BYTES(mh, mw);
    return coded > raw ? coded : raw;
#else
    return raw;
#endif
}

size_t hw_maps_size(int mh, int mw, int capacity)
{
    const size_t wpr = (size_t)words_per_row(mw);
    size_t n = 0;
    n += (sizeof(hw_maps) + 7) & ~(size_t)7;
    n += ((size_t)HW_MS_MASKS * mh * wpr * sizeof(uint32_t) + 7) & ~(size_t)7;
    n += ((size_t)HW_MV_LISTS * mh * sizeof(int32_t) + 7) & ~(size_t)7;
    n += ((size_t)capacity * sizeof(float) + 7) & ~(size_t)7;
    n += (link_bytes(mh, mw) + 7) & ~(size_t)7;
    n += ((size_t)HW_DETECTOR_OUTPUTS * mw * sizeof(float) + 7) & ~(size_t)7;
    return n;
}

hw_maps *hw_maps_new(hw_arena *a, const hw_ctx *ctx, int mh, int mw, int capacity)
{
    const int wpr = words_per_row(mw);
    hw_maps *m = hw_take(a, sizeof(hw_maps));
    if (!m)
        return NULL;
    memset(m, 0, sizeof *m);
    m->mh = mh;
    m->mw = mw;
    m->wpr = wpr;
    for (int i = 0; i < 9; i++)
        m->channels[i] = ctx->e->channels[i];
    m->written = (float)ctx->s->written;
    m->small = (float)ctx->s->small_word_probability;
    m->mask = hw_take(a, (size_t)HW_MS_MASKS * mh * wpr * sizeof(uint32_t));
    m->start = hw_take(a, (size_t)HW_MV_LISTS * mh * sizeof(int32_t));
#ifdef HW_LEAN_SEARCH
    /* board: the values and the row last, so that hw_maps_done can give the row back and the values not written */
    m->link = hw_take(a, link_bytes(mh, mw));
    m->values = hw_take(a, (size_t)capacity * sizeof(float));
#else
    m->values = hw_take(a, (size_t)capacity * sizeof(float));
    m->link = hw_take(a, (size_t)mh * mw * sizeof(hw_link_t));
#endif
    m->row = hw_take(a, (size_t)HW_DETECTOR_OUTPUTS * mw * sizeof(float));
    if (a->failed)
        return NULL;
    memset(m->mask, 0, (size_t)HW_MS_MASKS * mh * wpr * sizeof(uint32_t));
    m->capacity = capacity;
#ifdef HW_LEAN_SEARCH
    for (int k = 0; k < HW_MS_MASKS; k++)
        m->slot[k] = (int8_t)k;
#endif
    return m;
}

#ifdef HW_LEAN_SEARCH
void hw_maps_done(hw_arena *a, hw_maps *m)
{
    if (m->rows != m->mh || m->overflow)
        return;
    hw_give_back(a, m->row, (size_t)HW_DETECTOR_OUTPUTS * m->mw * sizeof(float));
    if (a->next == (uint8_t *)m->row) {
        m->row = NULL;
        const size_t whole = ((size_t)m->capacity * sizeof(float) + 7) & ~(size_t)7;
        hw_shrink(a, m->values, whole, (size_t)m->used * sizeof(float));
        if (a->next == (uint8_t *)m->values + (((size_t)m->used * sizeof(float) + 7) & ~(size_t)7))
            m->capacity = m->used;
    }
}
#endif

static inline uint32_t *mask_row(const hw_maps *m, int k, int y)
{
#ifdef HW_LEAN_SEARCH
    return m->mask + ((size_t)m->slot[k] * m->mh + y) * m->wpr;
#else
    return m->mask + ((size_t)k * m->mh + y) * m->wpr;
#endif
}

#ifdef HW_LEAN_SEARCH
void hw_maps_keep_masks(hw_maps *m)
{
    static const int kept[2] = {HW_MS_CARD, HW_MS_WRITTEN};
    const size_t one = (size_t)m->mh * m->wpr;
    for (int i = 0; i < 2; i++)   /* slot i < kept[i]: the masks still to move are above */
        memmove(m->mask + i * one, m->mask + (size_t)m->slot[kept[i]] * one, one * sizeof(uint32_t));
    for (int k = 0; k < HW_MS_MASKS; k++)
        m->slot[k] = -1;
    m->slot[HW_MS_CARD] = 0;
    m->slot[HW_MS_WRITTEN] = 1;
    m->start = NULL;
    m->values = NULL;
    m->row = NULL;
}
#endif

int hw_maps_bit(const hw_maps *m, int k, int y, int x)
{
    return (int)((mask_row(m, k, y)[x >> 5] >> (x & 31)) & 1u);
}

/* number of set bits of row y of mask k before column x */
static int bits_before(const hw_maps *m, int k, int y, int x)
{
    const uint32_t *r = mask_row(m, k, y);
    int n = 0;
    for (int i = 0; i < (x >> 5); i++)
        n += __builtin_popcount(r[i]);
    if (x & 31)
        n += __builtin_popcount(r[x >> 5] & ((1u << (x & 31)) - 1u));
    return n;
}

/* the mask of each value list */
static int mask_of_list(int v)
{
    if (v == HW_MV_WORD) return HW_MS_WORD;
    if (v == HW_MV_NUMBER) return HW_MS_NUMBER;
    if (v == HW_MV_HEIGHT) return HW_MS_KEEP;
    return HW_MS_LINE + (v - HW_MV_LINE);
}

float hw_maps_value(const hw_maps *m, int v, int y, int x)
{
    return m->values[m->start[(size_t)v * m->mh + y] + bits_before(m, mask_of_list(v), y, x)];
}

/* the map of each value list of probabilities (-1: none) */
static int channel_of_list(const hw_maps *m, int v)
{
    if (v == HW_MV_WORD) return m->channels[HW_CH_WORD];
    if (v == HW_MV_NUMBER) return m->channels[HW_CH_NUMBER];
    return m->channels[HW_CH_FINGERPRINT + (v - HW_MV_LINE)];
}

/* the row y of all the maps is complete in m->row: masks, values, link */
static void finish_row(hw_maps *m, int y)
{
    const int w = m->mw;
    const int *ch = m->channels;
    float *r = m->row;
    /* masks of the maps > 0 */
    static const int mask_roles[4] = {HW_CH_WORD, HW_CH_NUMBER, HW_CH_CARD, HW_CH_CARD_KERNEL};
    for (int k = 0; k < 4 + HW_LINE_ROLES; k++) {
        const int c = k < 4 ? ch[mask_roles[k]] : ch[HW_CH_FINGERPRINT + (k - 4)];
        if (c < 0)
            continue;
        const float *v = r + (size_t)c * w;
        uint32_t *bits = mask_row(m, k < 4 ? k : HW_MS_LINE + (k - 4), y);
        for (int x = 0; x < w; x++)
            if (v[x] > 0)
                bits[x >> 5] |= 1u << (x & 31);
    }
    /* the link map */
    const float *link = r + (size_t)ch[HW_CH_LINK] * w;
    hw_link_t *lr = m->link + (size_t)y * w;
    for (int x = 0; x < w; x++)
        lr[x] = hw_link_store(link[x]);
    /* probabilities (the logits replaced by their sigmoid, as the decoding computes it on the whole map) */
    for (int v = HW_MV_WORD; v < HW_MV_HEIGHT; v++) {
        const int c = channel_of_list(m, v);
        if (c >= 0)
            hw_sigmoid_f(r + (size_t)c * w, (size_t)w, r + (size_t)c * w);
    }
    /* pixels whose word probability reaches `written` and `small_word_probability`; pixels whose height is kept */
    const float *pw = r + (size_t)ch[HW_CH_WORD] * w;
    uint32_t *written = mask_row(m, HW_MS_WRITTEN, y), *small = mask_row(m, HW_MS_SMALL, y);
    uint32_t *keep = mask_row(m, HW_MS_KEEP, y);
    for (int x = 0; x < w; x++) {
        const uint32_t bit = 1u << (x & 31);
        if (pw[x] >= m->written)
            written[x >> 5] |= bit;
        if (pw[x] >= m->small)
            small[x >> 5] |= bit;
    }
    for (int i = 0; i < m->wpr; i++) {
        uint32_t k = small[i] | mask_row(m, HW_MS_WORD, y)[i] | mask_row(m, HW_MS_NUMBER, y)[i];
        for (int l = 0; l < HW_LINE_ROLES; l++)
            k |= mask_row(m, HW_MS_LINE + l, y)[i];
        keep[i] = k;
    }
    /* the value lists of the row */
    for (int v = 0; v < HW_MV_LISTS; v++) {
        m->start[(size_t)v * m->mh + y] = m->used;
        const int k = mask_of_list(v);
        const int c = v == HW_MV_HEIGHT ? ch[HW_CH_HEIGHT] : channel_of_list(m, v);
        if (c < 0)
            continue;
        const float *src = r + (size_t)c * w;
        const uint32_t *bits = mask_row(m, k, y);
        for (int x = 0; x < w; x++)
            if ((bits[x >> 5] >> (x & 31)) & 1u) {
                if (m->used < m->capacity)
                    m->values[m->used] = src[x];
                else
                    m->overflow = 1;
                m->used++;
            }
    }
    if (m->used > m->peak)
        m->peak = m->used;
}

void hw_maps_row(void *maps, int row, int channel, const float *values)
{
    hw_maps *m = maps;
    if (row < 0 || row >= m->mh || channel < 0 || channel >= HW_DETECTOR_OUTPUTS)
        return;
    memcpy(m->row + (size_t)channel * m->mw, values, (size_t)m->mw * sizeof(float));
    if (channel == HW_DETECTOR_OUTPUTS - 1) {
        finish_row(m, row);
        m->rows = row + 1;
    }
}

/* ---------- connected components of a mask (8 neighbours), from its runs ---------- */

typedef struct {
    int32_t y, x0, x1;   /* row, first and last column */
} run;

static int32_t find(int32_t *parent, int32_t i)
{
    while (parent[i] != i) {
        parent[i] = parent[parent[i]];
        i = parent[i];
    }
    return i;
}

/* the components of mask k: runs in raster order, the component of each run (renumbered among the kept ones, -1
   for the others), the pixels of each kept component, all in scratch; the number of runs, -1 on failure */
typedef struct {
    run *runs;
    int32_t *label;   /* component of each run, then its kept number (or -1) */
    int32_t *size;    /* pixels of each kept component */
    int kept;
} comps;

static int components_of(const hw_maps *m, int k, int least, hw_arena *scratch, comps *c)
{
    const int h = m->mh, w = m->mw;
    /* runs in raster order */
    int nr = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if (hw_maps_bit(m, k, y, x) && (x == 0 || !hw_maps_bit(m, k, y, x - 1)))
                nr++;
    run *runs = hw_take(scratch, (size_t)(nr + 1) * sizeof(run));
    int32_t *parent = hw_take(scratch, (size_t)(nr + 1) * sizeof(int32_t));
    int32_t *row_first = hw_take(scratch, (size_t)(h + 1) * sizeof(int32_t));
    if (!runs || !parent || !row_first)
        return -1;
    nr = 0;
    for (int y = 0; y < h; y++) {
        row_first[y] = nr;
        for (int x = 0; x < w; x++)
            if (hw_maps_bit(m, k, y, x) && (x == 0 || !hw_maps_bit(m, k, y, x - 1))) {
                int e = x;
                while (e + 1 < w && hw_maps_bit(m, k, y, e + 1))
                    e++;
                runs[nr].y = y, runs[nr].x0 = x, runs[nr].x1 = e;
                parent[nr] = nr;
                nr++;
            }
    }
    row_first[h] = nr;
    /* union of the runs touching a run of the row above (8 neighbours: columns overlapping within one) */
    for (int y = 1; y < h; y++) {
        int q = row_first[y - 1];
        for (int i = row_first[y]; i < row_first[y + 1]; i++) {
            while (q < row_first[y] && runs[q].x1 < runs[i].x0 - 1)
                q++;
            for (int j = q; j < row_first[y] && runs[j].x0 <= runs[i].x1 + 1; j++) {
                const int32_t a = find(parent, i), b = find(parent, j);
                if (a != b)
                    parent[a > b ? a : b] = a < b ? a : b;
            }
        }
    }
    /* components numbered by their first run in raster order (the order of their first pixel); sizes */
    int32_t *label = hw_take(scratch, (size_t)(nr + 1) * sizeof(int32_t));
    int32_t *size = hw_take(scratch, (size_t)(nr + 1) * sizeof(int32_t));
    if (!label || !size)
        return -1;
    int count = 0;
    for (int i = 0; i < nr; i++) {
        const int32_t r = find(parent, i);
        if (r == i)
            label[i] = count, size[count++] = 0;
        label[i] = label[r];
        size[label[i]] += runs[i].x1 - runs[i].x0 + 1;
    }
    /* kept components (at least `least` pixels), renumbered in order */
    int32_t *kept = hw_take(scratch, (size_t)(count + 1) * sizeof(int32_t));
    if (!kept)
        return -1;
    int nk = 0;
    for (int i = 0; i < count; i++) {
        kept[i] = size[i] >= least ? nk : -1;
        if (kept[i] >= 0)
            size[nk++] = size[i];   /* nk <= i: the sizes of the kept ones moved down in order */
    }
    for (int i = 0; i < nr; i++)
        label[i] = kept[label[i]];
    c->runs = runs;
    c->label = label;
    c->size = size;
    c->kept = nk;
    return nr;
}

int hw_maps_components(const hw_maps *m, int k, int least, hw_arena *scratch, hw_arena *out_arena,
                       hw_px **pixels, int32_t **ends)
{
    comps c;
    const int nr = components_of(m, k, least, scratch, &c);
    if (nr < 0)
        return -1;
    const int nk = c.kept;
    /* their pixels one after the other in raster order */
    int32_t *at = hw_take(scratch, (size_t)(nk + 1) * sizeof(int32_t));
    if (!at)
        return -1;
    int total = 0;
    for (int i = 0; i < nk; i++)
        at[i] = total, total += c.size[i];
    hw_px *px = hw_take(out_arena, (size_t)(2 * total + 2) * sizeof(hw_px));
    int32_t *en = hw_take(out_arena, (size_t)(nk + 1) * sizeof(int32_t));
    if (!px || !en)
        return -1;
    for (int i = 0; i < nk; i++)
        en[i] = at[i] + c.size[i];
    for (int i = 0; i < nr; i++) {
        const int l = c.label[i];
        if (l < 0)
            continue;
        for (int x = c.runs[i].x0; x <= c.runs[i].x1; x++) {
            px[2 * (size_t)at[l]] = c.runs[i].y;
            px[2 * (size_t)at[l] + 1] = x;
            at[l]++;
        }
    }
    *pixels = px;
    *ends = en;
    return nk;
}

int hw_maps_component_runs(const hw_maps *m, int k, int least, hw_arena *scratch, hw_arena *out_arena, hw_run **runs,
                           int32_t **run_ends, int32_t **ends)
{
    comps c;
    const int nr = components_of(m, k, least, scratch, &c);
    if (nr < 0)
        return -1;
    const int nk = c.kept;
    /* runs of each kept component */
    int32_t *at = hw_take(scratch, (size_t)(nk + 1) * sizeof(int32_t));
    if (!at)
        return -1;
    memset(at, 0, (size_t)(nk + 1) * sizeof(int32_t));
    int total = 0;
    for (int i = 0; i < nr; i++)
        if (c.label[i] >= 0)
            at[c.label[i]]++, total++;
    hw_run *out = hw_take(out_arena, (size_t)(total + 1) * sizeof(hw_run));
    int32_t *re = hw_take(out_arena, (size_t)(nk + 1) * sizeof(int32_t));
    int32_t *en = hw_take(out_arena, (size_t)(nk + 1) * sizeof(int32_t));
    if (!out || !re || !en)
        return -1;
    int32_t r = 0, p = 0;
    for (int i = 0; i < nk; i++) {
        const int32_t n = at[i];
        at[i] = r;
        re[i] = r += n;
        en[i] = p += c.size[i];
    }
    for (int i = 0; i < nr; i++) {
        const int l = c.label[i];
        if (l < 0)
            continue;
        hw_run *o = &out[at[l]++];
        o->y = (int16_t)c.runs[i].y, o->x0 = (int16_t)c.runs[i].x0, o->x1 = (int16_t)c.runs[i].x1;
    }
    *runs = out;
    *run_ends = re;
    *ends = en;
    return nk;
}

/* ---------- the card kernels of a detection ---------- */

#ifdef HW_LEAN_SEARCH
int hw_card_label(const hw_det *d, int y, int x)
{
    for (int k = 0; k < d->cards; k++) {
        /* the last run of the card starting at or before (y, x) in raster order: runs in raster order, disjoint */
        int lo = k ? d->card_ends[k - 1] : 0, hi = d->card_ends[k] - 1, at = -1;
        while (lo <= hi) {
            const int mid = lo + (hi - lo) / 2;
            const hw_run *r = &d->card_runs[mid];
            if (r->y < y || (r->y == y && r->x0 <= x))
                at = mid, lo = mid + 1;
            else
                hi = mid - 1;
        }
        if (at >= 0 && d->card_runs[at].y == y && x <= d->card_runs[at].x1)
            return k + 1;
    }
    return 0;
}
#else
int hw_card_label(const hw_det *d, int y, int x)
{
    const intptr_t key = (intptr_t)y * d->mw + x;
    for (int k = 0; k < d->cards; k++) {
        int lo = k ? d->card_ends[k - 1] : 0, hi = d->card_ends[k] - 1;   /* pixels in raster order */
        while (lo <= hi) {
            const int mid = lo + (hi - lo) / 2;
            const intptr_t v = d->card_pixels[2 * (size_t)mid] * d->mw + d->card_pixels[2 * (size_t)mid + 1];
            if (v == key)
                return k + 1;
            if (v < key)
                lo = mid + 1;
            else
                hi = mid - 1;
        }
    }
    return 0;
}
#endif

/* a finite double within the range of int32 truncated toward zero; 0 with *ok = 0 beyond (or for a NaN) */
static int py_int(double v, int *ok)
{
    *ok = v > -2147483648.0 && v < 2147483648.0;
    return *ok ? (int)v : 0;
}

int hw_det_card_of(const hw_det *d, double x, double y, double shrink)
{
    const int h = d->mh, w = d->mw, count = d->cards;
    const double *centers = d->card_centers;
    for (int i = 0; i < count; i++) {
        const double cx = centers[2 * i] + 0.5, cy = centers[2 * i + 1] + 0.5;
        const double u = cx + shrink * (x - cx), v = cy + shrink * (y - cy);
        int ou, ov;
        const int iu = py_int(u, &ou), iv = py_int(v, &ov);
        if (ou && ov && 0 <= iv && iv < h && 0 <= iu && iu < w && hw_card_label(d, iv, iu) == i + 1)
            return i;
    }
    int ox, oy;
    const int ix = py_int(x, &ox), iy = py_int(y, &oy);
    if (count && ox && oy && 0 <= iy && iy < h && 0 <= ix && ix < w && hw_maps_bit(d->maps, HW_MS_CARD, iy, ix)) {
        int best = 0;
        double best_d = 0.0;
        for (int i = 0; i < count; i++) {
            const double dd = hw_hypot(x - centers[2 * i] - 0.5, y - centers[2 * i + 1] - 0.5);
            if (i == 0 || dd < best_d)
                best = i, best_d = dd;
        }
        return best;
    }
    return -1;
}
