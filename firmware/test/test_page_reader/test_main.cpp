// Page reader + word reader end to end on sim/samples/handwritten_page.png:
// a synthetic photo (handwriting/make_page.py) of a 24-word seed, numbered, in two
// columns whose rows don't line up, ruled paper, a margin line, a 4 degree
// tilt, uneven light.
// Run: pio test -e test -f test_page_reader
#include <unity.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include "../../src/app/page_reader.h"
#include "../../src/app/seed_create.h"
#include "../../src/app/word_reader.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "../../src/sim/stb_image.h"

// A valid 24-word test seed (handwriting/make_page.py); never use it.
static const char *const WORDS[24] = {
    "calm", "scene", "merit", "capable", "noble", "great", "task", "reject", "also", "fury", "media",
    "vendor", "kiwi", "leaf", "census", "when", "skate", "canal", "obvious", "page", "ball", "certain",
    "unable", "test"};

static Page page;
static uint8_t *gray;
static int gw, gh;

void setUp() {
    TEST_ASSERT_TRUE(word_reader_init());
    int w, h, n;
    uint8_t *img = stbi_load("sim/samples/handwritten_page.png", &w, &h, &n, 1);
    TEST_ASSERT_NOT_NULL(img);
    gw = w / 2; gh = h / 2;   // 700x900, like page_cli 1000
    gray = (uint8_t *)malloc((size_t)gw * gh);
    for (int y = 0; y < gh; y++)
        for (int x = 0; x < gw; x++)
            gray[y * gw + x] = uint8_t((img[2 * y * w + 2 * x] + img[2 * y * w + 2 * x + 1] + img[(2 * y + 1) * w + 2 * x] +
                                        img[(2 * y + 1) * w + 2 * x + 1]) / 4);
    stbi_image_free(img);
}

void tearDown() {
    free(gray);
    word_reader_free();
}

// A printed 12-word BIP39 seed in two columns. This exercises the production
// photo detector and layout engine; it deliberately does not test recognition.
static void test_detect_printed_seed_image() {
    int w, h, n;
    uint8_t *img = stbi_load("sim/samples/printed_seed_12.png", &w, &h, &n, 1);
    TEST_ASSERT_NOT_NULL(img);
    Page detected = {};
    const bool ok = page_find_legacy(img, w, h, &detected);
    stbi_image_free(img);
    TEST_ASSERT_TRUE(ok);
    int found = 0, guessed = 0;
    for (int i = 0; i < detected.n; i++) {
        if (detected.words[i].guessed) guessed++;
        else found++;
    }
    printf("printed seed: %d word boxes found, %d guessed\n", found, guessed);
    TEST_ASSERT_EQUAL(12, found);
    TEST_ASSERT_EQUAL(0, guessed);
}

// The board's live camera gives the detector a 240x180 grayscale frame.
// Fit the supplied print into that 4:3 view (letterbox, never crop a word),
// using area averaging just as a camera/downscale path would.
static void test_detect_printed_seed_camera_frame() {
    int w, h, n;
    uint8_t *img = stbi_load("sim/samples/printed_seed_12.png", &w, &h, &n, 1);
    TEST_ASSERT_NOT_NULL(img);
    static uint8_t camera[240 * 180];
    memset(camera, 230, sizeof(camera));
    const int rw = (w * 180 < h * 240) ? w * 180 / h : 240;
    const int rh = (w * 180 < h * 240) ? 180 : h * 240 / w;
    const int ox = (240 - rw) / 2, oy = (180 - rh) / 2;
    for (int y = 0; y < rh; y++)
        for (int x = 0; x < rw; x++) {
            const int x0 = x * w / rw, x1 = (x + 1) * w / rw;
            const int y0 = y * h / rh, y1 = (y + 1) * h / rh;
            unsigned sum = 0, count = 0;
            for (int sy = y0; sy < y1; sy++)
                for (int sx = x0; sx < x1; sx++) sum += img[sy * w + sx], count++;
            camera[(oy + y) * 240 + ox + x] = uint8_t(sum / count);
        }
    stbi_image_free(img);
    // On hardware the camera lends its 86,400-byte two-frame buffer as
    // Haller's search arena after the still has been copied to preview_buf.
    static uint8_t workspace[2 * 240 * 180];
    Page detected = {};
    const bool ok = page_find_legacy(camera, 240, 180, &detected);
    int found = 0, guessed = 0;
    if (ok)
        for (int i = 0; i < detected.n; i++) {
            if (detected.words[i].guessed) guessed++;
            else found++;
        }
    printf("camera-sized printed seed: %d word boxes found, %d guessed\\n", found, guessed);
    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL(12, found);
    TEST_ASSERT_EQUAL(0, guessed);
}

