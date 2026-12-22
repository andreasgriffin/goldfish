#include "page_reader.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "seedqr.h"
#include "word_reader.h"

// ---------------------------------------------------------------- paper and ink
#define BLK 16
static const uint8_t *img;
static int W, H, gw, gh;
static uint8_t *bg;   // paper brightness per BLK x BLK block
static uint8_t *on_page;   // per block: 1 where the page is (not the desk or table around it)
static uint8_t *on_core;   // per block: 1 where the page is, without the block added round its edge
static int paper_ref;  // the picture's paper brightness: what "dark" and "much darker" are relative to

static void paper_levels() {
    uint16_t hist[256];
    for (int by = 0; by < gh; by++)
        for (int bx = 0; bx < gw; bx++) {
            memset(hist, 0, sizeof(hist));
            int n = 0;
            for (int y = by * BLK; y < (by + 1) * BLK && y < H; y++)
                for (int x = bx * BLK; x < (bx + 1) * BLK && x < W; x++) hist[img[y * W + x]]++, n++;
            int k = n * 9 / 10, v = 0;   // 90th percentile: paper, even where there's ink
            for (int seen = 0; v < 255 && (seen += hist[v]) <= k; v++) {}
            bg[by * gw + bx] = uint8_t(v);
        }
}

static inline int paper_at(int x, int y) {
    float fx = (x + 0.5f) / BLK - 0.5f, fy = (y + 0.5f) / BLK - 0.5f;
    int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
    float ax = fx - x0, ay = fy - y0;
    int x1 = x0 + 1, y1 = y0 + 1;
    x0 = x0 < 0 ? 0 : x0 >= gw ? gw - 1 : x0;
    x1 = x1 < 0 ? 0 : x1 >= gw ? gw - 1 : x1;
    y0 = y0 < 0 ? 0 : y0 >= gh ? gh - 1 : y0;
    y1 = y1 < 0 ? 0 : y1 >= gh ? gh - 1 : y1;
    float top = bg[y0 * gw + x0] * (1 - ax) + bg[y0 * gw + x1] * ax;
    float bot = bg[y1 * gw + x0] * (1 - ax) + bg[y1 * gw + x1] * ax;
    return int(top * (1 - ay) + bot * ay);
}

// The paper's brightness over the whole picture: the 75th percentile of the
// blocks' (most blocks are paper). The ink test is relative to it, so a dim
// picture (a dark room, the board's camera) works like a bright one.
static void paper_reference() {
    uint16_t hist[256] = {};
    for (int i = 0; i < gw * gh; i++) hist[bg[i]]++;
    int k = gw * gh * 3 / 4, v = 0;
    for (int seen = 0; v < 255 && (seen += hist[v]) <= k; v++) {}
    paper_ref = v;
}

// The page: the largest connected area of blocks about as bright as the paper
// (a desk's wood grain or a cloth around it would otherwise read as rows of
// ink), widened by one block so writing at its edge stays in. If that area is
// small (a page broken up by shadow), every paper-bright block counts.
static bool find_page() {
    int n = gw * gh;
    on_page = (uint8_t *)calloc(n, 1);
    on_core = (uint8_t *)calloc(n, 1);
    int16_t *queue = (int16_t *)malloc(sizeof(int16_t) * 2 * n);
    uint8_t *comp = (uint8_t *)calloc(n, 1);   // 0 unseen, 1 seen, 2 the best area so far
    if (!on_page || !on_core || !queue || !comp) { free(queue); free(comp); return false; }
    int bright_min = paper_ref * 7 / 10, best = 0, bright = 0;
    for (int i = 0; i < n; i++) bright += bg[i] >= bright_min;
    for (int start = 0; start < n; start++) {
        if (comp[start] || bg[start] < bright_min) continue;
        int head = 0, tail = 0, size = 0;
        queue[tail++] = int16_t(start % gw), queue[tail++] = int16_t(start / gw);
        comp[start] = 3;   // this area, while it's being filled
        while (head < tail) {
            int bx = queue[head++], by = queue[head++];
            size++;
            const int dx[4] = {1, -1, 0, 0}, dy[4] = {0, 0, 1, -1};
            for (int k = 0; k < 4; k++) {
                int nx = bx + dx[k], ny = by + dy[k];
                if (nx < 0 || ny < 0 || nx >= gw || ny >= gh) continue;
                int j = ny * gw + nx;
                if (comp[j] || bg[j] < bright_min) continue;
                comp[j] = 3;
                if (tail < 2 * n) queue[tail++] = int16_t(nx), queue[tail++] = int16_t(ny);
            }
        }
        for (int i = 0; i < n; i++)
            if (comp[i] == 3) comp[i] = size > best ? 2 : 1;
            else if (comp[i] == 2 && size > best) comp[i] = 1;
        if (size > best) best = size;
    }
    bool whole = best * 5 < bright;   // no single area: keep every bright block
    for (int i = 0; i < n; i++) on_core[i] = whole ? bg[i] >= bright_min : comp[i] == 2;
    for (int by = 0; by < gh; by++)
        for (int bx = 0; bx < gw; bx++) {
            bool in = false;
            for (int y = by - 1; y <= by + 1 && !in; y++)
                for (int x = bx - 1; x <= bx + 1 && !in; x++)
                    if (x >= 0 && y >= 0 && x < gw && y < gh)
                        in = whole ? bg[y * gw + x] >= bright_min : comp[y * gw + x] == 2;
            on_page[by * gw + bx] = in;
        }
    free(queue);
    secure_zero(comp, n);
    free(comp);
    return true;
}

// A block of the table round the page: not paper, and next to what isn't
// page (or the picture's border). A block of black writing, too dark to be
// paper, is page all round.
static bool table_block(int bx, int by) {
    if (bx < 0 || by < 0 || bx >= gw || by >= gh) return true;
    if (on_core[by * gw + bx]) return false;
    for (int y = by - 1; y <= by + 1; y++)
        for (int x = bx - 1; x <= bx + 1; x++)
            if (x < 0 || y < 0 || x >= gw || y >= gh || !on_page[y * gw + x]) return true;
    return false;
}

// How much darker than its paper ink must be, in 256ths of the paper's
// brightness, per block: a quarter of how dark the darkest strokes nearby
// (the block and the 8 around it) are, so pale pencil or a thin pen counts as
// ink even on a page with darker print. At most a fifth (51), never less than
// the paper's own noise, nor 12 (5%); a fifth where the strokes don't stand
// out from that noise.
static uint8_t *ink_frac;

static bool ink_contrast() {
    int n = gw * gh;
    uint8_t *strong = (uint8_t *)calloc(n, 1);
    ink_frac = (uint8_t *)malloc(n);
    if (!strong || !ink_frac) { free(strong); return false; }
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int b = (y / BLK) * gw + x / BLK;
            if (!on_page[b]) continue;
            int p = paper_at(x, y);
            if (p <= paper_ref * 3 / 10) continue;
            int c = (p - img[y * W + x]) * 256 / p;
            if (c > strong[b]) strong[b] = uint8_t(c > 255 ? 255 : c);
        }
    // the paper's own noise: the blocks with the least in them (the 10th
    // percentile), as a full page has writing in most of its blocks
    static uint16_t hist[256];   // not on the stack: the board's is small
    memset(hist, 0, sizeof(hist));
    int np = 0;
    for (int i = 0; i < n; i++) if (on_page[i]) hist[strong[i]]++, np++;
    int noise = 0;
    for (int seen = 0; noise < 255 && (seen += hist[noise]) <= np / 10; noise++) {}
    for (int by = 0; by < gh; by++)
        for (int bx = 0; bx < gw; bx++) {
            int m = 0;
            for (int y = by - 1; y <= by + 1; y++)
                for (int x = bx - 1; x <= bx + 1; x++)
                    if (x >= 0 && y >= 0 && x < gw && y < gh && strong[y * gw + x] > m) m = strong[y * gw + x];
            // strokes that don't stand out from the paper's noise keep the strict bar
            int f = m >= noise * 3 / 2 + 8 && m >= 24 ? m / 4 : 51;
            if (f < noise) f = noise;
            ink_frac[by * gw + bx] = uint8_t(f > 51 ? 51 : f < 12 ? 12 : f);
        }
    free(strong);
    return true;
}

// Ink: clearly darker than the paper around it (pencil included), where
// there is paper (not the desk around it). At ordinary light (paper about
// 200) and a dark pen that's paper above 60 and ink 40 below it.
static inline bool ink(int x, int y) {
    int b = (y / BLK) * gw + x / BLK;
    if (!on_page[b]) return false;
    int p = paper_at(x, y);
    int f = ink_frac[b];
    int d = p > paper_ref / 2 ? p * f / 256 : paper_ref * f / 512;
    return p > paper_ref * 3 / 10 && img[y * W + x] < p - d;
}

