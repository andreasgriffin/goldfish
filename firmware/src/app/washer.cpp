#include "washer.h"

#include <math.h>

// Dots sit in the middle of the ring between the hole and WASHER_CLEAR; a digit
// past five takes two rows, either side of that middle.
static const float MARK_R = 1110, MID_R = (WASHER_HOLE + WASHER_CLEAR) / 2.0f, ROW1_R = MID_R + 100, ROW2_R = MID_R - 100;

// r from the centre, deg clockwise from 12 o'clock
static WasherDot at(float r, float deg) {
    float a = deg * 3.14159265f / 180.0f;
    return {(int16_t)lroundf(r * sinf(a)), (int16_t)lroundf(-r * cosf(a))};
}

// n dots on one arc, `step` degrees apart, centred on `mid`
static int row(int n, float r, float mid, float step, WasherDot *out) {
    for (int i = 0; i < n; i++) out[i] = at(r, mid + (i - (n - 1) / 2.0f) * step);
    return n;
}

int washer_front(int number, WasherDot out[WASHER_FRONT_MAX]) {
    if (number < 1 || number > 2048) return 0;
    int n = 0;
    out[n++] = at(MARK_R, 0);
    const int digits[4] = {number / 1000, number / 100 % 10, number / 10 % 10, number % 10};
    for (int q = 0; q < 4; q++) {
        int d = digits[q], first = d < 5 ? d : 5;
        float mid = q * 90 + 45;
        n += row(first, d > 5 ? ROW1_R : MID_R, mid, 15, out + n);
        n += row(d - first, ROW2_R, mid, 18, out + n);
    }
    return n;
}

int washer_back(int place, WasherDot out[WASHER_BACK_MAX]) {
    if (place < 1 || place > WASHER_BACK_MAX) return 0;
    // one ring, halfway between the hole and the rim kept clear; past twelve, in the gaps
    for (int i = 0; i < place; i++) out[i] = at(MID_R, i < 12 ? i * 30 : (i - 12) * 30 + 15);
    return place;
}
