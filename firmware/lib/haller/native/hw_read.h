/*
 * Reading of a seed by the harness: the context of a reading and its parts (the outputs of the networks kept once per
 * crop, the boxes and detections, the layout of the words, the readings and their verification).
 *
 * C99, compiled with -ffp-contract=off, no function of the C math library (hw_math.h), no allocation: the memory of
 * a reading is one arena given by the caller.
 */
#ifndef HW_READ_H
#define HW_READ_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "handwriting.h"
#include "harness.h"
#include "hw_base.h"
#include "hw_settings.h"

/* The reader and the dictionary decoder, loaded by the caller. */
typedef struct {
    const hw_network *net;
    int classes;                  /* outputs of the reader: HW_NUM_CLASSES or HW_MAX_CLASSES */
    const hw_trie *trie;          /* the full words, then their abbreviated forms */
    int words;                    /* full words (2 048) */
    const int32_t *abbreviable;   /* index of the word of each abbreviated form */
    int abbreviated;              /* abbreviated forms */
    float beam;                   /* beam of the dictionary decoder (hw_word_scores) */
    hw_word_settings word;        /* how a crop becomes the ink map of the reader (hw_locate_word) */
    const hw_detector *detector;  /* the word detector (NULL: no detection, hw_detect fails) */
    int channels[9];              /* output map of each channel: word, number, card, height, card_kernel, link,
                                     fingerprint, code, other_text (-1: not given by the detector) */
    double height_factor;         /* factor of the height map (manifest key detector_height_factor); 0 is read as 1 */
} hw_engine;

enum { HW_CH_WORD, HW_CH_NUMBER, HW_CH_CARD, HW_CH_HEIGHT, HW_CH_CARD_KERNEL, HW_CH_LINK, HW_CH_FINGERPRINT,
       HW_CH_CODE, HW_CH_OTHER_TEXT };
/* roles of the lines of a reassigned detector (fingerprint, code and other_text channels given), in this order */
enum { HW_LINE_FINGERPRINT, HW_LINE_CODE, HW_LINE_OTHER_TEXT, HW_LINE_ROLES };

/* ---------- boxes and detections ---------- */

/* A box of the search, identified by its index in the table of the context (ctx->boxes). */
typedef struct {
#ifndef HW_LEAN_SEARCH
    double ux, uy;                /* direction of the text (the detection's) */
#else
    const double *u;              /* board: the direction of the text (ux, uy), shared by the boxes of a detection
                                     (ctx->dirs) */
#endif
    double a0, a1, c, h, score;
#ifndef HW_LEAN_SEARCH
    int64_t pixels;
#endif
    double ink;                   /* length of the ink along the text when the span was widened past it, else NaN */
#ifndef HW_LEAN_SEARCH
    double cover[HW_LINE_ROLES];  /* share of the kernel on each line channel (0 for a channel absent) */
#endif
    double k;                     /* slope of the center line of a slanted box (slanted = 1) */
#ifndef HW_LEAN_SEARCH
    int slanted;
#else
    /* board (80 bytes per box instead of 136): the same values in narrower fields: the pixels of a box are at most
       those of the photo (HALLER_MAX_SIDE squared fits in 32 bits), box indices are below HW_BOX_CAPACITY (at most
       32,767 here). The fitted box, kept in a table of the box capacity on the desktop (ctx->fitted), is kept in the
       box, valid when its generation is the search's (ctx->search_gen); a copy of a box starts with none. The crops
       of the ink statistics are cut again at each use (hw_search.c), not kept. */
    int32_t pixels;
    int16_t fitted;
    uint16_t fitted_gen;
    uint8_t slanted;
    uint8_t on_line;              /* bit r: share of the kernel on line channel r above cover_share (the only test
                                     made on the share, computed when the box is decoded) */
#endif
} hw_obox;

/* the direction of the text of a box */
#ifdef HW_LEAN_SEARCH
#define HW_UX(b) ((b)->u[0])
#define HW_UY(b) ((b)->u[1])
#else
#define HW_UX(b) ((b)->ux)
#define HW_UY(b) ((b)->uy)
#endif
/* HW_LEAN_SEARCH: detections decoded per photo (the whole photo, then the region of the document); one more fails */
#define HW_DIRS 4

/* a list of boxes (or of other indices), in the arena */
typedef struct {
    int32_t *id;
    int n;
} hw_ids;

/* The output maps of a detection in the form the decoding reads them (hw_maps.c), filled row by row:
   masks (mh x wpr 32-bit words each): maps > 0 (word, number, card, card kernel, each line channel), word probability
   >= written, >= small_word_probability, pixels whose height is kept (any of these but the card ones); value lists
   (row after row, in the pool `values`): the probabilities of the word, number and line maps where their mask is set,
   the height map where KEEP is set; the link map whole (hw_link_t). */
enum { HW_MS_WORD, HW_MS_NUMBER, HW_MS_CARD, HW_MS_CARD_KERNEL, HW_MS_LINE,
       HW_MS_WRITTEN = HW_MS_LINE + HW_LINE_ROLES, HW_MS_SMALL, HW_MS_KEEP, HW_MS_MASKS };
enum { HW_MV_WORD, HW_MV_NUMBER, HW_MV_LINE, HW_MV_HEIGHT = HW_MV_LINE + HW_LINE_ROLES, HW_MV_LISTS };
typedef struct {
    int mh, mw, wpr;
    int channels[9];
    float written, small;
    uint32_t *mask;
    int32_t *start;               /* HW_MV_LISTS x mh: first value of each list on each row */
    float *values;
    int capacity, used, peak, overflow;
    hw_link_t *link;              /* mh x mw; HW_LINK_CODED: given back once coded (NULL) */
#ifdef HW_LINK_CODED
    hw_link_map *link_code;       /* board: the link map coded by hw_link_encode after the decoding, or NULL */
    size_t link_code_bytes;
#endif
    float *row;                   /* HW_DETECTOR_OUTPUTS x mw: the row being received */
    int rows;                     /* rows complete */
#ifdef HW_LEAN_SEARCH
    int8_t slot[HW_MS_MASKS];     /* place of each mask in `mask` (-1: given back after the decoding) */
#endif
} hw_maps;

