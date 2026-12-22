/* Movement of the page between the two captures of the two-pass detector, from 1-D profiles of the pictures.
 *
 * The rows callback of hw8_detector_run adds every picture row it gives to the profile of its pass
 * (hw8_motion_add): the sum of each row and the sum of each column. After the run, hw8_motion_shift compares the
 * profiles of the two passes and gives the shift (dx, dy) of the second capture against the first that minimizes the
 * mean absolute difference of the profiles over their overlap (integers only). A caller that finds a shift larger
 * than the detector tolerates (2 picture pixels on the benches) takes a new second capture.
 * Memory: 2 x 2 x HW8_MOTION_MAX_SIDE x 4 bytes (8 KB), whatever the picture size. */
#ifndef HW8_MOTION_H
#define HW8_MOTION_H
#include <stdint.h>

#define HW8_MOTION_MAX_SIDE 512

typedef struct {
    int width, height;
    int32_t rows[2][HW8_MOTION_MAX_SIDE];   /* sum of each picture row, per pass */
    int32_t cols[2][HW8_MOTION_MAX_SIDE];   /* sum of each picture column, per pass */
} hw8_motion;

/* an empty pair of profiles for pictures of height x width (both at most HW8_MOTION_MAX_SIDE); 0, or -1 */
int hw8_motion_init(hw8_motion *m, int height, int width);
/* rows y .. y + n - 1 of the picture of pass 1 or 2 (n rows of width bytes) */
void hw8_motion_add(hw8_motion *m, int pass, int y, int n, const uint8_t *rows);
/* the shift of pass 2 against pass 1 within +-max pixels per axis (each axis on its own profile) */
void hw8_motion_shift(const hw8_motion *m, int max, int *dx, int *dy);
#endif
