/*
 * The implementation of haller.h: one entry point to the reading of a seed (hw_read_seed, hw_seed.c), a context on
 * the memory of the caller, a plain result, and the corrections of the user computed on the readings kept.
 */
#if !defined(ESP_PLATFORM) && !defined(HALLER_PLATFORM_CLOCK) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 199309L   /* clock_gettime: the pace of the progress, display only */
#endif
#include "haller.h"
#if defined(HW_ROW_SOURCE) && defined(HW_TEST_ROWS)
#include <stdlib.h>   /* the band of the bench builds */
#endif
#ifdef HW_MEMORY_STATS
#include <stdio.h>
#include <unistd.h>
#endif
#include "haller_internal.h"
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the weights blob is read in place: little-endian targets only"
#endif
#ifdef ESP_PLATFORM
#include "esp_timer.h"
#elif defined(HALLER_PLATFORM_CLOCK)
/* a platform without clock_gettime (newlib on a microcontroller): the caller defines this monotonic clock in
   microseconds, e.g. with time_us_64() of the Pico SDK */
int64_t haller_platform_clock_us(void);
#else
#include <time.h>
#endif

/* ---------- memory ---------- */

/* The parts of the block of a reading: the cache of the outputs of the networks, the work of one call, the objects of
   the photo (plus SEARCH_PER_PIXEL bytes per pixel: the copy of its region, the reductions read for the ink), and a
   copy of a photo whose rows are not contiguous. Each may be set at build time (-DMEMO_BYTES=...; the ESP32-P4 sets
   all three). The cache is emptied when full: its size changes the time of a reading, never its result; 16 MB holds
   the most measured on the benches (11.7 MB). The work of one call is that of the detector (9.6 MB). The objects of
   the photo are no cache: too small, the reading fails (HALLER_ERR_MEMORY). */
#ifndef MEMO_BYTES
#define MEMO_BYTES ((size_t)16 << 20)
#endif
#ifndef SCRATCH_BYTES
#define SCRATCH_BYTES ((size_t)12 << 20)
#endif
#ifndef SEARCH_BYTES
#define SEARCH_BYTES ((size_t)16 << 20)
#endif
#ifdef HW_LEAN_SEARCH
_Static_assert((uint64_t)HALLER_MAX_SIDE * HALLER_MAX_SIDE <= INT32_MAX && HALLER_MAX_SIDE <= INT16_MAX,
               "HW_LEAN_SEARCH keeps the pixels of a box in 32 bits and the sides of a crop in 16 bits");
#endif
#ifndef SEARCH_PER_PIXEL
#define SEARCH_PER_PIXEL 4
#endif
/* the room counted by haller_memory_size for a copy of a photo whose rows are not contiguous (1); 0: the caller gives
   contiguous rows (a photo with a stride then needs width x height more) */
#ifndef PHOTO_COPY
#define PHOTO_COPY 1
#endif
/* Board (RP2350, 480 x 360 camera rows given contiguous): with the board options (HW_LEAN_*, HW_RECUT_CROPS,
   HW_STREAM_INPUT, HW_LEAN_GRID) no photo copy, reduction or region copy is made, so SEARCH_PER_PIXEL=0 and
   PHOTO_COPY=0; the parts are set from the measured peaks (MEMO_BYTES a cache: time only; SCRATCH_BYTES the detection;
   SEARCH_BYTES the objects of the photo and the box table at its end). */
/* the analysis of the candidates kept (haller_confirm, haller_choices): the state of an analysis of 24 words of 30
   candidates, 270 KB with the default settings, and the 24 readings it is made of (16 KB); a board build with a
   smaller beam sets it (beam 64: 49 KB + 16 KB) */
#ifndef REVIEW_BYTES
#define REVIEW_BYTES ((size_t)512 << 10)
#endif
#define ALIGN(n) (((n) + 15) & ~(size_t)15)
/* the smallest cache haller_init_parts takes: a word entry needs its outputs, its two score arrays and the table of
   the entries at once; below the floor measured on the benches some pages return HALLER_ERR_MEMORY. A build that
   measured a smaller floor sets it (-DMEMO_FLOOR=...). */
#ifndef MEMO_FLOOR
#define MEMO_FLOOR MEMO_BYTES
#endif

size_t haller_review_memory_size(void)
{
    return ALIGN(sizeof(struct haller_ctx)) + REVIEW_BYTES;
}

size_t haller_memory_size(int width, int height)
{
    if (width <= 0 || height <= 0 || width > HALLER_MAX_SIDE || height > HALLER_MAX_SIDE)
        return 0;
    const size_t pixels = (size_t)width * height;
    return ALIGN(sizeof(struct haller_ctx)) + MEMO_BYTES + SCRATCH_BYTES + SEARCH_BYTES + SEARCH_PER_PIXEL * pixels
           + (PHOTO_COPY ? ALIGN(pixels) : 0);
}

/* ---------- the weights blob ---------- */

/* HWB1 (seedsigner.helpers.haller.bench, pack): "HWB1", the number of entries (uint32), one row of 48 bytes per entry
   (name of at most 39 bytes padded with NUL to 40, offset and length as uint32), each array on a multiple of 16 bytes
   so that int16 and int32 arrays are read in place. Little-endian. */
struct haller_model_storage {
    haller_model model;
    hw_network reader;
    hw_detector detector;
    hw_trie trie;
};

typedef struct {
    const uint8_t *data;
    size_t size;
} blob_view;

static const uint8_t *entry(blob_view b, const char *name, size_t *length)
{
    if (b.size < 8 || memcmp(b.data, "HWB1", 4))
        return NULL;
    uint32_t count;
    memcpy(&count, b.data + 4, 4);
    if ((size_t)count > (b.size - 8) / 48)
        return NULL;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = b.data + 8 + 48 * (size_t)i;
        char n[41];
        memcpy(n, e, 40);
        n[40] = 0;
        if (strcmp(n, name))
            continue;
        uint32_t at, len;
        memcpy(&at, e + 40, 4);
        memcpy(&len, e + 44, 4);
        if ((size_t)at > b.size || (size_t)len > b.size - at || at % 16)
            return NULL;
        *length = len;
        return b.data + at;
    }
    return NULL;
}

/* the array `prefix``name` of the blob, of exactly `bytes` bytes, or NULL */
static const void *array(blob_view b, const char *prefix, const char *name, size_t bytes)
{
    char full[48];
    size_t len;
    const size_t p = strlen(prefix), n = strlen(name);
    if (p + n >= sizeof full)
        return NULL;
    memcpy(full, prefix, p);
    memcpy(full + p, name, n + 1);
    const uint8_t *a = entry(b, full, &len);
    return a && len == bytes ? a : NULL;
}

static size_t length_of(blob_view b, const char *name)
{
    size_t len = 0;
    return entry(b, name, &len) ? len : 0;
}

/* the weight, bias and multiplier of a layer `name` with `outputs` outputs and `per_output` weights each */
static int layer(blob_view b, const char *prefix, const char *name, size_t outputs, size_t per_output, const int16_t **w,
                 const int32_t **bias, const int32_t **mul)
{
    char full[16];
    const size_t n = strlen(name);
    memcpy(full, name, n);
    strcpy(full + n, ".weight");
    *w = array(b, prefix, full, outputs * per_output * 2);
    strcpy(full + n, ".bias");
    *bias = array(b, prefix, full, outputs * 4);
    strcpy(full + n, ".mul");
    *mul = array(b, prefix, full, outputs * 4);
    return *w && *bias && *mul ? HALLER_OK : HALLER_ERR_MODEL;
}

