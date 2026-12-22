// Run the Haller engine on photos framed the way Goldfish's board_cli frames them, natively.
//   haller_cli <weights.bin> [--beam N] [--full] <image> <x0> <y0> <x1> <y1> [<image> <x0> <y0> <x1> <y1> ...]
// The window x0,y0..x1,y1 of each image (in its pixels; parts outside the image are grey, 128) is what the camera
// sees. By default it is fitted to the board's 480x360 picture with Goldfish's own camera model (src/sim/fit.h, the
// same call as board_cli), so both readers get the same pixels. With --full the window is read at the photo's own
// resolution instead (a reference, not the board). An empty window (0 0 0 0) is the whole image.
// Images are read as grey with stb_image, as board_cli reads them.
// Output: one JSON line per image: status (0 not found .. 4 verified), checksum_valid, the words proposed, the
// fingerprint and Word Check Code lines, the number of seeds compared with a fingerprint, the word outlines in the
// image's pixels.
// --dump DIR writes each picture read as DIR/<n>.pgm (n: its rank in the arguments).
// --beam N changes the beam width of the seed search (the board build reads with 64).
// The weights are the engine's blob (HWB1). For an 8-bit build (HW8_BENCH), the int8 networks are read from the
// blob named by the environment variable HW8_MODEL.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "qrscan.h"   // CAM_ZOOM, the 2x picture of the board
extern "C" {
#include "haller.h"
#include "hw_settings.h"
hw_settings *haller_tools_settings(haller_ctx *ctx);
#include "wally_core.h"
#include "wally_bip32.h"
#include "wally_bip39.h"
}
#define STBI_LIMIT(n) ((size_t)(n) <= (256u << 20))
#define STBI_MALLOC(n) (STBI_LIMIT(n) ? malloc(n) : nullptr)
#define STBI_FREE(p) free(p)
#define STBI_REALLOC(p, n) (STBI_LIMIT(n) ? realloc(p, n) : nullptr)
#define STB_IMAGE_IMPLEMENTATION
#include "../src/sim/stb_image.h"
#include "../src/sim/fit.h"

static const int ZW = FIT_W * CAM_ZOOM, ZH = FIT_H * CAM_ZOOM;
static int fingerprints;

// BIP32 master fingerprint of the mnemonic, no passphrase.
static int fingerprint(const char *mnemonic, size_t length, uint8_t out[4], void *) {
    fingerprints++;
    char *m = (char *)malloc(length + 1);
    memcpy(m, mnemonic, length);
    m[length] = 0;
    unsigned char seed[BIP39_SEED_LEN_512];
    size_t written = 0;
    ext_key key;
    int ok = bip39_mnemonic_to_seed(m, nullptr, seed, sizeof(seed), &written) == WALLY_OK &&
             bip32_key_from_seed(seed, sizeof(seed), BIP32_VER_MAIN_PRIVATE, 0, &key) == WALLY_OK &&
             bip32_key_get_fingerprint(&key, out, 4) == WALLY_OK;
    memset(seed, 0, sizeof(seed));
    memset(m, 0, length);
    free(m);
    return ok ? 0 : -1;
}

