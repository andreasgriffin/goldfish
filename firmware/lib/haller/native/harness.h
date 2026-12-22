/*
 * Harness of the handwriting reader: image operations, decoding of the reader
 * outputs, layout of the boxes and choice of the seed. Where the rounding
 * matters, each function follows the arithmetic of the numpy or Pillow
 * operation it names, so that its results are reproducible bit for bit.
 * Compiled into libhaller.so with handwriting.c; no allocation (work
 * buffers given by the caller) and no function of the C math library, for
 * the ESP32-P4.
 */
#ifndef HW_HARNESS_H
#define HW_HARNESS_H

#include <stddef.h>
#include <stdint.h>
#ifdef HW_ROW_SOURCE
#include "handwriting.h"   /* hw_rowsrc */
#endif

/* one coordinate of a pixel list ((y, x) pairs of the connected components): intptr_t as numpy's indices, int16_t in
   board builds (HW_LEAN_SEARCH: 4 B per pixel instead of 16; the maps are far smaller than 32,768 pixels a side) */
#ifdef HW_LEAN_SEARCH
typedef int16_t hw_px;
#else
typedef intptr_t hw_px;
#endif

/* one run of a connected component: the pixels (y, x0) to (y, x1) of a row (board builds keep components as runs) */
typedef struct {
    int16_t y, x0, x1;
} hw_run;

/*
 * A grayscale image (h x w bytes) reduced by a square factor >= 1: each block
 * averaged with the rounding of Image.reduce(factor) of Pillow 9.4 to 13.0
 * (libImaging/Reduce.c, its specialized loops for factors 2 to 5 and the
 * partial last row and column). out: ((h - 1) / factor + 1) x ((w - 1) /
 * factor + 1) bytes.
 */
void hw_reduce_l(const uint8_t *in, int w, int h, int factor, uint8_t *out);

/*
 * How a word crop becomes the input of the reader: its height, the widest input, the height the crop is first
 * brought to, and the ruled lines removed (runs longer than rule_text_heights heights of text, at least 24 pixels).
 */
typedef struct {
    int input_height;
    int max_input_width;
    int working_height;
    double rule_text_heights;  /* < 0: runs longer than a quarter of the line width */
    double rule_crop_heights;  /* height of the crop in text heights */
} hw_word_settings;

/*
 * Word of a grayscale line (h x w bytes): the ink map of the word
 * (input_height rows of width bytes, written contiguously to out, width
 * returned) and its box (left, top, right, bottom) in line coordinates.
 * Returns 0 if no word is found, -1 for an invalid argument or too small a
 * work. out: input_height x max_input_width bytes.
 * hw_word_work_size: bytes of work for a line of these sizes.
 */
size_t hw_word_work_size(int w, int h, const hw_word_settings *s);
int hw_locate_word(const uint8_t *gray, int w, int h, const hw_word_settings *s, void *work, size_t work_size,
                   uint8_t *out, int *box);

/*
 * The HW_NUM_CLASSES x frames log-probabilities of outputs of `classes` rows
 * (float32), the space of a multitask reader merged into the blank
 * (hw_logaddexpf_np, logaddexp in float32 as numpy computes it).
 */
void hw_merge_space(const float *lp, int classes, int frames, float *out);

/*
 * Scores of n words combining their full and abbreviated forms: out =
 * logaddexp(full, short - penalty) and lead = short - penalty - full where the
 * abbreviated score is finite, else full and -inf (penalty already in
 * float32; abbreviations: 0 to ignore the abbreviated forms).
 */
void hw_combine_forms(const float *full, const float *shortf, int n, float penalty, int abbreviations, float *out,
                      float *lead);
void hw_combine_raw_forms(const float *raw, const int32_t *abbreviable, int abbreviated, int n, float penalty,
                          int abbreviations, float *out, float *lead);

/*
 * Probabilities of the numbers 1 to count (out, doubles) on the outputs lp
 * (classes x frames, float32): the probability that the frames read the
 * digits of the number, any class other than a digit acting as the blank (a
 * repeated digit needs such a frame between its two occurrences).
 * work: hw_number_work_size bytes.
 */
