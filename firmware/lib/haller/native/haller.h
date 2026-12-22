/*
 * haller.h: reading of a handwritten BIP39 seed from a grayscale photo.
 *
 * haller_read() reads one photo into a plain struct that can be copied freely. Corrections by the user go through
 * haller_confirm(), which never reads the photo again.
 *
 * Memory: the library allocates nothing. The weights are read in place from a blob given by the caller; the model and
 * the context live in blocks of the caller, each aligned on 16 bytes. A context reads one photo at a time and is not
 * thread-safe.
 * Cryptography: the BIP32 fingerprint of a seed is computed by the host (haller_set_fingerprint). The library has only
 * the SHA-256 of the BIP39 checksum (one block, handwriting.c), run on every candidate seed.
 * Arithmetic: C99, compiled with -ffp-contract=off; results are bit-identical on x86, ARMv6 (Pi Zero) and the RISC-V
 * cores of the ESP32-P4. Every function of the reading whose last bits could depend on the platform is its own
 * (hw_math.h); of the C library only ceil, exact everywhere, is called.
 * Secrets: the context and the result hold seed words. haller_wipe() clears the context; the caller clears its
 * copies of haller_result.
 */
#ifndef HALLER_H
#define HALLER_H
#include <stddef.h>
#include <stdint.h>

#define HALLER_MAX_WORDS       24
#define HALLER_MAX_CANDIDATES  30
#define HALLER_NO_WORD         0xFFFF   /* no BIP39 word (empty suggestion, unread candidate) */
#define HALLER_MAX_SIDE        16384    /* the largest width or height of a photo */

typedef enum {
    HALLER_OK           =  0,
    HALLER_ERR_ARGUMENT = -1,   /* null pointer, no fingerprint function, image too small, stride < width, word or
                                   position out of range, a result not made by haller_read */
    HALLER_ERR_MEMORY   = -2,   /* block smaller than haller_memory_size() */
    HALLER_ERR_MODEL    = -3,   /* weights blob of another format or version */
    HALLER_ERR_HOST     = -4,   /* the fingerprint function or the row source of the host failed */
} haller_error;

typedef enum { HALLER_NOT_FOUND, HALLER_LOW, HALLER_MEDIUM, HALLER_HIGH, HALLER_VERIFIED } haller_status;

typedef enum {
    HALLER_FAILURE_NONE, HALLER_FAILURE_NO_WORDS, HALLER_FAILURE_WORDS_CUT_OFF, HALLER_FAILURE_CARD_CUT_OFF,
    HALLER_FAILURE_TOO_SMALL, HALLER_FAILURE_WRONG_COUNT,
} haller_failure;

typedef enum {   /* by priority: the first that applies is reported */
    HALLER_CAVEAT_NONE, HALLER_CAVEAT_FINGERPRINT_MISMATCH, HALLER_CAVEAT_CARD_AT_EDGE, HALLER_CAVEAT_AMBIGUOUS_ORDER,
    HALLER_CAVEAT_NUMBERS_DISAGREE, HALLER_CAVEAT_UNKNOWN_WORD, HALLER_CAVEAT_NO_FINGERPRINT,
} haller_caveat;

typedef enum { HALLER_LINE_ABSENT, HALLER_LINE_UNREADABLE, HALLER_LINE_MATCH, HALLER_LINE_MISMATCH } haller_line;

typedef struct { float x, y; } haller_point;          /* pixels of the photo */

typedef struct {
    uint16_t word;                                     /* BIP39 index of the word proposed */
    uint8_t doubtful, confirmed;
    uint8_t candidates;                                /* readings kept, most likely first */
    uint16_t candidate[HALLER_MAX_CANDIDATES];         /* BIP39 indices */
    double log_likelihood[HALLER_MAX_CANDIDATES];      /* double, as computed: haller_confirm must find the same seed */
    haller_point outline[4];                           /* the word on the photo */
    uint8_t paper;                                     /* gray of the paper, fill outside the photo (haller_word_image) */
} haller_word;

typedef struct {
    haller_status status;
    haller_status confidence;                          /* LOW, MEDIUM or HIGH: the level of status without the
                                                          verification by the fingerprint (NOT_FOUND if no seed) */
    haller_failure failure;
    int found_count;
    haller_caveat caveat;
    int checksum_valid;
    int count;                                         /* 0, or 12 to 24 (haller_read_words: its count) */
    haller_word words[HALLER_MAX_WORDS];
    haller_line fingerprint;
    char fingerprint_text[9];                          /* as read, NUL-terminated; "" if not read */
    haller_line check_code;                            /* UNREADABLE: a line that may hold a code, not read as one */
    char check_code_text[8];                           /* "RGN KXR"; "" if not read */
    uint16_t suggestion[HALLER_MAX_WORDS];             /* word suggested by the code, or HALLER_NO_WORD */
    int review_optional;
    uint8_t review_order[HALLER_MAX_WORDS];
    uint8_t state[256];                                /* private: flags of the reading and seeds of the fingerprint and
                                                          of the code, read by haller_confirm and haller_choices */
} haller_result;                                       /* about 9 KB; holds no pointer */

