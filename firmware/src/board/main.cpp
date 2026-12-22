// Board entry point: brings up the display and touch, then runs the shared UI.
#include <Arduino.h>
#include <lvgl.h>
#include "display.h"
#include "touch.h"
#include "../app/ui.h"

void platform_reboot_to_bootloader() { rp2040.rebootToBootloader(); }

// The second core does one thing: its half of reading a word
// (platform_parallel in word_reader.h). Otherwise it sleeps in WFE.
static void (*volatile core1_fn)(void *);
static void *volatile core1_arg;

void platform_parallel(void (*fn)(void *), void *a, void *b) {
    core1_arg = a;
    __dmb();
    core1_fn = fn;
    __sev();
    fn(b);
    while (core1_fn) __wfe();
    __dmb();   // core1's writes before ours from here
}

// Its own stack (8 KB, from the heap): the default one sits in the scratch RAM
// that core 0's stack otherwise has to itself (8 KB, not 4).
bool core1_separate_stack = true;

void setup1() {}

void loop1() {
    while (!core1_fn) __wfe();
    __dmb();
    core1_fn(core1_arg);
    __dmb();
    core1_fn = nullptr;
    __sev();
}

void setup() {
    lv_init();
    lv_tick_set_cb([]() -> uint32_t { return millis(); });
    display_init();
    if (!touch_init()) {
        // Do not present an apparently usable signer when no pointer exists.
        lv_obj_t *scr = lv_screen_active();
        lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
        lv_obj_t *label = lv_label_create(scr);
        lv_obj_set_width(label, lv_pct(90));
        lv_obj_set_style_text_color(label, lv_color_white(), 0);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
        lv_label_set_text(label, "Touchscreen initialization failed.\n\nCheck its connection and restart.");
        lv_obj_center(label);
        return;
    }
    ui_build();
}

void loop() {
    uint32_t wait = lv_timer_handler();
    delay(wait < 5 ? wait : 5);
}