// Every word offered is the right one, in reading order (left column top to
// bottom, then the right one), and nearly all of them are offered.
static void test_reads_page_in_order() {
    TEST_ASSERT_TRUE(page_find_legacy(gray, gw, gh, &page));
    static uint8_t strip[WR_H * WR_W];
    int next = 0, offered = 0;
    for (int i = 0; i < page.n; i++) {
        page_strip(gray, &page, i, strip);
        WordResult r;
        if (!word_reader_read(strip, nullptr, &r)) continue;
        int k = next;
        while (k < 24 && strcmp(WORDS[k], seed_word(r.word))) k++;
        TEST_ASSERT_TRUE_MESSAGE(k < 24, seed_word(r.word));   // a word that isn't next on the page
        next = k + 1;
        offered++;
    }
    TEST_ASSERT_GREATER_OR_EQUAL(20, offered);
}

// Box-filtered resize of the full sample, w x h.
static uint8_t *load_resized(int tw, int th) {
    int w, h, n;
    uint8_t *img = stbi_load("sim/samples/handwritten_page.png", &w, &h, &n, 1);
    TEST_ASSERT_NOT_NULL(img);
    uint8_t *out = (uint8_t *)malloc((size_t)tw * th);
    for (int y = 0; y < th; y++)
        for (int x = 0; x < tw; x++) {
            int xa = x * w / tw, xb = (x + 1) * w / tw, ya = y * h / th, yb = (y + 1) * h / th, sum = 0;
            for (int yy = ya; yy < yb; yy++)
                for (int xx = xa; xx < xb; xx++) sum += img[yy * w + xx];
            out[y * tw + x] = uint8_t(sum / ((xb - xa) * (yb - ya)));
        }
    stbi_image_free(img);
    return out;
}

// Counts the words offered, failing on one out of order.
static int read_in_order(const uint8_t *strips, int n) {
    int next = 0, offered = 0;
    for (int i = 0; i < n; i++) {
        WordResult r;
        if (!word_reader_read(strips + (size_t)i * WR_H * WR_W, nullptr, &r)) continue;
        int k = next;
        while (k < 24 && strcmp(WORDS[k], seed_word(r.word))) k++;
        TEST_ASSERT_TRUE_MESSAGE(k < 24, seed_word(r.word));
        next = k + 1;
        offered++;
    }
    return offered;
}

// The board: the words are found on its 240x320 preview frame, then cut from
// a picture twice that size, captured as bands of rows (it can't hold more).
// The page here is 200 pixels wide, a little short of filling the view: the
// preview's own strips then read about half the words, the sharper ones nearly all.
static void test_board_sized_bands() {
    const int lw = 200, lh = lw * 1800 / 1400, Z = 2, BAND = 100;
    uint8_t *low = load_resized(lw, lh), *hi = load_resized(lw * Z, lh * Z);
    TEST_ASSERT_TRUE(page_find_legacy(low, lw, lh, &page));
    static uint8_t strips[PAGE_MAX_WORDS][WR_H * WR_W];
    for (int i = 0; i < page.n; i++) page_strip(low, &page, i, strips[i]);
    int low_offered = read_in_order(&strips[0][0], page.n);
    for (int i = 0; i < page.n; i++) {
        int y0, y1;
        page_strip_rows(&page, i, Z, 0, &y0, &y1);
        TEST_ASSERT_TRUE(y1 > y0 && y1 - y0 <= BAND);   // one band holds a word
        int b0 = y1 - BAND < 0 ? 0 : y1 - BAND;          // a band ending at the word, as the board may get it
        page_strip_band(hi + (size_t)b0 * lw * Z, b0, BAND, Z, 0, 0, &page, i, strips[i]);
    }
    int hi_offered = read_in_order(&strips[0][0], page.n);
    printf("board-sized page: %d words found, %d read from the preview, %d from 2x bands\n", page.n, low_offered,
           hi_offered);
    TEST_ASSERT_GREATER_OR_EQUAL(20, hi_offered);
    TEST_ASSERT_GREATER_THAN(low_offered, hi_offered);
    free(low);
    free(hi);
}