typedef struct hw_det {
    const hw_maps *maps;
    int mh, mw;
    double s;                     /* to_photo: ((2u - ox) / s + x0, (2v - oy) / s + y0) */
    int ox, oy, x0, y0;
    int frames;                   /* sides of the photo inside the region detected, in the order top, bottom, left,
                                     right */
    int frame_side[4];            /* 0: (0, -1), 1: (0, 1), 2: (-1, 0), 3: (1, 0) */
    double frame_at[4];
    hw_ids words, numbers, set_aside, lines[HW_LINE_ROLES];
#ifdef HW_LEAN_SEARCH
    int cards;                    /* card kernels: runs in raster order, run ends (cumulated, without a leading 0) */
    hw_run *card_runs;
    int32_t *card_ends;
#else
    int cards;                    /* card kernels: pixels ((y, x) pairs), ends (cumulated, without a leading 0) */
    hw_px *card_pixels;
    int32_t *card_ends;
#endif
    double *card_centers;         /* hw_card_centers */
#ifdef HW_LEAN_SEARCH
    int too_small;                /* hw_det_too_small, computed before the map store is cut down */
#endif
    int reassigned;
    struct hw_det *first;         /* detection on the whole photo when this one is on the document region */
} hw_det;

/* tables of the CTC lattice of a line (prefixes before the symbols, the 16 symbols), see hw_lattice */
#define HW_LATTICE_PREFIXES 8
#define HW_LATTICE_LONGEST 16
typedef struct {
    int count, longest, length;
    int32_t labels[HW_LATTICE_PREFIXES * HW_LATTICE_LONGEST];
    double valid[HW_LATTICE_PREFIXES * HW_LATTICE_LONGEST];
    double differs[HW_LATTICE_PREFIXES * HW_LATTICE_LONGEST];
    int32_t last[HW_LATTICE_PREFIXES];
    uint8_t same_as_last[HW_LATTICE_PREFIXES * 16];
    int32_t classes[16];
} hw_lattice_tables;

const hw_lattice_tables *hw_lattice(int length);

/* Outputs of the networks on one crop, kept in the memo of the context for the reading of a photo. */
typedef struct {
    uint64_t hash;
    int w, h;
    const uint8_t *pixels;        /* copy of the crop */
    int ink_width;                /* 0: no ink found (no outputs) */
    uint8_t *ink;                 /* HW_INPUT_HEIGHT x ink_width */
    int frames;
    float *log_probs;             /* classes x frames, the outputs of the reader */
    float *scores;                /* scores of the dictionary words on log_probs, NULL until asked */
    float *raw_full, *raw_short;  /* scores of the full and abbreviated forms of a word crop, the digits before the
                                     word paying prefix_cost; NULL until asked */
} hw_line_memo;

/* memos of word crops a reading keeps (the cache of the reader outputs); a board build sets a smaller table */
#ifndef HW_LINE_MEMOS
#define HW_LINE_MEMOS 4096
#endif

struct hw_layout_s;
struct hw_word_reading_s;

/* The highest address written in each part of the block of a reading (by hw_take on its arenas), kept by the caller
   across readings until it clears them: haller_wipe clears what lies below, not the whole block. */
typedef struct {
    uint8_t *memo, *search, *scratch;
    uint8_t *boxes;               /* HW_LEAN_SEARCH: the lowest address of the box table (it grows down from the end
                                     of the search part), NULL if no box */
} hw_marks;

/* a crop of the reduced photo kept for the ink statistics (gray bytes, rows x cols) */
typedef struct hw_stats_crop {
    uint8_t *pixels;
    int rows, cols, known;
} hw_stats_crop;