typedef enum {
    HALLER_STAGE_LOAD, HALLER_STAGE_FIND, HALLER_STAGE_CLOSER, HALLER_STAGE_LINES, HALLER_STAGE_NUMBERS,
    HALLER_STAGE_ORDER, HALLER_STAGE_WORDS, HALLER_STAGE_REREAD, HALLER_STAGE_FINGERPRINT, HALLER_STAGE_CODE,
} haller_stage;

typedef struct {
    float fraction;                                    /* 0 to 1, never decreases */
    haller_stage stage;
    int done, total;                                   /* -1 when not counted */
    int attempt, attempt_kind;                         /* 1, 2…; 0 first, 1 as a list, 2 without crossed-out words */
    int document, document_kind, document_count;       /* -1 before a document is found; kind: 0 card12, 1 card24, 2 list */
    int document_settled;
    haller_point document_outline[4];
    int word;                                          /* -1, or the word read: its index in the layout found */
    uint16_t word_read;                                /* its first reading (BIP39 index) */
    haller_point word_outline[4];
} haller_progress;

/* Display only: called from the reading, at most every 0.1 s and on each change of stage or word; returns nothing. */
typedef void (*haller_progress_fn)(const haller_progress *progress, void *user);

/* The model on a weights blob (resources/haller/haller-2.bin; a file mapped, or flash on the ESP32-P4), aligned on 16
 * bytes and kept as long as the model: its arrays are read in place. `memory`: haller_model_memory_size() bytes for
 * the model and the weights it reorders for the path of the build (none on x86, the 3x3 layers on ARM, the detector
 * padded on the ESP32-P4). HALLER_ERR_MODEL for a blob of another format, or of a detector without the channels of
 * Haller-2. */
typedef struct haller_model haller_model;
int haller_model_open(haller_model **model, const void *blob, size_t size, void *memory, size_t memory_size);
size_t haller_model_memory_size(const void *blob, size_t size);   /* 0 if the blob cannot be read */

/* Bytes needed to read a photo of width x height, whatever its stride: the cache of the outputs of the networks (a
 * cache: emptied when full), the work of one call, the objects of the photo (their worst case on the benches, plus a
 * share per pixel). A photo whose rows are contiguous (stride == width) needs width x height bytes less. */
size_t haller_memory_size(int width, int height);

/* Bytes enough for haller_confirm and haller_choices only (about 0.5 MB): a result can be corrected in another
 * context than the one that read it, on the same model, so that the block of the reading is released as soon as the
 * reading is done (the ESP32-P4: the block of a reading is most of its free memory). haller_read in such a context
 * returns HALLER_ERR_MEMORY. */
size_t haller_review_memory_size(void);

/* A context on `size` bytes of `memory`: at least haller_review_memory_size(), and haller_memory_size() of a photo
 * to read it. */
typedef struct haller_ctx haller_ctx;
int haller_init(haller_ctx **ctx, const haller_model *model, void *memory, size_t size);
void haller_wipe(haller_ctx *ctx);                     /* clears the block; the context must be initialized again */

/* A context whose parts are three blocks of the caller instead of one, for a device that lends buffers it does not
 * use during a reading (a camera frame, a preview buffer, the heap): `ctx_memory` (haller_ctx_memory_size() bytes)
 * for the context itself, `memo` for the cache of the outputs of the networks (a smaller cache makes a reading
 * slower, down to a floor set by the build, MEMO_FLOOR, measured: below it some pages return HALLER_ERR_MEMORY, so
 * haller_init_parts refuses a smaller one with HALLER_ERR_MEMORY), `scratch` for the work of one call (at least the
 * size the build sets, SCRATCH_BYTES, or HALLER_ERR_MEMORY), `search` for the objects of the photo (a block too small
 * for a page makes haller_read return HALLER_ERR_MEMORY). Each block aligned on 16 bytes. haller_read then needs the
 * rows of the photo contiguous (stride == width). The end of haller_read, haller_confirm and haller_choices work in
 * the largest of the three blocks (the analysis of the candidates kept, up to REVIEW_BYTES: about 74 KB for 24 words
 * with a beam of 64); a smaller one makes them return HALLER_ERR_MEMORY. haller_wipe clears what the readings wrote
 * in the three blocks. */
size_t haller_ctx_memory_size(void);
int haller_init_parts(haller_ctx **ctx, const haller_model *model, void *ctx_memory, size_t ctx_size, void *memo,
                      size_t memo_size, void *scratch, size_t scratch_size, void *search, size_t search_size);