// The sharp picture is a later frame: here everything in it sits 8 pixels
// right and 6 up from where the first picture has it (a hand that moved).
// Cut where page_find saw the words, the strips miss their starts; with each
// word's shift found by page_band_shift they read as well as unmoved.
static void test_band_shift() {
    const int lw = 200, lh = lw * 1800 / 1400, Z = 2, SX = 8, SY = -6, M = PAGE_SHIFT * Z, BAND = 100 + 2 * M;
    uint8_t *low = load_resized(lw, lh), *hi = load_resized(lw * Z, lh * Z);
    const int hw = lw * Z, hh = lh * Z;
    uint8_t *moved = (uint8_t *)malloc((size_t)hw * hh);
    for (int y = 0; y < hh; y++)
        for (int x = 0; x < hw; x++) {
            int sx = x - SX < 0 ? 0 : x - SX >= hw ? hw - 1 : x - SX, sy = y - SY < 0 ? 0 : y - SY >= hh ? hh - 1 : y - SY;
            moved[y * hw + x] = hi[sy * hw + sx];
        }
    TEST_ASSERT_TRUE(page_find_legacy(low, lw, lh, &page));
    static uint8_t plain[PAGE_MAX_WORDS][WR_H * WR_W], fixed[PAGE_MAX_WORDS][WR_H * WR_W];
    int right = 0;
    for (int i = 0; i < page.n; i++) {
        int y0, y1, dx, dy;
        page_strip_rows(&page, i, Z, M, &y0, &y1);
        TEST_ASSERT_TRUE(y1 - y0 <= BAND);
        int b0 = y1 - BAND < 0 ? 0 : y1 - BAND;
        const uint8_t *band = moved + (size_t)b0 * hw;
        page_strip_band(band, b0, BAND, Z, 0, 0, &page, i, plain[i]);
        page_band_shift(low, lw, lh, band, b0, BAND, Z, &page, i, &dx, &dy);
        right += abs(dx - SX) <= 2 && abs(dy - SY) <= 2;
        page_strip_band(band, b0, BAND, Z, dx, dy, &page, i, fixed[i]);
    }
    int plain_offered = read_in_order(&plain[0][0], page.n), fixed_offered = read_in_order(&fixed[0][0], page.n);
    printf("moved 8 right, 6 up: shift found for %d of %d words; %d read uncorrected, %d corrected\n", right, page.n,
           plain_offered, fixed_offered);
    TEST_ASSERT_GREATER_OR_EQUAL(page.n - 2, right);   // a guessed (empty) word has nothing to match
    TEST_ASSERT_GREATER_OR_EQUAL(20, fixed_offered);
    free(low);
    free(hi);
    free(moved);
}

// Seen small, the preview misses faint letters: boxes stop short of a word's
// ends, or one word is found as two pieces. page_band_refine widens each box
// to the ink along its row in the sharper band, never so two pieces of a row
// overlap. Over pages 130 to 200 pixels wide (a page filling the board's view
// is about 140), more words are read, and none wrongly (read_in_order).
static void test_band_refine() {
    const int Z = 2;
    int plain_offered = 0, wide_offered = 0;
    for (int lw = 130; lw <= 200; lw += 70 / 3) {
        const int lh = lw * 1800 / 1400;
        uint8_t *low = load_resized(lw, lh), *hi = load_resized(lw * Z, lh * Z);
        TEST_ASSERT_TRUE(page_find_legacy(low, lw, lh, &page));
        static Page before;
        before = page;
        static uint8_t plain[PAGE_MAX_WORDS][WR_H * WR_W], wide[PAGE_MAX_WORDS][WR_H * WR_W];
        for (int i = 0; i < page.n; i++) {
            page_strip_band(hi, 0, lh * Z, Z, 0, 0, &page, i, plain[i]);
            page_band_refine(hi, 0, lh * Z, Z, 0, 0, &page, i);
            const PageWord &a = page.words[i], &b = before.words[i];
            TEST_ASSERT_TRUE(a.u0 <= b.u0 && a.u1 >= b.u1);   // only wider, along the row
            TEST_ASSERT_EQUAL_FLOAT(b.v0, a.v0);
            TEST_ASSERT_EQUAL_FLOAT(b.v1, a.v1);
            page_strip_band(hi, 0, lh * Z, Z, 0, 0, &page, i, wide[i]);
        }
        for (int i = 0; i < page.n; i++)
            for (int j = 0; j < page.n; j++) {
                const PageWord &a = page.words[i], &b = page.words[j];
                if (i == j || a.guessed || b.guessed) continue;
                float ov = fminf(a.v1, b.v1) - fmaxf(a.v0, b.v0);
                if (ov > 0.5f * fminf(a.v1 - a.v0, b.v1 - b.v0)) TEST_ASSERT_TRUE(a.u1 <= b.u0 || b.u1 <= a.u0);
            }
        int p = read_in_order(&plain[0][0], page.n), w = read_in_order(&wide[0][0], page.n);
        printf("%d px wide page: %d read as found, %d widened\n", lw, p, w);
        plain_offered += p;
        wide_offered += w;
        free(low);
        free(hi);
    }
    TEST_ASSERT_GREATER_OR_EQUAL(plain_offered + 5, wide_offered);
}

