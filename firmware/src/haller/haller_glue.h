#pragma once
// Haller-2 lite in the signer (builds with -DHALLER_READER only; see haller/README.md).
//
// Haller reads a whole handwritten page from one picture: it finds the words, reads them, and checks them against
// the fingerprint or the Word Check Code written on the page when there is one. It needs no memory of its own: during
// a reading it borrows three blocks the signer does not use then, and gives them back wiped:
//   - search: the camera's frame (86,400 bytes on the 2-inch board; 118,784 on the 3.5-inch board): what the reading finds on the page
//   - scratch: one contiguous block (HALLER_SCRATCH_BYTES), from the general heap or the idle LVGL pool:
//     the work of one step. The caller may swap the smaller JPEG/result buffers into the general heap
//     and suspend screen updates when the general heap cannot lend this large block.
//   the largest block (the camera's frame) also holds the last step, the analysis of the words read, once the
//   reading no longer needs what it found there
//   - memo: the idle part of the contiguous scan buffers after the JPEG (the UR decoder's free tail,
//     preview, motion reference and review strip): a cache of what the networks computed; smaller is slower,
//     down to MEMO_FLOOR (set in platformio.ini with a table of 32 entries)
//   - the aligned tail of those buffers for haller_small_bytes(): the unpacked model metadata and context. The int16
//     weights are read in flash with HW_UNPACKED; the int8 networks have their own in-place weights.
// The caller guarantees the JPEG, model/context and memo are disjoint and wipes the whole scan buffer after reading.
#include <stddef.h>
#include <stdint.h>
extern "C" {
#include "haller.h"
}

#define HALLER_SCRATCH_BYTES 75008   // the work of one step (SCRATCH_BYTES of the engine build)

struct HallerBlock {
    uint8_t *p;
    size_t n;
};

// What a reading used of each block, for reports (search: its objects from its start plus the box table that
// grows down from its end).
struct HallerUse {
    size_t memo, scratch, search;      // used
    size_t memo_n, scratch_n, search_n;   // given
    const char *memory_step;             // allocation/initialization/reading phase on HALLER_ERR_MEMORY
    unsigned parallel_jobs;             // split detector/reader jobs dispatched (no picture or seed data)
#ifdef HALLER_LAYER_PROFILE
    uint32_t detector_us[2][15];           // pass 1: e1-e8,d4; pass 2: e1-e3,e1-skip,d3-d1,head; row-source time
#endif
#ifdef SIM_X11
    unsigned reader_runs, reader_columns; // simulator-only counts of actual network work
#endif
};

size_t haller_small_bytes();

// The picture a reading takes: whole (w x h gray, rows contiguous), or row by row from a source, as on the board
// where it is kept as the camera's JPEG and decoded a band of rows at a time (jpeg_rows.h). With a source the engine
// holds only `band`, the last rows it asked for (at least 16 rows of w; HALLER_BAND_ROWS rows are enough), and asks
// again for rows it needs again: the same reading, bit for bit, as from the whole picture.
#define HALLER_BAND_ROWS 32
struct HallerPicture {
    const uint8_t *pixels;     // the whole picture, or nullptr for a source
    haller_rows_fn rows;       // the source: rows [y0, y1) into out, width bytes each; 0, or non-zero on failure
    void *rows_user;
    int w, h;
    HallerBlock band;
};

// Reads the picture in the blocks given. small: haller_small_bytes() bytes, 16-byte aligned.
// scratch: HALLER_SCRATCH_BYTES + 15 bytes (alignment allowance), owned and freed by the caller.
// Returns HALLER_OK and
// fills r (status HALLER_NOT_FOUND when no seed was found), or a HALLER_ERR_*: HALLER_ERR_MEMORY when the page needs
// more memory than this device has, HALLER_ERR_HOST when the source failed. Every block is wiped before it returns.
int haller_page_read(const HallerPicture &pic, void *small, HallerBlock memo, HallerBlock search,
                     HallerBlock scratch, haller_progress_fn progress, void *user, haller_result *r, HallerUse *use);

// Platform hook: the reading's progress, after the screen is drawn (the simulator's SIM_SHOTS takes a screenshot);
// a weak no-op elsewhere.
void platform_haller_progress(const haller_progress *p);
// Allocation-free display progress while LVGL's heap is loaned to Haller.
void platform_haller_wait_progress(unsigned percent);

// The picture of word k of r, rectified, ow x oh gray bytes. From a source, the rows around the word are decoded into
// work first (as many as it holds: the word is cut to them, the rest filled with the paper's gray); work is wiped.
bool haller_page_word_image(const HallerPicture &pic, const haller_result *r, int k, uint8_t *out, int ow, int oh,
                            HallerBlock work);