/* the reader (entries R.*): its channels from the biases, its classes from the rows of the output layer */
static int open_reader(blob_view b, hw_network *net)
{
    static const char *const layers[6] = {"b1", "b2", "b3", "b4", "t1", "t2"};
    const int c1 = (int)(length_of(b, "R.b1.bias") / 4), c2 = (int)(length_of(b, "R.b2.bias") / 4);
    const int c3 = (int)(length_of(b, "R.b3.bias") / 4), hidden = (int)(length_of(b, "R.t1.bias") / 4);
    if (c1 <= 0 || c2 <= 0 || c3 <= 0 || hidden <= 0 || c1 % 2 || c2 % 2 || c3 % 2 || hidden % 2)
        return HALLER_ERR_MODEL;
    const size_t rows = length_of(b, "R.out.weight") / (2 * (size_t)hidden);
    const int classes = rows == HW_MAX_CLASSES ? HW_MAX_CLASSES : HW_NUM_CLASSES;
    const int shapes[6][3] = {{c1, 9, 1}, {c2, 9, c1}, {c3, 9, c2}, {c3, 9, c3}, {hidden, 3, 2 * c3},
                              {hidden, 3, hidden}};
    net->c1 = c1, net->c2 = c2, net->c3 = c3, net->hidden = hidden, net->classes = classes;
    for (int i = 0; i < 6; i++)
        if (layer(b, "R.", layers[i], (size_t)shapes[i][0], (size_t)shapes[i][1] * shapes[i][2], &net->w[i],
                  &net->b[i], &net->m[i]))
            return HALLER_ERR_MODEL;
    net->wo = array(b, "R.", "out.weight", (size_t)classes * hidden * 2);
    net->so = array(b, "R.", "out.scale", (size_t)classes * 4);
    net->bo = array(b, "R.", "out.bias", (size_t)classes * 4);
    return net->wo && net->so && net->bo ? HALLER_OK : HALLER_ERR_MODEL;
}

/* the detector (entries D.*): a U-Net of 8 encoder and 4 decoder layers, each decoder layer also reading the output
   of the encoder layer of its size */
static int open_detector(blob_view b, hw_detector *det)
{
    static const char *const layers[HW_DETECTOR_LAYERS] = {"e1", "e2", "e3", "e4", "e5", "e6", "e7", "e8",
                                                           "d4", "d3", "d2", "d1"};
    int ch[HW_DETECTOR_LAYERS];
    for (int i = 0; i < HW_DETECTOR_LAYERS; i++) {
        char name[16];
        memcpy(name, "D.", 2);
        memcpy(name + 2, layers[i], 2);
        strcpy(name + 4, ".bias");
        ch[i] = (int)(length_of(b, name) / 4);
        if (ch[i] <= 0 || ch[i] % 4)
            return HALLER_ERR_MODEL;
        det->channels[i] = ch[i];
    }
    const int inputs[HW_DETECTOR_LAYERS] = {1, ch[0], ch[1], ch[2], ch[3], ch[4], ch[5], ch[6], ch[5] + ch[7],
                                            ch[2] + ch[8], ch[1] + ch[9], ch[0] + ch[10]};
    for (int i = 0; i < HW_DETECTOR_LAYERS; i++)
        if (layer(b, "D.", layers[i], (size_t)ch[i], (size_t)9 * inputs[i], &det->w[i], &det->b[i], &det->m[i]))
            return HALLER_ERR_MODEL;
    det->wo = array(b, "D.", "head.weight", (size_t)HW_DETECTOR_OUTPUTS * 9 * ch[11] * 2);
    det->so = array(b, "D.", "head.scale", HW_DETECTOR_OUTPUTS * 4);
    det->bo = array(b, "D.", "head.bias", HW_DETECTOR_OUTPUTS * 4);
    return det->wo && det->so && det->bo ? HALLER_OK : HALLER_ERR_MODEL;
}

/* the dictionary: the prefix tree of the 2 048 words then of their abbreviated forms (their first four letters), and
   the words that have one */
static int open_dictionary(blob_view b, hw_trie *trie, hw_engine *e)
{
    const size_t nodes = length_of(b, "trie_parent") / 4, ends = length_of(b, "trie_word_end") / 4;
    const size_t abbreviated = length_of(b, "abbrev") / 4;
    trie->nodes = (int)nodes;
    trie->words = (int)ends;
    trie->parent = array(b, "", "trie_parent", nodes * 4);
    trie->letter = array(b, "", "trie_letter", nodes * 2);
    trie->word_end = array(b, "", "trie_word_end", ends * 4);
    e->abbreviable = array(b, "", "abbrev", abbreviated * 4);
    e->abbreviated = (int)abbreviated;
    e->trie = trie;
    e->words = 2048;
    return nodes && trie->parent && trie->letter && trie->word_end && e->abbreviable && ends == 2048 + abbreviated
           ? HALLER_OK : HALLER_ERR_MODEL;
}

/* the channel of each role in the maps of the detector (word, number, card, height, card kernel, link, fingerprint,
   code, other text) and the factor of its height map (1 without the entry). A detector without a fingerprint channel
   is the detector of Haller-1, which the engine does not read. */
static int open_channels(blob_view b, hw_engine *e)
{
    const int32_t *channels = array(b, "", "channels", 9 * 4);
    if (!channels || channels[HW_CH_FINGERPRINT] < 0)
        return HALLER_ERR_MODEL;
    for (int i = 0; i < 9; i++) {
        if (channels[i] < -1 || channels[i] >= HW_DETECTOR_OUTPUTS)
            return HALLER_ERR_MODEL;
        e->channels[i] = channels[i];
    }
    e->height_factor = 1.0;
    const void *factor = array(b, "", "height_factor", sizeof(double));
    if (factor) {
        memcpy(&e->height_factor, factor, sizeof(double));
        if (!(e->height_factor > 0 && e->height_factor < 100))
            return HALLER_ERR_MODEL;
    }
    return HALLER_OK;
}

/* need not NULL: only the bytes of memory the model needs, in *need (memory then holds the storage only) */
static int model_open(haller_model **model, const void *data, size_t size, void *memory, size_t memory_size,
                      size_t *need)
{
    const blob_view b = {data, size};
    if (!model || !data || !memory || memory_size < sizeof(struct haller_model_storage) || ((uintptr_t)data & 15)
        || (!need && ((uintptr_t)memory & 15)))
        return HALLER_ERR_ARGUMENT;
    struct haller_model_storage *st = memory;
    memset(st, 0, sizeof *st);
    hw_engine *e = &st->model.engine;
    if (open_reader(b, &st->reader) || open_detector(b, &st->detector) || open_dictionary(b, &st->trie, e)
        || open_channels(b, e))
        return HALLER_ERR_MODEL;
    /* the weights reordered for the path of the build, after the storage */
    const size_t reader_pack = hw_network_pack_size(&st->reader), detector_pack = hw_detector_pack_size(&st->detector);
#if defined(HW_PIE_PACKS)
    /* or read in place, when the blob holds them (entry "pie.packs", hw_network_pack_attach) */
    size_t packs_size = 0;
    const uint8_t *packs = entry(b, "pie.packs", &packs_size);
    if (packs) {
        if (packs_size != ALIGN(reader_pack) + ALIGN(detector_pack) || !reader_pack || !detector_pack)
            return HALLER_ERR_MODEL;
        if (need) {
            *need = ALIGN(sizeof *st);
            return HALLER_OK;
        }
        hw_network_pack_attach(&st->reader, packs);
        hw_detector_pack_attach(&st->detector, packs + ALIGN(reader_pack));
        goto opened;
    }
#endif
    if (need) {
        *need = ALIGN(sizeof *st) + ALIGN(reader_pack) + ALIGN(detector_pack);
        return HALLER_OK;
    }
    if (ALIGN(sizeof *st) + ALIGN(reader_pack) + ALIGN(detector_pack) > memory_size)
        return HALLER_ERR_MEMORY;
    uint8_t *packed = (uint8_t *)memory + ALIGN(sizeof *st);
    if (reader_pack)
        hw_network_pack(&st->reader, packed);
    if (detector_pack)
        hw_detector_pack(&st->detector, packed + ALIGN(reader_pack));
#if defined(HW_PIE_PACKS)
opened:
#endif
    e->net = &st->reader;
    e->classes = st->reader.classes;
    e->detector = &st->detector;
    e->beam = 30.0f;   /* states of the decoder more than 30 below the best one are dropped */
    e->word = (hw_word_settings){HW_INPUT_HEIGHT, 256, 64, 3.0, 1.6};
    *model = &st->model;
    return HALLER_OK;
}

int haller_model_open(haller_model **model, const void *blob, size_t size, void *memory, size_t memory_size)
{
    return model_open(model, blob, size, memory, memory_size, NULL);
}

