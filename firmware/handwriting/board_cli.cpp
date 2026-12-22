// Run the firmware's page reader + word reader on photos the way the board
// does (ui.cpp's Scan seed -> Read words), natively.
//   board_cli <image> <x0> <y0> <x1> <y1> [<image> <x0> <y0> <x1> <y1> ...]
// The window x0,y0..x1,y1 of each image (4:3, in its pixels; parts outside
// the image are grey, like the simulator's border) is what the camera sees:
// fitted to the 2x picture (480x360, as src/sim/fit.h), the 240x180 still
// shrunk from it. Words are found on the still, then cut from the 2x picture
// in bands of the size the board's heap allows (page_band_alloc), as page_band does: page_band_shift, page_band_refine (kept only if
// it doesn't leave the band), page_strip_band, kept in the still's memory
// (page_store: a strip past its 2x240x180 bytes is lost, read as blank
// paper). No hand movement between the two pictures. Guessed rows (gaps in a column) are listed only when words
// are missing, as page_find_words does. Same JSON lines as page_cli, the
// words the device lists, corners in the original image's pixels; "zoom" is
// the 2x picture's pixels per image pixel. An empty window (0 0 0 0) is the
// whole image, fitted as the simulator does.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "page_reader.h"
#include "qrscan.h"
#include "seed_create.h"
#include "word_reader.h"
// stb grows a PNG's inflated data without limit, so a small crafted file could
// take gigabytes; no buffer for a real photo comes near 256 MB.
#define STBI_LIMIT(n) ((size_t)(n) <= (256u << 20))
#define STBI_MALLOC(n) (STBI_LIMIT(n) ? malloc(n) : nullptr)
#define STBI_FREE(p) free(p)
#define STBI_REALLOC(p, n) (STBI_LIMIT(n) ? realloc(p, n) : nullptr)
#define STB_IMAGE_IMPLEMENTATION
#include "../src/sim/stb_image.h"
#include "../src/sim/fit.h"

static const int SW = FIT_W, SH = FIT_H, ZW = FIT_W * CAM_ZOOM, ZH = FIT_H * CAM_ZOOM;

struct Cand { int piece, y0, y1; bool cut; };

