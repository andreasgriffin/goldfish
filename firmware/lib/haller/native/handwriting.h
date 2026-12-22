/*
 * Handwritten word recognition: integer word network, dictionary decoding and
 * flood fill used to find the seed card on the photo.
 *
 * Pure C99, no allocation: the caller provides the work buffers, whose sizes
 * are given by hw_network_work_size() and hw_decoder_work_size().
 */
#ifndef HANDWRITING_H
#define HANDWRITING_H

#include <stddef.h>
#include <stdint.h>

/* Two cores (HW_PARALLEL, the ESP32-P4): hw_parallel2, given by the program, runs fn(ctx, 0) and fn(ctx, 1) at the same
 * time, one on each core, and returns when both are done. hw_halves runs both halves, on the two cores with
 * HW_PARALLEL, one after the other otherwise; the halves of a computation write separate outputs, each computed as
 * on one core. */
#if defined(HW_PARALLEL)
void hw_parallel2(void (*fn)(void *, int), void *ctx);
#endif
static inline void hw_halves(void (*fn)(void *, int), void *ctx)
{
#if defined(HW_PARALLEL)
    hw_parallel2(fn, ctx);
#else
    fn(ctx, 0);
    fn(ctx, 1);
#endif
}

/* Floor of the fingerprint lattice in float: a probability, or a state relative to the largest state of its frame,
 * below 2^-56 is set to 0. A product of two kept values is then at least 2^-112, a normal float, and the lattice
 * computes no subnormal number: a processor that handles subnormals in software (the VFP of the ARM1176) runs at its
 * normal speed. A comparison and a choice on every target, the same bits everywhere (no flush-to-zero mode). */
#define HW_LATTICE_FLOOR 0x1p-56f
static inline float hw_lattice_floor(float x)
{
    return x < HW_LATTICE_FLOOR ? 0.0f : x;
}

#define HW_INPUT_HEIGHT 32
#define HW_NUM_CLASSES 37   /* 0: CTC blank, 1-26: a-z, 27-36: 0-9 */
#define HW_FIRST_DIGIT 27
#define HW_SPACE_CLASS 37   /* multitask readers: space between two written tokens */
#define HW_MAX_CLASSES 38

/*
 * Quantized word network (layout written by haller.quantize).
 *   conv 3x3 1->c1, max 2x2 ; conv 3x3 c1->c2, max 2x2 ;
 *   conv 3x3 c2->c3, max (2,1) ; conv 3x3 c3->c3, max (2,1) ;
 *   columns -> vectors of 2*c3 ; conv1d k3 -> hidden ; conv1d k3 dilation 2
 *   -> hidden ; conv1d k1 -> classes.
 * Activations are 12-bit integers in int16, channels last. Layer i has int16
 * weights w[i], int32 biases b[i] and int32 requantization multipliers m[i]
 * (fixed point, 16 fractional bits). The output layer has int16 weights wo
 * and float scales so and biases bo: logit = accumulator * so + bo.
 * c1, c2, c3 and hidden must be even (pairs of int16 per 32-bit load).
 * classes: number of output classes, HW_NUM_CLASSES or HW_MAX_CLASSES (a
 * multitask reader, whose class HW_SPACE_CLASS is the space); 0 is read as
 * HW_NUM_CLASSES.
 */
typedef struct {
    int c1, c2, c3, hidden;
    const int16_t *w[6];
    const int32_t *b[6];
    const int32_t *m[6];
    const int16_t *wo;
    const float *so, *bo;
    int classes;
    /* optional (NULL: unused), filled by hw_network_pack: weights of layers
     * 1-5 reordered for the scalar path, see hw_network_pack */
    const uint32_t *wp[6];
} hw_network;