/* Context of the reading of a photo. */
typedef struct {
    const hw_settings *s;
    const hw_engine *e;
    hw_arena arena;               /* memo of the crops (a cache: emptied when exhausted) */
    uint8_t *base;
    size_t size;
    hw_arena search;              /* objects of the reading of the photo (boxes, detections, layouts) */
    uint8_t *search_base;
    size_t search_size;
    void *scratch;                /* work memory of one call (networks, decoder, lattices) */
    size_t scratch_size;
    hw_line_memo *memo;
    int memos;
    int memo_bare;                /* 1: new memo entries keep no copy of their pixels (never found again) */
    hw_obox *boxes;               /* boxes of the search of the photo (read by HW_BOX) */
    int nboxes, box_capacity;
    int det_boxes;                /* HW_LEAN_SEARCH: boxes of the table once the detection is made (the later ones are
                                     copies made by a search, read by that search only) */
    const uint8_t *photo;         /* the photo read, gray, pw x ph */
#ifdef HW_ROW_SOURCE
    hw_rowsrc *rows;              /* NULL, or the rows of the photo read from this source (photo NULL) */
#endif
    int pw, ph;
    hw_det *det;                  /* detections of the photo (NULL until made) */
    int fill;                     /* gray of the paper: median of the photo reduced 16 times */
    struct {                      /* the photo reduced by each factor, pixels computed when read (ink statistics) */
        int factor;
        uint8_t *cache, *known;
    } reduced[24];
    int nreduced;
    struct hw_stats_crop *stats;  /* ink statistics: crop of each box (by its index), for one search */
    struct hw_crop *crops;        /* crops of lines tried as the fingerprint (hw_fp_crop), for one search */
    int ncrops, crop_capacity;
    int32_t *fitted;              /* the fitted box of each box (-1: not yet), for one search */
#ifdef HW_MEMORY_STATS
    long reader_runs, reader_columns;   /* bench: runs of the reader and their columns in this reading */
#endif
    uint16_t search_gen;          /* HW_LEAN_SEARCH: the number of the search (the boxes' stats and fitted box) */
#ifdef HW_LEAN_SEARCH
    double dirs[HW_DIRS][2];      /* the direction of the text of each detection decoded (read by its boxes) */
    int ndirs;
#endif
    int analysis_whole;           /* hw_analyze keeps the whole state of an analysis (the memory of a review) */
#ifdef HW_LEAN_SEARCH
    int analysis_keep;            /* board: hw_analyze keeps the compact state in the search part (read later only to
                                     put the most probable valid seeds of a layout into its pool); else the state stays
                                     in the scratch part and out->state is NULL */
#endif
    int words_only;               /* 0: a seed (seed_lengths, BIP39 checksum, fingerprint, Word Check Code); n: the
                                     first n words of a seed of n + 1 words (haller_read_words): n or n + 1 words
                                     found, no checksum, no fingerprint, no Word Check Code */
    void (*step)(void *, double); /* progress (display only): a step of this cost is done */
    void (*stage)(void *, const char *, int, int);   /* what the reading does: name, done, total (-1: none) */
    void (*expect)(void *, double); /* progress (display only): new estimate of the cost left */
    int tried_lines;              /* lines read as a fingerprint so far (display only) */
    /* what the reading tries (display only): HW_EVENT_ATTEMPT (k: its kind), HW_EVENT_DOCUMENT (the layout found),
       HW_EVENT_WORD (the first reading of the word k of the layout) */
    void (*event)(void *, int, const struct hw_layout_s *, int, const struct hw_word_reading_s *);
    void *user;
    /* the BIP32 fingerprint of a mnemonic, computed by the host (haller_fingerprint_fn) */
    int (*fingerprint)(const char *mnemonic, size_t length, uint8_t *out, void *user);
    void *fingerprint_user;
    int host_failed;              /* the fingerprint function of the host failed: the reading stops */
    hw_marks *marks;              /* NULL, or where the arenas of the context record what they hand out */
} hw_ctx;

/*
 * Context on `buffer` (`size` bytes: the memo of the crops), `search` (`search_size` bytes: the objects of the reading
 * of a photo) and `scratch` (`scratch_size` bytes: work of one call). Returns 0, or -1 if the buffers are too small.
 * hw_ctx_clear empties the memo; hw_ctx_photo starts the reading of a photo (gray, pw x ph,
 * kept by the caller during the reading): its objects are dropped. Returns 0, or -1.
 */
int hw_ctx_init(hw_ctx *ctx, const hw_settings *s, const hw_engine *e, void *buffer, size_t size, void *search,
                size_t search_size, void *scratch, size_t scratch_size);
void hw_ctx_clear(hw_ctx *ctx);
int hw_ctx_photo(hw_ctx *ctx, const uint8_t *photo, int pw, int ph);
#ifdef HW_ROW_SOURCE
/* hw_ctx_photo for a photo given by a row source (src->w x src->h, kept by the caller during the reading) */
int hw_ctx_rows(hw_ctx *ctx, hw_rowsrc *src);
#endif
/* The arenas of the context record in `marks` the highest end of what they hand out, from now on and for what they
   handed out already (after hw_ctx_init). */
void hw_ctx_marks(hw_ctx *ctx, hw_marks *marks);

/* The work memory of one call, its requests recorded in the marks of the context */
static inline hw_arena hw_scratch(const hw_ctx *ctx)
{
    hw_arena a = hw_arena_of(ctx->scratch, ctx->scratch_size);
    a.high = ctx->marks ? &ctx->marks->scratch : NULL;
    return a;
}
/* box `i` of the table of the context. HW_LEAN_SEARCH (board): the table takes no fixed capacity; it grows down from
   the end of the search part, one box at a time (ctx->boxes is box 0, the last slot), so that only the boxes made
   are counted; the arena's requests and the table fail cleanly when they meet. */
#ifdef HW_LEAN_SEARCH
#define HW_BOX(ctx, i) ((ctx)->boxes[-(ptrdiff_t)(i)])
#else
#define HW_BOX(ctx, i) ((ctx)->boxes[(i)])
#endif

/* kinds of the attempts (HW_EVENT_ATTEMPT), as haller_progress.attempt_kind */
enum { HW_EVENT_ATTEMPT, HW_EVENT_DOCUMENT, HW_EVENT_WORD };
enum { HW_ATTEMPT_FIRST, HW_ATTEMPT_LIST, HW_ATTEMPT_CROSSED };
/* the callbacks of the context (display only; NULL: none) */
void hw_ctx_callbacks(hw_ctx *ctx, void (*step)(void *, double), void (*stage)(void *, const char *, int, int),
                      void *user);

/* boxes of a photo: at most 2 167 on the benches of 2026-12-02 (345 pages). The table, the ink statistics and the fitted
   boxes are taken at this capacity for each photo; a build with less memory (the ESP32-P4) sets a smaller one. A photo
   with more boxes fails to read (HALLER_ERR_MEMORY), it is never read with boxes left out. */
#ifndef HW_BOX_CAPACITY
#define HW_BOX_CAPACITY 16384
#endif
#ifdef HW_LEAN_SEARCH
_Static_assert(HW_BOX_CAPACITY <= 32767, "HW_LEAN_SEARCH keeps box indices in 16 bits");
_Static_assert(sizeof(hw_obox) <= 80, "hw_obox of HW_LEAN_SEARCH: 80 bytes");
#endif

/* the value returned by a function of the harness that fails (memory exhausted, invalid input) */
#define HW_FAIL (-1)

