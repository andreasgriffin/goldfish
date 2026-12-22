#pragma once
#include <stdint.h>

#define WR_H 32
#define WR_W 192
#define WR_T 48
// Haller's blank, A-Z and 0-9 classes. Its space class is merged into blank.
#define WR_C 37
#define WR_MIN_MARGIN 5.0f

struct WordResult {
    int word;
    float margin;
};

// Haller-2 Lite uses a 56 KiB heap workspace and a 20 KiB loan from the idle
// preview buffer for the decoder, ink map and logits.
#define WR_LEND_BYTES (20 * 1024)
bool word_reader_init(void *lend = nullptr);
void word_reader_free();
bool word_reader_holds(const void *lend);
bool word_reader_haller_available();
bool word_reader_haller_read(const uint8_t *strip, bool (*allowed)(int), WordResult *out);
bool word_reader_read(const uint8_t *strip, bool (*allowed)(int), WordResult *out);

void platform_parallel(void (*fn)(void *), void *a, void *b);
