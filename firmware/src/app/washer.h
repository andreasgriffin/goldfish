#pragma once
#include <stdint.h>

// Center punch dots on a steel washer: the hole punch backup's layout. Sizes
// are an M8 x 24 washer's (DIN 9021: 24 mm across, 8.4 mm hole), in hundredths
// of a millimetre from its centre, x to the right and y down. Only the counts matter on a real washer; the
// places are where the screen draws them.
//
// Front: one dot at 12 o'clock by the edge, then the word's number (0001 to
// 2048) as dots, one digit per quarter, clockwise from that dot: up to five in
// one row mid-ring; more in two rows, five outside and the rest nearer the hole. No other dot goes past
// WASHER_CLEAR, so the 12 o'clock dot stands out.
// Back: the word's place in the seed, one dot per place, round a ring halfway
// between the hole and WASHER_CLEAR (past twelve, in the gaps between the first twelve).
struct WasherDot {
    int16_t x, y;
};

constexpr int WASHER_R = 1200, WASHER_HOLE = 420;
constexpr int WASHER_CLEAR = 970;                    // the rim from here out is the 12 o'clock dot's alone
constexpr int WASHER_FRONT_MAX = 37, WASHER_BACK_MAX = 24;

// out[0] is the 12 o'clock dot. Returns how many dots, or 0 for a number that is no word's.
int washer_front(int number, WasherDot out[WASHER_FRONT_MAX]);
// place: 1 to 24. Returns how many dots, or 0 for no such place.
int washer_back(int place, WasherDot out[WASHER_BACK_MAX]);