/*
 * The memo entry of a crop (h x w gray bytes): its ink map and the outputs of the reader, and with `scores` the
 * scores of the words on them. Returns 1 with ink, 0 without (no outputs), -1 if the memory of the context is
 * exhausted (the memo is then emptied: call again) or for an invalid crop.
 */
int hw_line_outputs(hw_ctx *ctx, const uint8_t *pixels, int w, int h, int scores, hw_line_memo **out);

/*
 * A memo entry is valid until the next call that may read a crop (the memo is a cache, emptied when exhausted).
 * hw_memo_keep copies its outputs (frames, log_probs) in the objects of the photo, for a reading kept longer;
 * NULL if that memory is exhausted.
 */
const hw_line_memo *hw_memo_keep(hw_ctx *ctx, const hw_line_memo *m);

#ifdef HW_LEAN_SEARCH
/*
 * Board: the outputs of a crop read before, without a copy kept: its memo entry found by the crop's hash and size, or,
 * when the memo was emptied meanwhile, the crop cut again (rows top .. top + h of `crop`, w columns) and read again.
 * 0 and *out (valid until the next call that may read a crop), < 0 on error or when the crop has no ink or another hash.
 */
int hw_memo_again(hw_ctx *ctx, uint64_t hash, int w, int h, const struct hw_crop *crop, int top,
                  const hw_line_memo **out);
#endif

/*
 * The log-likelihood ratio of the crop read as a fingerprint against the other text: 1 and *llr if the crop has ink,
 * 0 if not, -1 on error.
 */
int hw_line_llr(hw_ctx *ctx, const uint8_t *pixels, int w, int h, double *llr);

/*
 * The reading of a crop as a Word Check Code: returns 1 if the line reads as a code (llr of at least code_llr), 0 if not,
 * -1 on error; *llr: -inf without ink or for a line shorter than code_min_length heights, the bound on the margins
 * when it is below code_llr. *log_likelihood and letters (6 x 16 probabilities): the reading of the line as a code.
 */
int hw_read_code_line(hw_ctx *ctx, const uint8_t *pixels, int w, int h, double *llr, double *log_likelihood,
                      double *letters);

/* Margins of a memo entry with scores read as a fingerprint: against the best dictionary word (margin) and against
 * the free reading (fit). Returns 0, or -1 if the scratch memory is too small. */
int hw_fp_margins(hw_ctx *ctx, const hw_line_memo *m, double *margin, double *fit);


/* a crop of the photo under a box tried as a line (hw_fp_crop): its frame is kept for hw_read_crop */
typedef struct hw_crop {
    uint8_t *pixels;
    int w, h;
    int box;                      /* -1: a crop of no frame kept */
    double margins[3];
    int framed;                   /* 1: quad holds the corners of the crop on the photo (clockwise from top left);
                                     2 (HW_RECUT_CROPS): no pixels kept, cut again from quad and fill (hw_recut) */
    double quad[8];
    int fill;
} hw_crop;

/* HW_RECUT_CROPS: the pixels of a crop kept as its quad (framed 2), cut again into the search arena (the last
   request: given back by hw_recut_done once read); 0, or < 0 on error */
int hw_recut(hw_ctx *ctx, const hw_crop *c, uint8_t **pixels);
void hw_recut_done(hw_ctx *ctx, const hw_crop *c, uint8_t *pixels);
/* the pixels of a crop: its own, or (HW_RECUT_CROPS: a line crop kept without its pixels) cut again from its quad and
   fill; hw_crop_pixels_done gives the cut back. 0, or < 0 on error */
int hw_crop_pixels(hw_ctx *ctx, const hw_crop *c, uint8_t **pixels);
void hw_crop_pixels_done(hw_ctx *ctx, const hw_crop *c, uint8_t *pixels);

#ifndef HW_CROP_CAPACITY
#define HW_CROP_CAPACITY 4096
#endif

/* the fingerprint line found among the lines (with a reassigned detector: one other line at most) */
typedef struct {
    int line;                     /* -1: none */
    hw_crop *crop;
    hw_crop *other_crop;          /* a second fingerprint line (with and without a passphrase), or NULL */
    int other_line;
    int hypothesis, optional;
    int loose;                    /* the line of an optional check, -1 if none */
} hw_fp_line;

/* reading orders: n orders of `count` word indices */
typedef struct {
    int32_t **order;
    int n, count;
} hw_orders;

/* why no words were found: message, and the hints of the cause */
typedef struct {
    char message[48];
    int at_edge, line_count, card, small;
} hw_not_found;

/* the layout of the words as hw_find_words fills it (the crops are cut by the reading from the quads) */
typedef struct hw_layout_s {
    int kind;                     /* 0 list, 1 card12, 2 card24 */
    int count, variants;
    hw_orders orders;
    int orders_found;
    double *quads;                /* variants x count quads (8 photo coordinates each) */
    int complete;
    uint8_t *doubtful;            /* count flags */
    hw_crop *fingerprint, *fingerprint_other;   /* read crops (hw_read_crop), or NULL */
    int hypothesis, optional, single;
    int has_not_found;            /* (with hypothesis) not_found describes the list with the line */
    hw_not_found not_found;
    double *lengths;              /* count values */
    int left;                     /* word boxes left out: score, length, other document, center x, y on the photo */
    double *left_out;
    int numbers_linked, numbers_read, anchored, numbers_incoherent, numbers_checked;
    int cut_after_n, cut_after[4];   /* 0 "across", 1 "below" */
    int merged, cards_held;
    int codes;                    /* lines of the code channel: outline (8 values each) and crop */
    double *code_outlines;
    hw_crop **code_crops;
    int codes_more;
    hw_crop **code_more;
    int fill;                     /* gray of the paper: outside the photo in its crops */
} hw_layout;