int main(int argc, char **argv) {
    if (argc < 6 || (argc - 1) % 5 || !word_reader_init()) return 1;
    static uint8_t zoomed[ZW * ZH], still[SW * SH], strip[WR_H * WR_W];
    // Match the production camera's two-frame search arena exactly: 2 * 240 * 180.
    static uint8_t page_search[2 * SW * SH];
    static Page page;
    static Cand cands[PAGE_MAX_WORDS];
    static WordResult res[PAGE_MAX_WORDS];
    static bool ok[PAGE_MAX_WORDS], listed[PAGE_MAX_WORDS];
    for (int a = 1; a + 4 < argc; a += 5) {
        int w, h, n;
        uint8_t *img = stbi_load(argv[a], &w, &h, &n, 1);
        if (!img) { printf("{\"file\": \"%s\", \"error\": true}\n", argv[a]); continue; }
        int x0 = atoi(argv[a + 1]), y0 = atoi(argv[a + 2]), cw = atoi(argv[a + 3]) - x0, ch = atoi(argv[a + 4]) - y0;
        if (cw <= 0 || ch <= 0) x0 = y0 = 0, cw = w, ch = h;   // as the simulator: fit() adds the grey border
        uint8_t *win = (uint8_t *)malloc((size_t)cw * ch);
        for (int y = 0; y < ch; y++)
            for (int x = 0; x < cw; x++) {
                int ix = x0 + x, iy = y0 + y;
                win[y * cw + x] = ix >= 0 && iy >= 0 && ix < w && iy < h ? img[iy * w + ix] : 128;
            }
        stbi_image_free(img);
        // The simulator's camera: the view fitted to the 2x picture. A 240x180
        // input is already the exact production still; do not round-trip it
        // through an upscale/downscale before asking Haller to detect the page.
        fit(win, cw, ch, zoomed, ZW, ZH);
        if (w == SW && h == SH && x0 == 0 && y0 == 0 && cw == SW && ch == SH)
            memcpy(still, win, sizeof(still));
        else
            fit_still(zoomed, still, SW, SH, CAM_ZOOM);
        free(win);
        float s = fminf((float)ZW / cw, (float)ZH / ch);
        float ox = (ZW - int(cw * s)) / 2, oy = (ZH - int(ch * s)) / 2;

        // page_find_words: guessed rows (a gap in a column) only if words are missing
        int nc = 0, sure = 0;
        bool found = page_find_legacy(still, SW, SH, &page);
        for (int i = 0; found && i < page.n; i++) sure += !page.words[i].guessed && !page.words[i].unsure;
        int want = sure > 16 ? 24 : 12;
        for (int i = 0; found && i < page.n; i++) {
            ok[i] = listed[i] = false;
            res[i].word = -1;
            res[i].margin = 0;
            if (page.words[i].guessed && sure >= want) continue;
            listed[i] = true;
            Cand &c = cands[nc++];
            c.piece = i;
            c.cut = false;
            page_strip_rows(&page, i, CAM_ZOOM, PAGE_SHIFT * CAM_ZOOM, &c.y0, &c.y1);
        }
        // page_band_alloc: it halves the band until the heap gives it. In the
        // simulator, which has the board's heap, the largest block left then is
        // 91 KB: the 96 KB first ask (204 rows) fails and 102 rows are taken.
        const size_t band_heap = 91 * 1024;
        int need = 1;
        for (int i = 0; i < nc; i++) need = cands[i].y1 - cands[i].y0 > need ? cands[i].y1 - cands[i].y0 : need;
        int band_rows = 96 * 1024 / ZW > need ? 96 * 1024 / ZW : need;
        if (band_rows > ZH) band_rows = ZH;
        for (; band_rows >= 16 && (size_t)band_rows * ZW > band_heap; band_rows /= 2) {}
        size_t store_used = 0;
        // page_band, until every word is cut
        for (;;) {
            int start = -1;
            for (int i = 0; i < nc; i++)
                if (!cands[i].cut && (start < 0 || cands[i].y0 < start)) start = cands[i].y0;
            if (start < 0) break;
            int b0 = start + band_rows > ZH ? ZH - band_rows : start;
            const uint8_t *band = zoomed + (size_t)b0 * ZW;
            for (int i = 0; i < nc; i++) {
                Cand &c = cands[i];
                if (c.cut || !(c.y0 == start || (c.y0 >= b0 && c.y1 <= b0 + band_rows))) continue;
                int dx, dy;
                page_band_shift(still, SW, SH, band, b0, band_rows, CAM_ZOOM, &page, c.piece, &dx, &dy);
                auto outside = [&]() {
                    int r0, r1;
                    page_strip_rows(&page, c.piece, CAM_ZOOM, 0, &r0, &r1);
                    return (b0 > r0 + dy ? b0 - r0 - dy : 0) + (r1 + dy > b0 + band_rows ? r1 + dy - b0 - band_rows : 0);
                };
                PageWord was = page.words[c.piece];
                int out = outside();
                page_band_refine(band, b0, band_rows, CAM_ZOOM, dx, dy, &page, c.piece);
                if (outside() > out) page.words[c.piece] = was;
                int sw = page_strip_band(band, b0, band_rows, CAM_ZOOM, dx, dy, &page, c.piece, strip);
                if (store_used + (size_t)WR_H * sw > 2 * SW * SH) memset(strip, 230, sizeof(strip));   // page_store full
                else store_used += (size_t)WR_H * sw;
                ok[c.piece] = word_reader_read(strip, nullptr, &res[c.piece]);
                c.cut = true;
            }
        }

        // page_make_slots: an unsure piece not read is a stray, no row; then
        // no more slots than the seed has words where the extra can go
        uint8_t pieces[PAGE_MAX_WORDS];
        bool rd[PAGE_MAX_WORDS], keep[PAGE_MAX_WORDS];
        int np = 0;
        for (int i = 0; found && i < page.n; i++)
            if (listed[i] && (ok[i] || !page.words[i].unsure)) { pieces[np] = uint8_t(i); rd[np++] = ok[i]; }
        page_fit_slots(&page, pieces, rd, np, want, keep);
        for (int i = 0; found && i < page.n; i++) listed[i] = false;
        for (int k = 0; k < np; k++) listed[pieces[k]] = keep[k];
        printf("{\"file\": \"%s\", \"zoom\": %.4f, \"words\": [", argv[a], s);
        bool first = true;
        for (int i = 0; found && i < page.n; i++) {
            if (!listed[i]) continue;
            float xy[8];
            page_corners(&page, i, xy);   // still pixels -> 2x picture -> image
            printf("%s{\"corners\": [", first ? "" : ", ");
            first = false;
            for (int k = 0; k < 8; k++)
                printf("%s%.1f", k ? ", " : "", k % 2 ? (xy[k] * CAM_ZOOM - oy) / s + y0 : (xy[k] * CAM_ZOOM - ox) / s + x0);
            printf("], \"column\": %d, \"guessed\": %s, \"word\": \"%s\", \"margin\": %.2f, \"ok\": %s}",
                   page.words[i].column, page.words[i].guessed ? "true" : "false",
                   res[i].word >= 0 ? seed_word(res[i].word) : "", res[i].margin, ok[i] ? "true" : "false");
        }
        printf("]}\n");
        fflush(stdout);
    }
    word_reader_free();
    return 0;
}
