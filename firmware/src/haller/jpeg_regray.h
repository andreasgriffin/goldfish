#pragma once
// The camera's JPEG re-encoded as the picture the Haller reading takes (src/haller/jpeg_rows.c): its luma decoded by
// TJpgDec one row of MCUs at a time and encoded again by src/haller/jpeg_gray.c as a gray baseline JPEG with a
// restart marker after every row of 8x8 blocks, in one pass. The camera's JPEG may be color (YCbCr 4:2:2 or 4:2:0,
// as the OV5640 makes it) and needs no restart markers. Only a band of one MCU row is held decoded at a time.
#include <stddef.h>
#include <stdint.h>
#include "tjpgd/tjpgd.h"
#include "jpeg_gray.h"
#include "jpeg_rows.h"
#ifdef __cplusplus
extern "C" {
#endif

#define JPEG_REGRAY_MCU_ROWS 16   // rows of the tallest MCU (4:2:0)

typedef struct {
    const uint8_t *src;
    size_t size, at;              // the camera's JPEG and TJpgDec's read position
    uint8_t *band;                // one MCU row of the luma, width bytes per row
    int width, failed;
    JDEC jd;
    jpeg_gray_enc enc;
    uint8_t pool[JPEG_ROWS_WORK] __attribute__((aligned(8)));   // TJpgDec's work
} jpeg_regray_state;

// What a re-encode used of its work block, in bytes.
typedef struct {
    size_t state, decoder, band, total;   // the state (decoder struct, encoder, pool), the pool used, the band
} jpeg_regray_use;

// The work a camera picture `width` pixels wide needs.
size_t jpeg_regray_work_bytes(int width);

// Re-encodes the JPEG src (size bytes) as a gray JPEG of quality 1-100 into out (cap bytes), with `work` (work_n
// bytes, 8-aligned) for the state and the band; the work is wiped before returning. Returns the size of the gray
// JPEG, or 0 if src can't be decoded, the work is too small or the result doesn't fit in cap. use may be null.
size_t jpeg_regray(const uint8_t *src, size_t size, int quality, uint8_t *out, size_t cap, void *work, size_t work_n,
                   jpeg_regray_use *use);

#ifdef __cplusplus
}
#endif