/* ---------- reading of the words (hw_reading.c) ---------- */

#define HW_CANDIDATES 30          /* bound of the setting candidates: readings kept per word */

/* a word of the dictionary in a word reading: its BIP39 index (0 to 2047); 16 bits on the board */
#ifdef HW_LEAN_SEARCH
typedef int16_t hw_word_id;
#else
typedef int32_t hw_word_id;
#endif

/* the crop of a word reading. Board (HW_RECUT_CROPS with HW_LEAN_SEARCH): such a crop keeps no pixels and is cut again
   from its quad, so it is held as a pointer to the quad of its layout (l->quads) with its size and fill: 16 bytes on a
   32-bit device instead of a hw_crop (120). hw_word_crop_get gives back the hw_crop it was made from, field for field. */
#if defined(HW_RECUT_CROPS) && defined(HW_LEAN_SEARCH)
#define HW_WORD_CROP_QUAD 1
typedef struct {
    const double *quad;           /* the 8 corner values in the layout's quads, or NULL for a crop of zeros */
    int16_t w, h, fill, framed;
} hw_word_crop;
#else
typedef hw_crop hw_word_crop;
#endif

/* the reading of a word: candidates (BIP39 indices, calibrated scores), abbreviated ones, fit, the crop */
typedef struct hw_word_reading_s {
    int ink;
    int n;
    int nabbreviated;
    hw_word_id word[HW_CANDIDATES];
    double score[HW_CANDIDATES];
    hw_word_id abbreviated[2 * HW_CANDIDATES];
    double fit;
    hw_word_crop image;
} hw_word_reading;

/* the crop of a word reading as a hw_crop, and the crop c (cut from quad, the layout's quad of the word) put in one */
static inline void hw_word_crop_get(const hw_word_crop *c, hw_crop *out)
{
#ifdef HW_WORD_CROP_QUAD
    memset(out, 0, sizeof *out);
    if (!c->quad)
        return;
    out->w = c->w;
    out->h = c->h;
    out->box = -1;
    out->framed = c->framed;
    memcpy(out->quad, c->quad, sizeof out->quad);
    out->fill = c->fill;
#else
    *out = *c;
#endif
}

static inline void hw_word_crop_put(hw_word_crop *c, const hw_crop *crop, const double *quad)
{
#ifdef HW_WORD_CROP_QUAD
    c->quad = quad;
    c->w = (int16_t)crop->w;
    c->h = (int16_t)crop->h;
    c->fill = (int16_t)crop->fill;
    c->framed = (int16_t)crop->framed;
#else
    (void)quad;
    *c = *crop;
#endif
}

/* the seed analysis of a reading: its state (harness.c), status (0 invalid, 1 uncertain, 2 valid), seed */
typedef struct {
    void *state;
    int n, status;
    double confidence;
    int32_t *mnemonic;
} hw_analysis;

/* the reading of a seed as hw_read_layout makes it */
typedef struct {
    int n;
    hw_word_reading *words;       /* in the order read */
    uint8_t *doubtful;
    const int32_t *order;
    double min_seed_probability;
    int ambiguous_order, numbered;
    hw_analysis analysis;
    /* the lines of the fingerprint read with the words, the check of the fingerprint, the code lines */
    hw_crop *fingerprint, *fingerprint_other;
    struct hw_fp_check *check;    /* NULL before a check */
    int verified;
    const hw_layout *layout;
    hw_crop **code_crops;
    int ncode_crops;
    int disputed, extra_lines, numbers_incoherent;
    struct hw_code_check *code;   /* the Word Check Code read on one of the code lines, or NULL */
    int code_traces;              /* candidate lines of the Word Check Code not read as a code but at least as likely a
                                     code as other text (0 <= llr < code_llr): a code that may be there, not read */
} hw_seed_reading;

/* the reading of a line as a Word Check Code and its check against the seed */
typedef struct hw_code_check {
    const hw_line_memo *memo;
    hw_crop *crop;
    double ll, letters[6 * 16], llr;
    int32_t code[6];              /* the most probable letter at each position (index in "ghjkmnpqrstuwxyz") */
    char text[8];                 /* as written: "RGN KXR" */
    int status;                   /* 0 before a check, 1 match, 2 mismatch */
    double match_probability;
    int32_t checked[24];
    int nchecked;
    int has_suggestion, npositions;
    int32_t suggestion[24], positions[8];
} hw_code_check;

/* candidates of the fingerprint check (pool of hw_read_layout): rank, seed (BIP39 indices), word readings of the
   layout and the order of the seed (position k: words[order[k]]), log p */
typedef struct {
    int rank, count;
    const int32_t *seed;
    const hw_word_reading *words;
    const int32_t *order;
    double log_p;
} hw_pool_entry;

#define HW_POOL 64
typedef struct {
    int n;
    hw_pool_entry entry[HW_POOL];
} hw_pool;

#define HW_PLAUSIBLE 16
typedef struct {
    int n;
    const int32_t *seed[HW_PLAUSIBLE];
} hw_plausible;

/* the English BIP39 word list (hw_bip39.c) */
extern const char *const hw_bip39_words[2048];

/* ---------- verification by the fingerprint (hw_verify.c) ---------- */

#define HW_FP_READINGS 6          /* readings of a line: 3 crops of each of 2 lines */
#define HW_MAX_GROUP 64
#define HW_PENDING 8
#define HW_COMPARED 64

/* a line in the budget: the sizes and bytes of its crops */
typedef struct {
    int n, w[HW_FP_READINGS], h[HW_FP_READINGS];
    const uint8_t *pixels[HW_FP_READINGS];
#ifdef HW_RECUT_CROPS
    /* a crop kept without its pixels (pixels NULL): its quad, fill and first row in the crop cut from them; the same
       values cut the same bytes */
    double quad[HW_FP_READINGS][8];
    int fill[HW_FP_READINGS], top[HW_FP_READINGS];
#endif
} hw_line_key;