// A dim room: the same board-sized page at 30% brightness (paper about 65).
// The ink test is relative to the picture's paper, so the words are still
// all found and read about as well.
static void test_dim_page() {
    const int lw = 200, lh = lw * 1800 / 1400, Z = 2;
    uint8_t *low = load_resized(lw, lh), *hi = load_resized(lw * Z, lh * Z);
    for (int i = 0; i < lw * lh; i++) low[i] = uint8_t(low[i] * 3 / 10);
    for (int i = 0; i < lw * lh * Z * Z; i++) hi[i] = uint8_t(hi[i] * 3 / 10);
    TEST_ASSERT_TRUE(page_find_legacy(low, lw, lh, &page));
    static uint8_t strips[PAGE_MAX_WORDS][WR_H * WR_W];
    for (int i = 0; i < page.n; i++) page_strip_band(hi, 0, lh * Z, Z, 0, 0, &page, i, strips[i]);
    int offered = read_in_order(&strips[0][0], page.n);
    printf("dim page: %d words found, %d read\n", page.n, offered);
    TEST_ASSERT_GREATER_OR_EQUAL(24, page.n);
    TEST_ASSERT_GREATER_OR_EQUAL(18, offered);
    free(low);
    free(hi);
}

// Pale ink: the same board-sized page with its writing a third as dark (a
// thin pen or pencil in a washed-out picture; the darkest strokes then only
// about a quarter darker than the paper), plus a camera's grain (+-5). The
// darkness bar drops with the page's strokes but stays above the grain, so
// the words are still found.
static void faint(uint8_t *g, int n) {
    const int paper = 225;
    for (int i = 0; i < n; i++) {
        int v = g[i] < paper ? paper - (paper - g[i]) / 3 : g[i];
        v += int(((uint32_t)i * 2654435761u >> 24) % 11) - 5;
        g[i] = uint8_t(v < 0 ? 0 : v > 255 ? 255 : v);
    }
}

static void test_faint_ink() {
    const int lw = 200, lh = lw * 1800 / 1400, Z = 2;
    uint8_t *low = load_resized(lw, lh), *hi = load_resized(lw * Z, lh * Z);
    faint(low, lw * lh);
    faint(hi, lw * lh * Z * Z);
    TEST_ASSERT_TRUE(page_find_legacy(low, lw, lh, &page));
    static uint8_t strips[PAGE_MAX_WORDS][WR_H * WR_W];
    for (int i = 0; i < page.n; i++) page_strip_band(hi, 0, lh * Z, Z, 0, 0, &page, i, strips[i]);
    int offered = read_in_order(&strips[0][0], page.n);
    printf("faint ink: %d words found, %d read\n", page.n, offered);
    TEST_ASSERT_GREATER_OR_EQUAL(24, page.n);
    TEST_ASSERT_GREATER_OR_EQUAL(18, offered);
    free(low);
    free(hi);
}

// A real board still (sim/samples/board_grainy_card.png, 480x360): a 12-word
// test seed in pale pencil capitals on a ruled sheet, a little out of focus.
// The paper's grain passes the pale-ink bar as many small blobs; the letter
// height must still come from the letters, or every real letter is too tall
// to be one and only specks are found. Found on the half-size preview, cut
// from the full picture, as on the board.
static const char *const GRAINY[12] = {"powder", "gym", "until", "hero", "advice", "consider",
                                       "pool", "fall", "matrix", "snap", "garden", "canoe"};

static void test_grainy_board_still() {
    int w, h, n;
    uint8_t *hi = stbi_load("sim/samples/board_grainy_card.png", &w, &h, &n, 1);
    TEST_ASSERT_NOT_NULL(hi);
    const int lw = w / 2, lh = h / 2;
    uint8_t *low = (uint8_t *)malloc((size_t)lw * lh);
    for (int y = 0; y < lh; y++)
        for (int x = 0; x < lw; x++)
            low[y * lw + x] = uint8_t((hi[2 * y * w + 2 * x] + hi[2 * y * w + 2 * x + 1] + hi[(2 * y + 1) * w + 2 * x] +
                                       hi[(2 * y + 1) * w + 2 * x + 1]) / 4);
    TEST_ASSERT_TRUE(page_find_legacy(low, lw, lh, &page));
    static uint8_t strip[WR_H * WR_W];
    int in_place = 0;
    for (int i = 0; i < page.n; i++) {
        page_strip_band(hi, 0, h, 2, 0, 0, &page, i, strip);
        WordResult r;
        if (i < 12 && word_reader_read(strip, nullptr, &r) && !strcmp(GRAINY[i], seed_word(r.word))) in_place++;
    }
    printf("grainy board still: %d words found, %d read in place\n", page.n, in_place);
    TEST_ASSERT_LESS_OR_EQUAL(14, page.n);
    TEST_ASSERT_GREATER_OR_EQUAL(10, in_place);
    free(low);
    stbi_image_free(hi);
}