// ---------------------------------------------------------------- tilt
#define MAX_POINTS 8000

static float line_up_score(const int16_t *pts, int n, float a, int32_t *bins, int nb) {
    float c = cosf(a), s = sinf(a);
    memset(bins, 0, sizeof(int32_t) * nb);
    for (int i = 0; i < n; i++) {
        int b = int((-pts[2 * i] * s + pts[2 * i + 1] * c + W) / 2);
        if (b >= 0 && b < nb) bins[b]++;
    }
    float sc = 0;
    for (int i = 0; i < nb; i++) sc += (float)bins[i] * bins[i];
    return sc;
}

// The tilt (radians, within +-15 degrees) at which the ink's rows are sharpest.
static float find_tilt() {
    int total = 0;
    for (int y = 0; y < H; y += 2)
        for (int x = 0; x < W; x += 2) total += ink(x, y);
    if (total < 50) return 0;
    int stride = 2;
    while (total * 4 / (stride * stride) > MAX_POINTS) stride++;
    int16_t *pts = (int16_t *)malloc(sizeof(int16_t) * 2 * MAX_POINTS);
    int nb = (W + H) / 2 + 2;
    int32_t *bins = (int32_t *)malloc(sizeof(int32_t) * nb);
    float best_a = 0;
    if (pts && bins) {
        int n = 0;
        for (int y = 0; y < H; y += stride)
            for (int x = 0; x < W && n < MAX_POINTS; x += stride)
                if (ink(x, y)) { pts[2 * n] = int16_t(x); pts[2 * n + 1] = int16_t(y); n++; }
        float best = -1;
        for (float d = -15; d <= 15.01f; d += 0.5f) {
            float sc = line_up_score(pts, n, d * (float)M_PI / 180, bins, nb);
            if (sc > best) { best = sc; best_a = d; }
        }
        float coarse = best_a;
        for (float d = coarse - 0.5f; d <= coarse + 0.51f; d += 0.1f) {
            float sc = line_up_score(pts, n, d * (float)M_PI / 180, bins, nb);
            if (sc > best) { best = sc; best_a = d; }
        }
        secure_zero(pts, sizeof(int16_t) * 2 * MAX_POINTS);
    }
    free(pts);
    free(bins);
    return best_a * (float)M_PI / 180;
}

// ---------------------------------------------------------------- blobs and words
// Runs of ink along the map's rows, joined into blobs (letters, or letters
// that touch), then blobs into words.
#define MAX_LETTERS 3000
#define MAX_HS 1024
struct Run { int16_t u0, u1, v; int parent; };
struct Blob { int16_t u0, v0, u1, v1; int n; };
// All on the heap for one page_find, sized to what the page has (the board
// has about 120 KB to spare), wiped and freed after.
static Run *runs;
static Blob *blobs, *letters;
static int *lpar;
static int nruns, max_runs, max_letters;

static int find_run(int a) {
    while (runs[a].parent != a) a = runs[a].parent = runs[runs[a].parent].parent;
    return a;
}
static void join(int a, int b) {
    a = find_run(a); b = find_run(b);
    if (a < b) runs[b].parent = a;
    else if (b < a) runs[a].parent = b;
}
static int lfind(int a) {
    while (lpar[a] != a) a = lpar[a] = lpar[lpar[a]];
    return a;
}
static void lunite(int a, int b) {
    a = lfind(a); b = lfind(b);
    if (a < b) lpar[b] = a;
    else if (b < a) lpar[a] = b;
}

