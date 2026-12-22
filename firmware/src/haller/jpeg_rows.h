#pragma once
// Rows of a grayscale JPEG picture decoded on demand (Haller's row source on the board, where the 480x360 picture is
// kept as the camera's JPEG). The picture must be baseline with a restart marker after every row of MCUs (one
// restart interval per MCU row): any band of rows is then decoded from its first MCU row, without the rows above it.
// A JPEG without that interval still works, decoded from its top each time (slower). Color JPEGs (YCbCr) give their
// Y component. Uses TJpgDec (src/haller/tjpgd/), its work in the struct (no allocation).
#include <stddef.h>
#include <stdint.h>
#include "tjpgd/tjpgd.h"
#ifdef __cplusplus
extern "C" {
#endif

#define JPEG_ROWS_MAX_MCU_ROWS 128   // pictures up to 1024 rows (8-row MCUs) or 2048 (16-row MCUs)
#define JPEG_ROWS_WORK 4096          // TJpgDec's work: tables and one MCU (enough for a 4:2:2 picture)

typedef struct {
    const uint8_t *jpeg;
    size_t size, at;                 // the file, and the read position of TJpgDec's input
    int width, height, mcu_h, mcu_rows;
    int indexed;                     // 1: offsets of every MCU row's data known
    uint32_t start[JPEG_ROWS_MAX_MCU_ROWS];
    // the band being decoded
    uint8_t *out;
    int y0, y1;
    long decoded_rows;               // MCU rows decoded times their height (cost)
    JDEC jd;
    uint8_t work[JPEG_ROWS_WORK] __attribute__((aligned(8)));
} jpeg_rows;

// Opens the picture; 0, or -1 if it can't be decoded (format, size).
int jpeg_rows_open(jpeg_rows *j, const uint8_t *jpeg, size_t size);
// Rows [y0, y1) of the picture (width bytes each, contiguous) into out; 0, or -1. Matches haller_rows_fn.
int jpeg_rows_read(void *j, int y0, int y1, uint8_t *out);

#ifdef __cplusplus
}
#endif