/* The BIP32 fingerprint of the master key of a mnemonic, computed by the host with its own cryptography: the
 * BIP39 words separated by one space (`length` bytes, not NUL-terminated, no passphrase) into the first 4 bytes of
 * HASH160 of the compressed public key. Returns 0, or non-zero on failure (the reading then fails). Called at most
 * 3 times per photo, from haller_read. */
typedef int (*haller_fingerprint_fn)(const char *mnemonic, size_t length, uint8_t fingerprint[4], void *user);

/* The fingerprint function of the host for the next readings of `ctx` (after haller_init), required by haller_read:
 * the library holds no cryptography, the host has its own (embit on the Pi; the firmware of the ESP32-P4). */
void haller_set_fingerprint(haller_ctx *ctx, haller_fingerprint_fn fn, void *user);

/* Reads the seed written on a gray photo (width x height, at most HALLER_MAX_SIDE each, rows `stride` bytes apart).
 * Returns HALLER_OK and fills `result`, with status HALLER_NOT_FOUND and its failure when no seed is found: not an
 * error. On an error, `result` is cleared. */
int haller_read(haller_ctx *ctx, const uint8_t *gray, int width, int height, int stride,
                haller_progress_fn progress, void *user, haller_result *result);

/* Reads the first `count` words of a seed of count + 1 words (11, 14, 17, 20 or 23), as for the calculation of its
 * last word: the same search and reading of the words as haller_read, without the BIP39 checksum, the fingerprint
 * and the Word Check Code, which need the whole seed. The page may hold the last line left blank, or no last line; a
 * last word written there is left out of the result. The status is LOW, MEDIUM or HIGH (the confidence of the reader
 * in the words alone, never HALLER_VERIFIED), checksum_valid is 0, the fingerprint and the Word Check Code are
 * HALLER_LINE_ABSENT, review_optional is 0. No fingerprint function is needed. haller_confirm and haller_choices work
 * on its result. HALLER_ERR_ARGUMENT for another count. */
int haller_read_words(haller_ctx *ctx, const uint8_t *gray, int width, int height, int stride, int count,
                      haller_progress_fn progress, void *user, haller_result *result);

#ifdef HW_ROW_SOURCE
/* Device builds with HW_ROW_SOURCE: the photo is not held whole by the caller (e.g. kept as a JPEG). `rows` writes
 * rows y0..y1-1 of the photo (width bytes each, contiguous) into `out` and returns 0, or non-zero on failure. The
 * engine asks for groups of 16 rows starting at a multiple of 16 (the end clipped to the height), in any order,
 * several times per reading. `band` (band_size bytes, at least 16 x width; a multiple of 16 rows of it is used)
 * holds the rows asked last; the engine clears it before returning. The same reading as haller_read and
 * haller_read_words on the same pixels; a failure of `rows` makes the reading return HALLER_ERR_HOST. */
typedef int (*haller_rows_fn)(void *user, int y0, int y1, uint8_t *out);
int haller_read_rows(haller_ctx *ctx, haller_rows_fn rows, void *rows_user, int width, int height, uint8_t *band,
                     size_t band_size, haller_progress_fn progress, void *user, haller_result *result);
int haller_read_words_rows(haller_ctx *ctx, haller_rows_fn rows, void *rows_user, int width, int height, int count,
                           uint8_t *band, size_t band_size, haller_progress_fn progress, void *user,
                           haller_result *result);
#endif

/* The word at `position` set to `word` by the user: a new result, computed from the candidates kept in `in`.
 * Never makes HALLER_VERIFIED a reading that was not; keeps it while every confirmed word is the word of the
 * verified seed. `in` and `out` may be the same struct. */
int haller_confirm(haller_ctx *ctx, const haller_result *in, int position, uint16_t word, haller_result *out);

/* Up to `max` readings of `position` compatible with the other confirmed words, most probable first: their number,
 * or HALLER_ERR_*. */
typedef struct { uint16_t word; float probability; } haller_choice;
int haller_choices(haller_ctx *ctx, const haller_result *result, int position, haller_choice *out, int max);

/* Crop of a word, rectified to out_width x out_height gray bytes (for display). */
int haller_word_image(const uint8_t *gray, int width, int height, int stride, const haller_word *word,
                      uint8_t *out, int out_width, int out_height);

/* EXPERIMENTAL, not part of BIP39: the Word Check Code (WCC) of a mnemonic (draft "Word Check Code" 0.3.0, formerly "Mnemonic Check Code"), six capitals in
 * two groups, "RGN KXR", for the user to write under the last word when backing up the seed. `words`: `count` BIP39
 * indices, 12 to 24 by 3 (the BIP39 checksum is not checked). The code is as secret as the words. */
int haller_check_code(const uint16_t *words, int count, char out[8]);

const char *haller_bip39_word(uint16_t index);         /* static table of the 2 048 words */
int haller_bip39_index(const char *word);              /* -1 if not a BIP39 word */
const char *haller_error_text(int error);
#endif