// The sample page held over a dark table (60, a little grainy) in the board's
// 4:3 view, 3 degrees turned, 80% as wide as the view, its top edge a tenth of
// the way down: the frame's top shows the table, darker still along the
// frame's edge (the table further off), in the block the page finder adds
// round the page. Drawn at w x (w * 3 / 4), each pixel the mean of 4x4
// samples of the full-size sample.
static uint8_t *page_on_table(const uint8_t *src, int sw, int sh, int w) {
    const int h = w * 3 / 4;
    const float sc = w * 0.8f / sw, a = -3 * (float)M_PI / 180, c = cosf(a), s = sinf(a);
    const float cx = w / 2.0f, cy = 0.1f * h + sh * sc / 2;
    uint8_t *out = (uint8_t *)malloc((size_t)w * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
            float u = (dx * c - dy * s) / sc + sw / 2.0f, v = (dx * s + dy * c) / sc + sh / 2.0f;
            if (u < 0 || v < 0 || u >= sw || v >= sh) {
                uint32_t grain = (uint32_t(x) * 73856093u) ^ (uint32_t(y) * 19349663u);
                out[y * w + x] = uint8_t((y < h / 20 ? 42 : 60) + int(grain % 11) - 5);
                continue;
            }
            int sum = 0;
            for (int j = 0; j < 4; j++)
                for (int i = 0; i < 4; i++) {
                    float ex = dx + (i - 1.5f) / 4, ey = dy + (j - 1.5f) / 4;
                    int su = int((ex * c - ey * s) / sc + sw / 2.0f), sv = int((ex * s + ey * c) / sc + sh / 2.0f);
                    su = su < 0 ? 0 : su >= sw ? sw - 1 : su;
                    sv = sv < 0 ? 0 : sv >= sh ? sh - 1 : sv;
                    sum += src[sv * sw + su];
                }
            out[y * w + x] = uint8_t(sum / 16);
        }
    return out;
}

// No box on the table above the page (the darker band along the frame's top
// once came out as a wide, thin word there), and the words are still found and read.
static void test_page_on_dark_table() {
    const int W = 240, H = 180, Z = 2;
    int sw, sh, n;
    uint8_t *src = stbi_load("sim/samples/handwritten_page.png", &sw, &sh, &n, 1);
    TEST_ASSERT_NOT_NULL(src);
    uint8_t *low = page_on_table(src, sw, sh, W), *hi = page_on_table(src, sw, sh, W * Z);
    stbi_image_free(src);
    TEST_ASSERT_TRUE(page_find_legacy(low, W, H, &page));
    static uint8_t strips[PAGE_MAX_WORDS][WR_H * WR_W];
    int on_table = 0;
    float left = W, right = 0;
    for (int i = 0; i < page.n; i++) {
        float xy[8];
        page_corners(&page, i, xy);
        on_table += fminf(fminf(xy[1], xy[3]), fminf(xy[5], xy[7])) < H / 20;   // reaches into the band
        for (int k = 0; k < 4; k++) {
            left = fminf(left, xy[2 * k]);
            right = fmaxf(right, xy[2 * k]);
        }
        page_strip_band(hi, 0, H * Z, Z, 0, 0, &page, i, strips[i]);
    }
    int offered = read_in_order(&strips[0][0], page.n);
    printf("page on a dark table: %d words found, %d on the table, %d read\n", page.n, on_table, offered);
    TEST_ASSERT_EQUAL(0, on_table);
    // The synthetic page occupies 80% of the full camera width. Words at both
    // sides must survive Haller's full-frame coordinate mapping.
    TEST_ASSERT_LESS_THAN(W / 4, left);
    TEST_ASSERT_GREATER_THAN(3 * W / 4, right);
    TEST_ASSERT_GREATER_OR_EQUAL(19, offered);
    free(low);
    free(hi);
}

// Is there a found (not guessed) word whose box holds the point (x, y)?
static bool word_at(float x, float y) {
    for (int i = 0; i < page.n; i++) {
        if (page.words[i].guessed) continue;
        float xy[8], x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        page_corners(&page, i, xy);
        for (int k = 0; k < 4; k++) {
            x0 = fminf(x0, xy[2 * k]); x1 = fmaxf(x1, xy[2 * k]);
            y0 = fminf(y0, xy[2 * k + 1]); y1 = fmaxf(y1, xy[2 * k + 1]);
        }
        if (x >= x0 && x <= x1 && y >= y0 && y <= y1) return true;
    }
    return false;
}