static void *load(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return nullptr;
    fseek(f, 0, SEEK_END);
    *size = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *p = aligned_alloc(64, (*size + 63) / 64 * 64);
    if (fread(p, 1, *size, f) != *size) { free(p); p = nullptr; }
    fclose(f);
    return p;
}

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    int beam = 0, full = 0, a = 2, rank = -1;
    const char *dump = nullptr;
    for (; a < argc && !strncmp(argv[a], "--", 2); a++) {
        if (!strcmp(argv[a], "--beam") && a + 1 < argc) beam = atoi(argv[++a]);
        else if (!strcmp(argv[a], "--full")) full = 1;
        else if (!strcmp(argv[a], "--dump") && a + 1 < argc) dump = argv[++a];
        else return 1;
    }
    if ((argc - a) % 5 || wally_init(0) != WALLY_OK) return 1;
    size_t blob_size;
    void *blob = load(argv[1], &blob_size);
    if (!blob) return 1;
    size_t model_size = haller_model_memory_size(blob, blob_size);
    void *model_memory = aligned_alloc(64, (model_size + 63) / 64 * 64);
    haller_model *model;
    if (!model_size || haller_model_open(&model, blob, blob_size, model_memory, model_size) < 0) return 1;
    static uint8_t zoomed[ZW * ZH];
    static haller_result r;
    for (; a + 4 < argc; a += 5) {
        rank++;
        int w, h, n;
        uint8_t *img = stbi_load(argv[a], &w, &h, &n, 1);
        if (!img) { printf("{\"file\": \"%s\", \"error\": \"image\"}\n", argv[a]); continue; }
        int x0 = atoi(argv[a + 1]), y0 = atoi(argv[a + 2]), cw = atoi(argv[a + 3]) - x0, ch = atoi(argv[a + 4]) - y0;
        if (cw <= 0 || ch <= 0) x0 = y0 = 0, cw = w, ch = h;
        uint8_t *win = (uint8_t *)malloc((size_t)cw * ch);
        for (int y = 0; y < ch; y++)
            for (int x = 0; x < cw; x++) {
                int ix = x0 + x, iy = y0 + y;
                win[y * cw + x] = ix >= 0 && iy >= 0 && ix < w && iy < h ? img[iy * w + ix] : 128;
            }
        stbi_image_free(img);
        const uint8_t *pic = win;
        int pw = cw, ph = ch;
        float s = 1, ox = 0, oy = 0;
        if (!full) {   // the board's picture, as board_cli makes it
            fit(win, cw, ch, zoomed, ZW, ZH);
            s = fminf((float)ZW / cw, (float)ZH / ch);
            ox = (ZW - int(cw * s)) / 2, oy = (ZH - int(ch * s)) / 2;
            pic = zoomed, pw = ZW, ph = ZH;
        }
        if (dump) {
            char path[4096];
            snprintf(path, sizeof(path), "%s/%d.pgm", dump, rank);
            FILE *f = fopen(path, "wb");
            if (f) {
                fprintf(f, "P5\n%d %d\n255\n", pw, ph);
                fwrite(pic, 1, (size_t)pw * ph, f);
                fclose(f);
            }
        }
        size_t need = haller_memory_size(pw, ph);
        void *block = need ? aligned_alloc(64, (need + 63) / 64 * 64) : nullptr;
        haller_ctx *ctx;
        int err = block ? haller_init(&ctx, model, block, need) : HALLER_ERR_MEMORY;
        if (err >= 0) {
            haller_set_fingerprint(ctx, fingerprint, nullptr);
            if (beam > 0) haller_tools_settings(ctx)->beam_width = beam;
            fingerprints = 0;
            memset(&r, 0, sizeof(r));
            err = haller_read(ctx, pic, pw, ph, pw, nullptr, nullptr, &r);
        }
        free(win);
        printf("{\"file\": \"%s\", \"memory\": %zu", argv[a], need);
        if (err < 0) {
            printf(", \"error\": \"%s\"}\n", haller_error_text(err));
        } else {
            printf(", \"status\": %d, \"confidence\": %d, \"failure\": %d, \"caveat\": %d, \"checksum_valid\": %d, "
                   "\"fingerprint\": %d, \"fingerprint_text\": \"%s\", \"check_code\": %d, \"review_optional\": %d, "
                   "\"seeds_compared\": %d, \"words\": [", r.status, r.confidence, r.failure, r.caveat,
                   r.checksum_valid, r.fingerprint, r.fingerprint_text, r.check_code, r.review_optional, fingerprints);
            for (int i = 0; i < r.count; i++) {
                const haller_word &hw = r.words[i];
                printf("%s{\"word\": \"%s\", \"doubtful\": %d, \"corners\": [", i ? ", " : "",
                       haller_bip39_word(hw.word), hw.doubtful);
                for (int k = 0; k < 4; k++)   // picture pixels -> image pixels
                    printf("%s%.1f, %.1f", k ? ", " : "", (hw.outline[k].x - ox) / s + x0, (hw.outline[k].y - oy) / s + y0);
                printf("]}");
            }
            printf("]}\n");
        }
        fflush(stdout);
        if (block) {
            memset(block, 0, need);
            free(block);
        }
    }
    return 0;
}