size_t haller_model_memory_size(const void *blob, size_t size)
{
    struct haller_model_storage st;
    haller_model *model;
    size_t need = 0;
    return model_open(&model, blob, size, &st, sizeof st, &need) ? 0 : need;
}

/* ---------- context ---------- */

int haller_init(haller_ctx **ctx, const haller_model *model, void *memory, size_t size)
{
    if (!ctx || !model || !memory || ((uintptr_t)memory & 15))
        return HALLER_ERR_ARGUMENT;
    if (size < haller_review_memory_size())   /* haller_read checks the size it needs */
        return HALLER_ERR_MEMORY;
    haller_ctx *c = memory;
    memset(c, 0, sizeof *c);
    c->model = model;
    c->settings = hw_settings_default;
    c->memory = (uint8_t *)memory + ALIGN(sizeof *c);
    c->size = size - ALIGN(sizeof *c);
    *ctx = c;
    return HALLER_OK;
}

size_t haller_ctx_memory_size(void)
{
    return ALIGN(sizeof(struct haller_ctx));
}

int haller_init_parts(haller_ctx **ctx, const haller_model *model, void *ctx_memory, size_t ctx_size, void *memo,
                      size_t memo_size, void *scratch, size_t scratch_size, void *search, size_t search_size)
{
    if (!ctx || !model || !ctx_memory || !memo || !scratch || !search
        || (((uintptr_t)ctx_memory | (uintptr_t)memo | (uintptr_t)scratch | (uintptr_t)search) & 15))
        return HALLER_ERR_ARGUMENT;
    if (ctx_size < haller_ctx_memory_size() || memo_size < MEMO_FLOOR || scratch_size < SCRATCH_BYTES)
        return HALLER_ERR_MEMORY;
    haller_ctx *c = ctx_memory;
    memset(c, 0, sizeof *c);
    c->model = model;
    c->settings = hw_settings_default;
    c->parts = 1;
    c->part[0] = memo, c->part_size[0] = memo_size;
    c->part[1] = scratch, c->part_size[1] = scratch_size;
    c->part[2] = search, c->part_size[2] = search_size;
    /* the memory of a review (the end of haller_read, haller_confirm, haller_choices): the largest block, free
       once the reading is done */
    c->review_part = memo_size > scratch_size && memo_size > search_size ? 0 : scratch_size > search_size ? 1 : 2;
    c->memory = c->part[c->review_part];
    c->size = c->part_size[c->review_part];
    *ctx = c;
    return HALLER_OK;
}

void haller_set_fingerprint(haller_ctx *ctx, haller_fingerprint_fn fn, void *user)
{
    if (!ctx)
        return;
    ctx->fingerprint = fn;
    ctx->fingerprint_user = user;
}

/* the start of each part of the block of a reading: the cache (and the memory of a review), the work of one call,
   the copy of the photo followed by its objects */
#define SCRATCH_AT MEMO_BYTES
#define PHOTO_AT (MEMO_BYTES + SCRATCH_BYTES)
static uint8_t *memo_start(const haller_ctx *c) { return c->parts ? c->part[0] : c->memory; }
static uint8_t *scratch_start(const haller_ctx *c) { return c->parts ? c->part[1] : c->memory + SCRATCH_AT; }
static uint8_t *photo_start(const haller_ctx *c) { return c->parts ? c->part[2] : c->memory + PHOTO_AT; }
static inline uint8_t *part_start(const haller_ctx *c, int k)
{
    return k == 0 ? memo_start(c) : k == 1 ? scratch_start(c) : photo_start(c);
}

/* the bytes of part k from its start to `end` (a mark), cleared */
static void clear_part(const haller_ctx *c, int k, const uint8_t *end)
{
    static const size_t at[3] = {0, SCRATCH_AT, PHOTO_AT};
    if (!end)
        return;
    if (c->parts) {
        uint8_t *p = c->part[k];
        const size_t stop = end > p ? ((size_t)(end - p) < c->part_size[k] ? (size_t)(end - p) : c->part_size[k]) : 0;
        if (stop)
            memset(p, 0, stop);
        return;
    }
    if (at[k] >= c->size)
        return;
    const size_t stop = (size_t)(end - c->memory) < c->size ? (size_t)(end - c->memory) : c->size;
    if (at[k] < stop)
        memset(c->memory + at[k], 0, stop - at[k]);
}

#ifdef HW_MEMORY_STATS
/* Bench builds: the requests live in each part of the block (memo, scratch, search), as a stack of (start, size,
   call site): a request starting at or below a live one ends it (the arenas hand out memory in order and are
   copied by value). At each new peak of a part its stack is copied; haller_wipe prints the copy of each part. */
#define STAT_DEPTH 2048
typedef struct {
    const uint8_t *start;
    size_t bytes;
    const char *file;
    int line;
} stat_req;
typedef struct {
    stat_req live[STAT_DEPTH], peak[STAT_DEPTH];
    int nlive, npeak, dropped;
    const uint8_t *peak_end;
    const char *peak_stage;
} stat_stack;
static stat_stack stat_part[3];
static hw_marks *stat_marks;
/* the combined peak of the parts: at each request, the sum of the ends of the live requests of each part from the
   start of its arena (the search part without the photo copy), plus the box table of HW_LEAN_SEARCH; with and without
   the memo part. What one arena holding the three parts one after the other would need at the least. */
static const uint8_t *stat_base[3];
static const hw_ctx *stat_hw;
static size_t stat_total, stat_total_nomemo;
/* the search part's exact need: the highest sum, at one time, of its live requests and of the box table */
static const char *stat_stage = "start";
static size_t stat_search_need, stat_need_boxes;
static const char *stat_need_stage = "-";
static stat_req stat_need_live[STAT_DEPTH];   /* the live requests of the search part at its need's peak */
static int stat_need_n;
#ifdef HW_LEAN_SEARCH
typedef struct { const char *file; int line; } stat_site;
static stat_site stat_box_site[HW_BOX_CAPACITY], stat_need_box[HW_BOX_CAPACITY];
static int stat_need_nbox;
void hw_stat_box_site(int box, const char *file, int line)
{
    if (box >= 0 && box < HW_BOX_CAPACITY)
        stat_box_site[box].file = file, stat_box_site[box].line = line;
}
#endif
static void stat_need_keep(size_t need)
{
#ifdef HW_LEAN_SEARCH
    stat_need_nbox = stat_hw ? stat_hw->nboxes : 0;
    for (int b = 0; b < stat_need_nbox; b++)
        stat_need_box[b] = b < stat_hw->det_boxes || !stat_box_site[b].file ? (stat_site){"detection", 0}
                                                                              : stat_box_site[b];
#endif
    stat_search_need = need;
    stat_need_boxes = stat_hw ? (size_t)stat_hw->nboxes : 0;
    stat_need_stage = stat_stage;
    stat_need_n = stat_part[2].nlive;
    memcpy(stat_need_live, stat_part[2].live, (size_t)stat_need_n * sizeof(stat_req));
}

static int stat_part_of(uint8_t **high)
{
    if (!stat_marks)
        return -1;
    return high == &stat_marks->memo ? 0 : high == &stat_marks->scratch ? 1 : high == &stat_marks->search ? 2 : -1;
}

/* TAKEFAIL part bytes left file:line stage: the first request of an arena that did not fit (part 1 scratch, 2 search,
   -1 an arena that records no marks; the memo part, a cache emptied when full, is left out) */
void hw_stat_fail(uint8_t **high, size_t bytes, size_t left, const char *file, int line)
{
    if (stat_part_of(high) == 0)
        return;
    fprintf(stderr, "TAKEFAIL %d %zu %zu %s:%d %s\n", stat_part_of(high), bytes, left, file, line,
            stat_stage ? stat_stage : "-");
}