/* the reading of a crop as a fingerprint: 8 digits (ll, digits), and with shifts 7 and 9 digits */
#ifdef HW_LEAN_SEARCH
/* board: neither the digit probabilities (3 KB per reading) nor a copy of the reader outputs (classes x frames floats)
   are kept. The reading holds the hash of its crop and its index in the check's line key: the outputs are found again
   in the memo by hash and size, or the crop is cut again from the key and read again when the memo was emptied
   meanwhile (hw_memo_again); the digit probabilities are computed again from them. Same values. */
typedef struct {
    uint64_t hash;
    int part;                     /* the crop's index in the line key of the check */
    double ll;
    int shifts;
    double ll7, ll9;
} hw_fp_reading;
#else
typedef struct {
    const hw_line_memo *memo;
    double ll, digits[8 * 16];
    int shifts;
    double ll7, digits7[7 * 16], ll9, digits9[9 * 16];
} hw_fp_reading;
#endif

enum { HW_FP_UNCHECKED = 0, HW_FP_VERIFIED = 1, HW_FP_MISMATCH = 2 };

/* the fingerprint read on the line (readings of its crops) and its check against the seeds */
#ifdef HW_LEAN_SEARCH
/* board: the readings last, the check taken with room for the crops of its lines only (HW_FP_CHECK_SIZE) and kept
   with its n readings only */
typedef struct hw_fp_check {
    int n;
    const hw_line_key *key;       /* the crops of the readings */
    double digits[8 * 16];
    char text[9];
    int status, checked, rank;
    double match_probability;
    char matched[9];
    hw_fp_reading readings[HW_FP_READINGS];
} hw_fp_check;
#define HW_FP_CHECK_SIZE(k) (offsetof(hw_fp_check, readings) + (size_t)(k) * sizeof(hw_fp_reading))
#else
typedef struct hw_fp_check {
    int n;
    hw_fp_reading readings[HW_FP_READINGS];
    double digits[8 * 16];
    char text[9];
    int status, checked, rank;
    double match_probability;
    char matched[9];
} hw_fp_check;
#define HW_FP_CHECK_SIZE(k) sizeof(hw_fp_check)
#endif

/* a fingerprint check left pending, its candidates compared when the budget allows */
typedef struct {
    hw_fp_check *check;
    const hw_line_key *line;
    const hw_pool_entry *candidates[HW_POOL];
    int ncandidates;
    const int32_t *order;
    double min_seed_probability;
    int numbered;
    hw_crop *fingerprint, *fingerprint_other;
    const hw_layout *layout;
    hw_crop **code_crops;
    int ncode_crops;
} hw_pending;

/* fingerprints the photo may still compute (left), the pending checks, the seeds already compared with a line */
typedef struct {
    int left;
    int npending;
    hw_pending *pending[HW_PENDING];
    int ncompared;
    struct {
        const int32_t *seed;
        int n;
        const hw_line_key *line;
    } compared[HW_COMPARED];
} hw_budget;

int hw_check_fingerprint(hw_ctx *ctx, hw_seed_reading *reading, const hw_pool *pool, int trim, hw_budget *budget,
                         int now, hw_seed_reading *out);
int hw_resolve_fingerprints(hw_ctx *ctx, hw_budget *budget, hw_seed_reading *out);

/* the reading of the seed of the photo of the context, and the trust of a reading (hw_seed.c) */
int hw_read_seed(hw_ctx *ctx, hw_seed_reading *out, hw_not_found *nf);

int hw_analyze(hw_ctx *ctx, const hw_word_reading *words, int n, const uint8_t *doubtful, double min_seed_probability,
               hw_analysis *out);
int hw_read_layout(hw_ctx *ctx, const hw_layout *l, double min_seed_probability, hw_seed_reading *out, hw_pool *pool,
                   hw_plausible *plausible);

/* columns of lines */
typedef struct {
    hw_ids *col;
    int n;
} hw_cols;

/* the slots of the words anchored on the line numbers: columns, orders, number of each word */
typedef struct {
    hw_cols columns;
    int count;
    hw_orders orders;
    int32_t *number_of;           /* the number box of each word */
    uint8_t *synthetic;           /* words found by no word box */
} hw_anchored;

/* boxes and detections (hw_search.c) */
int hw_box_new(hw_ctx *ctx);
int hw_box_copy(hw_ctx *ctx, int id);
#if defined(HW_MEMORY_STATS) && defined(HW_LEAN_SEARCH)
/* bench builds: the call site of each copy noted (the boxes live at the search need's peak, per site: NEEDBOX) */
void hw_stat_box_site(int box, const char *file, int line);
#define hw_box_copy(ctx, id) hw_box_copy_noted((ctx), (id), __FILE__, __LINE__)
static inline int hw_box_copy_noted(hw_ctx *ctx, int id, const char *file, int line)
{
    const int c = (hw_box_copy)(ctx, id);
    if (c >= 0)
        hw_stat_box_site(c, file, line);
    return c;
}
#endif
void hw_boxes_back(hw_ctx *ctx, int n);
/* a trial dropped (board, HW_LEAN_SEARCH): the search part and the box table cut back to where they were before it
   (HW_TRIAL_MARK(name) taken before the trial), when nothing kept refers to what the trial made; no-ops on the
   desktop */