/*
 * Reordering of the weights of layers 1-5 (3x3 and 1D convolutions) for the
 * scalar path (ARM smlad, HW_GENERIC): [O/4][tap][C/2][4] pairs of int16, so
 * that the four outputs of a group read one contiguous stream (one LDM per
 * pair of channels on ARM). Same outputs, bit for bit (sums modulo 2^32).
 * hw_network_pack_size: bytes of the buffer (0 on the x86 vector path, which
 * does not use it); hw_network_pack: fills buf (4-byte aligned) and sets
 * net->wp. A layer whose sizes do not fit (O not a multiple of 4) keeps the
 * plain weights.
 */
#define HW_NETWORK_PACK 1
size_t hw_network_pack_size(const hw_network *net);
void hw_network_pack(hw_network *net, void *buf);

/*
 * HW_PIE_PACKS (ESP32-P4 vector path with its reordered copies): the copies may
 * be written once, before the build, into the weights blob (entry "pie.packs",
 * the bytes hw_network_pack then hw_detector_pack write, each at a multiple of
 * 16 bytes) and read there in place: hw_network_pack_attach and
 * hw_detector_pack_attach set net->wp to `buf` without writing, and set to NULL
 * the plain weights of the layers they cover, which the vector path no longer
 * reads. The memory of the model then holds no copy of the weights.
 */
#if !defined(HW_GENERIC) && !defined(HW_SIMD) && !defined(HW_UNPACKED) && defined(__riscv_xespv)
#define HW_PIE_PACKS 1
#endif
void hw_network_pack_attach(hw_network *net, const void *buf);

/* Prefix tree of the dictionary, nodes stored parent before child (node 0:
 * root). Letters are class indices 1-36. */
typedef struct {
    int nodes, words;
    const int32_t *parent;   /* nodes */
    const int16_t *letter;   /* nodes */
    const int32_t *word_end; /* words: node of the last letter of each word */
} hw_trie;

/* Number of output frames for an ink map of the given width. */
int hw_frames(int width);

size_t hw_network_work_size(const hw_network *net, int width);

/* Number of output classes of the network (see hw_network). */
int hw_network_classes(const hw_network *net);

/*
 * Logits (hw_network_classes(net) x hw_frames(width), class-major) of the ink map
 * img (HW_INPUT_HEIGHT x width, row-major, 0 paper, 255 ink).
 * work: at least hw_network_work_size() bytes, 4-byte aligned.
 * Returns the number of frames.
 */
int hw_network_logits(const hw_network *net, const uint8_t *img, int width, void *work, float *out);

/* In place log-softmax over the classes of each frame: HW_NUM_CLASSES
 * classes, or `classes` of them. */
void hw_log_softmax(float *z, int frames);
void hw_log_softmax_classes(float *z, int classes, int frames);

size_t hw_decoder_work_size(const hw_trie *trie);

/*
 * CTC log-likelihood of every dictionary word (out: trie->words values) given
 * log-probabilities lp (HW_NUM_CLASSES x frames). A prefix of blanks and
 * digits is allowed before the word (line numbers). States more than beam
 * below the best state of the previous frame are dropped (beam 0: exact);
 * words whose states were all dropped get about -1e30.
 * work: at least hw_decoder_work_size() bytes, 4-byte aligned.
 */
void hw_word_scores(const hw_trie *trie, const float *lp, int frames, float beam, void *work, float *out);
/*
 * The same for log-probabilities of `classes` classes (HW_NUM_CLASSES or
 * HW_MAX_CLASSES): with HW_MAX_CLASSES, the prefix before the word also takes
 * the space class (a line number, a separator read as a blank, then a space
 * before the word); the word itself takes blanks only between its letters.
 */
void hw_word_scores_classes(const hw_trie *trie, const float *lp, int classes, int frames, float beam, void *work,
                            float *out);