// The demo word card on its dark table, cut off a few pixels under its last
// row (a tight margin): those words touch the table, but they're words, not
// the card's edge, so they're still found.
static void test_last_row_at_card_edge() {
    int w, h, n;
    uint8_t *img = stbi_load("sim/samples/handwritten_page_demo.png", &w, &h, &n, 1);
    TEST_ASSERT_NOT_NULL(img);
    for (int y = 0; y < h; y++)
        for (int x = 150; x < 1180; x++)   // the table up to 12 pixels under the last row's letters
            if (y > 750 + 0.026f * (x - 345)) img[y * w + x] = uint8_t(58 + (x * 7 + y * 13) % 5);
    const int lw = 240, lh = lw * h / w;
    uint8_t *low = (uint8_t *)malloc((size_t)lw * lh);
    for (int y = 0; y < lh; y++)
        for (int x = 0; x < lw; x++) {
            int xa = x * w / lw, xb = (x + 1) * w / lw, ya = y * h / lh, yb = (y + 1) * h / lh, sum = 0;
            for (int yy = ya; yy < yb; yy++)
                for (int xx = xa; xx < xb; xx++) sum += img[yy * w + xx];
            low[y * lw + x] = uint8_t(sum / ((xb - xa) * (yb - ya)));
        }
    stbi_image_free(img);
    TEST_ASSERT_TRUE(page_find_legacy(low, lw, lh, &page));
    const float k = float(lw) / w;
    bool glass = word_at(345 * k, 718 * k), satoshi = word_at(880 * k, 733 * k);   // the last row, both columns
    printf("card cut under its last row: %d words found, GLASS %s, SATOSHI %s\n", page.n, glass ? "found" : "missed",
           satoshi ? "found" : "missed");
    TEST_ASSERT_TRUE(glass);
    TEST_ASSERT_TRUE(satoshi);
    free(low);
}

// Bold writing seen big: the sample page 400 pixels wide (a page close to
// the camera, or the sharp picture), its strokes thickened to a marker's.
// Black strokes are as dark as a table, but they're on the page: none of
// them is taken for the table.
static void test_bold_writing_big() {
    const int lw = 400, lh = lw * 1800 / 1400;
    uint8_t *img = load_resized(lw, lh), *bold = (uint8_t *)malloc((size_t)lw * lh);
    for (int y = 0; y < lh; y++)
        for (int x = 0; x < lw; x++) {
            int m = 255;
            for (int j = -2; j <= 2; j++)
                for (int i = -2; i <= 2; i++) {
                    int xx = x + i < 0 ? 0 : x + i >= lw ? lw - 1 : x + i, yy = y + j < 0 ? 0 : y + j >= lh ? lh - 1 : y + j;
                    if (img[yy * lw + xx] < m) m = img[yy * lw + xx];
                }
            bold[y * lw + x] = uint8_t(m < 140 ? m / 3 : img[y * lw + x]);   // strokes: thick and black
        }
    TEST_ASSERT_TRUE(page_find_legacy(bold, lw, lh, &page));
    int found = 0;
    for (int i = 0; i < page.n; i++) found += !page.words[i].guessed;
    printf("bold writing at 400 px: %d words found\n", found);
    TEST_ASSERT_GREATER_OR_EQUAL(20, found);   // as many as before the table checks
    free(img);
    free(bold);
}

// Two words without tall letters ("cream" over "ocean") on rows written close
// together: each is about 0.6 of a word tall, so together they're as tall as
// a word and a bit. They touch but don't overlap: two words, not one word's
// pieces. Letters here are plain blocks: 4 to a word, words 20 (tall) or 12
// pixels high, two columns of six.
static void test_short_words_stacked_close() {
    const int W = 240, H = 180;
    static uint8_t img[W * H];
    memset(img, 210, sizeof(img));
    auto word = [&](int x, int y, int hgt) {
        for (int l = 0; l < 4; l++)
            for (int yy = y; yy < y + hgt; yy++)
                for (int xx = x + l * 11; xx < x + l * 11 + 8; xx++) img[yy * W + xx] = 40;
    };
    // column 1: rows 3 and 4 short, 1 pixel apart; column 2: tall words, evenly spaced
    const int ys[6] = {10, 38, 66, 79, 104, 132}, hs[6] = {20, 20, 12, 12, 20, 20};
    for (int r = 0; r < 6; r++) {
        word(20, ys[r], hs[r]);
        word(130, 10 + 28 * r, 20);
    }
    TEST_ASSERT_TRUE(page_find_legacy(img, W, H, &page));
    int found = 0;
    for (int i = 0; i < page.n; i++) found += !page.words[i].guessed;
    printf("two short words stacked close: %d words found\n", found);
    TEST_ASSERT_EQUAL(12, found);
}