size_t hw_number_work_size(int frames, int count);
void hw_number_probabilities(const float *lp, int classes, int frames, int count, double *work, double *out);

/*
 * Posteriors of the digits of a fingerprint line on the outputs lp (classes x
 * frames, float32): log-likelihood and (length x 16) posteriors by a forward
 * and a backward pass, the lattice tables describing count prefixes of at
 * most longest letters (see hw_fp_lattice). Without a finite likelihood:
 * -inf and uniform posteriors. work: hw_digit_posteriors_work_size bytes.
 */
size_t hw_digit_posteriors_work_size(int frames, int length, int count, int longest);
int hw_digit_posteriors(const float *lp, int classes, int frames, int length, int count, int longest,
                        const int32_t *labels, const double *valid, const double *differs, const int32_t *last,
                        const uint8_t *same_as_last, const int32_t *hex_classes, double *work,
                        double *log_likelihood, double *posterior);

/*
 * Rectified crop of a grayscale photo (h x w bytes): the quad (x, y of its 4
 * corners, clockwise from the top left, doubles) cut out and straightened,
 * with the arithmetic of Image.transform(PERSPECTIVE, BILINEAR,
 * fillcolor=fill) of Pillow 10.0 to 13.0 (Geometry.c), coefficients from
 * hw_homography. size: width and height of the crop (hw_crop_size, mean
 * lengths of opposite sides, at least 4); out: at least capacity bytes.
 * Returns 0, 1 for a singular system (no crop), 2 if the crop exceeds
 * capacity.
 * hw_homography: the 8 coefficients of the perspective mapping the points
 * dst onto the points src (4 points each, as x, y pairs), by LU with partial
 * pivoting (the order of LAPACK dgesv); 1 for a singular system.
 * hw_transform_perspective: the transform alone, coefficients a[8].
 */
void hw_crop_size(const double *quad, int *w, int *h);
int hw_homography(const double *src, const double *dst, double *coefficients);
/* the same on rows `stride` bytes apart (stride >= w; the columns beyond w are never read) */
void hw_transform_perspective_rows(const uint8_t *in, int w, int h, int stride, const double *a, int ow, int oh,
                                   int fill, uint8_t *out);
void hw_transform_perspective(const uint8_t *in, int w, int h, const double *a, int ow, int oh, int fill,
                              uint8_t *out);
int hw_rectified_crop(const uint8_t *photo, int w, int h, const double *quad, int fill, int capacity, uint8_t *out,
                      int *size);

/*
 * Ink columns of a strip (rows x width gray levels, bytes): inked and dark
 * columns (bytes 0 or 1) and the height of the strokes of each column
 * (middle: mean row of the ink relative to the middle of the strip, in half
 * heights, NaN without ink). top, bottom: rows [top, bottom) of the central
 * band; c0, c1: columns [c0, c1) of the reference part (bounds clipped to the
 * strip). Returns 1, 0 if the strip has too little contrast, -1 for an
 * invalid argument or too small a work. work: hw_ink_work_size bytes.
 */
typedef struct {
    double level, contrast, rule, dark, thick, edge;   /* ink_level, ink_contrast, ... of hw_settings */
} hw_ink_settings;

size_t hw_ink_work_size(int rows, int width);

/*
 * The steps of hw_ink_columns without any array of the size of the strip (the same values, read again from the strip
 * when needed). hw_ink_limit: the gray level below which a pixel is a stroke, from the 90th percentile of the strip
 * and the 3rd percentile of rows [top, bottom) x columns [c0, c1) (bounds clipped; an empty part: the ink is the
 * background), each as np.percentile on its float32 values, computed from a histogram of the bytes; 1 and *limit, or
 * 0 if the contrast is below `contrast`. hw_ink_column_dark: column_dark[x] = share of the column below the limit
 * >= dark. hw_ink_clean_rows: the cleaned mask (below the limit, horizontal runs of at least `rule` pixels removed,
 * then pixels whose 3 x 3 box of run pixels, edges replicated, holds fewer than 3 removed) given row after row to
 * fn(user, y, row); work: hw_ink_rows_work_size bytes.
 */
int hw_ink_limit(const uint8_t *strip, int rows, int width, int top, int bottom, int c0, int c1, double level,
                 double contrast, float *limit);