/*
 * Word detector: fully convolutional network finding the words, the line
 * numbers and the cards on a photo reduced to HW_DETECTOR_WIDTH x
 * HW_DETECTOR_HEIGHT (layout written by haller.detector.quantize).
 *   e1-e4: conv 3x3, max 2x2 ; e5, e6: conv 3x3 ; e7: conv 3x3, max 2x2 ;
 *   e8: conv 3x3 ; d4 = conv 3x3 (e6 + up(e8)) ; d3 = conv (e3 + up(d4)) ;
 *   d2 = conv (e2 + up(d3)) ; d1 = conv (e1 + up(d2)) ; output conv 3x3 on d1
 * where up() is a nearest upsampling by 2 and + a channel concatenation.
 * Same arithmetic as the word network: layer i has int16 weights w[i]
 * ([O][3][3][C]), int32 biases b[i], requantization multipliers m[i] and
 * channels[i] outputs (multiples of 4, even sums of concatenated channels);
 * the output layer has int16 weights wo and float scales so and biases bo.
 */
/* input size of the detector (multiples of 32); a build for another camera picture may set its own */
#ifndef HW_DETECTOR_WIDTH
#define HW_DETECTOR_WIDTH 288
#endif
#ifndef HW_DETECTOR_HEIGHT
#define HW_DETECTOR_HEIGHT 384
#endif
#define HW_DETECTOR_LAYERS 12
#define HW_DETECTOR_OUTPUTS 11

typedef struct {
    int channels[HW_DETECTOR_LAYERS];
    const int16_t *w[HW_DETECTOR_LAYERS];
    const int32_t *b[HW_DETECTOR_LAYERS];
    const int32_t *m[HW_DETECTOR_LAYERS];
    const int16_t *wo;
    const float *so, *bo;
    /* optional (NULL: unused), filled by hw_detector_pack */
    const uint32_t *wp[HW_DETECTOR_LAYERS];
} hw_detector;

/* The same reordering as hw_network_pack for the 3x3 layers of the detector
 * (first layer and output layer excepted). */
size_t hw_detector_pack_size(const hw_detector *net);
void hw_detector_pack(hw_detector *net, void *buf);
void hw_detector_pack_attach(hw_detector *net, const void *buf);   /* HW_PIE_PACKS, see hw_network_pack_attach */

size_t hw_detector_work_size(const hw_detector *net);

/*
 * Output maps (HW_DETECTOR_OUTPUTS x HW_DETECTOR_HEIGHT / 2 x
 * HW_DETECTOR_WIDTH / 2, channel-major) of the grayscale image img
 * (HW_DETECTOR_HEIGHT x HW_DETECTOR_WIDTH, row-major).
 * work: at least hw_detector_work_size() bytes, 4-byte aligned.
 */
void hw_detector_maps(const hw_detector *net, const uint8_t *img, void *work, float *out);

/*
 * 8-connected components of mask (h x w, nonzero: in): labels (h x w) set to
 * 1..n in raster order of the first pixel of each component, 0 outside.
 * work: at least h * w int32 values. Returns n.
 */
int hw_components(const uint8_t *mask, int h, int w, int32_t *labels, int32_t *work);

/*
 * Frames of the CTC lattice of a fingerprint line, in floats; at each frame
 * the states are divided by the largest one, whose log is added to log_scale.
 * p (classes x frames, class-major, probabilities), digit masks (batch x length x 16); prefix
 * tables labels, valid, differs (count x longest), last (count),
 * same_as_last (count x 16), hex_classes (16). The state start (count),
 * q_on, q_off (count x longest), h_on, h_off (count x batch x length x 16)
 * and log_scale is updated in place. If not NULL, entering (frames x batch x
 * length x 16) receives at each frame the probability entering each digit
 * state, summed over the prefixes, and scales (frames) log_scale before the
 * frame (-inf once the lattice is empty).
 * work: at least count * (batch * length * 17 + 16 + longest) floats. The log scales (log_scale,
 * scales) are in double.
 */
