// The board's side of the Haller reading. The whole picture is not kept (480x360 bytes, more than the RAM the
// signer can lend beside the engine's blocks): the reading is meant to take the camera's own JPEG of the picture (in
// the camera's frame buffer), re-encoded by the app as a gray JPEG with restart markers and decoded a band of rows at
// a time (haller/README.md). The camera's JPEG mode is not written yet, so both hooks have no picture and the signer
// reads the page with its own word reader.
#include <stddef.h>
#include <stdint.h>
#include <pico/time.h>
#include "../app/qrscan.h"

// The engine paces its progress calls by a monotonic clock that the board's C library lacks (HALLER_PLATFORM_CLOCK):
// the microseconds since boot.
extern "C" int64_t haller_platform_clock_us(void) { return (int64_t)time_us_64(); }

const uint8_t *platform_camera_picture(int *width, int *height) {
    *width = *height = 0;
    return nullptr;
}

const uint8_t *platform_camera_jpeg(size_t *size) {
    *size = 0;
    return nullptr;
}