void hw_stat_take(uint8_t **high, const uint8_t *start, size_t bytes, const char *file, int line)
{
    const int k = stat_part_of(high);
    if (k < 0)
        return;
    stat_stack *P = &stat_part[k];
    while (P->nlive && P->live[P->nlive - 1].start >= start)
        P->nlive--;
    if (P->nlive == STAT_DEPTH) {
        P->dropped++;
        return;
    }
    P->live[P->nlive++] = (stat_req){start, bytes, file, line};
    {
        size_t sum[3] = {0, 0, 0};
        for (int q = 0; q < 3; q++)
            if (stat_base[q] && stat_part[q].nlive) {
                const stat_req *t = &stat_part[q].live[stat_part[q].nlive - 1];
                if (t->start + t->bytes > stat_base[q])
                    sum[q] = (size_t)(t->start + t->bytes - stat_base[q]);
            }
#ifdef HW_LEAN_SEARCH
        if (stat_hw)
            sum[2] += (size_t)stat_hw->nboxes * sizeof(hw_obox);
#endif
        if (sum[2] > stat_search_need)
            stat_need_keep(sum[2]);
        if (sum[0] + sum[1] + sum[2] > stat_total)
            stat_total = sum[0] + sum[1] + sum[2];
        if (sum[1] + sum[2] > stat_total_nomemo)
            stat_total_nomemo = sum[1] + sum[2];
    }
    if (!P->peak_end || start + bytes > P->peak_end) {
        P->peak_end = start + bytes;
        memcpy(P->peak, P->live, (size_t)P->nlive * sizeof(stat_req));
        P->npeak = P->nlive;
        P->peak_stage = stat_stage;
    }
}

/* a box added to the table (HW_LEAN_SEARCH): the search part's need with the live requests of the search */
void hw_stat_box(void)
{
#ifdef HW_LEAN_SEARCH
    if (!stat_hw || !stat_base[2])
        return;
    size_t need = (size_t)stat_hw->nboxes * sizeof(hw_obox);
    if (stat_part[2].nlive) {
        const stat_req *t = &stat_part[2].live[stat_part[2].nlive - 1];
        if (t->start + t->bytes > stat_base[2])
            need += (size_t)(t->start + t->bytes - stat_base[2]);
    }
    if (need > stat_search_need)
        stat_need_keep(need);
#endif
}

void hw_stat_rewind(uint8_t **high, const uint8_t *mark)
{
    const int k = stat_part_of(high);
    if (k < 0)
        return;
    stat_stack *P = &stat_part[k];
    while (P->nlive && P->live[P->nlive - 1].start >= mark)
        P->nlive--;
    if (P->nlive && P->live[P->nlive - 1].start + P->live[P->nlive - 1].bytes > mark)
        P->live[P->nlive - 1].bytes = (size_t)(mark - P->live[P->nlive - 1].start);
}

void hw_stat_shrink(uint8_t **high, const uint8_t *start, size_t kept)
{
    const int k = stat_part_of(high);
    if (k >= 0 && stat_part[k].nlive && stat_part[k].live[stat_part[k].nlive - 1].start == start) {
        if (kept)
            stat_part[k].live[stat_part[k].nlive - 1].bytes = kept;
        else
            stat_part[k].nlive--;   /* given back */
    }
}

/* one line per call site live at the peak of each part (requests of the same site that follow each other are
   summed): MEMSITE part stage offset bytes count file:line pid reading; offsets from the start of the part. The
   bench runs several processes on one log: the pid and the number of the reading in the process tell the readings
   apart. */
static void stat_print(const haller_ctx *ctx)
{
    static long reading;
    const long pid = (long)getpid();
    reading++;
    static const char *names[3] = {"memo", "scratch", "search"};
    const uint8_t *base[3] = {part_start(ctx, 0), part_start(ctx, 1), part_start(ctx, 2)};
    for (int k = 0; k < 3; k++) {
        stat_stack *P = &stat_part[k];
        for (int i = 0; i < P->npeak;) {
            int j = i + 1;
            size_t sum = P->peak[i].bytes;
            while (j < P->npeak && P->peak[j].line == P->peak[i].line && !strcmp(P->peak[j].file, P->peak[i].file))
                sum += P->peak[j++].bytes;
            fprintf(stderr, "MEMSITE %s %s %ld %zu %d %s:%d %ld %ld\n", names[k], P->peak_stage ? P->peak_stage : "-",
                    (long)(P->peak[i].start - base[k]), sum, j - i, P->peak[i].file, P->peak[i].line, pid, reading);
            i = j;
        }
        if (P->dropped)
            fprintf(stderr, "MEMSITE %s dropped %d\n", names[k], P->dropped);
    }
    memset(stat_part, 0, sizeof stat_part);
    stat_stage = "start";
}
#endif

/* the end of the box table: the end of the search part (a review may have moved hw.search elsewhere since) */
static inline uint8_t *boxes_end(const haller_ctx *ctx)
{
    return ctx->parts ? ctx->part[2] + ctx->part_size[2] / 8 * 8 : ctx->hw.search_base + ctx->hw.search_size / 8 * 8;
}

void haller_wipe(haller_ctx *ctx)
{
    if (!ctx)
        return;
    /* the parts written since haller_init, up to their marks, by wide stores (memset); the barrier keeps the compiler
     * from leaving out the stores to memory that is not read afterwards. The rest of the block holds nothing of a
     * reading: clearing it all took 0.3 s for 70 MB on a Pi Zero. */
#ifdef HW_MEMORY_STATS
    /* bench builds: the highest bytes used in each part by the reading (memo, scratch, search with the photo copy) */
#ifdef HW_LEAN_SEARCH
    /* the box table at the end of the search part: its largest size added to the search part's peak (an upper bound:
       the two ends may not reach their highest at the same time) and printed apart */
    const long box_bytes = ctx->marks.boxes
        ? (long)(boxes_end(ctx) - ctx->marks.boxes) : 0L;
    fprintf(stderr, "BOXTABLE %ld\n", box_bytes);
#else
    const long box_bytes = 0;
#endif
    if (ctx->marks.memo || ctx->marks.scratch || ctx->marks.search)
        fprintf(stderr, "MEMPEAK %ld %ld %ld\n", ctx->marks.memo ? (long)(ctx->marks.memo - part_start(ctx, 0)) : 0L,
                ctx->marks.scratch ? (long)(ctx->marks.scratch - part_start(ctx, 1)) : 0L,
                (ctx->marks.search ? (long)(ctx->marks.search - part_start(ctx, 2)) : 0L) + box_bytes);
    fprintf(stderr, "BOXES %d MEMOS %d CROPS %d\n", ctx->hw.nboxes, ctx->hw.memos, ctx->hw.ncrops);
    fprintf(stderr, "MEMTOTAL %zu %zu\n", stat_total, stat_total_nomemo);
    /* the search part's need, the process, the boxes in the table and the stage of the reading at that time */
    fprintf(stderr, "SEARCHNEED %zu %ld %zu %s\n", stat_search_need, (long)getpid(), stat_need_boxes, stat_need_stage);
    /* NEEDSITE bytes file:line pid: the search requests live at the need's peak (requests of the same site that
       follow each other summed) */
    for (int i = 0; i < stat_need_n;) {
        int j = i + 1;
        size_t sum = stat_need_live[i].bytes;
        while (j < stat_need_n && stat_need_live[j].line == stat_need_live[i].line
               && !strcmp(stat_need_live[j].file, stat_need_live[i].file))
            sum += stat_need_live[j++].bytes;
        fprintf(stderr, "NEEDSITE %zu %s:%d %ld\n", sum, stat_need_live[i].file, stat_need_live[i].line, (long)getpid());
        i = j;
    }
#ifdef HW_LEAN_SEARCH
    /* NEEDBOX count file:line pid: the boxes in the table at the need's peak, per call site of their copy */
    for (int i = 0; i < stat_need_nbox; i++) {
        if (!stat_need_box[i].file)
            continue;
        int count = 0;
        const char *f = stat_need_box[i].file;
        const int l = stat_need_box[i].line;
        for (int j = i; j < stat_need_nbox; j++)
            if (stat_need_box[j].file && stat_need_box[j].line == l && !strcmp(stat_need_box[j].file, f)) {
                count++;
                if (j > i)
                    stat_need_box[j].file = NULL;
            }
        fprintf(stderr, "NEEDBOX %d %s:%d %ld\n", count, f, l, (long)getpid());
    }
    stat_need_nbox = 0;
#endif
    stat_search_need = stat_need_boxes = 0;
    stat_need_n = 0;
    stat_need_stage = "-";
    fprintf(stderr, "READER %ld %ld\n", ctx->hw.reader_runs, ctx->hw.reader_columns);
    stat_total = stat_total_nomemo = 0;
    stat_print(ctx);
#endif
    clear_part(ctx, 0, ctx->marks.memo);
    clear_part(ctx, 1, ctx->marks.scratch);
    clear_part(ctx, 2, ctx->marks.search);
#ifdef HW_LEAN_SEARCH
    if (ctx->marks.boxes)   /* the box table, at the end of the search part */
        memset(ctx->marks.boxes, 0, (size_t)(boxes_end(ctx) - ctx->marks.boxes));
#endif
    __asm__ __volatile__("" : : "r"(ctx->memory) : "memory");
    volatile uint8_t *q = (volatile uint8_t *)ctx;
    for (size_t i = 0; i < sizeof *ctx; i++)
        q[i] = 0;
}