#ifdef HW_LEAN_SEARCH
void hw_trial_back(hw_ctx *ctx, uint8_t *mark, int n);
#define HW_TRIAL_MARK(name) uint8_t *const name##_mark = ctx->search.next; const int name##_boxes = ctx->nboxes
#define HW_TRIAL_BACK(name) hw_trial_back(ctx, name##_mark, name##_boxes)
#else
#define HW_TRIAL_MARK(name)
#define HW_TRIAL_BACK(name) ((void)0)
#endif
void hw_box_quad(const hw_obox *b, const double *margins, double *q);
void hw_box_center(const hw_obox *b, double *x, double *y);
hw_ids hw_ids_take(hw_ctx *ctx, int n);
void hw_to_photo(const hw_det *d, double u, double v, double *x, double *y);
int hw_detect(hw_ctx *ctx, const int *region, hw_det *d);
int hw_detections(hw_ctx *ctx, hw_det **out);
/* geometry, ink (hw_search.c) */
int hw_covers(const hw_obox *line, double x, double y, double margin, double across);
int hw_covered(const hw_ctx *ctx, const hw_ids *lines, int box);
double hw_median_height(hw_ctx *ctx, const hw_ids *boxes);
int hw_touches_frame(const double *q, double w, double h, double margin);
int hw_column_at_edge(hw_ctx *ctx, const hw_ids *lines, double w, double h);
void hw_row_bounds(const hw_ctx *ctx, int b, const hw_ids *others, double following, double *before, double *after);
/* 1 if a pixel of the central band of the box (0.3 heights each side of its center line) has a word probability
   of at least `written`, else 0; < 0 on error */
int hw_band_written(hw_ctx *ctx, const hw_det *d, int box);
int hw_crop_reduced(hw_ctx *ctx, int factor, const double *quad, int fill, uint8_t **out, int *rows, int *cols);
int hw_stats_background(hw_ctx *ctx, const hw_det *d, int box, double *out);
int hw_off_sheet(hw_ctx *ctx, const hw_det *d, const hw_ids *boxes, uint8_t *flags);
int hw_crossed_out(hw_ctx *ctx, const hw_det *d, const hw_ids *boxes, uint8_t *flags);
int hw_ink_strip(hw_ctx *ctx, const hw_det *d, int box, double a0, double a1, double span, uint8_t **out,
                 int *rows, int *cols);
int hw_ink_reach(hw_ctx *ctx, const hw_det *d, int box, double before, double after, double gap, double *out);
int hw_ink_slot(hw_ctx *ctx, const hw_det *d, int box, double *out);
int hw_ink_line(hw_ctx *ctx, const hw_det *d, int b, const hw_ids *others, double following, double gap, double *out);
int hw_ink_extend(hw_ctx *ctx, const hw_det *d, const hw_cols *cols, const hw_ids *others, const uint8_t *skip,
                  double gap);

/* lines, columns, grids of the boxes (hw_layout.c) */
int hw_copies(hw_ctx *ctx, const hw_ids *boxes, hw_ids *out);
#if defined(HW_MEMORY_STATS) && defined(HW_LEAN_SEARCH)
/* bench builds: the copies of hw_copies noted with the call site of hw_copies */
int hw_copies_noted(hw_ctx *ctx, const hw_ids *boxes, hw_ids *out, const char *file, int line);
#define hw_copies(ctx, boxes, out) hw_copies_noted((ctx), (boxes), (out), __FILE__, __LINE__)
#endif
int hw_word_count(const hw_cols *cols);
int hw_valid_count(const hw_ctx *ctx, int n);
int hw_group_boxes(hw_ctx *ctx, const hw_ids *boxes, hw_cols *out);
void hw_sort_ids(hw_ctx *ctx, hw_ids *ids, int by_a0);
int hw_rows_boxes(hw_ctx *ctx, const hw_ids *boxes, double h, hw_cols *out);
int hw_piece_count(const hw_ctx *ctx, const hw_ids *row, double h);
int hw_grid_boxes(hw_ctx *ctx, const hw_ids *boxes, hw_cols *out);
int hw_aligned_boxes(hw_ctx *ctx, const hw_ids *boxes, hw_cols *out);
int hw_row_words_boxes(hw_ctx *ctx, const hw_ids *boxes, int chained, hw_cols *out);
int hw_merged_line(hw_ctx *ctx, const hw_ids *row);
int hw_word_columns(hw_ctx *ctx, const hw_ids *boxes, hw_cols *out);
int hw_closes(hw_ctx *ctx, double *spans, int n, double c0, double c1, double h);
int hw_bridged_columns(hw_ctx *ctx, const hw_ids *boxes, hw_cols *columns, hw_cols *removed_rows);
int hw_double_lines(hw_ctx *ctx, const hw_cols *columns, const hw_ids *boxes);

/* line numbers (hw_numbers.c) */
int hw_numbers_before_boxes(hw_ctx *ctx, const hw_ids *lines, const hw_ids *numbers);
int hw_link_numbers_boxes(hw_ctx *ctx, const hw_det *d, const hw_ids *lines, const hw_ids *numbers, int32_t **pairs);
int hw_split_at_numbers_boxes(hw_ctx *ctx, const hw_ids *words, const hw_ids *numbers, hw_ids *out);
int hw_candidate_orders(hw_ctx *ctx, const hw_cols *columns, hw_orders *out);
int hw_numbers_contradict(const hw_orders *orders, const int *values);
int hw_order_by_numbers(hw_ctx *ctx, const hw_orders *orders, double *const *probabilities, const int *lengths);
int hw_numbered_columns(hw_ctx *ctx, const hw_ids *words_in, const hw_ids *numbers, hw_cols *out);
int hw_anchored_slots(hw_ctx *ctx, const hw_det *d, const hw_ids *words_in, const hw_ids *numbers, int use_reach,
                      int fill_slots, hw_anchored *out);