// A blurry still (dim light, a moving hand): a letter runs into the one below
// it, joined by a thin neck. The two rows are still two words, not one box
// over both. A long tail on a letter of the last row ("g", "y"), as tall
// against its row but stroke-thick all the way, isn't cut off.
static void test_rows_run_together() {
    const int W = 240, H = 180;
    static uint8_t img[W * H];
    memset(img, 210, sizeof(img));
    auto box = [&](int x0, int y0, int x1, int y1) {
        for (int yy = y0; yy < y1; yy++)
            for (int xx = x0; xx < x1; xx++) img[yy * W + xx] = 40;
    };
    auto word = [&](int x, int y) {
        for (int l = 0; l < 4; l++) box(x + l * 11, y, x + l * 11 + 8, y + 16);
    };
    for (int r = 0; r < 6; r++) {
        word(20, 10 + 22 * r);
        word(130, 10 + 22 * r);
    }
    box(34, 10 + 22 * 2 + 16, 36, 10 + 22 * 3);         // column 1: rows 3 and 4 joined by a neck (under 40 pixels down, so not a line the eraser takes)
    box(152, 10 + 22 * 5 + 16, 155, 10 + 22 * 5 + 34);  // column 2: a tail under row 6
    TEST_ASSERT_TRUE(page_find_legacy(img, W, H, &page));
    int found = 0, tall = 0;
    float tail = 0;
    for (int i = 0; i < page.n; i++) {
        const PageWord &pw = page.words[i];
        if (pw.guessed) continue;
        found++;
        tall += pw.v1 - pw.v0 > 22 && pw.u0 < 100;   // a box over two rows of column 1
        if (pw.u0 > 100 && pw.v0 > 10 + 22 * 5 - 4) tail = pw.v1;
    }
    printf("rows run together: %d words found, %d over two rows, last row ends at %.0f\n", found, tall, tail);
    TEST_ASSERT_EQUAL(12, found);
    TEST_ASSERT_EQUAL(0, tall);
    TEST_ASSERT_TRUE(tail >= 10 + 22 * 5 + 30);   // the tail is still part of its word
}

// Grain on a dark still pulls the page's letter height down (here to 9, by
// dashes of grain between the columns), so every letter of an ordinary row is
// twice that. Letters with a thin waist ("8", "B", "X") are as tall as the
// letters beside them, so they aren't cut in half.
static void test_grain_lowers_letter_height() {
    const int W = 240, H = 180;
    static uint8_t img[W * H];
    memset(img, 210, sizeof(img));
    auto box = [&](int x0, int y0, int x1, int y1) {
        for (int yy = y0; yy < y1; yy++)
            for (int xx = x0; xx < x1; xx++) img[yy * W + xx] = 40;
    };
    auto word = [&](int x, int y) {   // three letters, each two blocks joined by a thin waist
        for (int l = 0; l < 3; l++) {
            box(x + l * 11, y, x + l * 11 + 8, y + 8);
            box(x + l * 11 + 3, y + 8, x + l * 11 + 5, y + 12);
            box(x + l * 11, y + 12, x + l * 11 + 8, y + 20);
        }
    };
    for (int r = 0; r < 6; r++) {
        word(20, 10 + 28 * r);
        word(130, 10 + 28 * r);
    }
    const int dash_x[9] = {76, 88, 100, 112, 184, 196, 208, 220, 232};
    for (int c = 0; c < 9; c++)   // grain: dashes 2 x 9, too narrow to be words
        for (int y = 0; y + 9 <= H; y += 10) box(dash_x[c], y, dash_x[c] + 2, y + 9);
    TEST_ASSERT_TRUE(page_find_legacy(img, W, H, &page));
    int found = 0, short_ = 0;
    for (int i = 0; i < page.n; i++) {
        const PageWord &pw = page.words[i];
        if (pw.guessed) continue;
        found++;
        short_ += pw.v1 - pw.v0 < 16;   // half a letter: a word cut at its waist
    }
    printf("grain lowers the letter height: %d words found, %d cut at the waist\n", found, short_);
    TEST_ASSERT_EQUAL(12, found);
    TEST_ASSERT_EQUAL(0, short_);
}