void hw_ink_column_dark(const uint8_t *strip, int rows, int width, float limit, double dark, uint8_t *column_dark);
size_t hw_ink_rows_work_size(int width);
void hw_ink_clean_rows(const uint8_t *strip, int rows, int width, float limit, int rule, void *work,
                       void (*fn)(void *, int, const uint8_t *), void *user);
int hw_ink_columns(const uint8_t *strip, int rows, int width, int top, int bottom, int c0, int c1,
                   const hw_ink_settings *s, void *work, size_t work_size, uint8_t *inked, uint8_t *dark,
                   double *middle);

/*
 * Forward pass on the outputs lp (classes x frames, float32): the
 * log-likelihood of the line under each of `batch` masks (batch x length x
 * 16 doubles, 0 or 1), written to out. Tables: see hw_digit_posteriors.
 * work: hw_fp_forward_work_size bytes.
 */
size_t hw_fp_forward_work_size(int frames, int batch, int length, int count, int longest);
void hw_fp_forward(const float *lp, int classes, int frames, const double *mask, int batch, int length, int count,
                   int longest, const int32_t *labels, const double *valid, const double *differs,
                   const int32_t *last, const uint8_t *same_as_last, const int32_t *hex_classes, double *work,
                   double *out);

/*
 * Probabilities of the numbers 0 to max_number - 1 (out) on the merged outputs lp (HW_NUM_CLASSES x frames, float32):
 * the CTC log-probability of each of `count` label strings (labels: 2 classes per string, lengths[i] of them used)
 * added to the score of its value (values[i]), then the scores normalized. work: max_number + 10 doubles.
 */
void hw_number_ctc(const float *lp, int frames, int count, const int32_t *labels, const int32_t *lengths,
                   const int32_t *values, int max_number, double *work, double *out);

/*
 * Analysis: choice of the seed among the readings of its words (sums plain or
 * compensated, `compensated`: see hw_py_sum).
 * hw_analysis_size: bytes of the state for n positions (3 to 24, by 3; 1 to
 * 24 with no_checksum), at
 * most `stride` readings per position, max_readings and width as in s.
 * hw_analysis_compact: after hw_analysis_run, the state made smaller in place
 * (the beams that are not valid seeds and the work of the run left out), for
 * the functions below; returns its size in bytes.
 * hw_analysis_run: readings of position k: counts[k] words (ids[k * stride +
 * j], their index in the BIP39 list, or >= 2048 for another word) and
 * calibrated scores (scores[k * stride + j]); doubtful: positions marked
 * uncertain after the others, in this order. Returns 0, -1 for an invalid
 * argument or too small a state, -2 if a word followed by the beam is not a
 * BIP39 word.
 * Then, on the state: hw_analysis_result (word ids of the mnemonic, status:
 * 0 invalid, 1 uncertain, 2 valid), hw_analysis_uncertain (i-th uncertain
 * position in the order of marking, and its other words), hw_analysis_valid
 * (the `count` first valid seeds), hw_analysis_word_probability (probability
 * of a word at position k) and hw_analysis_options (the words proposed at
 * position k, at most `count`).
 */
typedef struct {
    int max_readings, width, compensated;   /* max_readings, beam_width, compensated_sum of hw_settings */
    double min_alternative, max_log_ratio;
    double min_confident_word, min_seed_probability, min_plausible_seed;
    int no_checksum;   /* 1: words that are not a whole seed (1 to 24 of them): every combination counts as valid */
} hw_analysis_settings;

size_t hw_analysis_size(int n, int stride, int max_readings, int width);
int hw_analysis_run(void *state, size_t size, int n, int stride, const int32_t *counts, const int32_t *ids,
                    const double *scores, const hw_analysis_settings *s, const int32_t *doubtful, int ndoubtful);
size_t hw_analysis_compact(void *state);
int hw_analysis_result(void *state, int32_t *mnemonic, double *confidence, int32_t *uncertain_count);
int hw_analysis_uncertain(void *state, int i, int32_t *position, int32_t *others);
int hw_analysis_valid(void *state, int count, double *log_p, int32_t *ids);
double hw_analysis_word_probability(void *state, int k, int32_t id);
int hw_analysis_options(void *state, int k, int count, int32_t *ids, double *probabilities);