/* lines tried as the fingerprint or the code (hw_find.c) */
int hw_judge(hw_ctx *ctx, const hw_crop *c);
int hw_judge_margin(hw_ctx *ctx, const hw_crop *c);
int hw_judge_code(hw_ctx *ctx, const hw_crop *c);
hw_crop *hw_fp_crop(hw_ctx *ctx, const hw_det *d, int box, const double *margins, int *err);
hw_crop *hw_read_crop(hw_ctx *ctx, const hw_det *d, hw_crop *c, int *err);
int hw_with_number(hw_ctx *ctx, int line, const hw_ids *numbers, int after);
int hw_among_lines(hw_ctx *ctx, const hw_det *d, const hw_cols *columns, int count, const hw_ids *boxes,
                   const hw_ids *numbers, hw_cols *out_columns, hw_fp_line *found);
void hw_sort_longest_first(hw_ctx *ctx, hw_ids *ids);
int hw_in_document(const hw_ctx *ctx, const hw_det *d, double x, double y, int g);
int hw_channel_fingerprint(hw_ctx *ctx, const hw_det *d, int g, const hw_cols *columns, int loose, int role,
                           const double (*margins)[3], int nm, int left_out, hw_fp_line *found);
int hw_code_among_lines(hw_ctx *ctx, const hw_det *d, const hw_cols *columns, int count, hw_cols *out, int *line,
                        hw_crop **crop);

/* the search of the words (hw_words.c): 1 and the layout, 0 and the cause, < 0 on error (-2: a singular crop) */
int hw_find_words(hw_ctx *ctx, int crossed, int merged, hw_layout *out, hw_not_found *nf);

void hw_fill_polygon(const double *quad, int count, int w, int h, uint8_t *m);

/* The boxes and the cards of a detection from its maps (d->maps, d->mh, d->mw; the frame and the scale set). */
int hw_det_decode(hw_ctx *ctx, hw_det *d);

/* The maps of a detection (hw_maps.c). hw_maps_size: bytes of a store of mh x mw maps holding `capacity` values;
   hw_maps_new: an empty store; hw_maps_row: row `row` of map `channel` (mw values; a row is complete when its last
   map is given, maps given in any order before it), a hw8_maps_fn; hw_maps_bit: bit (y, x) of mask k;
   hw_maps_value: the value of list v at (y, x) (its mask set there); hw_maps_components: the connected components
   (8 neighbours) of mask k with at least `least` pixels, numbered by their first pixel in raster order, their (y, x)
   pixels one after the other in raster order and their cumulated ends (without a leading 0) in out_arena, work in
   scratch; their count or -1. hw_maps_component_runs: the same components as runs (each component's runs in raster
   order, which lists its pixels in the same order), run ends and pixel ends (both cumulated, without a leading 0) in
   out_arena. hw_card_label: 1 + the card kernel of the detection holding pixel (y, x), else 0. */
#if !defined(HW_MAPS_CAPACITY) && defined(HW_MAPS_VALUES)   /* a board build: a fixed number of values */
#define HW_MAPS_CAPACITY(mh, mw) ((void)(mh), (void)(mw), (int)(HW_MAPS_VALUES))
#endif
#ifndef HW_MAPS_CAPACITY   /* values a store holds: by default every value the lists can hold */
#define HW_MAPS_CAPACITY(mh, mw) ((int)HW_MV_LISTS * (mh) * (mw))
#endif
size_t hw_maps_size(int mh, int mw, int capacity);
hw_maps *hw_maps_new(hw_arena *a, const hw_ctx *ctx, int mh, int mw, int capacity);
#ifdef HW_LEAN_SEARCH
/* the store complete (every row received): its row buffer given back and its values not written, when they are the
   last requests of the arena (nothing otherwise) */
void hw_maps_done(hw_arena *a, hw_maps *m);
#endif
void hw_maps_row(void *maps, int row, int channel, const float *values);
int hw_maps_bit(const hw_maps *m, int k, int y, int x);
float hw_maps_value(const hw_maps *m, int v, int y, int x);
int hw_maps_components(const hw_maps *m, int k, int least, hw_arena *scratch, hw_arena *out_arena,
                       hw_px **pixels, int32_t **ends);
int hw_maps_component_runs(const hw_maps *m, int k, int least, hw_arena *scratch, hw_arena *out_arena, hw_run **runs,
                           int32_t **run_ends, int32_t **ends);
int hw_card_label(const hw_det *d, int y, int x);
#ifdef HW_LEAN_SEARCH
/* board: after the decoding, the store keeps only what the search reads (the link map, the card and written masks);
   the masks kept moved to the start of `mask` (hw_maps_keep_masks). hw_det_too_small (hw_words.c): 1 when the
   words are too small to be read, 0 if not, < 0 on error */
void hw_maps_keep_masks(hw_maps *m);
int hw_det_too_small(hw_ctx *ctx, const hw_det *d);
#endif
/* the link map of a detection as the search reads it. HW_LINK_CODED (board): hw_det_code_link codes the link map of a
   store over its own place (hw_link_encode, through the scratch part) once the maps are decoded, and gives the map
   back (m->link NULL); 0, or HW_FAIL */
#ifdef HW_LINK_CODED
int hw_det_code_link(hw_ctx *ctx, hw_maps *m);
#define HW_DET_LINK(d) ((const hw_link_map *)(d)->maps->link_code)
#else
#define HW_DET_LINK(d) ((const hw_link_map *)(d)->maps->link)
#endif
/* hw_card_of on the cards of the detection */
int hw_det_card_of(const hw_det *d, double x, double y, double shrink);

/* The memo of the crops: the key of a crop (FNV-1a of its size and pixels), its entry if read already, else NULL.
   Also used by the fuzzing targets (tools/hw_inject.c). */
uint64_t hw_crop_hash(const uint8_t *p, int w, int h);
hw_line_memo *hw_memo_find(hw_ctx *ctx, const uint8_t *pixels, int w, int h, uint64_t hash);

#endif
