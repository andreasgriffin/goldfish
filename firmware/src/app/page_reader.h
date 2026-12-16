#pragma once
#include <stdint.h>

// Finds the handwritten words on a photo of a backup (any paper: plain,
// ruled, a printed card; one or more columns; numbered or not) and cuts each
// into a strip for word_reader.
//
//   1. paper brightness per 16x16 block -> ink = clearly darker than its paper
//      (by up to a fifth; less on a page whose darkest strokes are faint)
//   2. tilt: the angle (within +-15 degrees) at which ink rows line up best
//   3. rows: where ink lies along that angle; ruled lines are too thin to count
//   4. words: within a row, ink separated by a gap wider than the row height;
//      a letter run into the one below it (a blurry still) is cut between the rows
//   5. order: columns left to right, then rows top to bottom. A column starts
//      where several words start (columns are left-aligned; a long word may
//      reach under the next one), and starts closer than a word is wide are
//      one (a printed row number joins some words, not others); specks far smaller than the page's words
//      are dropped, pieces of one word in a column's row joined, and two
//      words run together across a column's start cut apart
//   6. not words: a short piece on the dark table's edge (a card's corner),
//      and a heading over a column (a card's printed "FINGERPRINT", a title)
//   7. gaps: where a column skips a row (a word too faint to find), a guessed
//      word in its place, so the words after it keep their numbers
// Each word is cut along the tilt into a WR_H x WR_W strip, its row filling
// about two thirds of the height, the way the strips were made for training.
//
// No perspective correction yet: a photo taken at a steep angle won't line up.
// Every buffer is wiped and freed before page_find returns; Page holds only
// geometry.

#define PAGE_MAX_WORDS 160

struct PageWord {
    float u0, u1, v0, v1;   // the word's box along the tilt (u across, v down)
    float u_text;           // where its letters start: u0 without a row number joined in front
    int column;             // reading order: columns, then top to bottom within one
    bool guessed;           // no ink found here, but the rows around it leave a gap for a word
    bool unsure;            // as narrow as a stray, kept for a short word that reaches up and down ("day"): a word only if read
    bool edge;              // every letter is next to the table round the page: a corner if short, kept only in a column
    bool apart;             // off the columns, not on a row of theirs (a title, a note): after them in reading order
};

struct Page {
    int w, h;
    float cos_a, sin_a;     // tilt: u = x cos + y sin, v = -x sin + y cos
    int n;
    PageWord words[PAGE_MAX_WORDS];
};

// gray: w x h, one byte per pixel. False if no rows of words were found.
bool page_find(const uint8_t *gray, int w, int h, Page *page);
// The strip of page->words[i], WR_H x WR_W (word_reader.h).
void page_strip(const uint8_t *gray, const Page *page, int i, uint8_t *strip);
// The same strip cut from a sharper picture of the same view, `zoom` times
// page->w x page->h, of which only rows [y0, y0 + rows) are given (a band:
// the board can't hold the whole picture), with the word moved by (dx, dy)
// pixels of that picture. page_strip_rows says which rows the strip needs,
// [*y0, *y1), with `margin` more on each side; rows it needs but the band
// lacks are taken from the band's nearest edge. Returns how many columns of
// the strip are the word's (the rest is plain paper).
void page_strip_rows(const Page *page, int i, int zoom, int margin, int *y0, int *y1);
int page_strip_band(const uint8_t *band, int y0, int rows, int zoom, int dx, int dy, const Page *page, int i,
                    uint8_t *strip);
// The sharper picture is a later frame: the hand moves, and the camera's
// bigger output needn't line up exactly. Where word i moved to in it, as
// (*dx, *dy) in its pixels: the band, shrunk by zoom, is slid against `ref`
// (the picture page_find saw, or a copy of it at rw x rh) by up to PAGE_SHIFT
// pixels each way around the word, and the best match wins.
#define PAGE_SHIFT 6
void page_band_shift(const uint8_t *ref, int rw, int rh, const uint8_t *band, int y0, int rows, int zoom,
                     const Page *page, int i, int *dx, int *dy);
// Word i widened to the ink along its row in the band (moved by dx, dy, as
// page_band_shift found): the preview misses faint letters, most often at a
// word's ends. Never into another piece of the row. Before page_strip_band.
void page_band_refine(const uint8_t *band, int y0, int rows, int zoom, int dx, int dy, Page *page, int i);
// Corners of a word's box in image pixels (x0, y0 .. x3, y3), for drawing it.
void page_corners(const Page *page, int i, float xy[8]);
// The Check words list: one slot per piece, in reading order. With more
// slots than the seed has words (`want`, 12 or 24), the pieces that can't be
// words of it go until it has `want`: unread pieces (those set apart from the
// columns first, then the narrowest), then read pieces set apart (a title, a
// fingerprint, a note). Read words in the columns and guessed rows stay; if
// dropping the others isn't enough, or a list taken for 12 words has more
// than 16 slots (it may be a 24-word page), nothing goes (the user removes
// what's extra). pieces[i] is a
// page word, ok[i] whether it was read; keep[i] says whether it stays.
// Returns how many stay.
int page_fit_slots(const Page *page, const uint8_t *pieces, const bool *ok, int n, int want, bool *keep);