/*
 * Box of a kernel of n pixels ((y, x) pairs, int64) on maps of map_h x map_w (probability and height, float32 or
 * float64), text direction (ux, uy) = (cos, sin) of its angle, computed by the caller: out = (h, a0, a1, c, score),
 * h the median height times height_scale (at least 1), a0 and a1 the extent along the text widened by 0.5 + h / 4,
 * c the mean center across it, score the mean probability, means by pairwise sums (hw_sum_np). Returns 0, or -1 for
 * an invalid argument (no pixel, pixel outside the maps, too small a work). work: hw_box_work_size(n) bytes.
 */
size_t hw_box_work_size(int n);
/* hw_box_init on the values of the float32 maps at the n pixels, gathered in pixel order (the same results) */
int hw_box_init_f(const int64_t *pixels, int n, const float *probability, const float *height, double ux, double uy,
                  double height_scale, void *work, size_t work_size, double *out);
int hw_box_init(const int64_t *pixels, int n, const void *probability, int probability_double, const void *height,
                int height_double, int map_h, int map_w, double ux, double uy, double height_scale,
                void *work, size_t work_size, double *out);

/*
 * Connected components of a mask: hw_components, then the (y, x) pixels of components 1..n one after the other in
 * raster order (pixels: 2 hw_px values per pixel of a component), component k from ends[k - 1] to ends[k]
 * (ends[0] = 0). labels, work: h * w int32 values; ends: h * w / 2 + 2 values at most (n + 1). Returns n.
 * hw_sigmoid_f: 1 / (1 + exp(-clip(z, -50, 50))) in float32; out may be z.
 */
int hw_component_pixels(const uint8_t *mask, int h, int w, int32_t *labels, int32_t *work, hw_px *pixels,
                        int32_t *ends);
void hw_sigmoid_f(const float *z, size_t n, float *out);

/*
 * Second moments of n pixels ((y, x) pairs, hw_px), for their principal angle: out = (variance of x, variance of
 * y, covariance), means by pairwise sums. work: 3 * n doubles. Returns 0, or -1 without pixel.
 */
int hw_principal_moments(const hw_px *pixels, int n, double *work, double *out);
/* the same with the columns already in work[0, n) and the rows in work[n, 2n) (work: 3n doubles) */
int hw_principal_moments_filled(int n, double *work, double *out);

/*
 * Gap and line test of every word with every number: words and numbers as (a0, a1, c, h)
 * quadruples, following[j]: start of the next column after number j (inf for the last one). gap[k * nn + j] = |b.c -
 * n.c - slope * (b.middle - n.middle) - offset|; on[t * nw * nn + k * nn + j] = 1 if the word is on the line of the
 * number with tolerance[t] (gap < tolerance * max(b.h, n.h), b.a1 > n.a1, b.middle < following - 0.3 n.h).
 */
void hw_line_matrix(const double *words, int nw, const double *numbers, int nn, const double *following,
                    double drift_slope, double drift_offset, const double *tolerance, int nt, double *gap,
                    uint8_t *on);

/*
 * Rows across the document of n boxes sorted by their center c (heights bh): a box joins the row above it if
 * |c - mean c of that row| < same_line * max(h, its height), the mean by a pairwise sum. Writes the row
 * of each box, returns the number of rows.
 */
int hw_rows_across(const double *c, const double *bh, int n, double h, double same_line, int32_t *row);

/*
 * hw_rectified_crop on the photo (w x h) reduced by factor, its pixels computed only where the crop reads them
 * (the arithmetic of hw_reduce_l), quad in reduced pixels. cache, known: (w - 1) / factor + 1 by (h - 1) / factor + 1
 * bytes kept between the crops of the same photo and factor, known zeroed at first (1 where cache holds the pixel);
 * cache NULL: no cache, each reduced pixel computed when read (the same bytes).
 * Returns as hw_rectified_crop, or 3 for an invalid size or factor.
 */
int hw_rectified_crop_reduced(const uint8_t *photo, int w, int h, int factor, const double *quad, int fill,
                              int capacity, uint8_t *out, int *size, uint8_t *cache, uint8_t *known);