/* ---------- progress: one event, for display only ---------- */

/* the clock of the pace of the calls: nothing of the reading depends on it */
static int64_t now_us(void)
{
#ifdef ESP_PLATFORM
    return esp_timer_get_time();
#elif defined(HALLER_PLATFORM_CLOCK)
    return haller_platform_clock_us();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
#endif
}

#define PACE_US 100000   /* the bar alone: at most one call every 0.1 s, never in the loop of a computation */

static void report(haller_ctx *c)
{
    if (c->fn) {
        c->reported = now_us();
        c->fn(&c->progress, c->user);
    }
}

static void on_step(void *user, double cost)
{
    haller_ctx *c = user;
    const double share = c->remaining <= 2 * cost ? 0.5 : cost / c->remaining;
    c->remaining = c->remaining - cost > 0.0 ? c->remaining - cost : 0.0;
    c->progress.fraction = (float)(c->progress.fraction + (1 - c->progress.fraction) * share);
    if (c->fn && now_us() - c->reported >= PACE_US)
        report(c);
}

static void quad_points(const double *q, haller_point *out)
{
    for (int j = 0; j < 4; j++)
        out[j].x = (float)q[2 * j], out[j].y = (float)q[2 * j + 1];
}

/* an attempt, the document it found (outline: the box of its words on the photo), the first reading of a word */
static void on_event(void *user, int what, const hw_layout *l, int k, const hw_word_reading *w)
{
    haller_ctx *c = user;
    haller_progress *p = &c->progress;
    if (what == HW_EVENT_ATTEMPT) {
        p->attempt = ++c->attempts;
        p->attempt_kind = k;
        p->document = p->document_kind = p->word = -1;
        p->document_count = 0;
        p->document_settled = 0;
    } else if (what == HW_EVENT_DOCUMENT) {
        p->document = c->documents++;
        p->document_kind = l->kind == 1 ? 0 : l->kind == 2 ? 1 : 2;   /* card12, card24, list */
        p->document_count = l->count;
        p->document_settled = 0;
        double x0 = l->quads[0], y0 = l->quads[1], x1 = x0, y1 = y0;
        for (int i = 0; i < 4 * l->count; i++) {
            const double x = l->quads[2 * i], y = l->quads[2 * i + 1];
            x0 = x < x0 ? x : x0, x1 = x > x1 ? x : x1, y0 = y < y0 ? y : y0, y1 = y > y1 ? y : y1;
        }
        const double box[8] = {x0, y0, x1, y0, x1, y1, x0, y1};
        quad_points(box, p->document_outline);
        p->word = -1;
    } else {
        p->document_settled = 1;   /* its words are being read */
        p->word = k;
        p->word_read = w->n > 0 ? (uint16_t)w->word[0] : HALLER_NO_WORD;
        quad_points(l->quads + 8 * k, p->word_outline);
    }
    report(c);
}

static void on_expect(void *user, double remaining)
{
    ((haller_ctx *)user)->remaining = remaining;
}

static void on_stage(void *user, const char *name, int done, int total)
{
    static const struct {
        const char *name;
        haller_stage stage;
    } stages[] = {{"find", HALLER_STAGE_FIND}, {"closer", HALLER_STAGE_CLOSER}, {"lines", HALLER_STAGE_LINES},
                  {"numbers", HALLER_STAGE_NUMBERS}, {"order", HALLER_STAGE_ORDER}, {"words", HALLER_STAGE_WORDS},
                  {"reread", HALLER_STAGE_REREAD}, {"spare", HALLER_STAGE_FINGERPRINT},
                  {"fp_read", HALLER_STAGE_FINGERPRINT}, {"fp_check", HALLER_STAGE_FINGERPRINT},
                  {"code", HALLER_STAGE_CODE}};
    haller_ctx *c = user;
#ifdef HW_MEMORY_STATS
    stat_stage = name;
#endif
    for (size_t i = 0; i < sizeof stages / sizeof stages[0]; i++)
        if (!strcmp(name, stages[i].name)) {
            const int changed = c->progress.stage != stages[i].stage;
            c->progress.stage = stages[i].stage;
            c->progress.done = done;
            c->progress.total = total;
            /* a new stage at once; its counts (numbers, fingerprints) at the pace of the bar; the words: on_event */
            if (changed || (c->fn && now_us() - c->reported >= PACE_US))
                report(c);
            return;
        }
}

/* ---------- the private state of a result ---------- */

/* What haller_confirm needs beside the words: the flags of the reading that bound the confidence, the seed of the
   Word Check Code read. Copied in haller_result.state. */
typedef struct {
    uint32_t magic;
    uint32_t doubtful;            /* positions whose crop may miss part of the word: uncertain unless confirmed */
    uint32_t fit_low;             /* positions read where the reader sees no BIP39 word (fit below WORD_FIT_LOW) */
    uint8_t verified, mismatch, incoherent, cut_across, ambiguous, code_match;
    uint8_t words_only;           /* a result of haller_read_words: its number of words (no checksum), else 0 */
    double min_seed_probability;
    uint16_t code_checked[HALLER_MAX_WORDS];   /* the seed the Word Check Code read matches */
    uint16_t verified_seed[HALLER_MAX_WORDS];  /* the seed verified by the fingerprint, if verified */
} state;

#define MAGIC 0x48414c52u   /* "HALR" */

typedef char state_fits[sizeof(state) <= sizeof(((haller_result *)0)->state) ? 1 : -1];

/* 1 if `count` is a number of words haller_read_words reads: one word less than a seed of 12 to 24 words */
static int words_only_count(int count)
{
    return count >= 11 && count < HALLER_MAX_WORDS && (count + 1) % 3 == 0;
}

/* the state of a result made by haller_read (a seed of 12 to 24 words by 3) or haller_read_words (its number of
   words), its readings in range, or HALLER_ERR_ARGUMENT */
static int state_of(const haller_result *r, state *st)
{
    memcpy(st, r->state, sizeof *st);
    if (st->magic != MAGIC)
        return HALLER_ERR_ARGUMENT;
    if (st->words_only ? !words_only_count(r->count) || r->count != st->words_only
                       : r->count < 12 || r->count > HALLER_MAX_WORDS || r->count % 3)
        return HALLER_ERR_ARGUMENT;
    for (int k = 0; k < r->count; k++) {
        const haller_word *w = &r->words[k];
        if (w->candidates > HALLER_MAX_CANDIDATES)
            return HALLER_ERR_ARGUMENT;
        for (int j = 0; j < w->candidates; j++)
            if (w->candidate[j] >= 2048)
                return HALLER_ERR_ARGUMENT;
    }
    return HALLER_OK;
}

/* the memory of the analysis of the candidates kept: the start of the block, which holds nothing of a reading once
   it is read (the crops cached are dropped by the next reading) */
static void use_review_memory(haller_ctx *c)
{
    c->hw.s = &c->settings;
    c->hw.search_base = c->memory;
    c->hw.search_size = c->size;
    c->hw.search = hw_arena_of(c->memory, c->size);
    if (c->parts) {   /* the largest block: its mark records what the review writes there */
        uint8_t **mark = c->review_part == 0 ? &c->marks.memo : c->review_part == 1 ? &c->marks.scratch
                         : &c->marks.search;
        if (!*mark)
            *mark = c->memory;
        c->hw.search.high = mark;
    } else {
        if (!c->marks.memo)
            c->marks.memo = memo_start(c);
        c->hw.search.high = &c->marks.memo;   /* the start of the block: the part of the cache */
    }
    c->hw.analysis_whole = 1;   /* one analysis: its state where it is computed, within REVIEW_BYTES */
}