void hw_fp_lattice(const float *p, int classes, int frames, const float *mask, int batch, int length,
                   int count, int longest, const int32_t *labels, const float *valid, const float *differs,
                   const int32_t *last, const uint8_t *same_as_last, const int32_t *hex_classes,
                   float *start, float *q_on, float *q_off, float *h_on, float *h_off, double *log_scale,
                   float *entering, double *scales, float *work);

/*
 * hw_seed_beam: beam of the seed analysis (see hw_analysis_run in harness.h).
 * positions: number of words (12, 15, 18, 21
 * or 24); options: at most `stride` readings per position, counts[k] of them
 * for position k, index of the word in the BIP39 list words[k * stride + j]
 * and log-probability logq[k * stride + j], most probable first. At each
 * position, every combination of the beam is extended by every reading whose
 * log-probability sum is at least that of the best combination plus the best
 * reading less max_log_ratio; the combinations are sorted by decreasing
 * log-probability (equal ones keep their order) and the first `width` kept.
 * Writes the n combinations of the last position (returned): log-probability
 * out_logp[i], its exponential out_p[i], reading chosen at each position
 * out_options[i * positions + k], 1 in out_valid[i] if the words pass the
 * BIP39 checksum (always 1 when `checksum` is 0: positions may then be 1 to
 * 24); and per position and reading the sum of out_p over the
 * valid combinations (valid_sums) and over all of them (beam_sums), both
 * positions x stride, added in the order of the combinations.
 * work: hw_seed_beam_work_size(positions, stride, width) bytes.
 */
/* BIP39 checksum of n word indices (below 2048), n = 3 to 24 by 3: 1 if valid, 0 if not, -1 for another n */
int hw_bip39_checksum_ok(const int32_t *index, int n);

size_t hw_seed_beam_work_size(int positions, int stride, int width);
int hw_seed_beam(int positions, int stride, const int32_t *counts, const int32_t *words, const double *logq,
                 int width, double max_log_ratio, int checksum, double *out_logp, double *out_p, int32_t *out_options,
                 uint8_t *out_valid, double *valid_sums, double *beam_sums, void *work);

/*
 * Word image normalization.
 * hw_box_mean: mean of a (h x w float32) over a (2r+1) x (2r+1) window, edges
 * replicated, through the integral image in doubles, rounded to float32 into
 * out. work: (h + 2r + 2) * (w + 2r + 2) doubles. With HW_FLOAT_BOX (for a
 * processor without double in its FPU), the same bits through an integral
 * image in uint32_t: a must hold integers from 0 to 255, as every caller gives.
 * hw_remove_long_runs: out = mask without its horizontal runs of at least
 * min_length pixels (h x w bytes, 0 or 1).
 */
void hw_box_mean(const float *a, int h, int w, int r, double *work, float *out);
void hw_remove_long_runs(const uint8_t *mask, int h, int w, int min_length, uint8_t *out);

/*
 * Order statistics for a percentile interpolated as numpy.percentile does: the k-th and
 * (k + 1)-th smallest of the n values of a (float32 if is_double is 0, else
 * float64; k + 1 < n, or k = n - 1 for the largest twice), as doubles in
 * out[0], out[1]. Returns 1 without computing them if a holds a NaN.
 * work: n values of the type of a.
 */
int hw_order_pair(const void *a, int is_double, int n, int k, double *out, void *work);

/*
 * Resize of a grayscale image (h x w bytes) to oh x ow bytes with the BOX
 * (filter 0) or BILINEAR (filter 1) filter of Pillow up to 12.2
 * (libImaging/Resample.c, ImagingResample on the whole image, 8 bits per
 * pixel): coefficients in doubles, normalized to fixed point (22 bits), the
 * horizontal pass first, then the vertical one. Pillow 13 runs the vertical
 * pass first when the height shrinks more than twice as much as the width,
 * which changes pixels by one gray level; this copy keeps the engine
 * independent of the Pillow version.
 * hw_resample_work_size: bytes of work for these sizes and filter.
 * Returns 0, or -1 for an invalid size or filter.
 */