/*
 * hw_follow_strokes on n columns (inked, dark: bytes 0 or 1): the span [first, last] extended on each side to the
 * inked columns reached through gaps of at most `gap` columns, stopping at a dark column; out = (first, last).
 * hw_reduced_median: median gray level of a grayscale photo (w x h) reduced by factor (hw_reduce_l), the mean of the
 * two middle values truncated for an even count, or -1 for an invalid argument;
 * work: ((w - 1) / factor + 1) * ((h - 1) / factor + 1) bytes.
 */
void hw_follow_strokes(const uint8_t *inked, const uint8_t *dark, int n, int first, int last, double gap, int *out);
int hw_reduced_median(const uint8_t *photo, int w, int h, int factor, uint8_t *work);
#ifdef HW_ROW_SOURCE
/* HW_ROW_SOURCE: hw_rectified_crop, hw_rectified_crop_reduced (no cache) and hw_reduced_median on the photo of a row
   source (handwriting.h), the same bytes; the crops return 3 and the median -1 when the source failed */
int hw_rectified_crop_src(hw_rowsrc *src, const double *quad, int fill, int capacity, uint8_t *out, int *size);
int hw_rectified_crop_reduced_src(hw_rowsrc *src, int factor, const double *quad, int fill, int capacity,
                                  uint8_t *out, int *size);
int hw_reduced_median_src(hw_rowsrc *src, int factor, uint8_t *work);
#endif

/*
 * Probabilities of `count` fingerprints (fps: count x L digit values 0..15) for a line: from the log-likelihood of
 * each under the line read as exactly L digits (scores, hw_fp_forward), the log-likelihood of the line
 * (log_likelihood), and with `shifts` the reading of the line as L - 1 and L + 1 digits (shift_ll: their
 * log-likelihoods; digits_minus, digits_plus: (L - 1) x 16 and (L + 1) x 16 digit probabilities), mixed with the prior
 * shift_prior per shift. Sums plain or compensated (compensated, see hw_py_sum). Writes out[count].
 */
void hw_fp_mixture(const double *scores, int count, int L, double log_likelihood, int shifts, const double *shift_ll,
                   const double *digits_minus, const double *digits_plus, const int32_t *fps, double shift_prior,
                   int compensated, double *out);

/*
 * Lines of n boxes (a0, a1, c, h and pixels of each, merged in place: union of the extents, center weighted by the
 * pixels, largest height): columns of
 * lines separated by an empty corridor of column_gap median heights, lines merged within same_word heights across
 * the text, or same_line heights when not stacked. Writes the boxes heading each line (heads), column after column,
 * and the number of lines of each column (column_lengths); returns the number of columns (-1: work too small).
 * A box may head lines of two columns (its middle moved into the next column by a merge).
 * heads: n * n values at most; column_lengths: n; work: n * 32 + 64 bytes.
 */
int hw_group_lines(int n, double *a0, double *a1, double *c, double *h, int64_t *px, double column_gap,
                   double same_word, double same_line, int32_t *heads, int32_t *column_lengths, void *work,
                   size_t work_size);

/*
 * Grid of n boxes (copies, merged in place): rows across the document (hw_rows_across), split into
 * words (gaps over grid_word_gap heights), every row but a shorter last one holding the same number m >= 2 of words, at
 * least min_rows_share of them in full, columns not overlapping (medians of their starts and ends). Returns m and
 * writes the word of row r and column j to cells[r * m + j] (-1 past the end of the last row) and the number of rows;
 * 0 if the boxes form no grid, -1 for too small a work. cells: n * n values at most; work: n * 56 + 128 bytes.
 */
int hw_grid_columns(int n, double *a0, double *a1, double *c, double *h, int64_t *px, double grid_word_gap,
                    double min_rows_share, double same_line, int32_t *cells, int32_t *rows_out,
                    void *work, size_t work_size);

/*
 * hw_row_words of n boxes (copies): rows across the document split into words (gaps over grid_word_gap heights), or
 * with `chained` the rows followed from box to box with every box a word; every row but the last holds at least
 * min_row_words words, every word is at least min_row_word_length heights long. Returns the number of rows and
 * writes their words one row after the other (words, n values) and the length of each row; 0 if these conditions
 * fail, -1 for too small a work. work: n * n * 4 + n * 64 + 256 bytes.
 */
