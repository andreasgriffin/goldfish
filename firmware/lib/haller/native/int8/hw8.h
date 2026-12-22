/*
 * Haller-2 networks in int8 for microcontrollers (RP2350 class: about 100 KB of working memory, weights read in place
 * from flash). Same networks and same weights as the engine (handwriting.h), quantized after training:
 *
 *   weights   w8 = clip(round_half_even(w16 / 16), -127, 127), one scale per output channel (w16 = 16 * w8);
 *   inputs    the pixels, 0..255 (the engine's input is pixel << 3);
 *   layers    acc = bias + 128 * sum(w8 * a8), modulo 2^32 as in the engine; max pooling of acc; then
 *             a8 = clamp((acc * mul + 2^18) >> 19, 0, 255) if acc > 0, else 0: an unsigned 8-bit activation with
 *             a step of 8 on the engine's 12-bit scale;
 *   outputs   (float)acc * scale + bias, acc of the output layer computed the same way (no bias, no ReLU).
 *
 * These are exactly the values of the int16 engine whose weights are 16 * w8 and whose requantization returns
 * a8 << 3: the int8 networks reproduce that engine bit for bit, on any target (integer arithmetic; the only float
 * operation is the product and sum of the output layers, compiled without contraction).
 *
 * Detector: computed in two passes over the picture, rows streamed from top to bottom, so that no layer output is held
 * whole except the 1/16-scale decoder layer d4:
 *   pass 1  encoder e1-e8 and d4 from the first capture; d4 is kept;
 *   pass 2  e1-e3 again from a second capture, then d3, d2, d1 and the output layer; each row of output maps is given
 *           to the caller as soon as it is computed. The skip connection from e1 into d1 reads a second copy of e1,
 *           computed from picture rows kept for it (cheaper to hold than e1 rows).
 * Each layer output keeps only the rows its consumers still need (a ring of rows). The picture is never stored: the
 * caller supplies its rows on request, once per pass (on a board, from two camera captures taken in bands).
 *
 * Reader: one ink strip (HW8_STRIP_HEIGHT rows), layer after layer in two int8 buffers, convolution and pooling fused
 * (no int32 accumulator arrays).
 *
 * No dynamic allocation: the caller gives a work area of the size returned by the *_work_size functions.
 */
#ifndef HW8_H
#define HW8_H

#include <stddef.h>
#include <stdint.h>

#define HW8_DETECTOR_LAYERS 12
#define HW8_DETECTOR_OUTPUTS 11
#define HW8_READER_LAYERS 6

#ifdef HALLER_LAYER_PROFILE
/* Slots: e1-e8,d4-d1; then the pass-2 e1 skip copy, output head, and input-row source. */
#define HW8_PROFILE_E1_SKIP HW8_DETECTOR_LAYERS
#define HW8_PROFILE_HEAD (HW8_DETECTOR_LAYERS + 1)
#define HW8_PROFILE_ROWS (HW8_DETECTOR_LAYERS + 2)
#define HW8_PROFILE_SLOTS (HW8_DETECTOR_LAYERS + 3)
typedef void (*hw8_profile_fn)(void *ctx, int pass, int slot, int begin);
void hw8_set_profile(hw8_profile_fn fn, void *ctx);
#endif
#define HW8_STRIP_HEIGHT 32

#define HW8_OK 0
#define HW8_ERR_MODEL (-1)    /* missing or malformed entry in the weights blob */
#define HW8_ERR_SIZE (-2)     /* picture size not supported, or work area too small */
#define HW8_ERR_CAMERA (-3)   /* the row callback failed */

/* Second core (optional): fn runs job(arg0) and job(arg1) at the same time, one on each core, and returns when both
 * have finished. The widened kernels then split each row by columns between the two jobs. NULL (default): one core.
 * The results do not depend on it. */
typedef void (*hw8_par_fn)(void *ctx, void (*job)(void *arg), void *arg0, void *arg1);
void hw8_set_parallel(hw8_par_fn fn, void *ctx);

typedef struct {
    const int8_t *w;     /* [O][taps][C] */
    const int32_t *b;    /* [O] */
    const int32_t *m;    /* [O] requantization multipliers (16 fractional bits, as the engine) */
    const uint32_t *ww;  /* optional, the same weights widened (blob entry <name>.wide<G>, G = HW8_GROUP): by groups
                          * of G outputs, [O / G][taps][C / 4][G][2] words, each word two int16 weights (channels
                          * c, c + 2 then c + 1, c + 3 of a group of four); NULL: the int8 kernels are used */
    const uint32_t *wp;  /* optional, one-channel 3x3 layers (entry <name>.pair): per output and kernel row, the words
                          * (w0, w2), (w1, 0), (0, w1) of int16 weights */
    int O, C;
} hw8_layer;

typedef struct {
    int channels[HW8_DETECTOR_LAYERS];
    hw8_layer l[HW8_DETECTOR_LAYERS];   /* e1-e8, d4-d1 */
    const int8_t *wo;                   /* output layer [11][3][3][channels[11]] */
    const uint32_t *wwo;                /* optional, the output layer widened as the hidden layers, padded to 12
                                         * outputs (entry D8.head.wide<G>) */
    const float *so, *bo;               /* its scales and biases */
} hw8_detector;

