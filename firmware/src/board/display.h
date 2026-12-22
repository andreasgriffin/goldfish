#pragma once
#include <lvgl.h>
#include <stddef.h>
#include <stdint.h>

// Bring up the panel and register it with LVGL. Call after lv_init().
lv_display_t *display_init();

#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
// Temporarily lend the idle camera frame buffer to LVGL for large double-buffered
// DMA flushes when the camera and Haller are not using it.
void display_use_shared_buf(uint8_t *buf, size_t n);
void display_release_shared_buf();
#endif
