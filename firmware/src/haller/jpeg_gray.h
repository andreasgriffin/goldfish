#pragma once
// A small baseline JPEG encoder for gray pictures. On the board it re-encodes the luma of the camera's JPEG
// (src/haller/jpeg_regray.c) as the picture the Haller reading takes through src/haller/jpeg_rows.c. Standard
// luminance tables scaled by quality as libjpeg does, standard Huffman tables, one restart marker after every row of
// 8x8 blocks (any band of rows can then be decoded on its own). The picture is given a row of blocks (8 rows) at a
// time, so no whole picture is needed.
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t dc_code[12], ac_code[256];
    uint8_t dc_len[12], ac_len[256];
} jpeg_huff;

typedef struct {
    uint8_t *out;
    size_t cap, n;
    uint32_t acc;   // bits not written yet, in the low `bits` bits
    int bits;
    int full;       // out ran out of room
} jpeg_sink;

typedef struct {
    jpeg_sink s;
    jpeg_huff huff;
    uint8_t q[64];
    int w, h, block_rows, row;   // row: the next row of blocks
} jpeg_gray_enc;

// Starts a w x h picture of quality 1-100 into out (cap bytes): writes the headers.
void jpeg_gray_begin(jpeg_gray_enc *e, int w, int h, int quality, uint8_t *out, size_t cap);
// The next row of blocks: `rows` rows (8, or fewer for the picture's last one; the last row is then repeated), w
// pixels each, `stride` bytes apart.
void jpeg_gray_rows(jpeg_gray_enc *e, const uint8_t *pixels, int stride, int rows);
// Ends the picture. Returns the size of the JPEG, or 0 if it doesn't fit in cap or rows are missing.
size_t jpeg_gray_end(jpeg_gray_enc *e);

// The whole picture at once (w x h gray pixels, rows `stride` bytes apart). Returns the size or 0.
size_t jpeg_gray_encode(const uint8_t *pixels, int w, int h, int stride, int quality, uint8_t *out, size_t cap);

// A color JPEG as a camera makes it, for the simulator and the checks: YCbCr 4:2:2 (16x8 MCUs), standard luminance and
// chrominance tables scaled by quality, no restart markers. The gray pixels are its luma; its chroma is neutral (128).
size_t jpeg_camera_encode(const uint8_t *pixels, int w, int h, int stride, int quality, uint8_t *out, size_t cap);

#ifdef __cplusplus
}
#endif