size_t hw_resample_work_size(int w, int h, int ow, int oh, int filter);
int hw_resample_l(const uint8_t *in, int w, int h, int ow, int oh, int filter, void *work, uint8_t *out);

#ifdef HW_ROW_SOURCE
/*
 * Row source of the photo (HW_ROW_SOURCE, device builds): the photo is not held whole; `fn` writes rows y0..y1-1
 * (w bytes each, contiguous) into `out` and returns 0, or nonzero on failure (e.g. a JPEG decoded by rows). The rows
 * are kept in a band of the caller (`rows` rows of w bytes, a multiple of HW_ROW_ALIGN); a row outside the band is
 * fetched with the rows around it, asked by groups of HW_ROW_ALIGN rows from a multiple of HW_ROW_ALIGN (the MCU rows
 * of a JPEG). hw_rowsrc_row returns the row y (valid until the next call); after a failure of `fn` every row reads as
 * zeros and `failed` stays set: the caller checks it after each operation. `fetched` counts the rows asked of `fn`.
 */
#define HW_ROW_ALIGN 16
typedef struct {
    int (*fn)(void *user, int y0, int y1, uint8_t *out);
    void *user;
    uint8_t *band;
    int w, h, rows;               /* the photo w x h, the band holds `rows` rows */
    int b0, b1;                   /* rows held: [b0, b1) */
    int failed;
    long fetched, calls;          /* rows asked of fn, calls of fn */
} hw_rowsrc;
/* the source on `band` (band_size bytes: rows of w bytes, rounded down to a multiple of HW_ROW_ALIGN, at least
   HW_ROW_ALIGN); 0, or -1 when the band is too small */
int hw_rowsrc_init(hw_rowsrc *s, int (*fn)(void *, int, int, uint8_t *), void *user, int w, int h, uint8_t *band,
                   size_t band_size);
const uint8_t *hw_rowsrc_miss(hw_rowsrc *s, int y);
static inline const uint8_t *hw_rowsrc_row(hw_rowsrc *s, int y)
{
    if (y >= s->b0 && y < s->b1)
        return s->band + (size_t)(y - s->b0) * s->w;
    return hw_rowsrc_miss(s, y);
}
/* the rows [y0, y1] about to be read (a crop): fetched together when they fit in the band and are not all held */
void hw_rowsrc_want(hw_rowsrc *s, int y0, int y1);
#endif

#ifdef HW_LEAN_RESAMPLE
/*
 * The same resampling, one output row at a time (board: the detector input made from the photo as the network asks
 * for its rows). The input is read in place with a row pitch (`stride` bytes from one row to the next). Rows are
 * computed in order; asking for a row before the last one given starts again from the top (the detector reads its
 * input once per pass). Same bytes as hw_resample_l, row for row. work: hw_resample_stream_size bytes, kept while
 * rows are asked; temp: hw_resample_stream_temp_size bytes, read by hw_resample_stream_init only; both 8-aligned.
 */
typedef struct {
    const uint8_t *in;
#ifdef HW_ROW_SOURCE
    hw_rowsrc *src;               /* NULL, or the rows of the input read from it (rows y0.., columns x0..) */
    int x0, y0;
#endif
    int w, h, stride, ow, oh, kh, kv, next, done;
    const int32_t *ikh, *ikv;
    const int *bh, *bv;
    uint8_t *ring;
} hw_resample_stream;
size_t hw_resample_stream_size(int w, int h, int ow, int oh, int filter);
size_t hw_resample_stream_temp_size(int w, int h, int ow, int oh, int filter);
int hw_resample_stream_init(hw_resample_stream *st, const uint8_t *in, int w, int h, int stride, int ow, int oh,
                            int filter, void *work, void *temp);
/* output row yy (ow bytes) into out; 0, or -1 on error */
int hw_resample_stream_row(hw_resample_stream *st, int yy, uint8_t *out);
#endif

#endif