typedef struct {
    int c1, c2, c3, hidden, classes;
    hw8_layer l[HW8_READER_LAYERS];     /* b1-b4 (3x3), t1, t2 (kernel 3 along the frames, dilation 1 and 2) */
    const int8_t *wo;                   /* output layer [classes][hidden] */
    const float *so, *bo;
} hw8_reader;

/* Points the networks at their arrays in a weights blob (format HWB1, entries D8.* and R8.*, written by
 * hw8_ref.py pack, then widen); the arrays are read in place. det or rdr may be NULL. */
int hw8_open(const void *blob, size_t size, hw8_detector *det, hw8_reader *rdr);

/* ---------- detector ---------- */

/* Rows [y, y + n) of capture `pass` (1 or 2) of the picture (width bytes per row, 0 paper, 255 ink, as the engine's
 * detector input), written to dst. Returns 0, or nonzero to stop. */
typedef int (*hw8_rows_fn)(void *ctx, int pass, int y, int n, uint8_t *dst);

/* One row of one output map: row `row` of map `channel` (of HW8_DETECTOR_OUTPUTS maps of (height / 2) x (width / 2)),
 * width / 2 floats, the values of the engine's hw_detector_maps. Rows come in order, the channels of a row in order. */
typedef void (*hw8_maps_fn)(void *ctx, int row, int channel, const float *values);

/* Memory of a run, in bytes (filled by hw8_detector_work_size). */
typedef struct {
    size_t kept;                       /* d4, kept from pass 1 to pass 2 */
    size_t pass1, pass2;               /* rings of rows of each pass (the same area serves both) */
    size_t maps_row;                   /* one row of one output map (floats) */
    size_t temp;                       /* per-pixel accumulators */
    size_t total;                      /* the work area */
    int rows[2][2 + HW8_DETECTOR_LAYERS];   /* rows held per tensor (picture, e1..d1, then the copy of e1 that feeds
                                               d1 in pass 2) in pass 1 and pass 2, 0 if the tensor is not computed in
                                               that pass; d4: all its rows */
    long long macs[2];                 /* multiply-accumulates of the convolutions of each pass (output layer in
                                          pass 2) */
} hw8_det_sizes;

/* Work size for a picture of height x width (both multiples of 32), or 0 if not supported. sizes may be NULL. */
size_t hw8_detector_work_size(const hw8_detector *det, int height, int width, hw8_det_sizes *sizes);

/* Runs both passes. work: at least hw8_detector_work_size() bytes, 4-byte aligned. */
int hw8_detector_run(const hw8_detector *det, int height, int width, hw8_rows_fn rows, hw8_maps_fn maps, void *ctx,
                     void *work, size_t work_size);

/* ---------- student detector (one pass) ---------- */

/* A small detector trained from the Haller-2 detector (haller.student_detector): 3x3 convolutions, some with a dilation
 * along the rows, 2x2 max pooling, one skip connection, then a 1x1 output layer; its 11 maps are at a quarter of the
 * input resolution. Computed in one pass over the picture rows; each row of maps is given to the caller as soon as it
 * is computed (hw8_maps_fn, width / 4 values). Blob entries S8.layout (int32 [layers][4]: input a, input b upsampled
 * by 2 or -1, pooling, dilation; -1 for the picture), S8.l<i>.weight/.bias/.mul, S8.head.weight/.scale/.bias. */
#define HW8_STUDENT_MAX_LAYERS 12

typedef struct {
    int layers;
    int8_t a[HW8_STUDENT_MAX_LAYERS], b[HW8_STUDENT_MAX_LAYERS], pool[HW8_STUDENT_MAX_LAYERS],
        dil[HW8_STUDENT_MAX_LAYERS];
    hw8_layer l[HW8_STUDENT_MAX_LAYERS];
    const int8_t *wo;                   /* output layer [11][channels of the last layer] */
    const float *so, *bo;
} hw8_student;

int hw8_open_student(const void *blob, size_t size, hw8_student *s);

/* Work size for a picture of height x width (multiples of 8), or 0. sizes: rows[0][] and pass1 are filled. */
size_t hw8_student_work_size(const hw8_student *s, int height, int width, hw8_det_sizes *sizes);

/* Maps of (height / 4) x (width / 4), row by row (`rows` is called with pass 1). */
int hw8_student_run(const hw8_student *s, int height, int width, hw8_rows_fn rows, hw8_maps_fn maps, void *ctx,
                    void *work, size_t work_size);

/* Maps of an engine at half the input resolution from maps at a quarter: bilinear upsampling by 2 (half-pixel
 * centers, borders repeated), in float32 without contraction: for each output row, the two nearest input rows
 * weighted 3/4 and 1/4 (first along the columns, then along the rows). in: h x w, out: 2h x 2w. */
void hw8_upsample2(const float *in, int h, int w, float *out);

/* ---------- reader ---------- */

/* Padded width of a strip (as the engine: width + 16 empty columns, rounded up to a multiple of 4) and its number of
 * output frames (width / 4, at least 1). */
int hw8_reader_padded_width(int width);
int hw8_reader_frames(int width);

size_t hw8_reader_work_size(const hw8_reader *rdr, int width);

/* Logits (classes x frames, class-major) of an ink strip (HW8_STRIP_HEIGHT x width bytes, 0 paper, 255 ink): the
 * values of the engine's hw_network_logits. Returns the number of frames, or a negative HW8_ERR_*. */
int hw8_reader_logits(const hw8_reader *rdr, const uint8_t *strip, int width, void *work, size_t work_size,
                      float *out);

#endif