int haller_review_analysis(haller_ctx *c, const haller_result *r, int free_position, hw_analysis *a)
{
    state st;
    if (state_of(r, &st))
        return HALLER_ERR_ARGUMENT;
    uint8_t doubtful[HALLER_MAX_WORDS] = {0};
    use_review_memory(c);
    c->hw.words_only = st.words_only;   /* the words of no seed: no checksum */
    /* the readings in the memory of the review, not on the stack (16 KB: the stack of the ESP32-P4) */
    hw_word_reading *words = hw_take(&c->hw.search, (size_t)HALLER_MAX_WORDS * sizeof(hw_word_reading));
    if (!words)
        return HALLER_ERR_MEMORY;
    for (int k = 0; k < r->count; k++) {
        const haller_word *w = &r->words[k];
        memset(&words[k], 0, sizeof words[k]);
        if (w->confirmed && k != free_position) {
            words[k].n = 1;
            words[k].word[0] = w->word;
        } else {
            words[k].n = w->candidates;
            for (int j = 0; j < w->candidates; j++)
                words[k].word[j] = w->candidate[j], words[k].score[j] = w->log_likelihood[j];
        }
        doubtful[k] = (st.doubtful >> k) & 1;
    }
    return hw_analyze(&c->hw, words, r->count, doubtful, st.min_seed_probability, a) ? HALLER_ERR_MEMORY : HALLER_OK;
}

/* the level of confidence in the words (1 LOW to 3 HIGH) without the fingerprint, from the analysis (status 0
   invalid, 1 uncertain, 2 valid) and the flags of the reading; *caveat: what bounds it */
static int unverified_level(const haller_ctx *c, const state *st, int ambiguous, int status, double confidence,
                            haller_caveat *caveat)
{
    const int fit_low = st->fit_low != 0;
    *caveat = st->mismatch ? HALLER_CAVEAT_FINGERPRINT_MISMATCH : st->cut_across ? HALLER_CAVEAT_CARD_AT_EDGE
              : ambiguous ? HALLER_CAVEAT_AMBIGUOUS_ORDER : st->incoherent ? HALLER_CAVEAT_NUMBERS_DISAGREE
              : fit_low ? HALLER_CAVEAT_UNKNOWN_WORD : HALLER_CAVEAT_NO_FINGERPRINT;
    if (st->mismatch || st->incoherent || st->cut_across || ambiguous || fit_low)
        return 1;
    if (status == 2)
        return 3;
    return status == 1 && confidence >= c->settings.min_medium_seed_probability ? 2 : 1;
}

/* the words the code suggests first, then the doubtful ones, then the others */
static void review_order(haller_result *r)
{
    int at = 0;
    for (int pass = 0; pass < 3; pass++)
        for (int k = 0; k < r->count; k++) {
            const int suggested = r->suggestion[k] != HALLER_NO_WORD, doubt = r->words[k].doubtful;
            if ((pass == 0 && suggested) || (pass == 1 && !suggested && doubt) || (pass == 2 && !suggested && !doubt))
                r->review_order[at++] = (uint8_t)k;
        }
}

/* the result from its words (candidates kept, words confirmed) and its state: the seed proposed and its uncertain
   words, the status and its caveat, whether the review may be skipped, the order of the review */
static int finish(haller_ctx *c, haller_result *r)
{
    state st;
    hw_analysis a;
    const int error = haller_review_analysis(c, r, -1, &a);
    if (error)
        return error;
    state_of(r, &st);
    const int n = r->count;
    int confirmed = 0, same_as_verified = 1;
    for (int k = 0; k < n; k++)
        if (r->words[k].confirmed) {
            confirmed++;
            same_as_verified &= st.verified && r->words[k].word == st.verified_seed[k];
        }
    int32_t mnemonic[HALLER_MAX_WORDS], marked, position, others[8];
    double confidence;
    const int status = hw_analysis_result(a.state, mnemonic, &confidence, &marked);
    for (int k = 0; k < n; k++) {
        r->words[k].word = (uint16_t)mnemonic[k];
        r->words[k].doubtful = 0;
    }
    for (int i = 0; i < marked; i++) {
        hw_analysis_uncertain(a.state, i, &position, others);
        r->words[position].doubtful = 1;
    }
    /* the words of no seed (haller_read_words) pass no checksum: status 2 only says that every word is confident */
    r->checksum_valid = !st.words_only && status != 0;
    /* VERIFIED only from a reading verified by its fingerprint, kept while every word confirmed is the word of the
       verified seed: a confirmation never verifies */
    static const haller_status levels[5] = {HALLER_LOW, HALLER_LOW, HALLER_MEDIUM, HALLER_HIGH, HALLER_VERIFIED};
    const int unverified = unverified_level(c, &st, st.ambiguous && confirmed < n, status, confidence, &r->caveat);
    const int verified = st.verified && same_as_verified;
    r->status = levels[verified ? 4 : unverified];
    r->confidence = levels[unverified];
    if (verified || (st.words_only && r->caveat == HALLER_CAVEAT_NO_FINGERPRINT))
        r->caveat = HALLER_CAVEAT_NONE;
    /* the review may be skipped when the checksum passes, the seed is verified and the Word Check Code read matches it */
    int same_code = st.code_match && status != 0 && verified;
    for (int k = 0; k < n && same_code; k++)
        same_code = st.code_checked[k] == mnemonic[k];
    r->review_optional = same_code;
    review_order(r);
    hw_wipe(mnemonic, sizeof mnemonic);
    return HALLER_OK;
}

/* ---------- haller_read ---------- */

/* the context of the reading of `rows` (contiguous rows), its progress started */
#ifndef HW_ROW_SOURCE
typedef struct hw_rowsrc_none hw_rowsrc;   /* no row source in this build */
#endif
static int start_reading(haller_ctx *ctx, const uint8_t *rows, hw_rowsrc *src, int width, int height, size_t copy,
                         haller_progress_fn progress, void *user)
{
    uint8_t *memo = memo_start(ctx), *scratch = scratch_start(ctx), *search = photo_start(ctx) + copy;
    const size_t search_size = ctx->parts ? ctx->part_size[2] : ctx->size - MEMO_BYTES - SCRATCH_BYTES - copy;
    const size_t memo_size = ctx->parts ? ctx->part_size[0] : MEMO_BYTES;
    const size_t scratch_size = ctx->parts ? ctx->part_size[1] : SCRATCH_BYTES;
    hw_marks *m = &ctx->marks;
    if (!m->memo)
        m->memo = memo;
    if (!m->scratch)
        m->scratch = scratch;
    if (!m->search || m->search < search)
        m->search = search;   /* the copy of the photo, written before (haller_read) */
    if (hw_ctx_init(&ctx->hw, &ctx->settings, &ctx->model->engine, memo, memo_size, search, search_size, scratch,
                    scratch_size))
        return HALLER_ERR_MEMORY;
#ifdef HW_MEMORY_STATS
    stat_marks = m;
    stat_base[0] = memo, stat_base[1] = scratch, stat_base[2] = search;
    stat_hw = &ctx->hw;
#endif
    hw_ctx_marks(&ctx->hw, m);
#ifdef HW_ROW_SOURCE
    if (src ? hw_ctx_rows(&ctx->hw, src) : hw_ctx_photo(&ctx->hw, rows, width, height))
        return HALLER_ERR_MEMORY;
#else
    (void)src;
    if (hw_ctx_photo(&ctx->hw, rows, width, height))
        return HALLER_ERR_MEMORY;
#endif
    ctx->hw.fingerprint = ctx->fingerprint;
    ctx->hw.fingerprint_user = ctx->fingerprint_user;
    ctx->fn = progress;
    ctx->user = user;
    memset(&ctx->progress, 0, sizeof ctx->progress);
    ctx->progress.done = ctx->progress.total = -1;
    ctx->progress.attempt = 1;
    ctx->attempts = ctx->documents = 0;
    ctx->progress.document = ctx->progress.document_kind = ctx->progress.word = -1;
    ctx->remaining = ctx->settings.detector_cost + 12 * ctx->settings.word_cost;
    hw_ctx_callbacks(&ctx->hw, on_step, on_stage, ctx);
    ctx->hw.expect = on_expect;
    ctx->hw.event = on_event;
    ctx->progress.stage = HALLER_STAGE_FIND;
    report(ctx);
    return HALLER_OK;
}