static int cmp_int(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
static int cmp_float(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

// Retained only as a diagnostic reference; live scans use Haller's detector/layout adapter.
bool page_find_legacy(const uint8_t *gray, int w, int h, Page *page) {
    memset(page, 0, sizeof(*page));
    img = gray; W = w; H = h;
    page->w = w; page->h = h;
    gw = (w + BLK - 1) / BLK; gh = (h + BLK - 1) / BLK;
    bg = (uint8_t *)malloc(gw * gh);
    if (!bg) return false;
    paper_levels();
    paper_reference();
    if (!find_page() || !ink_contrast()) {
        free(on_page); on_page = nullptr;
        free(on_core); on_core = nullptr;
        free(ink_frac); ink_frac = nullptr;
        secure_zero(bg, gw * gh); free(bg); bg = nullptr;
        return false;
    }

    float a = find_tilt(), c = cosf(a), s = sinf(a);
    page->cos_a = c; page->sin_a = s;
    // v (down the page along the tilt) and u (across) ranges of the image
    float vmin = fminf(fminf(0, -w * s), fminf(h * c, -w * s + h * c));
    float vmax = fmaxf(fmaxf(0, -w * s), fmaxf(h * c, -w * s + h * c));
    float umin = fminf(fminf(0, w * c), fminf(h * s, w * c + h * s));
    float umax = fmaxf(fmaxf(0, w * c), fmaxf(h * s, w * c + h * s));
    int nv = int(vmax - vmin) + 2, nu = int(umax - umin) + 2, stride = (nu + 7) / 8;
    uint8_t *map = (uint8_t *)calloc((size_t)stride * nv, 1);   // ink along the tilt, 1 bit per pixel
    bool ok = false;
    int letter_h = 0;   // the median letter height, once the letters are found
    nruns = max_runs = max_letters = 0;
    if (!map) goto done;
#define MAP_GET(u, v) ((map[(size_t)(v) * stride + ((u) >> 3)] >> ((u) & 7)) & 1)
#define MAP_CLR(u, v) (map[(size_t)(v) * stride + ((u) >> 3)] &= uint8_t(~(1 << ((u) & 7))))
    // Not in the block added round the page where that's on the table: its
    // paper level is the table's, and a darker band on the table isn't a word
    // (the tilt keeps it: a page's edges and their shadows run with the rows).
    for (int v = 0; v < nv; v++)
        for (int u = 0; u < nu; u++) {
            float fu = u + umin, fv = v + vmin;
            int x = int(fu * c - fv * s), y = int(fu * s + fv * c);
            if (x < 0 || x >= w || y < 0 || y >= h || !ink(x, y)) continue;
            if (table_block(x / BLK, y / BLK) && paper_at(x, y) < paper_ref / 2) continue;
            map[(size_t)v * stride + (u >> 3)] |= uint8_t(1 << (u & 7));
        }
    {
        // Lines are not words: erase runs of ink far longer than a letter.
        // Across: ruled lines (they'd join every row to the next). Down: a
        // notebook's margin, the paper's edge, a binding (they'd add ink to
        // every row). The strips come from the photo, lines and all, as in
        // training; this only decides where the words are.
        int lh = nu / 8 > 24 ? nu / 8 : 24, lv = nv / 6 > 40 ? nv / 6 : 40;
        for (int v = 0; v < nv; v++)
            for (int u = 0; u < nu;) {
                if (!MAP_GET(u, v)) { u++; continue; }
                int e = u;
                while (e < nu && MAP_GET(e, v)) e++;
                if (e - u >= lh) for (int k = u; k < e; k++) MAP_CLR(k, v);
                u = e;
            }
        for (int u = 0; u < nu; u++)
            for (int v = 0; v < nv;) {
                if (!MAP_GET(u, v)) { v++; continue; }
                int e = v;
                while (e < nv && MAP_GET(u, e)) e++;
                if (e - v >= lv) for (int k = v; k < e; k++) MAP_CLR(u, k);
                v = e;
            }
    }
    for (int v = 0; v < nv; v++)   // how many runs of ink there are, to allocate just those
        for (int u = 0; u < nu; u++)
            if (MAP_GET(u, v) && (u == 0 || !MAP_GET(u - 1, v))) max_runs++;
    if (!max_runs) goto done;
    runs = (Run *)malloc(sizeof(Run) * max_runs);
    blobs = (Blob *)malloc(sizeof(Blob) * max_runs);
    if (!runs || !blobs) goto done;
    {
        // Blobs of ink: runs along each map row, joined where they touch a
        // run on the row above (8-connected), with union-find.
        bool overflow = false;
        nruns = 0;
        int prev0 = 0, prev1 = 0;   // runs of the previous row: [prev0, prev1)
        for (int v = 0; v < nv && !overflow; v++) {
            int row0 = nruns;
            for (int u = 0; u < nu && !overflow;) {
                if (!MAP_GET(u, v)) { u++; continue; }
                int e = u;
                while (e < nu && MAP_GET(e, v)) e++;
                if (nruns == max_runs) { overflow = true; break; }
                Run &r = runs[nruns];
                r.u0 = int16_t(u); r.u1 = int16_t(e - 1); r.v = int16_t(v); r.parent = nruns;
                for (int k = prev0; k < prev1; k++)
                    if (runs[k].u0 <= e && runs[k].u1 >= u - 1) join(k, nruns);
                nruns++;
                u = e;
            }
            prev0 = row0; prev1 = nruns;
        }
        if (overflow || !nruns) goto done;
        // blob boxes, on the roots
        for (int i = 0; i < nruns; i++) {
            Run &r = runs[i];
            int root = find_run(i);
            Blob &b = blobs[root];
            if (root == i) b = {r.u0, r.v, r.u1, r.v, 0};
            if (r.u0 < b.u0) b.u0 = r.u0;
            if (r.u1 > b.u1) b.u1 = r.u1;
            if (r.v < b.v0) b.v0 = r.v;
            if (r.v > b.v1) b.v1 = r.v;
            b.n += r.u1 - r.u0 + 1;
        }
        // the letter height: median height of blobs that aren't specks, each
        // counted by its ink (up to 64 pixels). Camera grain on a blurry
        // still makes many small blobs; counted one each, they outnumbered
        // the letters and every real letter was then too tall to be one.
        // Height and ink are packed in one int, so sorting sorts by height.
        static int hs[MAX_HS];   // static: the board's stack is small
        auto median_height = [&]() {
            int nh = 0;
            long ink_total = 0;
            for (int i = 0; i < nruns && nh < MAX_HS; i++)
                if (find_run(i) == i && blobs[i].n >= 8 && blobs[i].v1 - blobs[i].v0 >= 3) {
                    int n = blobs[i].n < 64 ? blobs[i].n : 64;
                    hs[nh++] = (blobs[i].v1 - blobs[i].v0 + 1) << 8 | n;
                    ink_total += n;
                }
            if (!nh) return 0;
            qsort(hs, nh, sizeof(int), cmp_int);
            int k = 0;
            for (long seen = hs[0] & 255; k < nh - 1 && seen * 2 < ink_total; seen += hs[++k] & 255) {}
            return hs[k] >> 8;
        };
        int lh = median_height();
        if (!lh) goto done;
        {
            // Rows that touch: on a blurry still (dim light, a moving hand) a
            // letter can run into the one below it, and the two rows' words
            // then come out as one box over both, which can't be read. A blob
            // twice a letter tall that narrows to a thin neck at least most
            // of a letter from its top and bottom is cut there. One letter
            // reaching up and down ("g", "f") is rarely that tall, and a stroke
            // through it seldom that thin next to its others.
            // hs is free until the letter height is taken again: the first
            // 256 hold the blob's ink per map row, the next 64 its neighbours' heights.
            int *prof = hs, *nb = hs + 256;
            // three rows run together take two cuts, and a later pass sees
            // neighbours cut; a pass that cuts nothing ends it
            for (int pass = 0, cuts = 1; pass < 3 && cuts; pass++) {
                cuts = 0;
                for (int i = 0; i < nruns; i++) {
                    if (find_run(i) != i) continue;
                    Blob &b = blobs[i];
                    int bh = b.v1 - b.v0 + 1;
                    if (bh < 2 * lh || bh > 3 * lh || b.u1 - b.u0 + 1 > lh * 12 || bh > 256) continue;   // not a picture
                    memset(prof, 0, sizeof(int) * bh);
                    for (int r = i; r < nruns && runs[r].v <= b.v1; r++)
                        if (find_run(r) == i) prof[runs[r].v - b.v0] += runs[r].u1 - runs[r].u0 + 1;
                    int lo = lh * 7 / 10, cut = -1;
                    for (int v = lo; v < bh - lo; v++)
                        if (cut < 0 || prof[v] < prof[cut]) cut = v;
                    // thin: under a third of the blob's ink per row
                    if (cut < 0 || prof[cut] * 3 * bh >= b.n) continue;
                    // and twice as tall as the letters beside it, not only as the
                    // page's letter height: grain on a dark still makes that low,
                    // and every letter of an ordinary row is then twice as tall
                    int nn = 0;
                    for (int j = 0; j < nruns && nn < 64; j++) {
                        if (j == i || find_run(j) != j) continue;
                        const Blob &q = blobs[j];
                        if (q.n * 6 < b.n || q.v1 - q.v0 < 3) continue;   // grain
                        if (q.u1 < b.u0 - 6 * lh || q.u0 > b.u1 + 6 * lh || q.v1 < b.v0 || q.v0 > b.v1) continue;
                        nb[nn++] = q.v1 - q.v0 + 1;
                    }
                    if (nn < 2) continue;
                    for (int x = 1; x < nn; x++)   // insertion sort: a few
                        for (int y = x; y > 0 && nb[y - 1] > nb[y]; y--) { int t = nb[y]; nb[y] = nb[y - 1]; nb[y - 1] = t; }
                    if (bh * 10 < nb[nn / 2] * 17) continue;
                    // the rows below the neck become a blob of their own,
                    // rooted at its first run (union-find roots are the first);
                    // every run first points straight at its root, so moving
                    // one doesn't move those found through it
                    for (int r = i; r < nruns && runs[r].v <= b.v1; r++) runs[r].parent = find_run(r);
                    int below = -1;
                    for (int r = i; r < nruns && runs[r].v <= b.v1; r++) {
                        if (runs[r].parent != i) continue;
                        if (runs[r].v - b.v0 > cut) {
                            if (below < 0) below = r;
                            runs[r].parent = below;
                        } else {
                            runs[r].parent = i;
                        }
                    }
                    if (below < 0) continue;
                    Blob top = {b.u1, b.v0, b.u0, b.v0, 0}, bot = {b.u1, int16_t(b.v0 + cut + 1), b.u0, b.v1, 0};
                    for (int r = i; r < nruns && runs[r].v <= b.v1; r++) {
                        Blob *t = runs[r].parent == i && r != below ? &top : runs[r].parent == below ? &bot : nullptr;
                        if (!t) continue;
                        if (runs[r].u0 < t->u0) t->u0 = runs[r].u0;
                        if (runs[r].u1 > t->u1) t->u1 = runs[r].u1;
                        if (t == &top && runs[r].v > t->v1) t->v1 = runs[r].v;
                        t->n += runs[r].u1 - runs[r].u0 + 1;
                    }
                    blobs[i] = top;
                    blobs[below] = bot;
                    cuts++;
                }
            }
            int lh2 = median_height();
            if (lh2) lh = lh2;
        }
        letter_h = lh;
        // letters: not specks, not pictures
        auto is_letter = [&](int i) {
            if (find_run(i) != i) return false;
            const Blob &b = blobs[i];
            int bh = b.v1 - b.v0 + 1, bw = b.u1 - b.u0 + 1;
            return !(bh < lh * 3 / 10 || b.n < 6 || bh > lh * 3 || bw > lh * 12);
        };
        for (int i = 0; i < nruns && max_letters < MAX_LETTERS; i++) max_letters += is_letter(i);
        if (!max_letters) goto done;
        letters = (Blob *)malloc(sizeof(Blob) * max_letters);
        lpar = (int *)malloc(sizeof(int) * max_letters);
        if (!letters || !lpar) goto done;
        int nl = 0;
        for (int i = 0; i < nruns && nl < max_letters; i++)
            if (is_letter(i)) letters[nl++] = blobs[i];
        // words: letters that overlap vertically and sit closer than ~a letter apart
        for (int i = 0; i < nl; i++) lpar[i] = i;
        for (int i = 0; i < nl; i++)
            for (int j = 0; j < nl; j++) {
                if (i == j) continue;
                const Blob &p = letters[i], &q = letters[j];
                int gap = q.u0 - p.u1;
                if (gap < -lh || gap > lh * 6 / 10) continue;
                int ov = (p.v1 < q.v1 ? p.v1 : q.v1) - (p.v0 > q.v0 ? p.v0 : q.v0);
                int mh = (p.v1 - p.v0) < (q.v1 - q.v0) ? (p.v1 - p.v0) : (q.v1 - q.v0);
                if (ov * 5 >= mh * 2) lunite(i, j);
            }
        // Closer than 0.6 of a letter, not 0.9: columns written a word's gap
        // apart ("5. basic  9. gravity") stay apart. A letter that sits a
        // little further from the rest of its word would come off it, and
        // alone it's too small to be kept: a small piece within 0.9 of a letter
        // of the piece on its left is joined to it, unless something follows
        // it as closely (then it's a row number, in front of its word). Not
        // on a picture of noise (more letters than a few pages hold): each
        // such pair looks at every letter, too slow for that many.
        auto same_line = [&](const Blob &p, const Blob &q) {
            int ov = (p.v1 < q.v1 ? p.v1 : q.v1) - (p.v0 > q.v0 ? p.v0 : q.v0);
            int mh = (p.v1 - p.v0) < (q.v1 - q.v0) ? (p.v1 - p.v0) : (q.v1 - q.v0);
            return ov * 5 >= mh * 2;
        };
        for (int i = 0; i < nl && nl <= 600; i++)
            for (int j = 0; j < nl; j++) {
                const Blob &p = letters[i], &q = letters[j];
                int gap = q.u0 - p.u1;
                if (i == j || gap <= lh * 6 / 10 || gap > lh * 9 / 10 || !same_line(p, q)) continue;
                int s = lfind(j);
                if (lfind(i) == s) continue;
                int su0 = q.u0, su1 = q.u1;   // the piece on the right
                for (int k = 0; k < nl; k++)
                    if (lfind(k) == s) { su0 = letters[k].u0 < su0 ? letters[k].u0 : su0; su1 = letters[k].u1 > su1 ? letters[k].u1 : su1; }
                if (su1 - su0 >= lh) continue;   // a word of its own
                bool number = false;
                for (int k = 0; k < nl && !number; k++)
                    number = lfind(k) != s && letters[k].u0 > su1 && letters[k].u0 - su1 <= lh * 9 / 10 && same_line(q, letters[k]);
                if (!number) lunite(i, j);
            }
        // A letter next to the table round the page (see the corners, below),
        // or (frame) next to the picture's border; pad: how far round it to look.
        auto at_edge = [&](const Blob &q, bool frame, int pad) {
            const int dx[5] = {0, pad / 2, -pad / 2, 0, 0}, dy[5] = {0, 0, 0, pad / 2, -pad / 2};
            for (int k = 0; k < 4; k++) {
                float fu = (k & 1 ? q.u1 + pad : q.u0 - pad) + umin, fv = (k & 2 ? q.v1 + pad : q.v0 - pad) + vmin;
                int x = int(fu * c - fv * s), y = int(fu * s + fv * c);
                if (x < 0 || y < 0 || x >= W || y >= H) {
                    if (frame) return true;
                    continue;
                }
                int bx = x / BLK, by = y / BLK, b = by * gw + bx;
                if (table_block(bx, by) && bg[b] < paper_ref / 2) return true;   // a dark table, not a shadow on the paper
                // The table in a block the page's edge crosses (the block counts
                // as paper): dark here and all round, or past the border. Only at
                // the page's edge (a block next to the table, not just the picture's
                // border): inside the page, that's a black or marker stroke.
                bool rim = false;
                for (int j = by - 1; j <= by + 1 && !rim; j++)
                    for (int i = bx - 1; i <= bx + 1 && !rim; i++)
                        rim = i >= 0 && j >= 0 && i < gw && j < gh && table_block(i, j);
                bool dark = rim;
                for (int j = 0; j < 5 && dark; j++) {
                    int tx = x + dx[j], ty = y + dy[j];
                    dark = tx < 0 || ty < 0 || tx >= W || ty >= H || img[ty * W + tx] < paper_ref / 2;
                }
                if (dark) return true;
            }
            return false;
        };
        for (int i = 0; i < nl && page->n < PAGE_MAX_WORDS; i++) {
            if (lfind(i) != i) continue;
            Blob wb = letters[i];
            // on the table: closer than for the corners below, as a word near the
            // page's edge still has some paper round it, its edge has none
            bool inside = !at_edge(letters[i], true, BLK / 2), off_table = !at_edge(letters[i], false, BLK / 4);
            for (int j = 0; j < nl; j++)
                if (j != i && lfind(j) == i) {
                    const Blob &q = letters[j];
                    if (q.u0 < wb.u0) wb.u0 = q.u0;
                    if (q.u1 > wb.u1) wb.u1 = q.u1;
                    if (q.v0 < wb.v0) wb.v0 = q.v0;
                    if (q.v1 > wb.v1) wb.v1 = q.v1;
                    inside |= !at_edge(q, true, BLK / 2);
                    off_table |= !at_edge(q, false, BLK / 4);
                }
            // every letter next to the dark table: the page's edge or a shadow
            // along it (not straight along the rows, so not erased as a line)
            if (!off_table) continue;
            int ww = wb.u1 - wb.u0 + 1, wh = wb.v1 - wb.v0 + 1;
            if (ww < lh * 8 / 10 || wh < lh / 2) continue;   // a lone speck or dash
            PageWord &pw = page->words[page->n++];
            pw.u0 = wb.u0 + umin; pw.u1 = wb.u1 + 1 + umin;
            pw.u_text = pw.u0;
            pw.v0 = wb.v0 + vmin; pw.v1 = wb.v1 + 1 + vmin;
            pw.edge = !inside;
        }
        if (!page->n) goto done;

        // A row number written a little apart ("11.   MEDIA") would be a word
        // of its own that can't be read: join a short piece to the word just
        // after it on the same line (the reader expects numbers in front).
        for (int i = 0; i < page->n; i++) {
            PageWord &a = page->words[i];
            if (a.u1 - a.u0 > 2.5f * (a.v1 - a.v0)) continue;   // a word, not a number
            int best = -1;
            float best_gap = 0;
            for (int j = 0; j < page->n; j++) {
                const PageWord &b = page->words[j];
                if (j == i || b.u0 < a.u1) continue;
                float ov = fminf(a.v1, b.v1) - fmaxf(a.v0, b.v0);
                if (ov < 0.4f * fminf(a.v1 - a.v0, b.v1 - b.v0)) continue;
                float gap = b.u0 - a.u1;   // closer than the word is tall
                if (gap < b.v1 - b.v0 && (best < 0 || gap < best_gap)) { best_gap = gap; best = j; }
            }
            if (best < 0) continue;
            PageWord &b = page->words[best];
            b.u0 = a.u0;
            b.v0 = fminf(a.v0, b.v0);
            b.v1 = fmaxf(a.v1, b.v1);
            b.edge = b.edge && a.edge;
            page->words[i] = page->words[--page->n];
            i = -1;   // indexes moved: start over (a page has few words)
        }
    }

    {
        // a lone row number or a speck is narrower than any word. A short word
        // that reaches both up and down ("day") is tall for its width too, so
        // a piece wider than one and a half letters stays, marked unsure: on a
        // busy photo most such pieces are strays, which only the reader tells apart.
        // A short piece whose letters all touch the dark table round the page
        // is its corner: a card or page lying on a table, whose rounded corner
        // and shadow are darker than the paper next to them, and curved, so
        // not erased as a line. A word there is longer, or reaches further in.
        int k = 0;
        for (int i = 0; i < page->n; i++) {
            float ww = page->words[i].u1 - page->words[i].u0;
            if (page->words[i].edge && ww < 2.5f * (page->words[i].v1 - page->words[i].v0)) continue;
            bool wide = ww >= 1.2f * (page->words[i].v1 - page->words[i].v0);
            if (wide || ww >= 1.5f * letter_h) {
                page->words[i].unsure = !wide;
                page->words[k++] = page->words[i];
            }
        }
        page->n = k;
        if (!page->n) goto done;
    }
    {
        static float sz[PAGE_MAX_WORDS];   // not on the stack
        // the page's typical word: median height and width
        for (int i = 0; i < page->n; i++) sz[i] = page->words[i].v1 - page->words[i].v0;
        qsort(sz, page->n, sizeof(float), cmp_float);
        float mh = sz[page->n / 2];
        for (int i = 0; i < page->n; i++) sz[i] = page->words[i].u1 - page->words[i].u0;
        qsort(sz, page->n, sizeof(float), cmp_float);
        float mw = sz[page->n / 2];
        // a speck (a dot, the corner of a frame) is far smaller than the page's words both ways
        int k = 0;
        for (int i = 0; i < page->n; i++) {
            const PageWord &pw = page->words[i];
            if (!(pw.u1 - pw.u0 < 0.3f * mw && pw.v1 - pw.v0 < 0.7f * mh)) page->words[k++] = pw;
        }
        page->n = k;

        // Columns start where several words start: a backup's columns are
        // left-aligned, while a long word may reach under the next column, so
        // where words overlap says little. Left edges within 1.5 word heights
        // of each other make one start; a start needs a third as many words
        // as the busiest one (and at least 2), so a word broken in two doesn't
        // make a column of its piece.
        // Unsure pieces (mostly strays) and pieces on the page's edge don't
        // make columns; one left of them all is dropped.
        float *st = sz;   // sz is free again: the left edges go there
        static float cs[16], cr[16];   // column starts and their words' usual right edge
        int ns = 0;
        for (int i = 0; i < page->n; i++)
            if (!page->words[i].unsure && !page->words[i].edge) st[ns++] = page->words[i].u0;
        qsort(st, ns, sizeof(float), cmp_float);
        const float tol = 1.5f * mh;
        int busiest = 0;
        for (int i = 0; i < ns;) {
            int j = i + 1;
            while (j < ns && st[j] - st[j - 1] <= tol) j++;
            if (j - i > busiest) busiest = j - i;
            i = j;
        }
        int nc = 0;
        for (int i = 0; i < ns;) {
            int j = i + 1;
            while (j < ns && st[j] - st[j - 1] <= tol) j++;
            if (j - i >= 2 && 3 * (j - i) >= busiest && nc < 16) cs[nc++] = st[i];
            i = j;
        }
        // Two starts closer than a word is wide are one column: on a card with
        // printed row numbers a word starts at its number where the two touch
        // and at its first letter where they don't. Columns are a word apart.
        // A word's width here is the words' own, without the row numbers that
        // stand apart (narrower than two letters): on a list numbered to 24,
        // a third of the pieces are numbers, and they'd make it too short.
        int kc = 0, nw = 0;
        for (int i = 0; i < page->n; i++) {
            float ww = page->words[i].u1 - page->words[i].u0;
            if (ww >= 2 * mh) st[nw++] = ww;
        }
        qsort(st, nw, sizeof(float), cmp_float);
        const float word_w = nw ? st[nw / 2] : mw;
        for (int c = 0; c < nc; c++)
            if (!kc || cs[c] - cs[kc - 1] >= 0.6f * word_w) cs[kc++] = cs[c];
        nc = kc;
        // A start where only row numbers start ("10." to "24." printed apart
        // from their words, too far to be joined in front): every piece there
        // is narrower than two letters and has its word on the same row at the
        // next start. That's one column with its numbers, not two.
        for (int c = 0; c + 1 < nc; c++) {
            int pieces = 0, numbers = 0;
            for (int i = 0; i < page->n; i++) {
                const PageWord &a = page->words[i];
                if (a.unsure || a.edge || fabsf(a.u0 - cs[c]) > tol) continue;
                pieces++;
                if (a.u1 - a.u0 >= 2 * mh) continue;
                for (int j = 0; j < page->n; j++) {
                    const PageWord &b = page->words[j];
                    if (j == i || fabsf(b.u0 - cs[c + 1]) > tol || b.u0 < a.u1 || b.u0 - a.u1 > 2 * mh) continue;
                    if (fminf(a.v1, b.v1) - fmaxf(a.v0, b.v0) < 0.4f * fminf(a.v1 - a.v0, b.v1 - b.v0)) continue;
                    numbers++;
                    break;
                }
            }
            if (pieces >= 2 && numbers == pieces) {
                for (int k = c + 1; k + 1 < nc; k++) cs[k] = cs[k + 1];
                nc--;
            }
        }
        // where a column's words usually end: the median right edge of those
        // that start in it (not only at its start: with printed row numbers,
        // what starts exactly there may be mostly the short pieces)
        for (int c = 0; c < nc; c++) {
            int n = 0;
            for (int i = 0; i < page->n; i++) {
                const PageWord &pw = page->words[i];
                if (!pw.unsure && !pw.edge && pw.u0 >= cs[c] - tol && (c + 1 == nc || pw.u0 < cs[c + 1] - tol)) st[n++] = pw.u1;
            }
            qsort(st, n, sizeof(float), cmp_float);
            cr[c] = n ? st[n / 2] : cs[c];
        }
        // each word belongs to the last column starting at or before its
        // letters: a row number joined in front ("12. GRAPE", where the other
        // rows' numbers were too faint to find) can start it further left than
        // its column's tolerance, into the column before. Unless what was
        // joined in front starts a column itself: then it was a short word
        // ("SPIKE  SMOKE"), and the box is cut at the next column below. One
        // that starts further in, is centred past the column's words and
        // shares no row with them (a title over the list) isn't one of its rows: it
        // gets a column of its own, after the others, so it moves no word
        // out of its slot.
        int kept = 0;
        for (int i = 0; i < page->n; i++) {
            PageWord pw = page->words[i];
            if (nc && pw.u0 + tol < cs[0] && (pw.unsure || pw.edge)) continue;
            float u = pw.u_text;
            for (int c = 0; c < nc && u != pw.u0; c++)
                if (fabsf(pw.u0 - cs[c]) <= tol && cs[c] + tol < pw.u_text) u = pw.u0;
            pw.column = 0;
            for (int c = 0; c < nc; c++)
                if (cs[c] <= u + tol) pw.column = c;
            if (nc && pw.u0 > cs[pw.column] + tol && (pw.u0 + pw.u1) / 2 > cr[pw.column]) {
                // a word after its number ("22.  CERTAIN") shares a row with a piece at the start
                bool on_row = false;
                for (int j = 0; j < page->n && !on_row; j++) {
                    const PageWord &q = page->words[j];
                    on_row = j != i && q.u0 <= cs[pw.column] + tol && q.u0 >= cs[pw.column] - tol &&
                             fminf(q.v1, pw.v1) - fmaxf(q.v0, pw.v0) > 0.4f * fminf(q.v1 - q.v0, pw.v1 - pw.v0);
                }
                if (!on_row) { pw.column = nc + i; pw.apart = true; }
            }
            page->words[kept++] = pw;
        }
        page->n = kept;
        if (!page->n) goto done;
        // those set apart, in order top to bottom (not in the order their
        // letters happened to be grouped)
        for (int i = 0; i < page->n; i++) {
            PageWord &pw = page->words[i];
            if (pw.column < nc) continue;
            int rank = 0;
            for (int j = 0; j < page->n; j++) {
                const PageWord &q = page->words[j];
                rank += j != i && q.column >= nc && (q.v0 < pw.v0 || (q.v0 == pw.v0 && j < i));
            }
            pw.column = nc + PAGE_MAX_WORDS + rank;   // past every nc + i, so none is taken twice
        }
        for (int i = 0; i < page->n; i++)
            if (page->words[i].column >= nc + PAGE_MAX_WORDS) page->words[i].column -= PAGE_MAX_WORDS;
        // two words run together across a column's start ("MUFF FAUL" on a
        // narrow card): cut at the start
        for (int i = 0; i < page->n; i++) {
            PageWord &pw = page->words[i];
            int c = pw.column + 1;
            if (c >= nc || pw.u1 < cs[c] + mh || pw.u0 > cs[c] - mh || page->n >= PAGE_MAX_WORDS) continue;
            if (pw.u1 - pw.u0 < 1.6f * mw) continue;   // only a box as long as two words
            PageWord right = pw;
            right.u0 = cs[c];
            right.column = c;
            pw.u1 = cs[c] - 0.2f * mh;
            page->words[page->n++] = right;   // looked at again: it may cross the next start too
        }
        // one word per row of a column: pieces side by side in the same
        // column and row (a word broken into specks, a number apart) are one
        for (int i = 0; i < page->n; i++)
            for (int j = i + 1; j < page->n; j++) {
                PageWord &a = page->words[i], &b = page->words[j];
                if (a.column != b.column) continue;
                float ov = fminf(a.v1, b.v1) - fmaxf(a.v0, b.v0);
                if (ov < 0.4f * fminf(a.v1 - a.v0, b.v1 - b.v0)) continue;
                // close: pieces of one word, not two columns found as one
                if (fmaxf(a.u0, b.u0) - fminf(a.u1, b.u1) > 2 * mh) continue;
                if (fminf(a.u1 - a.u0, b.u1 - b.u0) > 0.6f * mw) continue;   // one of them is a fragment
                // the row's height is the longer piece's (the word's, not a tall "1" in front of it):
                // the strip is scaled to the box
                if (b.u1 - b.u0 > a.u1 - a.u0) { a.v0 = b.v0; a.v1 = b.v1; }
                a.u0 = fminf(a.u0, b.u0); a.u1 = fmaxf(a.u1, b.u1);
                a.unsure = a.unsure && b.unsure;
                a.edge = a.edge && b.edge;
                page->words[j] = page->words[--page->n];
                j = i;   // a has grown: look at the others again
            }
        // A piece above or below a word, within its width and touching it, is
        // part of it, not a row of its own: a sliver under half a word tall (a
        // descender, the tops of tall letters the threshold cut off), or a
        // word broken across (its lower half fainter) when the two together are
        // about a word tall. Two words of a column, however tight the rows,
        // are more: even two without tall letters ("cream" over "ocean") are
        // each over half a word tall, and their boxes don't overlap.
        for (int i = 0; i < page->n; i++)
            for (int j = 0; j < page->n; j++) {
                if (i == j) continue;
                PageWord &a = page->words[i], &b = page->words[j];
                float ah = a.v1 - a.v0, bh = b.v1 - b.v0;
                if (a.column != b.column || bh > ah) continue;
                if (fminf(a.u1, b.u1) - fmaxf(a.u0, b.u0) < 0.8f * (b.u1 - b.u0)) continue;
                if (fmaxf(a.v0, b.v0) - fminf(a.v1, b.v1) > 0.25f * mh) continue;
                float v0 = fminf(a.v0, b.v0), v1 = fmaxf(a.v1, b.v1);
                bool sliver = bh < 0.5f * mh;
                // boxes that overlap are one word's pieces up to 1.3 words; two words
                // without tall letters reach into each other's box no further than touching
                bool overlap = fminf(a.v1, b.v1) > fmaxf(a.v0, b.v0);
                if (!sliver && v1 - v0 > (overlap ? 1.3f : 1.1f) * fmaxf(mh, ah)) continue;
                if (!sliver) { a.v0 = v0; a.v1 = v1; a.u0 = fminf(a.u0, b.u0); a.u1 = fmaxf(a.u1, b.u1); }
                a.unsure = a.unsure && b.unsure;
                a.edge = a.edge && b.edge;
                page->words[j] = page->words[--page->n];
                i = -1;   // indexes moved: start over (a page has few words)
                break;
            }
        // A row above the list: the columns of a backup start on the same row
        // (1 and 7 side by side). A column's first piece that sits a row or so
        // above where every other column starts, with its second piece level
        // with them, is something written over the list (the fingerprint in a
        // card's boxes, "EF5F E801"): it's dropped, as is a piece beside it on
        // that row that's already off the columns, so it moves no word out of
        // its slot and its letters aren't offered as a word ("EF5F" as "effort").
        {
            float f[16], s2[16], stp[16];
            int cnt[16];
            for (int c = 0; c < nc; c++) {
                int n = 0;
                for (int i = 0; i < page->n; i++)
                    if (page->words[i].column == c && !page->words[i].unsure)
                        st[n++] = (page->words[i].v0 + page->words[i].v1) / 2;
                qsort(st, n, sizeof(float), cmp_float);
                cnt[c] = n;
                f[c] = n ? st[0] : 0;
                s2[c] = n > 1 ? st[1] : 0;
                stp[c] = n > 2 ? (st[n - 1] - st[1]) / (n - 2) : 0;
            }
            for (int c = 0; c < nc; c++) {
                if (cnt[c] < 4 || stp[c] <= 0) continue;
                float other = 1e9f;
                for (int d = 0; d < nc; d++)
                    if (d != c && cnt[d] >= 4) other = fminf(other, f[d]);
                if (other > 1e8f || f[c] > other - 0.6f * stp[c] || fabsf(s2[c] - other) > 0.35f * stp[c]) continue;
                for (int i = 0; i < page->n; i++) {
                    PageWord &pw = page->words[i];
                    if (pw.column != c || pw.unsure || (pw.v0 + pw.v1) / 2 != f[c]) continue;
                    // a row across the card has another piece beside it; a first word
                    // written a little high has nothing at its height
                    bool company = false;
                    for (int j = 0; j < page->n && !company; j++) {
                        const PageWord &q = page->words[j];
                        company = j != i && q.column != c &&
                                  fminf(q.v1, pw.v1) - fmaxf(q.v0, pw.v0) > 0.4f * fminf(q.v1 - q.v0, pw.v1 - pw.v0);
                    }
                    if (company) pw.column = -2;
                    break;
                }
            }
            // dropped, with what lies on its row beside it (the fingerprint's
            // other half): neither is a word of the list
            int kept3 = 0;
            for (int i = 0; i < page->n; i++) {
                const PageWord &pw = page->words[i];
                bool beside = false;
                for (int j = 0; j < page->n && !beside; j++) {
                    const PageWord &q = page->words[j];
                    beside = q.column == -2 && fminf(q.v1, pw.v1) - fmaxf(q.v0, pw.v0) > 0.4f * fminf(q.v1 - q.v0, pw.v1 - pw.v0) &&
                             pw.column >= nc;   // only pieces already off the columns (the title rule's)
                }
                if (pw.column != -2 && !beside) page->words[kept3++] = pw;
            }
            page->n = kept3;
            if (!page->n) goto done;
        }
        // reading order: column, then down the page
        for (int i = 1; i < page->n; i++)
            for (int j = i; j > 0; j--) {
                PageWord &p0 = page->words[j - 1], &p1 = page->words[j];
                bool before = p1.column < p0.column || (p1.column == p0.column && p1.v0 < p0.v0);
                if (!before) break;
                PageWord t2 = p0; p0 = p1; p1 = t2;
            }

        // per column, for the heading and the gaps below
        static float steps[PAGE_MAX_WORDS], hts[PAGE_MAX_WORDS], u0s[PAGE_MAX_WORDS];   // not on the stack

        // A heading: a column's first piece, small and about one and a half
        // rows above the list (a printed label like a card's "FINGERPRINT"),
        // or not lined up with the words below, further above than a row but
        // not far enough to be a missing word (a title, a fingerprint written
        // over the list). Only in columns of at least 4 words, whose spacing
        // is known.
        {
            int kept2 = 0;
            for (int i = 0; i < page->n;) {
                int j = i, cn = 0, first = -1, second = -1, prev = -1;
                while (j < page->n && page->words[j].column == page->words[i].column) j++;
                for (int k = i; k < j; k++) {
                    const PageWord &q = page->words[k];
                    if (q.unsure) continue;
                    hts[cn] = q.v1 - q.v0;
                    u0s[cn] = q.u0;
                    if (prev >= 0) steps[cn - 1] = (q.v0 + q.v1) / 2 - (page->words[prev].v0 + page->words[prev].v1) / 2;
                    if (first < 0) first = k; else if (second < 0) second = k;
                    prev = k;
                    cn++;
                }
                int drop = -1;
                if (cn >= 5) {   // the heading and at least 4 words
                    qsort(steps + 1, cn - 2, sizeof(float), cmp_float);   // the spacing without the heading's
                    qsort(hts, cn, sizeof(float), cmp_float);
                    qsort(u0s, cn, sizeof(float), cmp_float);
                    float step = steps[1 + (cn - 2) / 2], ht = hts[cn / 2], u0 = u0s[cn / 2];
                    const PageWord &f = page->words[first], &g = page->words[second];
                    float gap = (g.v0 + g.v1) / 2 - (f.v0 + f.v1) / 2;
                    bool small = f.v1 - f.v0 < 0.7f * ht, apart = fabsf(f.u0 - u0) > 2 * ht;
                    if ((small && gap >= 1.45f * step) || (apart && gap >= 1.25f * step && gap < 1.6f * step)) drop = first;
                }
                for (int k = i; k < j; k++)
                    if (k != drop) page->words[kept2++] = page->words[k];
                i = j;
            }
            page->n = kept2;
        }

        // Gaps: a column's words sit at a steady row spacing; a step of about
        // two (or three) rows is a word that wasn't found (too faint, or broken
        // into specks). Put a guessed word there, so it gets a picture and a
        // place in the list instead of every later word moving up one. Only in
        // columns of at least 4 words, and for at most 2 missing in a row.
        static PageWord out[PAGE_MAX_WORDS];
        int no = 0;
        // the longest column, and how far down its words go: a shorter column
        // ending higher up is missing its last words. Spacing, length and gaps
        // come from the sure words; an unsure piece where a word is missing is
        // the word there ("day"), so it's made sure instead of guessing one.
        int longest = 0;
        float bottom = 0;
        for (int i = 0; i < page->n;) {
            int j = i, cn = 0;
            while (j < page->n && page->words[j].column == page->words[i].column) j++;
            for (int k = i; k < j; k++)
                if (!page->words[k].unsure) { cn++; bottom = fmaxf(bottom, page->words[k].v1); }
            if (cn > longest) longest = cn;
            i = j;
        }
        for (int i = 0; i < page->n;) {
            int j = i;
            while (j < page->n && page->words[j].column == page->words[i].column) j++;
            int cn = 0, prev = -1;   // the column's sure words, the last one seen
            for (int k = i; k < j; k++) {
                const PageWord &q = page->words[k];
                if (q.unsure) continue;
                hts[cn] = q.v1 - q.v0;
                u0s[cn] = q.u0;
                if (prev >= 0) steps[cn - 1] = (q.v0 + q.v1) / 2 - (page->words[prev].v0 + page->words[prev].v1) / 2;
                prev = k;
                cn++;
            }
            float step = 0, ht = 0, u0 = 0;
            if (cn >= 4) {
                qsort(steps, cn - 1, sizeof(float), cmp_float);
                qsort(hts, cn, sizeof(float), cmp_float);
                qsort(u0s, cn, sizeof(float), cmp_float);
                step = steps[(cn - 1) / 2]; ht = hts[cn / 2]; u0 = u0s[cn / 2];
            }
            prev = -1;
            int between = 0;   // unsure pieces since the last sure word
            for (int k = i; k < j && no < PAGE_MAX_WORDS; k++) {
                if (page->words[k].unsure) {
                    between++;
                    out[no++] = page->words[k];
                    continue;
                }
                if (prev >= 0 && step > 0) {
                    const PageWord &a = page->words[prev], &b = page->words[k];
                    float gap = (b.v0 + b.v1) / 2 - (a.v0 + a.v1) / 2;
                    int missing = int(gap / step + 0.5f) - 1;
                    if (gap < 1.6f * step || missing > 2) missing = 0;
                    for (int m = 0; m < between && missing > 0; m++, missing--) out[no - between + m].unsure = false;
                    if (missing >= 1)
                        for (int m = 1; m <= missing && no < PAGE_MAX_WORDS; m++) {
                            PageWord g = {};
                            float vc = (a.v0 + a.v1) / 2 + gap * m / (missing + 1);
                            g.u0 = u0; g.u1 = fmaxf(a.u1, b.u1);
                            g.v0 = vc - ht / 2; g.v1 = vc + ht / 2;
                            g.column = a.column; g.guessed = true;
                            out[no++] = g;
                        }
                }
                if (no < PAGE_MAX_WORDS) out[no++] = page->words[k];
                prev = k;
                between = 0;
            }
            // the column's end: as long as the others, if there's room above their bottom
            PageWord last = page->words[prev];
            for (int m = 0; step > 0 && m < between && cn < longest; m++) {
                PageWord &q = out[no - between + m];
                if ((q.v0 + q.v1) / 2 > bottom + step / 4) break;
                q.unsure = false;
                last = q;
                cn++;
            }
            for (int m = 1; step > 0 && m <= longest - cn && m <= 2 && no < PAGE_MAX_WORDS; m++) {
                float vc = (last.v0 + last.v1) / 2 + step * m;
                if (vc > bottom + step / 4) break;
                PageWord g = {};
                g.u0 = u0; g.u1 = last.u1;
                g.v0 = vc - ht / 2; g.v1 = vc + ht / 2;
                g.column = last.column; g.guessed = true;
                out[no++] = g;
            }
            i = j;
        }
        memcpy(page->words, out, sizeof(PageWord) * no);
        page->n = no;
        secure_zero(out, sizeof(out));
    }
    ok = true;

done:
    if (runs) { secure_zero(runs, sizeof(Run) * max_runs); free(runs); }
    if (blobs) { secure_zero(blobs, sizeof(Blob) * max_runs); free(blobs); }
    if (letters) { secure_zero(letters, sizeof(Blob) * max_letters); free(letters); }
    free(lpar);
    runs = nullptr; blobs = letters = nullptr; lpar = nullptr;
    if (map) { secure_zero(map, (size_t)stride * nv); free(map); }
    if (bg) { secure_zero(bg, gw * gh); free(bg); bg = nullptr; }
    if (on_page) { free(on_page); on_page = nullptr; }
    if (on_core) { free(on_core); on_core = nullptr; }
    if (ink_frac) { free(ink_frac); ink_frac = nullptr; }
    return ok;
}

// ---------------------------------------------------------------- strips
// Where a word's strip comes from, in an image `zoom` times the size page_find saw.
struct StripGeom { float u0, v0, sx, scale; int sw, k; };
// Pixel counts by shade, for a strip's paper or a row's ink (static: little stack, and the board's RAM is short)
static uint16_t shade_hist[256];

static StripGeom strip_geom(const Page *page, int i, int zoom) {
    const PageWord &pw = page->words[i];
    StripGeom g;
    float hgt = (pw.v1 - pw.v0) * zoom;
    float sh = hgt / 0.65f;                       // strip height in image pixels
    g.v0 = (pw.v0 + pw.v1) * zoom / 2 - sh / 2;
    g.u0 = pw.u0 * zoom - 0.3f * hgt;
    float uw = (pw.u1 - pw.u0) * zoom + 0.6f * hgt;
    g.scale = sh / WR_H;
    g.sw = int(uw / g.scale + 0.5f);
    if (g.sw > WR_W) g.sw = WR_W;                 // squeeze a long row into the strip
    if (g.sw < 8) g.sw = 8;
    g.sx = uw / g.sw;
    g.k = int(ceilf(g.scale > g.sx ? g.scale : g.sx));   // samples per output pixel and axis
    if (g.k < 1) g.k = 1;
    if (g.k > 6) g.k = 6;
    return g;
}

void page_strip_rows(const Page *page, int i, int zoom, int margin, int *y0, int *y1) {
    StripGeom g = strip_geom(page, i, zoom);
    float c = page->cos_a, s = page->sin_a, lo = 1e9f, hi = -1e9f;
    for (int j = 0; j < 4; j++) {
        float u = g.u0 + (j & 1 ? g.sw * g.sx : 0), v = g.v0 + (j & 2 ? WR_H * g.scale : 0);
        float y = u * s + v * c;
        lo = fminf(lo, y);
        hi = fmaxf(hi, y);
    }
    lo -= margin;
    hi += margin;
    int h = page->h * zoom;
    *y0 = int(floorf(lo)) < 0 ? 0 : int(floorf(lo)) > h ? h : int(floorf(lo));
    *y1 = int(floorf(hi)) + 1 < *y0 ? *y0 : int(floorf(hi)) + 1 > h ? h : int(floorf(hi)) + 1;
}

int page_strip_band(const uint8_t *band, int y0, int rows, int zoom, int dx, int dy, const Page *page, int i,
                    uint8_t *strip) {
    StripGeom g = strip_geom(page, i, zoom);
    float c = page->cos_a, s = page->sin_a;
    int w = page->w * zoom, ylo = y0, yhi = y0 + rows - 1;
    if (yhi > page->h * zoom - 1) yhi = page->h * zoom - 1;
    const int k = g.k, sw = g.sw;
    memset(shade_hist, 0, sizeof(shade_hist));
    for (int oy = 0; oy < WR_H; oy++)
        for (int ox = 0; ox < sw; ox++) {
            int sum = 0;
            for (int j = 0; j < k; j++)
                for (int q = 0; q < k; q++) {
                    float u = g.u0 + (ox + (q + 0.5f) / k) * g.sx, v = g.v0 + (oy + (j + 0.5f) / k) * g.scale;
                    int x = int(u * c - v * s) + dx, y = int(u * s + v * c) + dy;
                    x = x < 0 ? 0 : x >= w ? w - 1 : x;
                    y = y < ylo ? ylo : y > yhi ? yhi : y;
                    sum += band[(y - y0) * w + x];
                }
            uint8_t v = uint8_t(sum / (k * k));
            strip[oy * WR_W + ox] = v;
            shade_hist[v]++;
        }
    // the rest of the strip: plain paper, the strip's median
    int n = WR_H * sw, seen = 0, med = 0;
    for (; med < 255 && (seen += shade_hist[med]) <= n / 2; med++) {}
    for (int oy = 0; oy < WR_H; oy++)
        for (int ox = sw; ox < WR_W; ox++) strip[oy * WR_W + ox] = uint8_t(med);
    secure_zero(shade_hist, sizeof(shade_hist));
    return sw;
}

void page_strip(const uint8_t *gray, const Page *page, int i, uint8_t *strip) {
    page_strip_band(gray, 0, page->h, 1, 0, 0, page, i, strip);
}

void page_band_shift(const uint8_t *ref, int rw, int rh, const uint8_t *band, int y0, int rows, int zoom,
                     const Page *page, int i, int *dx, int *dy) {
    *dx = *dy = 0;
    // the word's box in page_find's pixels, a little wider
    float xy[8], fx0 = 1e9f, fy0 = 1e9f, fx1 = -1e9f, fy1 = -1e9f;
    page_corners(page, i, xy);
    for (int k = 0; k < 4; k++) {
        fx0 = fminf(fx0, xy[2 * k]); fx1 = fmaxf(fx1, xy[2 * k]);
        fy0 = fminf(fy0, xy[2 * k + 1]); fy1 = fmaxf(fy1, xy[2 * k + 1]);
    }
    const int R = PAGE_SHIFT, pw = page->w, ph = page->h;
    int x0 = int(fx0) - 2, x1 = int(fx1) + 3, by0 = int(fy0) - 2, by1 = int(fy1) + 3;
    x0 = x0 < 0 ? 0 : x0; by0 = by0 < 0 ? 0 : by0;
    x1 = x1 > pw ? pw : x1; by1 = by1 > ph ? ph : by1;
    int bw = x1 - x0, bh = by1 - by0;
    if (bw < 4 || bh < 4) return;
    // the band around it, shrunk to page_find's size; -1 where the band has no rows
    int sw = bw + 2 * R, sh = bh + 2 * R;
    int16_t *small = (int16_t *)malloc(sizeof(int16_t) * sw * sh);
    if (!small) return;
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            int px = x0 - R + x, py = by0 - R + y, sum = 0;
            bool in = px >= 0 && px < pw && py * zoom >= y0 && (py + 1) * zoom <= y0 + rows;
            for (int j = 0; in && j < zoom; j++)
                for (int q = 0; q < zoom; q++) sum += band[(py * zoom + j - y0) * pw * zoom + px * zoom + q];
            small[y * sw + x] = in ? int16_t(sum / (zoom * zoom)) : -1;
        }
    // ref's mean over the box: brightness can differ between the two frames, so both sides lose their mean
    long rsum = 0;
    for (int y = by0; y < by1; y++)
        for (int x = x0; x < x1; x++) rsum += ref[(y * rh / ph) * rw + x * rw / pw];
    int rmean = int(rsum / (bw * bh));
    float best = 1e30f;
    for (int sy = -R; sy <= R; sy++)
        for (int sx = -R; sx <= R; sx++) {
            long bsum = 0;
            int n = 0;
            for (int y = 0; y < bh; y++)
                for (int x = 0; x < bw; x++) {
                    int v = small[(y + R + sy) * sw + x + R + sx];
                    if (v >= 0) bsum += v, n++;
                }
            if (n < bw * bh / 2) continue;
            int bmean = int(bsum / n);
            long sad = 0;
            for (int y = 0; y < bh; y++)
                for (int x = 0; x < bw; x++) {
                    int v = small[(y + R + sy) * sw + x + R + sx];
                    if (v < 0) continue;
                    int r = ref[((by0 + y) * rh / ph) * rw + (x0 + x) * rw / pw] - rmean;
                    sad += abs(r - (v - bmean));
                }
            // per pixel, and a nudge toward no shift where a plain patch matches anywhere
            float score = float(sad) / n + 0.02f * (sx * sx + sy * sy);
            if (score < best) { best = score; *dx = sx * zoom; *dy = sy * zoom; }
        }
    secure_zero(small, sizeof(int16_t) * sw * sh);
    free(small);
}

// The preview misses a word's faint or thin letters (most often at its ends:
// the box stops short, or one word is two pieces). Along the word's row in the
// sharper band, ink within a row height of the box widens it, but not on a
// side where that ink runs on into the next piece of the row: two pieces of
// one word, or a row number found apart from its word, are left as they are
// (widened, both pieces of a word read as it, and a number reads as a word).
void page_band_refine(const uint8_t *band, int y0, int rows, int zoom, int dx, int dy, Page *page, int i) {
    PageWord &pw = page->words[i];
    if (pw.guessed) return;
    const float c = page->cos_a, s = page->sin_a;
    const int w = page->w * zoom;
    const float U0 = pw.u0 * zoom, V0 = pw.v0 * zoom, h = (pw.v1 - pw.v0) * zoom, ext = 3 * h;
    const int nu = int((pw.u1 - pw.u0) * zoom + 2 * ext) + 1, nv = int(h) + 1;
    if (h < 2 || nv > 64) return;   // a row up to 64 pixels high: one bit each below
    // the band's pixel at (b, a) of the row's window, -1 outside the band
    auto px = [&](int b, int a) -> int {
        float u = U0 - ext + b, v = V0 + a;
        int x = int(u * c - v * s) + dx, y = int(u * s + v * c) + dy;
        return x < 0 || x >= w || y < y0 || y >= y0 + rows ? -1 : band[(y - y0) * w + x];
    };
    // ink: well under the window's paper (its median), by a share of the way to its darkest strokes
    memset(shade_hist, 0, sizeof(shade_hist));
    int n = 0;
    for (int b = 0; b < nu; b++)
        for (int a = 0; a < nv; a++) {
            int p = px(b, a);
            if (p >= 0) shade_hist[p]++, n++;
        }
    int seen = 0, med = 0, dark = 0;
    for (; med < 255 && (seen += shade_hist[med]) <= n / 2; med++) {}
    for (seen = 0; dark < 255 && (seen += shade_hist[dark]) <= n / 50; dark++) {}
    secure_zero(shade_hist, sizeof(shade_hist));
    if (!n) return;
    int thr = med - (med - dark) * 3 / 10;
    if (thr > med - 10) thr = med - 10;
    // rows of the window that are mostly ink are a ruled line, not letters
    uint64_t line = 0;
    for (int a = 0; a < nv; a++) {
        int k = 0;
        for (int b = 0; b < nu; b++) { int p = px(b, a); k += p >= 0 && p < thr; }
        if (k * 2 > nu) line |= 1ull << a;
    }
    // a letter's stroke: ink down a quarter of the row, not a speck of grain
    // or a line across (a ruled line a little off the tilt, a dark band of
    // the sensor's), which would run the word on to the picture's edge
    const int stroke = nv / 4 > 2 ? nv / 4 : 2;
    auto inked = [&](int b) {
        int run = 0;
        for (int a = 0; a < nv; a++) {
            int p = px(b, a);
            run = !(line >> a & 1) && p >= 0 && p < thr ? run + 1 : 0;
            if (run >= stroke) return true;
        }
        return false;
    };
    const int b0 = int(ext), b1 = int(ext + (pw.u1 - pw.u0) * zoom), gap = int(h);
    int last = b1, first = b0;
    for (int b = b1; b < nu && b - last <= gap; b++) if (inked(b)) last = b;
    for (int b = b0; b >= 0 && first - b <= gap; b--) if (inked(b)) first = b;
    float u1 = (U0 - ext + last + 1) / zoom, u0 = (U0 - ext + first) / zoom;
    const bool small = pw.u1 - pw.u0 < 2 * (pw.v1 - pw.v0);   // a row number's size
    for (int j = 0; j < page->n; j++) {   // never into another piece of the row
        const PageWord &q = page->words[j];
        if (j == i || q.guessed) continue;
        float ov = fminf(q.v1, pw.v1) - fmaxf(q.v0, pw.v0);
        if (ov <= 0.5f * fminf(q.v1 - q.v0, pw.v1 - pw.v0)) continue;
        if (q.u0 >= pw.u1 && u1 > q.u0) u1 = small ? pw.u1 : q.u0;   // ink runs on into it
        if (q.u1 <= pw.u0 && u0 < q.u1) u0 = small ? pw.u0 : q.u1;
    }
    if (u1 > pw.u1) pw.u1 = u1;
    if (u0 < pw.u0) pw.u0 = u0;
}

void page_corners(const Page *page, int i, float xy[8]) {
    const PageWord &pw = page->words[i];
    float c = page->cos_a, s = page->sin_a;
    float uv[4][2] = {{pw.u0, pw.v0}, {pw.u1, pw.v0}, {pw.u1, pw.v1}, {pw.u0, pw.v1}};
    for (int k = 0; k < 4; k++) {
        xy[2 * k] = uv[k][0] * c - uv[k][1] * s;
        xy[2 * k + 1] = uv[k][0] * s + uv[k][1] * c;
    }
}

int page_fit_slots(const Page *page, const uint8_t *pieces, const bool *ok, int n, int want, bool *keep) {
    int can = 0;
    for (int i = 0; i < n; i++) {
        const PageWord &w = page->words[pieces[i]];
        keep[i] = true;
        can += w.apart || (!ok[i] && !w.guessed);
    }
    int extra = n - want;
    // more than 16 slots may be a 24-word page that was taken for 12 (few
    // words found): its unread pieces are words, not extras
    if (extra <= 0 || can < extra || (want == 12 && n > 16)) return n;
    // what goes first: unread and set apart, unread, then read and set apart
    auto rank = [&](int i) {
        const PageWord &w = page->words[pieces[i]];
        return ok[i] ? 2 : w.apart ? 0 : 1;
    };
    for (; extra > 0; extra--) {
        int drop = -1;
        for (int i = 0; i < n; i++) {
            const PageWord &w = page->words[pieces[i]];
            if (!keep[i] || (!w.apart && (ok[i] || w.guessed))) continue;
            if (drop < 0) { drop = i; continue; }
            const PageWord &d = page->words[pieces[drop]];
            int ri = rank(i), rd = rank(drop);
            if (ri != rd ? ri < rd : w.u1 - w.u0 < d.u1 - d.u0) drop = i;
        }
        keep[drop] = false;
    }
    return want;
}