// A typed list on a screen, as the board's still shows it: rows 9 to 24
// numbered "10." and so on, a letter's height before their words (too far to
// be joined in front). The numbers' starts are no columns of their own: 24
// words in 3 columns, each number in its word's box.
static void test_two_digit_numbers_apart() {
    const int W = 240, H = 180;
    static uint8_t img[W * H];
    memset(img, 210, sizeof(img));
    auto box = [&](int x0, int y0, int x1, int y1) {
        for (int yy = y0; yy < y1; yy++)
            for (int xx = x0; xx < x1; xx++) img[yy * W + xx] = 40;
    };
    auto word = [&](int x, int y) {
        for (int l = 0; l < 4; l++) box(x + l * 7, y, x + l * 7 + 5, y + 7);
    };
    auto number = [&](int x, int y) {   // two digits and a full stop: 11 wide
        box(x, y, x + 4, y + 7);
        box(x + 5, y, x + 9, y + 7);
        box(x + 10, y + 5, x + 11, y + 7);
    };
    for (int r = 0; r < 8; r++) {
        const int y = 14 + 14 * r;
        word(14, y);
        number(90, y);
        word(108, y);
        number(170, y);
        word(188, y);
    }
    TEST_ASSERT_TRUE(page_find_legacy(img, W, H, &page));
    int found = 0, columns = 0, joined = 0;
    for (int i = 0; i < page.n; i++) {
        const PageWord &pw = page.words[i];
        if (pw.guessed) continue;
        found++;
        columns = pw.column + 1 > columns ? pw.column + 1 : columns;
        joined += pw.u0 < 100 && pw.u0 > 80 && pw.u1 > 120;   // "10." and its word in one box
    }
    printf("two-digit numbers apart: %d words, %d columns, %d with their number\n", found, columns, joined);
    TEST_ASSERT_EQUAL(24, found);
    TEST_ASSERT_EQUAL(3, columns);
    TEST_ASSERT_EQUAL(8, joined);
}

static void test_blank_page() {
    memset(gray, 210, (size_t)gw * gh);
    TEST_ASSERT_FALSE(page_find_legacy(gray, gw, gh, &page));
}

// The Check words list keeps a seed's words: extra pieces that can't be words
// of it go (unread first, narrowest first, then read titles set apart), read
// words in the columns and guessed rows stay, and nothing goes when that isn't
// enough or the page may hold 24 words.
static void test_fit_slots() {
    static Page p;
    memset(&p, 0, sizeof(p));
    p.n = 18;
    for (int i = 0; i < p.n; i++) { p.words[i].u0 = 0; p.words[i].u1 = 50; }
    p.words[0].apart = true;               // a title, read as a word
    p.words[5].u1 = 10;                    // unread, narrow
    p.words[9].u1 = 30;                    // unread, wider
    p.words[13].guessed = true;            // a row the reader guessed, unread
    uint8_t pieces[18];
    bool ok[18], keep[18];
    for (int i = 0; i < 18; i++) { pieces[i] = uint8_t(i); ok[i] = i != 5 && i != 9 && i != 13; }
    // 14 slots (0..13), 12 wanted: the two unread go, the title and the guessed row stay
    TEST_ASSERT_EQUAL(12, page_fit_slots(&p, pieces, ok, 14, 12, keep));
    TEST_ASSERT_TRUE(keep[0]);
    TEST_ASSERT_FALSE(keep[5]);
    TEST_ASSERT_FALSE(keep[9]);
    TEST_ASSERT_TRUE(keep[13]);
    // 15 slots: the title goes too, after the unread
    TEST_ASSERT_EQUAL(12, page_fit_slots(&p, pieces, ok, 15, 12, keep));
    TEST_ASSERT_FALSE(keep[0]);
    TEST_ASSERT_FALSE(keep[5]);
    TEST_ASSERT_FALSE(keep[9]);
    for (int i = 1; i < 15; i++)
        if (ok[i] || i == 13) TEST_ASSERT_TRUE(keep[i]);
    // 16 slots: not enough that can go, all stay
    TEST_ASSERT_EQUAL(16, page_fit_slots(&p, pieces, ok, 16, 12, keep));
    for (int i = 0; i < 16; i++) TEST_ASSERT_TRUE(keep[i]);
    // 17 slots taken for 12 words, enough unread: may be a 24-word page, all stay
    ok[14] = ok[15] = ok[16] = false;
    TEST_ASSERT_EQUAL(17, page_fit_slots(&p, pieces, ok, 17, 12, keep));
    for (int i = 0; i < 17; i++) TEST_ASSERT_TRUE(keep[i]);
    // no more than wanted: all stay
    TEST_ASSERT_EQUAL(12, page_fit_slots(&p, pieces, ok, 12, 12, keep));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_detect_printed_seed_image);
    RUN_TEST(test_detect_printed_seed_camera_frame);
    RUN_TEST(test_reads_page_in_order);
    RUN_TEST(test_board_sized_bands);
    RUN_TEST(test_band_shift);
    RUN_TEST(test_band_refine);
    RUN_TEST(test_dim_page);
    RUN_TEST(test_faint_ink);
    RUN_TEST(test_grainy_board_still);
    RUN_TEST(test_page_on_dark_table);
    RUN_TEST(test_last_row_at_card_edge);
    RUN_TEST(test_bold_writing_big);
    RUN_TEST(test_short_words_stacked_close);
    RUN_TEST(test_rows_run_together);
    RUN_TEST(test_grain_lowers_letter_height);
    RUN_TEST(test_two_digit_numbers_apart);
    RUN_TEST(test_blank_page);
    RUN_TEST(test_fit_slots);
    return UNITY_END();
}