/*
 * Columns aligned on the starts of the pieces of n boxes (copies): records 0..n-1 are the boxes, the pieces cut at the
 * start of a column are new records (their share of the pixels; origin: the box they come from), up to `capacity`
 * records (fields arrays of that size); merges in place. Returns the number of columns m and writes the record of row
 * r and column j to cells[r * m + j] (-1 past the end of the last row), the number of rows and of records; 0 if the
 * boxes form no such columns, -1 for too small a work or capacity. work: capacity * 96 + n * 16 + 256 bytes.
 */
int hw_aligned_columns(int n, int capacity, double *a0, double *a1, double *c, double *h, int64_t *px, int32_t *origin,
                       double piece_gap, double alignment, double min_rows_share, double min_cut_length,
                       double min_word_length, double same_line, int32_t *cells, int32_t *rows_out,
                       int32_t *records_out, void *work, size_t work_size);

int hw_row_words(int n, double *a0, double *a1, double *c, double *h, int64_t *px, int chained, int min_row_words,
                 double min_row_word_length, double grid_word_gap, double same_line, int32_t *words,
                 int32_t *lengths, void *work, size_t work_size);

/*
 * Detection: hw_kernel_cover, the share of each of `count` kernels (pixels and ends of hw_component_pixels)
 * on a mask (h x w bytes, row length w); hw_card_centers, the mean column and row of each card kernel; hw_card_of,
 * the card holding the point (x, y): the first card whose kernel label holds the point moved toward its center by
 * `shrink` (kernel_shrink), else the nearest center if the point lies in card_area, else -1 (centers of
 * hw_card_centers, labels and card_area of the detection, h x w); hw_link_score, the mean sigmoid of the link logits
 * (float32, h x w) at points evenly spaced from a to b, work: hypot(b - a) + 2 floats.
 */
void hw_kernel_cover(const hw_px *pixels, const int32_t *ends, int count, const uint8_t *mask, int w, double *out);
void hw_card_centers(const hw_px *pixels, const int32_t *ends, int count, double *out);
int hw_card_of(double x, double y, int count, const double *centers, const int32_t *labels, const uint8_t *card_area,
               int h, int w, double shrink);
/* the link map as stored by the detection: float32, or with HW_LINK_Q 8-bit codes of step 1 / HW_LINK_Q */
#ifdef HW_LINK_Q
typedef int8_t hw_link_t;
static inline hw_link_t hw_link_store(float v)
{
    const float q = v * (float)HW_LINK_Q;
    const float r = q < -128.0f ? -128.0f : q > 127.0f ? 127.0f : q;
    const float f = (float)(int)r, d = r - f;   /* half to even, toward zero first */
    int k = (int)f;
    if (d > 0.5f || (d == 0.5f && (k & 1)))
        k++;
    else if (d < -0.5f || (d == -0.5f && (k & 1)))
        k--;
    return (hw_link_t)k;
}
static inline float hw_link_load(hw_link_t q) { return (float)q / (float)HW_LINK_Q; }
#else
typedef float hw_link_t;
static inline hw_link_t hw_link_store(float v) { return v; }
static inline float hw_link_load(hw_link_t q) { return q; }
#endif
/* the link map as the search reads it. Board (HW_LEAN_SEARCH with HW_LINK_Q): the 8-bit codes coded row by row
 * (hw_link_encode) and decoded on demand, the same codes; otherwise the map itself (h x w hw_link_t) */