static void not_found(const hw_not_found *nf, haller_result *r)
{
    r->status = HALLER_NOT_FOUND;
    r->failure = nf->at_edge && nf->card ? HALLER_FAILURE_CARD_CUT_OFF : nf->at_edge ? HALLER_FAILURE_WORDS_CUT_OFF
                 : nf->small ? HALLER_FAILURE_TOO_SMALL : nf->line_count ? HALLER_FAILURE_WRONG_COUNT
                 : HALLER_FAILURE_NO_WORDS;
    r->found_count = nf->line_count;
}

/* the words of the reading (in the order read), their candidates and their place on the photo, and the flags of
   the reading in the state */
static void words_of(const haller_ctx *ctx, const hw_seed_reading *s, haller_result *r, state *st)
{
    const hw_layout *l = s->layout;
    /* haller_read_words: a last word written after the words asked for is left out */
    r->count = ctx->hw.words_only && s->n > ctx->hw.words_only ? ctx->hw.words_only : s->n;
    st->words_only = (uint8_t)ctx->hw.words_only;
    st->min_seed_probability = s->min_seed_probability;
    st->verified = (uint8_t)s->verified;
    st->mismatch = s->check && s->check->status == HW_FP_MISMATCH;
    st->incoherent = (uint8_t)s->numbers_incoherent;
    for (int i = 0; i < l->cut_after_n; i++)
        st->cut_across |= l->cut_after[i] == 0;
    st->ambiguous = (uint8_t)s->ambiguous_order;
    for (int k = 0; k < r->count; k++) {
        haller_word *w = &r->words[k];
        const hw_word_reading *v = &s->words[k];
        w->candidates = (uint8_t)v->n;
        for (int j = 0; j < v->n; j++)
            w->candidate[j] = (uint16_t)v->word[j], w->log_likelihood[j] = v->score[j];
        quad_points(l->quads + 8 * s->order[k], w->outline);
        w->paper = (uint8_t)l->fill;
        if (s->verified)
            st->verified_seed[k] = (uint16_t)v->word[0];   /* a verified reading keeps its seed alone */
        st->doubtful |= (uint32_t)(s->doubtful[k] != 0) << k;
        st->fit_low |= (uint32_t)(v->fit < ctx->settings.word_fit_low) << k;
    }
}

/* the fingerprint line and the Word Check Code line of the reading */
static void lines_of(const haller_ctx *ctx, const hw_seed_reading *s, haller_result *r, state *st)
{
    if (ctx->hw.words_only)
        return;   /* the words of no seed: no fingerprint, no Word Check Code (both HALLER_LINE_ABSENT) */
    r->fingerprint = !s->fingerprint && !s->check ? HALLER_LINE_ABSENT
                     : !s->check ? HALLER_LINE_UNREADABLE
                     : s->check->status == HW_FP_VERIFIED ? HALLER_LINE_MATCH : HALLER_LINE_MISMATCH;
    if (s->check)
        memcpy(r->fingerprint_text, s->check->text, 9);
    if (s->code) {
        r->check_code = s->code->status == 1 ? HALLER_LINE_MATCH : HALLER_LINE_MISMATCH;
        memcpy(r->check_code_text, s->code->text, 8);
        st->code_match = s->code->status == 1;
        for (int k = 0; k < s->code->nchecked && k < HALLER_MAX_WORDS; k++)
            st->code_checked[k] = (uint16_t)s->code->checked[k];
        if (s->code->has_suggestion)
            for (int i = 0; i < s->code->npositions; i++)
                r->suggestion[s->code->positions[i]] = (uint16_t)s->code->suggestion[s->code->positions[i]];
    } else if (ctx->settings.check_code && s->code_traces) {
        /* a line at least as likely a Word Check Code as other text, not read as one */
        r->check_code = HALLER_LINE_UNREADABLE;
    }
}

/* haller_read (words_only 0) and haller_read_words (words_only: the number of words) */
static int read_prepared(haller_ctx *ctx, const uint8_t *rows, hw_rowsrc *src, int width, int height, size_t copy,
                         int words_only, haller_progress_fn progress, void *user, haller_result *result);

#ifdef HW_ROW_SOURCE
static int read_rows(haller_ctx *ctx, haller_rows_fn fn, void *rows_user, int width, int height, uint8_t *band,
                     size_t band_size, int words_only, haller_progress_fn progress, void *user, haller_result *result);
#ifdef HW_TEST_ROWS
/* bench builds (HW_TEST_ROWS=N): haller_read reads a photo of contiguous rows through the row source, its rows served
   from the photo, in a band of N rows */
typedef struct { const uint8_t *gray; int width; } test_rows;
static int test_rows_fn(void *user, int y0, int y1, uint8_t *out)
{
    const test_rows *t = user;
    memcpy(out, t->gray + (size_t)y0 * t->width, (size_t)(y1 - y0) * t->width);
    return 0;
}
#endif
#endif

static int read_photo(haller_ctx *ctx, const uint8_t *gray, int width, int height, int stride, int words_only,
                      haller_progress_fn progress, void *user, haller_result *result)
{
    if (result)
        memset(result, 0, sizeof *result);   /* no part of an earlier result is left on an error */
    if (!ctx || !gray || !result || width < 8 || height < 8 || width > HALLER_MAX_SIDE || height > HALLER_MAX_SIDE
        || stride < width || (!words_only && !ctx->fingerprint))
        return HALLER_ERR_ARGUMENT;
#if defined(HW_ROW_SOURCE) && defined(HW_TEST_ROWS)
    if (stride == width && ctx && gray && result) {
        static uint8_t *band;
        static size_t band_size;
        const size_t need = (size_t)(HW_TEST_ROWS) * width;
        if (need > band_size) {
            free(band);
            band = malloc(need);
            band_size = band ? need : 0;
        }
        test_rows t = {gray, width};
        return read_rows(ctx, test_rows_fn, &t, width, height, band, band_size, words_only, progress, user, result);
    }
#endif
    const size_t pixels = (size_t)width * height;
    const size_t copy = stride != width ? ALIGN(pixels) : 0;   /* a copy of a photo whose rows are not contiguous */
    if (ctx->parts && copy)
        return HALLER_ERR_ARGUMENT;   /* parts: the rows of the photo must be contiguous */
    if (!ctx->parts && ctx->size < MEMO_BYTES + SCRATCH_BYTES + SEARCH_BYTES + SEARCH_PER_PIXEL * pixels + copy)
        return HALLER_ERR_MEMORY;
    const uint8_t *rows = gray;
    if (copy) {
        uint8_t *photo = photo_start(ctx);
        for (int y = 0; y < height; y++)
            memcpy(photo + (size_t)y * width, gray + (size_t)y * stride, (size_t)width);
        rows = photo;
    }
    return read_prepared(ctx, rows, NULL, width, height, copy, words_only, progress, user, result);
}

/* the reading of the photo given by its contiguous rows or by a row source (src) */
static int read_prepared(haller_ctx *ctx, const uint8_t *rows, hw_rowsrc *src, int width, int height, size_t copy,
                         int words_only, haller_progress_fn progress, void *user, haller_result *result)
{
    if (start_reading(ctx, rows, src, width, height, copy, progress, user))
        return HALLER_ERR_MEMORY;
    ctx->hw.words_only = words_only;
    hw_seed_reading s;
    hw_not_found nf;
    const int found = hw_read_seed(&ctx->hw, &s, &nf);
    hw_ctx_callbacks(&ctx->hw, NULL, NULL, NULL);
    ctx->hw.expect = NULL;
    ctx->hw.event = NULL;
    if (found < 0)
        return ctx->hw.host_failed ? HALLER_ERR_HOST : HALLER_ERR_MEMORY;
    for (int k = 0; k < HALLER_MAX_WORDS; k++)
        result->suggestion[k] = HALLER_NO_WORD;
    int done = HALLER_OK;
    if (found) {
        state st;
        memset(&st, 0, sizeof st);
        st.magic = MAGIC;
        words_of(ctx, &s, result, &st);
        lines_of(ctx, &s, result, &st);
        memcpy(result->state, &st, sizeof st);
        done = finish(ctx, result);
        if (done < 0)
            memset(result, 0, sizeof *result);   /* no part of the reading is left on an error */
    } else {
        not_found(&nf, result);
    }
    ctx->progress.fraction = 1.0f;
    report(ctx);
    return done;
}