#if defined(HW_LEAN_SEARCH) && defined(HW_LINK_Q)
#define HW_LINK_CODED
typedef uint8_t hw_link_map;
/*
 * hw_link_encode: the codes of the map (h x w) coded row by row: h offsets (uint16, bytes from the end of the
 * offsets to the start of each row), then each row from a whole byte: a 4-bit mode, the first code (8 bits), then
 * the w - 1 differences to the code on the left, as Rice codes of parameter `mode` (0 to 7: quotient in unary, ones
 * ended by a zero, then `mode` low bits, of the difference mapped to 0, -1, 1, -2, ... -> 0, 1, 2, 3, ...), or with
 * mode 15 the w - 1 codes as 8 bits each; the mode giving the fewest bits (on a tie: 15, else the lowest parameter).
 * Bits from the high bit of each byte. Returns the bytes written (out NULL: counted only), at most HW_LINK_CODE_BYTES(h, w), or 0 when
 * the offsets cannot hold the size (h * (w + 1) > 65535).
 * hw_link_code_at: the code at (y, x) of a coded map; `cur` keeps the position of the last code decoded, so that
 * reading along a row from left to right decodes each code once (cur->y = -1 before the first call).
 */
#define HW_LINK_CODE_BYTES(h, w) ((size_t)(h) * 2 + (size_t)(h) * ((size_t)(w) + 1))
size_t hw_link_encode(const hw_link_t *raw, int h, int w, uint8_t *out);
typedef struct {
    int y, x, value, mode;
    size_t bit;
} hw_link_cursor;
int hw_link_code_at(const hw_link_map *code, int h, int y, int x, hw_link_cursor *cur);
#else
typedef hw_link_t hw_link_map;
#endif
double hw_link_score(const hw_link_map *link, int h, int w, double ax, double ay, double bx, double by,
                     void *work);

/*
 * Numbers and words, on boxes given as rows of 6 doubles (a0, a1, c, h, ux, uy):
 * hw_numbers_before: 1 if at least three numbers lie just before a word;
 * hw_link_numbers: the (line, number) pairs linked, by decreasing link score (+ 0.5 when near), then increasing gap,
 *   each line and number in one pair at most (out: 2 values per pair; link: the link logits, float32 h x w; work:
 *   nl * nn * 48 + nl + nn + 16 448 bytes), or -1;
 * hw_split_at_numbers: words cut at the numbers inside them, the pieces in order: source word (src), its span (spans,
 *   NaN for the whole word itself) and pixels (out_pixels, -1 for the whole word); nw * (nn + 1) pieces at most;
 *   tmp: nn values.
 */
int hw_numbers_before(const double *lines, int nl, const double *numbers, int nn, double same_line);
int hw_link_numbers(const double *lines, int nl, const double *numbers, int nn, const hw_link_map *link, int h, int w,
                    int link_channel, double link_threshold, double number_gap, double same_line,
                    int32_t *out, void *work, size_t work_size);
int hw_split_at_numbers(const double *words, const int64_t *pixels, int nw, const double *numbers, int nn,
                        double same_line, int32_t *src, double *spans, int64_t *out_pixels, int32_t *tmp);

/*
 * Word Check Code of a seed, Reed-Solomon over GF(2^12) (x^12 + x^6 + x^4 + x + 1), message: version tag, number of words,
 * word indices: hw_cc_parity (r parity symbols), hw_cc_decode (correction mode: the unique codeword
 * differing on the erased positions and at most (r - f) / 2 other symbols, whose words pass the BIP39 checksum;
 * returns 1 with its indices, symbols and the word positions changed, 0 if none or several). All return -1 for
 * more than 64 words, a number of symbols r outside 1..8, or an erasure outside the words or symbols.
 */
int hw_cc_parity(const int32_t *idx, int n, int r, int32_t *out);
int hw_cc_decode(const int32_t *idx, int n, const int32_t *symbols_in, int r, const int32_t *erasures_in, int ne,
                 const int32_t *parity_erasures_in, int npe, int32_t *out_idx, int32_t *out_sym, int32_t *out_pos,
                 int *npos);

/* The free reading of reader outputs (classes x frames, float32): the sum over the frames of the best class, summed
 * pairwise. work: frames floats. */
double hw_free_reading(const float *lp, int classes, int frames, float *work);

/* Median of n doubles as np.median computes it, NaN if n is 0 or a value is NaN. work: 2 * n doubles. */
double hw_median(const double *x, int n, double *work);

/* Sum of n floats from left to right: plain, or compensated (Neumaier), the arithmetic of Python's sum() up to 3.11
   and from 3.12 respectively */
double hw_py_sum(const double *x, int n, int compensated);

#endif