#ifdef HW_ROW_SOURCE
static int read_rows(haller_ctx *ctx, haller_rows_fn fn, void *rows_user, int width, int height, uint8_t *band,
                     size_t band_size, int words_only, haller_progress_fn progress, void *user, haller_result *result)
{
    if (result)
        memset(result, 0, sizeof *result);
    if (!ctx || !fn || !band || !result || width < 8 || height < 8 || width > HALLER_MAX_SIDE
        || height > HALLER_MAX_SIDE || (!words_only && !ctx->fingerprint))
        return HALLER_ERR_ARGUMENT;
    if (!ctx->parts && ctx->size < MEMO_BYTES + SCRATCH_BYTES + SEARCH_BYTES + SEARCH_PER_PIXEL * (size_t)width * height)
        return HALLER_ERR_MEMORY;
    if (hw_rowsrc_init(&ctx->rowsrc, fn, rows_user, width, height, band, band_size))
        return HALLER_ERR_MEMORY;
    int done = read_prepared(ctx, NULL, &ctx->rowsrc, width, height, 0, words_only, progress, user, result);
    if (ctx->rowsrc.failed) {   /* the source failed: whatever the reading made of zeros is dropped */
        memset(result, 0, sizeof *result);
        done = HALLER_ERR_HOST;
    }
#ifdef HW_MEMORY_STATS
    /* bench builds: the rows asked of the source and its calls */
    fprintf(stderr, "ROWSRC %ld %ld\n", ctx->rowsrc.fetched, ctx->rowsrc.calls);
#endif
    hw_wipe(band, band_size);   /* rows of the photo */
    memset(&ctx->rowsrc, 0, sizeof ctx->rowsrc);
    ctx->hw.rows = NULL;
    return done;
}

int haller_read_rows(haller_ctx *ctx, haller_rows_fn rows, void *rows_user, int width, int height, uint8_t *band,
                     size_t band_size, haller_progress_fn progress, void *user, haller_result *result)
{
    return read_rows(ctx, rows, rows_user, width, height, band, band_size, 0, progress, user, result);
}

int haller_read_words_rows(haller_ctx *ctx, haller_rows_fn rows, void *rows_user, int width, int height, int count,
                           uint8_t *band, size_t band_size, haller_progress_fn progress, void *user,
                           haller_result *result)
{
    if (!words_only_count(count)) {
        if (result)
            memset(result, 0, sizeof *result);
        return HALLER_ERR_ARGUMENT;
    }
    return read_rows(ctx, rows, rows_user, width, height, band, band_size, count, progress, user, result);
}
#endif

int haller_read(haller_ctx *ctx, const uint8_t *gray, int width, int height, int stride, haller_progress_fn progress,
                void *user, haller_result *result)
{
    return read_photo(ctx, gray, width, height, stride, 0, progress, user, result);
}

int haller_read_words(haller_ctx *ctx, const uint8_t *gray, int width, int height, int stride, int count,
                      haller_progress_fn progress, void *user, haller_result *result)
{
    if (!words_only_count(count)) {
        if (result)
            memset(result, 0, sizeof *result);
        return HALLER_ERR_ARGUMENT;
    }
    return read_photo(ctx, gray, width, height, stride, count, progress, user, result);
}

/* ---------- corrections of the user ---------- */

int haller_confirm(haller_ctx *ctx, const haller_result *in, int position, uint16_t word, haller_result *out)
{
    state st;
    if (!ctx || !in || !out || position < 0 || position >= in->count || word >= 2048 || state_of(in, &st))
        return HALLER_ERR_ARGUMENT;
    if (out != in)
        *out = *in;
    out->words[position].confirmed = 1;
    out->words[position].word = word;
    /* the word confirmed is kept by finish: its readings stay for a later change */
    const uint16_t keep = word;
    const int done = finish(ctx, out);
    out->words[position].word = keep;
    return done;
}

int haller_choices(haller_ctx *ctx, const haller_result *result, int position, haller_choice *out, int max)
{
    state st;
    if (!ctx || !result || !out || position < 0 || position >= result->count || max < 0 || state_of(result, &st))
        return HALLER_ERR_ARGUMENT;
    hw_analysis a;
    const int error = haller_review_analysis(ctx, result, position, &a);
    if (error)
        return error;
    int32_t ids[HALLER_MAX_CANDIDATES + 1];
    double p[HALLER_MAX_CANDIDATES + 1];
    const int m = hw_analysis_options(a.state, position, max < HALLER_MAX_CANDIDATES ? max : HALLER_MAX_CANDIDATES,
                                      ids, p);
    for (int i = 0; i < m; i++)
        out[i].word = (uint16_t)ids[i], out[i].probability = (float)p[i];
    return m;
}

/* ---------- the image of a word, the words ---------- */

int haller_word_image(const uint8_t *gray, int width, int height, int stride, const haller_word *word, uint8_t *out,
                      int out_width, int out_height)
{
    if (!gray || !word || !out || width <= 0 || height <= 0 || stride < width || out_width <= 0 || out_height <= 0)
        return HALLER_ERR_ARGUMENT;
    double src[8], dst[8] = {0, 0, out_width, 0, out_width, out_height, 0, out_height}, a[8];
    for (int j = 0; j < 4; j++)
        src[2 * j] = word->outline[j].x, src[2 * j + 1] = word->outline[j].y;
    if (hw_homography(src, dst, a))
        return HALLER_ERR_ARGUMENT;
    hw_transform_perspective_rows(gray, width, height, stride, a, out_width, out_height, word->paper, out);
    return HALLER_OK;
}

int haller_check_code(const uint16_t *words, int count, char out[8])
{
    static const char letters[] = "GHJKMNPQRSTUWXYZ";   /* 16 capitals: no hexadecimal digit, no I, L, O, V */
    if (!words || !out || count < 12 || count > HALLER_MAX_WORDS || count % 3)
        return HALLER_ERR_ARGUMENT;
    int32_t indices[HALLER_MAX_WORDS], parity[2];
    for (int k = 0; k < count; k++) {
        if (words[k] >= 2048)
            return HALLER_ERR_ARGUMENT;
        indices[k] = words[k];
    }
    if (hw_cc_parity(indices, count, 2, parity))
        return HALLER_ERR_ARGUMENT;
    /* each parity symbol of 12 bits: three letters of 4 bits, most significant first */
    int at = 0;
    for (int g = 0; g < 2; g++) {
        if (g)
            out[at++] = ' ';
        for (int shift = 8; shift >= 0; shift -= 4)
            out[at++] = letters[(parity[g] >> shift) & 15];
    }
    out[at] = 0;
    hw_wipe(indices, sizeof indices);
    return HALLER_OK;
}

const char *haller_bip39_word(uint16_t index)
{
    return index < 2048 ? hw_bip39_words[index] : "";
}

int haller_bip39_index(const char *word)
{
    if (!word)
        return -1;
    int lo = 0, hi = 2047;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2, c = strcmp(hw_bip39_words[mid], word);
        if (!c)
            return mid;
        if (c < 0)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return -1;
}

const char *haller_error_text(int error)
{
    switch (error) {
    case HALLER_OK:
        return "ok";
    case HALLER_ERR_ARGUMENT:
        return "invalid argument";
    case HALLER_ERR_MEMORY:
        return "memory block too small";
    case HALLER_ERR_HOST:
        return "the fingerprint function of the host failed";
    case HALLER_ERR_MODEL:
        return "weights of another format or version";
    }
    return "unknown error";
}
