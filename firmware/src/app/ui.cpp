#include "ui.h"
#include <lvgl.h>
#include <ctype.h>
#include <math.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef SIM_X11
#include <chrono>
#endif
#include <wally_core.h>
#include <src/libs/qrcode/qrcodegen.h>
#include "address_verify.h"
#include "amount.h"
#include "bip85.h"
#include "multisig.h"
#include "page_reader.h"
#include "psbt_review.h"
#include "seed_create.h"
#include "washer.h"
#include "entropy_check.h"
#include "qrscan.h"
#include "seedqr.h"
#include "theme.h"
#include "ur.h"
#include "version.h"
#include "wallet.h"
#include "word_reader.h"
#include "src/libs/qrcode/qrcodegen.h"
#include "src/stdlib/builtin/lv_tlsf.h"
#include "src/widgets/buttonmatrix/lv_buttonmatrix_private.h"
#ifdef HALLER_READER
#include "../haller/haller_glue.h"
#include "../haller/jpeg_rows.h"
#include "../haller/jpeg_gray.h"
#include "../haller/jpeg_regray.h"
#endif

using namespace th;

static UiScreen current = UI_HOME;
static bool fresh_backup;                // Seed loaded screen follows a checked backup
// The BIP-85 child loaded with Use it: its number and fingerprint, for the
// Wallet chip. Shown only while that fingerprint is the loaded one.
static char loaded_child[11];
static uint8_t loaded_child_fp[4];

// LVGL frees without wiping, so its pool keeps what screens held: a label's
// copy of a word read from a written backup, the draw tasks that drew a
// SeedQR's squares. After each screen change, once the screen before is
// deleted, every free block is taken, zeroed and given back.
static void lvgl_wipe_free() {
    void *held = nullptr;
    for (;;) {
        lv_mem_monitor_t m;
        lv_mem_monitor(&m);
        size_t n = m.free_biggest_size;
        void *p = nullptr;
        // a large request is rounded up to its size class: step down until one fits
        while (n >= sizeof(void *) && !(p = lv_malloc(n))) n -= n / 32 + 1;
        if (!p) break;
        secure_zero(p, lv_tlsf_block_size(p));   // all of it, also a tail too small to split off
        *(void **)p = held;
        held = p;
    }
    while (held) {
        void *next = *(void **)held;
        lv_free(held);
        held = next;
    }
}

// SCREEN_LOADED comes just before the old screen is deleted: wipe right after,
// on a timer made once, so a nearly full pool can't skip it.
static lv_timer_t *wipe_timer;
static void wipe_timer_cb(lv_timer_t *t) {
    lv_timer_pause(t);
    lvgl_wipe_free();
}
static void screen_loaded_cb(lv_event_t *) {
    if (!wipe_timer) { lvgl_wipe_free(); return; }   // no timer: at least what was freed before
    lv_timer_reset(wipe_timer);
    lv_timer_resume(wipe_timer);
}

// The typing screens (Enter words, Passphrase) can be turned on their side:
// the keys are then a third wider, the device held like a phone typing in
// landscape. The button at the right end of their bar turns the screen and
// turns it back; the choice is kept until the cable comes out, and every other
// screen stays upright. The display then counts 320 across and 240 down and
// the platform turns the panel and the touches (platform_landscape).
static bool kb_landscape;   // as the turn button left it
static bool landscape;      // how the display is turned now
static bool turned;         // by the ui_goto under way
static int scr_w() { return landscape ? H : W; }
static int scr_h() { return landscape ? W : H; }
static void orient(bool on) {
    if (on == landscape) return;
    landscape = on;
    turned = true;
    lv_display_set_resolution(nullptr, scr_w(), scr_h());
    platform_landscape(on);
}

static void show(lv_obj_t *scr, bool immediate = false) {
    if (!wipe_timer) {
        wipe_timer = lv_timer_create(wipe_timer_cb, 0, nullptr);
        lv_timer_pause(wipe_timer);
    }
    lv_obj_add_event_cb(scr, screen_loaded_cb, LV_EVENT_SCREEN_LOADED, nullptr);
#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
    // Avoid a full-screen fade layer on the larger panel's constrained LVGL pool.
    (void)immediate;
    lv_screen_load_anim(scr, LV_SCR_LOAD_ANIM_NONE, 0, 0, true);
#else
    // A Haller transition or a newly turned display does not have room for a fade.
    const bool no_fade = immediate || turned;
    lv_screen_load_anim(scr, no_fade ? LV_SCR_LOAD_ANIM_NONE : LV_SCR_LOAD_ANIM_FADE_IN,
                        no_fade ? 0 : 120, 0, true);
#endif
    turned = false;
}

// Before a step that holds the screen (deriving a key from a seed): "Loading…"
// over everything, drawn now. The next ui_goto (once its screen is built), or
// loading_hide, takes it away.
static lv_obj_t *loading;
static void loading_hide();
static void loading_show() {
    loading_hide();
    loading = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(loading);
    lv_obj_remove_flag(loading, LV_OBJ_FLAG_CLICKABLE);   // taps reach the next screen while it fades
    lv_obj_set_size(loading, LV_PCT(100), LV_PCT(100));   // the display may be turned under it
    lv_obj_set_style_bg_opa(loading, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(loading, BG, 0);
    lv_obj_center(text(loading, "Loading" "\xE2\x80\xA6", &rethink_24, TEXT));
    lv_refr_now(nullptr);
}
static void loading_hide() {
    if (!loading) return;
    lv_obj_clean(loading);                   // the words go now; the cover stays until the next screen's
    lv_obj_fade_out(loading, 120, 120);      // fade-in (from the old screen) is done, then fades itself
    lv_obj_delete_delayed(loading, 240);
    loading = nullptr;
}
static void go_cb(lv_event_t *e) { ui_goto((UiScreen)(intptr_t)lv_event_get_user_data(e)); }
static void to_menu_cb(lv_event_t *) { ui_goto(UI_WALLET_OPTIONS); }
static void to_wallet_cb(lv_event_t *) { ui_goto(UI_WALLET); }
static void to_scan_cb(lv_event_t *) { ui_goto(UI_SCAN); }
static void go_cb_multisig(lv_event_t *) { ui_goto(UI_MULTISIG_OPTIONS); }
static void to_home_cb(lv_event_t *) { ui_goto(UI_HOME); }
#define GO(s) ((void *)(intptr_t)(s))

static void place_bottom(lv_obj_t *o) { lv_obj_align(o, LV_ALIGN_BOTTOM_MID, 0, -M); }

// A confirmation over the screen that asks, for a step that changes which
// wallet this is or throws something away: what will happen, Cancel, and the
// step's own word on the button. It sits on the top layer, so the screen under
// it and its state stay as they are; any change of screen closes it.
static lv_obj_t *ask_scrim, *menu_scrim;   // a question; Enter words' menu
static void (*ask_run)();
static void ask_close() {
    if (ask_scrim) {
        lv_obj_add_flag(ask_scrim, LV_OBJ_FLAG_HIDDEN);   // gone from the next draw, before a step that holds the screen
        lv_obj_delete_async(ask_scrim);                  // a tap on its own button gets here
    }
    ask_scrim = nullptr;
    ask_run = nullptr;
    if (menu_scrim) {
        lv_obj_add_flag(menu_scrim, LV_OBJ_FLAG_HIDDEN);
        lv_obj_delete_async(menu_scrim);
    }
    menu_scrim = nullptr;
}
void ui_confirm(bool yes) {
    void (*run)() = ask_run;
    if (!ask_scrim) return;
    ask_close();
    if (yes && run) run();
}
static void ask_no_cb(lv_event_t *) { ui_confirm(false); }
static void ask_yes_cb(lv_event_t *) { ui_confirm(true); }
// mono: text to check character by character, shown as it is (not copied: it may be a secret).
static void ask(const char *title, const char *body, const char *yes, void (*run)(), bool danger = false,
                const char *mono = nullptr) {
    ask_close();
    ask_run = run;
    ask_scrim = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(ask_scrim);
    lv_obj_set_size(ask_scrim, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(ask_scrim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ask_scrim, LV_OPA_50, 0);
    lv_obj_add_flag(ask_scrim, LV_OBJ_FLAG_CLICKABLE);       // taps beside the card go nowhere
    lv_obj_remove_flag(ask_scrim, LV_OBJ_FLAG_SCROLLABLE);
    const int IN = scr_w() - 2 * M - 28;
    lv_obj_t *c = card(ask_scrim, IN + 28, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(c, 14, 0);
    lv_obj_set_style_pad_row(c, 10, 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_center(c);
    lv_obj_set_width(text(c, title, &inter_17_semi, TEXT, LV_TEXT_ALIGN_LEFT), IN);
    if (mono) {
        lv_obj_t *m = lv_label_create(c);
        lv_label_set_text_static(m, mono);
        lv_obj_set_style_text_font(m, &mono_16, 0);
        lv_obj_set_style_text_color(m, TEXT, 0);
        lv_obj_set_width(m, IN);
    }
    lv_obj_set_width(text(c, body, &inter_13, TEXT_2, LV_TEXT_ALIGN_LEFT), IN);
    lv_obj_t *row = lv_obj_create(c);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, IN, 44);
    lv_obj_t *no = btn_ghost(row, "Cancel", ask_no_cb, nullptr, TEXT);
    lv_obj_set_size(no, 72, 44);
    lv_obj_align(no, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *go = danger ? btn_danger(row, yes, ask_yes_cb) : btn_primary(row, yes, ask_yes_cb);
    lv_obj_set_size(go, IN - 72 - 8, 44);
    lv_obj_align(go, LV_ALIGN_RIGHT_MID, 0, 0);
}

// Secondary + primary side by side at the bottom.
static void bottom_pair(lv_obj_t *secondary, lv_obj_t *primary) {
    lv_obj_set_size(secondary, 76, 48);
    lv_obj_set_width(primary, CW - 76 - 8);
    lv_obj_align(secondary, LV_ALIGN_BOTTOM_LEFT, M, -M);
    lv_obj_align(primary, LV_ALIGN_BOTTOM_RIGHT, -M, -M);
    lv_obj_set_style_bg_opa(secondary, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(secondary, SURFACE_2, 0);
}

// The space from y down to the bottom buttons. Scrolls if what goes in it is
// taller (only for huge amounts), so nothing runs under the buttons.
static lv_obj_t *scroll_area(lv_obj_t *scr, int y) {
    lv_obj_t *a = lv_obj_create(scr);
    lv_obj_remove_style_all(a);
    // Full width, with the side margins as padding: the scrollbar sits at the
    // very edge of the screen, clear of the cards.
    lv_obj_set_size(a, W, H - M - BTN_H - 4 - y);
    lv_obj_set_style_pad_hor(a, M, 0);
    lv_obj_align(a, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_set_scroll_dir(a, LV_DIR_VER);
    lv_obj_set_style_pad_right(a, 0, LV_PART_SCROLLBAR);
    lv_obj_set_style_width(a, 3, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(a, TEXT_3, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(a, LV_OPA_COVER, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(a, 2, LV_PART_SCROLLBAR);
    return a;
}

// White rounded card holding a QR code (the white is the quiet zone).
// The QR is drawn here, not with lv_qrcode: that one always uses byte mode and
// ECC medium, then grows the version to fill the space at the same scale, so an
// animated PSBT frame came out 73 modules wide at 2 px. Here an uppercase UR
// part goes in alphanumeric mode at ECC low, at the smallest version, as large
// as fits: a 30-byte fragment is 33 modules at 5 px (about 0.64 mm each), a
// 41-module code 4 px.
constexpr int QR_PX = 165;               // the code itself: 33 modules x 5 px
constexpr int QR_CARD = QR_PX + 16;      // plus the white quiet zone
static const lv_color_t QR_LIGHT = lv_color_white();
// A 1-bit canvas for a QR, side x side, in the given static buffer: palette
// index 0 light, 1 dark.
static lv_obj_t *qr_canvas(lv_obj_t *parent, lv_draw_buf_t *buf, uint8_t *data, uint32_t size, int side) {
    lv_draw_buf_init(buf, side, side, LV_COLOR_FORMAT_I1, LV_STRIDE_AUTO, data, size);
    lv_draw_buf_set_flag(buf, LV_IMAGE_FLAGS_MODIFIABLE);
    lv_obj_t *qr = lv_canvas_create(parent);
    lv_canvas_set_draw_buf(qr, buf);
    lv_canvas_set_palette(qr, 0, lv_color_to_32(QR_LIGHT, LV_OPA_COVER));
    lv_canvas_set_palette(qr, 1, lv_color_to_32(lv_color_black(), LV_OPA_COVER));
    lv_obj_center(qr);
    return qr;
}

static lv_obj_t *qr_card(lv_obj_t *parent, int y, lv_obj_t **qr_out) {
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, QR_CARD, QR_CARD);
    lv_obj_set_style_bg_color(c, QR_LIGHT, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 16, 0);
    lv_obj_set_style_border_color(c, BORDER, 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, y);
    static uint8_t buf_data[LV_DRAW_BUF_SIZE(QR_PX, QR_PX, LV_COLOR_FORMAT_I1)];
    static lv_draw_buf_t buf;
    lv_obj_t *qr = qr_canvas(c, &buf, buf_data, sizeof(buf_data), QR_PX);
    *qr_out = qr;
    return c;
}

// Draws text (NUL-terminated) into a qr_card's canvas, and into `also` if
// given (the full-screen view of the same frame). Encoded once: choosing the
// mask is most of a frame's time (153 ms of 212 for a 256-byte part).
// A module is as large as fits QR_FIT pixels, or `module_px` where a canvas has
// the room (the full-screen view's zoom buttons).
constexpr int QR_FIT = 204;
static void qr_set(lv_obj_t *canvas, const char *s, lv_obj_t *also = nullptr,
                   qrcodegen_Mask mask = qrcodegen_Mask_AUTO, int module_px = 0) {
    static uint8_t qr[qrcodegen_BUFFER_LEN_MAX], tmp[qrcodegen_BUFFER_LEN_MAX];
    bool ok = qrcodegen_encodeText(s, tmp, qr, qrcodegen_Ecc_LOW, qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                                   mask, false);
    lv_obj_t *canvases[] = {canvas, also};
    for (lv_obj_t *c : canvases) {
        if (!c) continue;
        lv_draw_buf_t *buf = lv_canvas_get_draw_buf(c);
        uint8_t *px = buf->data + 8;   // past the two-colour palette
        uint32_t stride = buf->header.stride;
        int side = buf->header.w;   // square: QR_PX, or QR_FULL when tapped full screen
        memset(px, 0, stride * side);
        if (ok) {
            int n = qrcodegen_getSize(qr);
            int scale = module_px && n * module_px <= side ? module_px : (side < QR_FIT ? side : QR_FIT) / n;
            int off = (side - n * scale) / 2;
            for (int y = 0; y < n * scale; y++)
                for (int x = 0; x < n * scale; x++)
                    if (qrcodegen_getModule(qr, x / scale, y / scale))
                        px[(off + y) * stride + ((off + x) >> 3)] |= 0x80 >> ((off + x) & 7);
        }
        lv_image_cache_drop(buf);
        lv_obj_invalidate(c);
    }
}

// ---------------------------------------------------------------- home
static lv_obj_t *quiet_link(lv_obj_t *parent, const char *s, lv_event_cb_t cb, void *ud);
static void restore_cb(lv_event_t *);
static void new_seed_cb(lv_event_t *);
static void child_start_cb(lv_event_t *);

// The keys are narrower than a fingertip, so every key (KB_CHAR: characters,
// space, Del, the layer keys and OK alike) shows itself in a balloon above the
// finger and only acts on release, once: none repeats while held. LVGL drops
// the press when the finger slides off the key; kb_touch_cb keeps it and
// follows the finger:
// - onto another key: that one is held instead, so a wrong key is corrected
//   by sliding;
// - onto a key that is off, or onto OK: the held key stays;
// - well above the keyboard: the press is called off.
// A lifting finger rolls and often reports a last position on the next key,
// so a key held for less than KB_SETTLE ms when the finger lifts gives way to
// the one held before it (kb_lift_cb).
constexpr int KB_CHAR = LV_BUTTONMATRIX_CTRL_POPOVER | LV_BUTTONMATRIX_CTRL_NO_REPEAT;
constexpr uint32_t KB_NONE = LV_BUTTONMATRIX_BUTTON_NONE, KB_SETTLE = 100;
constexpr int KB_CALL_OFF = 24;   // px above the keyboard
static bool kb_sliding;           // a key callback during the pick-up isn't a key press
static uint32_t kb_held = KB_NONE, kb_before = KB_NONE, kb_since;

static bool kb_is_char(lv_obj_t *kb, uint32_t b) {
    return b != KB_NONE && lv_buttonmatrix_has_button_ctrl(kb, b, LV_BUTTONMATRIX_CTRL_POPOVER);
}

// Room above the top row for the raised balloon: LVGL keeps one row's worth.
constexpr int KB_RAISE = 20;

static bool kb_key_balloon_area(lv_obj_t *kb, uint32_t btn, lv_area_t *out) {
    lv_buttonmatrix_t *m = (lv_buttonmatrix_t *)kb;
    if (!m->button_areas || btn >= m->btn_cnt) return false;
    lv_area_t a = m->button_areas[btn];
    lv_area_t c;
    lv_obj_get_coords(kb, &c);
    lv_area_move(&a, c.x1, c.y1);
    int h = lv_area_get_height(&a);
    a.x1 -= 48;
    a.x2 += 48;
    a.y1 -= h + KB_RAISE + 8;
    a.y2 += 4;
    *out = a;
    return true;
}

static void kb_touch_cb(lv_event_t *e) {
    if (kb_sliding) return;
    lv_obj_t *kb = lv_event_get_target_obj(e);
    lv_event_code_t code = lv_event_get_code(e);
    uint32_t b = lv_buttonmatrix_get_selected_button(kb);
    if (code == LV_EVENT_PRESSED) {
        kb_held = kb_before = b;
    } else if (code == LV_EVENT_PRESSING) {
        lv_point_t p;
        lv_indev_get_point(lv_event_get_indev(e), &p);
        lv_area_t a;
        lv_obj_get_coords(kb, &a);
        if (p.y < a.y1 - KB_CALL_OFF) {
            b = KB_NONE;
        } else if (b == KB_NONE) {               // LVGL let go of the key, or there was none
            kb_sliding = true;
            lv_obj_send_event(kb, LV_EVENT_PRESSED, lv_event_get_indev(e));   // the key under the finger
            kb_sliding = false;
            b = lv_buttonmatrix_get_selected_button(kb);
            if (!kb_is_char(kb, b) || !strcmp(lv_buttonmatrix_get_button_text(kb, b), "OK")) b = kb_held;
        }
        lv_buttonmatrix_set_selected_button(kb, b);
        if (b != kb_held) {
            kb_before = kb_held;
            kb_held = b;
            kb_since = lv_tick_get();
        }
    }
    // LVGL only redraws the key's own column; invalidate only the old and new
    // key+balloon region instead of the entire keyboard.
    static uint32_t shown = KB_NONE;
    static lv_obj_t *shown_kb = nullptr;
    if (shown_kb != kb) {
        shown = KB_NONE;
        shown_kb = kb;
    }
    b = lv_obj_has_state(kb, LV_STATE_PRESSED) ? lv_buttonmatrix_get_selected_button(kb) : KB_NONE;
    if (b != shown) {
        lv_area_t r;
        if (shown != KB_NONE) {
            if (kb_key_balloon_area(kb, shown, &r)) lv_obj_invalidate_area(kb, &r);
            else lv_obj_invalidate(kb);
        }
        if (b != KB_NONE) {
            if (kb_key_balloon_area(kb, b, &r)) lv_obj_invalidate_area(kb, &r);
            else lv_obj_invalidate(kb);
        }
    }
    shown = b;
}

// Before LVGL types the held key on release.
static void kb_lift_cb(lv_event_t *e) {
    lv_obj_t *kb = lv_event_get_target_obj(e);
    if (kb_held != KB_NONE && kb_before != KB_NONE && lv_tick_elaps(kb_since) < KB_SETTLE)
        lv_buttonmatrix_set_selected_button(kb, kb_before);
}

static void kb_ext_cb(lv_event_t *e) {
    int32_t *s = (int32_t *)lv_event_get_param(e);
    lv_event_set_ext_draw_size(e, *s + KB_RAISE);
}

// The balloon: LVGL's own popover is the pressed key stretched one row up, as
// narrow as the key and with the same small letter. Over its upper half goes a
// wider box with the character in a large font, kept inside the screen.
static void kb_draw_cb(lv_event_t *e) {
    lv_obj_t *kb = lv_event_get_target_obj(e);
    lv_draw_task_t *t = lv_event_get_draw_task(e);
    lv_draw_dsc_base_t *base = (lv_draw_dsc_base_t *)lv_draw_task_get_draw_dsc(t);
    uint32_t b = lv_buttonmatrix_get_selected_button(kb);
    if (base->part != LV_PART_ITEMS || base->id1 != b || !lv_obj_has_state(kb, LV_STATE_PRESSED) ||
        !lv_buttonmatrix_has_button_ctrl(kb, b, LV_BUTTONMATRIX_CTRL_POPOVER)) return;
    if (lv_draw_task_get_type(t) == LV_DRAW_TASK_TYPE_LABEL) {   // the small letter: the balloon has it
        lv_draw_task_get_label_dsc(t)->opa = LV_OPA_TRANSP;
        return;
    }
    if (lv_draw_task_get_type(t) != LV_DRAW_TASK_TYPE_FILL) return;
    const char *key = lv_buttonmatrix_get_button_text(kb, b);
    const lv_font_t *font = key[1] ? &inter_17_semi : &mono_26;   // "Del", "space": a word, smaller
    int BW = LV_MAX(46, lv_text_get_width(key, strlen(key), font, 0) + 20);
    lv_area_t a;
    lv_draw_task_get_area(t, &a);                 // the key and the row above it
    a.y2 = a.y1 + (a.y2 - a.y1) / 2 - 2 - KB_RAISE;   // the row above, and KB_RAISE higher: clear of a thumb
    a.y1 -= KB_RAISE;
    a.x1 = LV_CLAMP(2, (a.x1 + a.x2 + 1 - BW) / 2, scr_w() - 2 - BW);
    a.x2 = a.x1 + BW - 1;
    lv_draw_rect_dsc_t r;
    lv_draw_rect_dsc_init(&r);
    r.bg_color = ACCENT;
    r.radius = 10;
    lv_draw_rect(base->layer, &r, &a);
    lv_draw_label_dsc_t l;
    lv_draw_label_dsc_init(&l);
    l.text = key;
    l.font = font;
    l.color = lv_color_white();
    l.align = LV_TEXT_ALIGN_CENTER;
    a.y1 += (a.y2 - a.y1 + 1 - lv_font_get_line_height(l.font)) / 2;
    lv_draw_label(base->layer, &l, &a);
}

// Look of the on-screen keyboards (button matrices): Enter words and Passphrase.
static void kb_style(lv_obj_t *kb) {
    lv_obj_set_style_bg_opa(kb, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(kb, 0, 0);
    lv_obj_set_style_pad_all(kb, 4, 0);
    lv_obj_set_style_pad_gap(kb, 3, 0);
    lv_obj_set_style_bg_color(kb, SURFACE_2, LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_radius(kb, 7, LV_PART_ITEMS);
    lv_obj_set_style_border_width(kb, 0, LV_PART_ITEMS);
    lv_obj_set_style_shadow_width(kb, 0, LV_PART_ITEMS);
    lv_obj_set_style_text_font(kb, &inter_17_semi, LV_PART_ITEMS);
    lv_obj_set_style_text_color(kb, TEXT, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(kb, ACCENT_DIM, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_add_event_cb(kb, kb_touch_cb, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(kb, kb_touch_cb, LV_EVENT_PRESSING, nullptr);
    lv_obj_add_event_cb(kb, kb_touch_cb, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(kb, kb_touch_cb, LV_EVENT_PRESS_LOST, nullptr);
    lv_obj_add_event_cb(kb, kb_lift_cb,lv_event_code_t(LV_EVENT_RELEASED | LV_EVENT_PREPROCESS), nullptr);
    lv_obj_remove_flag(kb, LV_OBJ_FLAG_SCROLLABLE);   // a slide over the keys is not a scroll
    lv_obj_add_flag(kb, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS);
    lv_obj_add_event_cb(kb, kb_draw_cb, LV_EVENT_DRAW_TASK_ADDED, nullptr);
    lv_obj_add_event_cb(kb, kb_ext_cb, LV_EVENT_REFR_EXT_DRAW_SIZE, nullptr);
}

// Turn screen in the typing screens' menu: the screen is built again the
// other way, with what was typed (see orient).
constexpr int TURN_W = 40;
void ui_turn() {
    if (ui_current() != UI_ENTER_WORDS && ui_current() != UI_PASSPHRASE) return;
    kb_landscape = !kb_landscape;
    ui_goto(ui_current());
}
// New seed's, Enter words' and Passphrase's menu button: three small dots stacked at the
// right end of the bar, no heavier than the back arrow (ui_words_menu).
static void menu_dots(lv_obj_t *bar) {
    lv_obj_t *menu = lv_button_create(bar);
    lv_obj_remove_style_all(menu);
    lv_obj_set_size(menu, TURN_W, 44);
    lv_obj_align(menu, LV_ALIGN_RIGHT_MID, -2, 2);
    lv_obj_set_ext_click_area(menu, 8);
    lv_obj_add_event_cb(menu, [](lv_event_t *) { ui_words_menu(); }, LV_EVENT_CLICKED, nullptr);
    for (int i = -1; i <= 1; i++) {
        lv_obj_t *dot = lv_obj_create(menu);
        lv_obj_remove_style_all(dot);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(dot, 3, 3);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, TEXT_2, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_align(dot, LV_ALIGN_CENTER, 0, i * 6);
    }
}

static void build_home() {
    lv_obj_t *scr = screen();
    lv_obj_t *logo = lv_image_create(scr);
    lv_image_set_src(logo, &goldfish_logo);
    // Logo, name and tagline (about 116px tall) centred in the 176px above Enter words.
    lv_obj_align(logo, LV_ALIGN_TOP_MID, 0, 30);
    lv_obj_align(text(scr, "goldfish", &rethink_32, TEXT), LV_ALIGN_TOP_MID, 0, 88);
    lv_obj_align(para(scr, "Sign and forget."), LV_ALIGN_TOP_MID, 0, 128);
    // Which build this is, to compare with the one the flasher offers.
    // Tapping it opens Update firmware: the case has no BOOT button.
    lv_obj_t *ver = text(scr, FW_VERSION, &inter_13, TEXT_3);
    lv_obj_align(ver, LV_ALIGN_TOP_RIGHT, -8, 6);
    lv_obj_add_flag(ver, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(ver, 12);
    lv_obj_add_event_cb(ver, go_cb, LV_EVENT_CLICKED, GO(UI_UPDATE));
    // The board has no Wi-Fi or Bluetooth hardware, and this firmware has no USB stack
    // (USB is power only): say so where a phone shows its radios.
    lv_obj_t *radios = text(scr, ICON_WIFI_OFF "  " ICON_BT_OFF, &inter_13, TEXT_3);
    lv_obj_align(radios, LV_ALIGN_TOP_LEFT, 8, 6);
    lv_obj_t *usb = lv_image_create(scr);
    lv_image_set_src(usb, &usb_off_13);
    lv_obj_update_layout(radios);
    lv_obj_align_to(usb, radios, LV_ALIGN_OUT_RIGHT_MID, 7, 0);
    // Loading a seed you have: scan it or type it, grouped at the bottom.
    lv_obj_t *words = btn_ghost(scr, ICON_KEYBOARD "   Enter words", restore_cb, nullptr, TEXT);
    lv_obj_set_height(words, 48);
    lv_obj_set_style_bg_opa(words, LV_OPA_COVER, 0);
    lv_obj_align(words, LV_ALIGN_BOTTOM_MID, 0, -40 - 48 - 8);
    lv_obj_t *scan = btn_primary(scr, ICON_CAMERA "   Scan", go_cb, GO(UI_SCAN_SEED));
    lv_obj_align(scan, LV_ALIGN_BOTTOM_MID, 0, -40);
    // Making a new seed is a different job, so it sits apart and quieter.
    lv_obj_align(quiet_link(scr, ICON_DICE "  Create new seed", new_seed_cb, nullptr), LV_ALIGN_BOTTOM_MID, 0, -4);
    show(scr);
}

// ---------------------------------------------------------------- scanning
#define PREV_W 240
#define PREV_H 180
// Keep the camera's 4:3 source buffer small; scale its view to the larger panel.
#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
#define PREV_VIEW_W 320
#define PREV_VIEW_H 240
#else
#define PREV_VIEW_W PREV_W
#define PREV_VIEW_H PREV_H
#endif
// These buffers remain independent during scanning, QR transactions and word
// review. During the synchronous Haller reading only the compressed JPEG at
// the START of ur is live. Put the idle buffers after it so the JPEG's unused
// tail plus the preview, motion-reference and review-strip buffers can form
// ONE contiguous neural-network memo. No extra SRAM, no smaller search or
// row cache. Haller and the caller wipe the loan before any of them is reused.
struct alignas(16) ScanBuffers {
    alignas(16) UrDecoder ur;
    alignas(16) uint8_t preview[PREV_W * PREV_H];
    alignas(16) uint8_t steady[(PREV_W / 4) * (PREV_H / 4)];
    alignas(16) uint8_t strip[WR_H * WR_W];
};
static ScanBuffers scan_buffers;
static_assert(offsetof(ScanBuffers, ur) == 0, "the JPEG must begin the loan");
static_assert(offsetof(ScanBuffers, preview) % 16 == 0, "preview alignment");
static UrDecoder &ur_dec = scan_buffers.ur;
static auto &preview_buf = scan_buffers.preview;
static auto &steady_ref = scan_buffers.steady;
static auto &page_strip_buf = scan_buffers.strip;
static_assert(sizeof(preview_buf) >= WR_LEND_BYTES, "the word reader's loan doesn't fit");
static lv_image_dsc_t preview_dsc;
static lv_obj_t *preview_img, *scan_msg, *scan_sub, *scan_bar;
static lv_obj_t *scan_hints;   // what the wallet scanner takes, until a status
// Scan seed: a shutter under the picture, its ring filling while the view
// holds still until the picture is taken by itself; a tap takes it now. A
// tip over the picture says that no words were found; "Hold still" waits
// for the camera's pictures (ui_page_read), when moving would spoil them. A
// status (two lines) takes the shutter's place.
static lv_obj_t *shutter, *shutter_ring, *hold_tip;
// Scan speed, per second: frames from the camera, QRs decoded, quirc's time
// per frame (average and slowest). A long press on the preview shows it in
// its own line at the bottom, above the progress bar.
static lv_obj_t *scan_stats;
static uint32_t st_t0, st_frames, st_codes, st_ms, st_max;
static lv_timer_t *scan_timer;
// SCAN_SEED: written words, read once the camera holds still on them, or a SeedQR, read as soon as it is seen
enum ScanMode { SCAN_SEED, SCAN_WALLET, SCAN_CONFIRM };
static ScanMode scan_mode;
// Scan QR starts with a short shutter, which keeps animated QRs on a screen
// sharp. Paper in room light needs more: after ASSIST_MS without a read it
// gets Scan seed's long exposure, and a read brings the short one back.
// A tap on the picture zooms in 2x, for a code too fine for the whole view
// (a descriptor on paper); the chip in its corner says which.
#define ASSIST_MS 1000
static bool qr_assist, qr_zoomed;
static uint32_t qr_last_read;
static lv_obj_t *zoom_chip;
static AddressCheck check;
static int qr_w, qr_h;
static PsbtReview review;
static int out_index;

// Written words on Scan seed are read once the view has held still on them
// for STEADY_MS (the sharper picture that follows needs the user still
// anyway), or at a tap on the shutter or the picture. A QR never starts it
// (any finder pattern seen restarts the wait, and a tap is ignored), but a
// blurry one can look like words: Words found offers Retake.
#define STEADY_MS 4000
#define PROBE_MS 500        // at most this often: finding the words takes a while on the board
#define STEADY_DIFF 6       // mean change per pixel between frames (of 255) that counts as moving
#define PAGE_MIN_WORDS 8
#define HOLD_GRACE_MS 300   // a pause this short shows nothing: the pill only shows after it
static bool steady_have;
static uint32_t steady_since, last_probe;
// hold_missed: the ring filled on no words; nothing more shows until the view moves.
static bool hold_shown, hold_missed;
static int hold_last = -1;   // the ring's fill as last drawn (0..100)
// The view moved (no QR in it) since the last status: the status gives way to
// the shutter again, even for a hand that never holds still.
static bool view_moved;
// Back from the page flow (Retake, Back, a failure): no new try until the
// view changes, or the same picture would be taken again at once.
static bool page_retake, page_armed;

// camera_off false: just the preview stops (reading a page takes more pictures)
static void scan_stop(bool camera_off = true) {
    if (scan_timer) lv_timer_delete(scan_timer);
    scan_timer = nullptr;
    platform_camera_zoom(false);   // Scan QR's; the next screen wants the whole view
    zoom_chip = nullptr;
    if (camera_off) platform_camera_stop();
    qrscan_free();
    qr_w = qr_h = 0;
    memset(preview_buf, 0, sizeof(preview_buf));
    memset(steady_ref, 0, sizeof(steady_ref));
    steady_have = false;
    hold_shown = hold_missed = false;
    hold_last = -1;
}

static bool starts_with_ci(const QrPayload &p, const char *s) {
    size_t n = strlen(s);
    return p.len >= n && strncasecmp((const char *)p.data, s, n) == 0;
}

static bool looks_like_psbt(const QrPayload &p) {
    return starts_with_ci(p, "ur:crypto-psbt") || starts_with_ci(p, "cHNidP") || starts_with_ci(p, "B$") ||
           (p.len >= 5 && memcmp(p.data, "psbt\xff", 5) == 0);
}

static void scan_status(const char *msg, const char *sub, lv_color_t c) {
    if (scan_hints) lv_obj_add_flag(scan_hints, LV_OBJ_FLAG_HIDDEN);
    if (shutter) lv_obj_add_flag(shutter, LV_OBJ_FLAG_HIDDEN);
    if (hold_tip) lv_obj_add_flag(hold_tip, LV_OBJ_FLAG_HIDDEN);
    hold_shown = false;   // a status ends the countdown: the next one is drawn from the start
    view_moved = false;
    lv_obj_remove_flag(scan_msg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(scan_sub, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(scan_msg, msg);
    lv_obj_set_style_text_color(scan_msg, c, 0);
    lv_label_set_text(scan_sub, sub ? sub : "");
}

static void psbt_complete(const uint8_t *data, size_t len) {
    scan_stop();
    psbt_load(data, len, &review);
    ur_decoder_reset(&ur_dec);
    ui_goto(review.error == PSBT_OK ? UI_PSBT_OVERVIEW : UI_PSBT_ERROR);
}

static void handle_seed_payload(QrPayload &p) {
    SeedEntropy e;
    SeedQrResult r = seedqr_decode(p.data, p.len, p.mode == QR_MODE_BYTE, &e);
    bool is_psbt = looks_like_psbt(p);
    memset(&p, 0, sizeof(p));
    if (r == SEEDQR_OK) {
        scan_stop();
        loading_show();
        bool ok = wallet_load(e);
        seedqr_wipe(&e);
        ui_goto(ok ? UI_WALLET : UI_HOME);
        return;
    }
    seedqr_wipe(&e);
    if (r == SEEDQR_BAD_CHECKSUM || r == SEEDQR_BAD_WORD_INDEX) scan_status("Damaged QR", "The checksum is wrong", RED);
    else if (is_psbt) scan_status("That's a transaction", "Load your seed first", AMBER);
    else scan_status("No seed found", "This QR doesn't hold a seed", AMBER);
}

// A multisig descriptor shown to the scanner. It is only used once the user
// has checked it on the Multisig wallet screen (ms_confirmed). One wallet at a
// time: while one is in use the scanner doesn't take another (Leave multisig first).
static bool ms_confirmed;
static bool ms_scan;          // the scanner was opened from the Multisig screen: back there
bool ui_scanning_multisig() { return ms_scan; }
static bool pass_from_scan;   // Passphrase was opened from the scanner: back there
static bool pass_asked;       // the scanner asked about a passphrase already
// Where Passphrase goes back to, applied or not.
static UiScreen pass_back() { return pass_from_scan ? UI_SCAN : UI_WALLET; }

static void ms_passphrase_apply() {
    pass_from_scan = true;
    ui_goto(UI_PASSPHRASE);
}

static void descriptor_result(MsResult r) {
    if (r == MS_OK) {
        ms_confirmed = false;
        scan_stop();
        ur_decoder_reset(&ur_dec);
        ui_goto(UI_MULTISIG);
    } else if (r == MS_SAME) {
        ur_decoder_reset(&ur_dec);
        scan_status("Already in use", "This wallet is loaded", GREEN);
    } else if (r == MS_IN_USE) {
        ur_decoder_reset(&ur_dec);
        scan_status("A wallet is in use", "Leave it first: Options, Multisig", AMBER);
    } else if (r == MS_NOT_OURS) {
        scan_status("Wrong descriptor", "This seed isn't one of its keys", AMBER);
        // The device can't tell why; a passphrase not entered yet is the likely reason.
        if (!wallet_has_passphrase() && !pass_asked) {
            pass_asked = true;
            ask("Do you use a passphrase?", "This seed isn't one of the wallet's keys. Enter the passphrase, then scan again.",
                "Enter it", ms_passphrase_apply);
        }
    } else if (r == MS_NO_ORIGIN) {
        scan_status("Key fingerprint missing", "Re-add keys with fingerprints", AMBER);
    } else if (r == MS_UNSUPPORTED) {
        scan_status("Not supported yet", "Only wsh(sortedmulti) multisig", AMBER);
    } else if (r == MS_NOT_P2WSH) {
        scan_status("Not supported yet", "Only native segwit (P2WSH)", AMBER);
    } else {
        scan_status("Damaged descriptor", "Export it again", RED);
    }
}

// Plain text descriptor. False if the QR isn't one.
static bool handle_descriptor_text(const QrPayload &p) {
    MsResult r = multisig_load((const char *)p.data, p.len, false);
    if (r == MS_NOT_DESCRIPTOR) return false;
    descriptor_result(r);
    return true;
}

// A UR part: a transaction or a multisig descriptor.
static void handle_ur(QrPayload &p) {
    const uint8_t *payload; size_t plen;
    UrResult r = ur_decoder_add(&ur_dec, (const char *)p.data, p.len, &payload, &plen);
    if (r == UR_COMPLETE && ur_dec.type == UR_TYPE_PSBT) {
        psbt_complete(payload, plen);
    } else if (r == UR_COMPLETE) {
        MsResult m = ur_dec.type == UR_TYPE_OUTPUT ? multisig_load_ur_output(payload, plen, false)
                                                   : multisig_load((const char *)payload, plen, false);
        if (m != MS_NOT_DESCRIPTOR) descriptor_result(m);
        else scan_status("Nothing to sign or verify", "Show a transaction or an address", AMBER);
    } else if (r == UR_PROGRESS) {
        char m[32];
        snprintf(m, sizeof(m), "%d%% received", ur_decoder_percent(&ur_dec));
        scan_status(m, "Hold steady until it's done", ACCENT);
        lv_obj_remove_flag(scan_bar, LV_OBJ_FLAG_HIDDEN);
        lv_bar_set_value(scan_bar, ur_decoder_percent(&ur_dec), LV_ANIM_ON);
    } else if (r == UR_WRONG_TYPE) {
        scan_status("Nothing to sign or verify", "Show a transaction or an address", AMBER);
    } else if (r == UR_TOO_BIG && starts_with_ci(p, "ur:crypto-psbt")) {
        // No use scanning on: say why on the error screen, with room for what to do.
        scan_stop();
        psbt_clear();
        memset(&review, 0, sizeof(review));
        review.error = PSBT_TOO_BIG;
        ur_decoder_reset(&ur_dec);
        ui_goto(UI_PSBT_ERROR);
    } else if (r == UR_TOO_BIG) {
        scan_status("Too big", "More than this signer takes", AMBER);
    }
}

// The wallet's one scanner: a transaction to sign, an address to verify, or a
// multisig descriptor. Each is told apart by its own format, so the order only
// decides which message a QR that is none of them gets.
static void handle_wallet_payload(QrPayload &p) {
    static uint8_t raw[sizeof(QrPayload::data) * 3 / 4];   // one QR of base64
    if (starts_with_ci(p, "ur:")) { handle_ur(p); return; }
    if (starts_with_ci(p, "cHNidP")) {
        // libwally wants a C string without line breaks: drop whitespace in place.
        size_t len = 0;
        for (size_t i = 0; i < p.len; i++)
            if (!isspace(p.data[i])) p.data[len++] = p.data[i];
        p.len = len;
        size_t n = 0;
        if (len < sizeof(p.data)) {
            p.data[len] = 0;
            if (wally_base64_to_bytes((const char *)p.data, 0, raw, sizeof(raw), &n) == WALLY_OK && n &&
                n <= sizeof(raw)) {
                psbt_complete(raw, n);
                return;
            }
        }
    }
    if (p.len >= 5 && memcmp(p.data, "psbt\xff", 5) == 0) { psbt_complete(p.data, p.len); return; }
    if (starts_with_ci(p, "B$")) { scan_status("BBQr not supported", "Export it as UR instead", AMBER); return; }
    if (handle_descriptor_text(p)) return;

    AddressParse r = address_parse(p.data, p.len, &check);
    if (r == ADDR_OK) {
        scan_stop();
        ui_goto(UI_VERIFY_RESULT);
        return;
    }
    if (r == ADDR_UNSUPPORTED) { scan_status("Not supported yet", "Only bc1q addresses for now", AMBER); return; }
    if (r == ADDR_NEEDS_DESCRIPTOR) { scan_status("Multisig address", "Scan the descriptor first", AMBER); return; }

    SeedEntropy e;
    bool seed = seedqr_decode(p.data, p.len, p.mode == QR_MODE_BYTE, &e) == SEEDQR_OK;
    seedqr_wipe(&e);
    if (seed) scan_status("That's a seed", "A seed is already loaded", AMBER);
    else scan_status("Nothing to sign or verify", "Show a transaction or an address", AMBER);
}

static void handle_confirm_payload(QrPayload &p);
static bool page_probe(const uint8_t *frame, int w, int h);
static const char *const SEED_MISSED = "No words found yet";
static const char *const SEED_CROWDED = "More light, fill the view";   // PAGE_CROWDED
// Kept separate from LVGL: the crowded-page tip survives page_flow_wipe().
static char seed_crowded_detail[48];
static const char *seed_miss = SEED_MISSED;   // why the last look found no words

static bool cam_err;   // the scan screen is showing platform_camera_error()

// The shutter, or a tap on the picture: take it now
#define SHUTTER 64
static void shutter_tap() {
    if (scan_timer && !cam_err && !qrscan_finders() && !ui_page_read()) hold_missed = true;
}

// Scan seed's shutter in place of a status, and the tip over the picture (none: hidden)
static void shutter_show(const char *tip) {
    lv_obj_add_flag(scan_msg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(scan_sub, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(shutter, LV_OBJ_FLAG_HIDDEN);
    if (tip) lv_label_set_text(lv_obj_get_child(hold_tip, 0), tip);
    if (tip) lv_obj_remove_flag(hold_tip, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(hold_tip, LV_OBJ_FLAG_HIDDEN);
}

// The shutter's ring on Scan seed, from how long the view has held still.
static void hold_show() {
    bool on = steady_have && page_armed && !hold_missed && !qrscan_finders() &&
              lv_tick_elaps(steady_since) >= HOLD_GRACE_MS;
    if (!on) {
        // the countdown gone, or a miss or another status the view has since moved off
        bool missed_shown = !lv_obj_has_flag(hold_tip, LV_OBJ_FLAG_HIDDEN) &&
                            !strcmp(lv_label_get_text(lv_obj_get_child(hold_tip, 0)), seed_miss);
        if (hold_shown || (!hold_missed && missed_shown) ||
            (view_moved && lv_obj_has_flag(shutter, LV_OBJ_FLAG_HIDDEN))) {
            hold_shown = false;
            shutter_show(hold_missed ? seed_miss : nullptr);
        }
        if (hold_last) lv_arc_set_value(shutter_ring, hold_last = 0);
        return;
    }
    uint32_t held = lv_tick_elaps(steady_since);
    int pct = held >= STEADY_MS ? 100 : int((held - HOLD_GRACE_MS) * 100 / (STEADY_MS - HOLD_GRACE_MS));
    if (pct != hold_last) lv_arc_set_value(shutter_ring, hold_last = pct);
    if (hold_shown) return;
    hold_shown = true;
    shutter_show(nullptr);   // the ring alone: moving now only starts it over
}

// The preview's mean change per pixel since the last frame (also one with a
// QR, so the first frame after it counts as a move); -1 on the first frame.
static int steady_step() {
    int diff = 0, k = 0;
    for (int y = 0; y < PREV_H; y += 4)
        for (int x = 0; x < PREV_W; x += 4, k++) {
            uint8_t v = preview_buf[y * PREV_W + x];
            diff += abs(v - steady_ref[k]);
            steady_ref[k] = v;
        }
    if (!steady_have) { steady_have = true; return -1; }
    return diff / k;
}

// True once the view has held still on what looks like written words.
static bool page_watch(const uint8_t *frame, int w, int h) {
    uint32_t now = lv_tick_get();
    int diff = steady_step();
    if (diff < 0) { steady_since = now; page_armed = true; return false; }
    if (diff > STEADY_DIFF) page_armed = true;
    if (diff > STEADY_DIFF && !qrscan_finders()) view_moved = true;
    if (diff > STEADY_DIFF || qrscan_finders()) { steady_since = now; hold_missed = false; return false; }
    if (!page_armed || now - steady_since < STEADY_MS || now - last_probe < PROBE_MS) return false;
    last_probe = now;
    if (page_probe(frame, w, h)) return true;
    hold_missed = true;   // still probed every PROBE_MS: the camera may settle on them
    // the reason can change between probes (the camera settling): show the latest
    if (!hold_shown && strcmp(lv_label_get_text(lv_obj_get_child(hold_tip, 0)), seed_miss)) shutter_show(seed_miss);
    return false;
}


static void scan_tick(lv_timer_t *) {
    if (ask_scrim) return;   // a question over the scanner: wait for the answer
    if (scan_mode == SCAN_SEED && !cam_err) hold_show();   // every tick: smoother than the camera's frames
    int w, h;
    const uint8_t *frame = platform_camera_frame(&w, &h);
    if (!frame) {
        const char *err = platform_camera_error();
        if (err && !cam_err) { scan_status("Camera error", err, RED); cam_err = true; }
        return;
    }
    if (cam_err) { scan_status("Camera is back", "Show the QR again", TEXT); cam_err = false; }
    if (w != qr_w || h != qr_h) {
        if (!qrscan_init(w, h)) { scan_status("Camera error", "Restart the device", RED); return; }
        qr_w = w; qr_h = h;
    }
    for (int y = 0; y < PREV_H; y++)
        for (int x = 0; x < PREV_W; x++)
            preview_buf[y * PREV_W + x] = frame[(y * h / PREV_H) * w + (x * w / PREV_W)];
    lv_obj_invalidate(preview_img);

    static QrPayload p;   // static: 3KB is a lot of stack on the RP2350
    uint32_t t = lv_tick_get();
    bool found = qrscan_frame(frame, &p);
    uint32_t dt = lv_tick_elaps(t);
    st_frames++;
    st_codes += found;
    st_ms += dt;
    if (dt > st_max) st_max = dt;
    if (scan_mode != SCAN_SEED) {
        if (found) qr_last_read = lv_tick_get();
        bool assist = !found && lv_tick_elaps(qr_last_read) >= ASSIST_MS;
        if (assist != qr_assist) platform_camera_long_exposure(qr_assist = assist);
    }
    if (lv_tick_elaps(st_t0) >= 1000) {
        uint32_t span = lv_tick_elaps(st_t0);
        lv_label_set_text_fmt(scan_stats, "%lu.%lu fps  %lu.%lu qr/s  %lu ms (%lu)",
                              (unsigned long)(st_frames * 1000 / span), (unsigned long)(st_frames * 10000 / span % 10),
                              (unsigned long)(st_codes * 1000 / span), (unsigned long)(st_codes * 10000 / span % 10),
                              (unsigned long)(st_frames ? st_ms / st_frames : 0), (unsigned long)st_max);
        st_t0 = lv_tick_get();
        st_frames = st_codes = st_ms = st_max = 0;
    }
    if (!found) {
        // read: this timer is gone now; no picture: its status stays until the view moves
        if (scan_mode == SCAN_SEED && page_watch(frame, w, h) && !ui_page_read()) hold_missed = true;
        return;
    }
    if (scan_mode == SCAN_SEED) { steady_step(); handle_seed_payload(p); }
    else if (scan_mode == SCAN_WALLET) handle_wallet_payload(p);
    else handle_confirm_payload(p);
    memset(&p, 0, sizeof(p));
}

static void page_flow_wipe();
static void page_tick(lv_timer_t *t);
static lv_timer_t *page_timer;

static void scan_back_cb(lv_event_t *) {
    if (scan_mode == SCAN_SEED && page_timer) {   // finding the words: cancel, the live camera again
        page_flow_wipe();
        page_retake = true;
        ui_goto(UI_SCAN_SEED);
        return;
    }
    scan_stop();
    ur_decoder_reset(&ur_dec);
    ui_goto(scan_mode == SCAN_SEED ? UI_HOME : scan_mode == SCAN_CONFIRM ? UI_BACKUP_BLOCK
            : ms_scan ? UI_MULTISIG_OPTIONS : UI_WALLET);
}

// Viewfinder corner brackets around the target area of the preview.
static void corners(lv_obj_t *parent, int cx, int cy, int cw, int ch) {
    const int L = 22, T = 3;
    for (int i = 0; i < 4; i++) {
        int sx = (i & 1) ? 1 : -1, sy = (i & 2) ? 1 : -1;
        int x0 = cx + sx * cw / 2, y0 = cy + sy * ch / 2;
        for (int k = 0; k < 2; k++) {
            lv_obj_t *a = lv_obj_create(parent);
            lv_obj_remove_style_all(a);
            lv_obj_set_style_bg_color(a, ACCENT, 0);
            lv_obj_set_style_bg_opa(a, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(a, 2, 0);
            int w = k ? T : L, hh = k ? L : T;
            lv_obj_set_size(a, w, hh);
            lv_obj_set_pos(a, sx < 0 ? x0 : x0 - w, sy < 0 ? y0 : y0 - hh);
        }
    }
}

// preview_buf on screen, under the top bar. A screen that shows it takes it
// back from the word reader (reads fail until it's set up again), so the
// picture is never the reader's working memory.
static void preview_image(lv_obj_t *scr) {
    if (word_reader_holds(preview_buf)) word_reader_free();
    preview_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    preview_dsc.header.cf = LV_COLOR_FORMAT_L8;
    preview_dsc.header.w = PREV_W;
    preview_dsc.header.h = PREV_H;
    preview_dsc.header.stride = PREV_W;
    preview_dsc.data_size = sizeof(preview_buf);
    preview_dsc.data = preview_buf;
    preview_img = lv_image_create(scr);
    lv_image_set_src(preview_img, &preview_dsc);
    lv_obj_set_size(preview_img, PREV_VIEW_W, PREV_VIEW_H);
    lv_image_set_inner_align(preview_img, LV_IMAGE_ALIGN_STRETCH);
    lv_obj_set_pos(preview_img, (W - PREV_VIEW_W) / 2, BAR);
}

void ui_scan_zoom() {
    if (!zoom_chip) return;   // only Scan QR has it
    platform_camera_zoom(qr_zoomed = !qr_zoomed);
    lv_label_set_text(lv_obj_get_child(zoom_chip, 0), qr_zoomed ? "2x" : "1x");
}

static void build_scan(ScanMode mode) {
    scan_mode = mode;
    cam_err = false;
    bool seed = mode == SCAN_SEED;
    platform_camera_long_exposure(seed);   // a seed holds still; animated QRs need a short shutter
    qr_assist = qr_zoomed = false;
    qr_last_read = lv_tick_get();
    platform_camera_zoom(false);
    if (mode == SCAN_WALLET) ur_decoder_reset(&ur_dec);
    lv_obj_t *scr = screen();
    static const char *titles[] = {"Scan seed", "Scan", "Check card"};
    // The title says what is scanned; one line says what to do. The second
    // line stays empty until there is something to report. Scan seed shows
    // its shutter instead of both lines, until a status. The wallet's scanner
    // says what it takes instead, until a status.
    static const char *prompts[] = {"", "", "Let's check it matches"};
    lv_obj_t *bar = topbar(scr, titles[mode], scan_back_cb);
    // Turns the picture around, for a camera module that sits the other way
    // up from the kit's: in the bar, opposite the back arrow and like it. Not
    // while a page is read: the words are found on the still and cut from
    // the pictures after it, which must come the same way up.
    lv_obj_t *rot = lv_button_create(bar);
    lv_obj_remove_style_all(rot);
    lv_obj_set_size(rot, 44, 44);
    lv_obj_align(rot, LV_ALIGN_RIGHT_MID, -4, 2);
    lv_obj_set_ext_click_area(rot, 12);
    lv_obj_add_event_cb(rot, [](lv_event_t *) { if (!page_timer) platform_camera_rotate(); }, LV_EVENT_CLICKED, nullptr);
    lv_obj_center(text(rot, ICON_ROTATE, &icons_17, TEXT_2));
    preview_image(scr);
    st_t0 = lv_tick_get();
    st_frames = st_codes = st_ms = st_max = 0;
    scan_stats = text(scr, "", &inter_13, TEXT_3, LV_TEXT_ALIGN_CENTER);
    lv_obj_align(scan_stats, LV_ALIGN_BOTTOM_MID, 0, -22);
    lv_obj_add_flag(scan_stats, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(preview_img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(preview_img, [](lv_event_t *) {
        if (lv_obj_has_flag(scan_stats, LV_OBJ_FLAG_HIDDEN)) lv_obj_remove_flag(scan_stats, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(scan_stats, LV_OBJ_FLAG_HIDDEN);
        if (scan_hints) lv_obj_add_flag(scan_hints, LV_OBJ_FLAG_HIDDEN);   // it would sit under the readout
    }, LV_EVENT_LONG_PRESSED, nullptr);
    // Scan seed: a tap takes the picture now, for hands that can't hold still
    // long enough for it to start by itself (a short tap: a long one is the readout)
    if (seed) lv_obj_add_event_cb(preview_img, [](lv_event_t *) { shutter_tap(); }, LV_EVENT_SHORT_CLICKED, nullptr);
    zoom_chip = nullptr;
    if (!seed) {
        zoom_chip = chip(scr, "1x", TEXT, SURFACE);
        lv_obj_update_layout(zoom_chip);   // between the corner marks, mid right
        lv_obj_align(zoom_chip, LV_ALIGN_TOP_RIGHT, -6, BAR + (PREV_H - lv_obj_get_height(zoom_chip)) / 2);
        lv_obj_add_flag(zoom_chip, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(zoom_chip, 10);
        lv_obj_add_event_cb(zoom_chip, [](lv_event_t *) { ui_scan_zoom(); }, LV_EVENT_CLICKED, nullptr);
        lv_obj_add_event_cb(preview_img, [](lv_event_t *) { ui_scan_zoom(); }, LV_EVENT_SHORT_CLICKED, nullptr);
    }
    // a seed: a square as tall as the preview (a QR, or a written page, is still read anywhere in the picture)
    if (seed) corners(scr, W / 2, BAR + PREV_H / 2, PREV_H - 16, PREV_H - 16);
    else corners(scr, W / 2, BAR + PREV_H / 2, 150, 150);
    page_armed = !page_retake;
    page_retake = false;
    last_probe = lv_tick_get();

    scan_msg = text(scr, prompts[mode], &inter_17_semi, TEXT, LV_TEXT_ALIGN_CENTER);
    lv_obj_align(scan_msg, LV_ALIGN_TOP_MID, 0, BAR + PREV_H + (seed ? 18 : 14));
    scan_sub = text(scr, "", &inter_13, TEXT_3, LV_TEXT_ALIGN_CENTER);
    // one line each, kept off the screen edge: status texts are written to fit, this only catches a slip
    lv_obj_t *lines[] = {scan_msg, scan_sub};
    for (lv_obj_t *l : lines) {
        lv_obj_set_width(l, CW);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    }
    lv_obj_align(scan_sub, LV_ALIGN_TOP_MID, 0, BAR + PREV_H + (seed ? 44 : 40));
    scan_hints = nullptr;
    shutter = hold_tip = nullptr;
    hold_last = 0;   // a new, empty ring
    if (seed) {
        // a camera's shutter: an accent disc in a ring that fills as the view holds still
        shutter = lv_obj_create(scr);
        lv_obj_remove_style_all(shutter);
        lv_obj_remove_flag(shutter, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(shutter, SHUTTER, SHUTTER);
        lv_obj_set_style_radius(shutter, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_ext_click_area(shutter, 8);
        lv_obj_align(shutter, LV_ALIGN_TOP_MID, 0, BAR + PREV_H + (H - BAR - PREV_H - SHUTTER) / 2);
        shutter_ring = lv_arc_create(shutter);
        lv_obj_remove_style_all(shutter_ring);
        lv_obj_remove_flag(shutter_ring, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(shutter_ring, SHUTTER, SHUTTER);
        lv_arc_set_rotation(shutter_ring, 270);
        lv_arc_set_bg_angles(shutter_ring, 0, 360);
        lv_arc_set_range(shutter_ring, 0, 100);
        lv_arc_set_value(shutter_ring, 0);
        lv_obj_set_style_arc_width(shutter_ring, 4, LV_PART_MAIN);
        lv_obj_set_style_arc_color(shutter_ring, SURFACE_2, LV_PART_MAIN);
        lv_obj_set_style_arc_width(shutter_ring, 4, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(shutter_ring, ACCENT, LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(shutter_ring, false, LV_PART_INDICATOR);
        lv_obj_t *disc = lv_obj_create(shutter);
        lv_obj_remove_style_all(disc);
        lv_obj_remove_flag(disc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(disc, SHUTTER - 14, SHUTTER - 14);
        lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(disc, ACCENT, 0);
        lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);
        lv_obj_center(disc);
        lv_obj_center(text(disc, ICON_CAMERA, &icons_34, BG, LV_TEXT_ALIGN_CENTER));
        lv_obj_add_flag(disc, LV_OBJ_FLAG_EVENT_BUBBLE);
        // the disc goes pale under the finger
        auto press = [](lv_event_t *e) {
            bool down = lv_event_get_code(e) == LV_EVENT_PRESSED;
            lv_obj_set_style_bg_color(lv_obj_get_child(shutter, 1), down ? ACCENT_DIM : ACCENT, 0);
        };
        lv_obj_add_event_cb(shutter, press, LV_EVENT_PRESSED, nullptr);
        lv_obj_add_event_cb(shutter, press, LV_EVENT_RELEASED, nullptr);
        lv_obj_add_event_cb(shutter, press, LV_EVENT_PRESS_LOST, nullptr);
        lv_obj_add_event_cb(shutter, [](lv_event_t *) { shutter_tap(); }, LV_EVENT_CLICKED, nullptr);
        // the tip: a pill over the foot of the picture
        hold_tip = lv_obj_create(scr);
        lv_obj_remove_style_all(hold_tip);
        lv_obj_remove_flag(hold_tip, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(hold_tip, LV_SIZE_CONTENT, 32);
        lv_obj_set_style_pad_hor(hold_tip, 16, 0);
        lv_obj_set_style_radius(hold_tip, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(hold_tip, BG, 0);
        lv_obj_set_style_bg_opa(hold_tip, LV_OPA_80, 0);
        lv_obj_t *tip = text(hold_tip, "", &inter_17_semi, TEXT, LV_TEXT_ALIGN_CENTER);
        lv_obj_set_style_max_width(tip, CW, 0);   // tips are written to fit; this only keeps a slip on screen
        lv_obj_center(tip);
        lv_obj_align(hold_tip, LV_ALIGN_TOP_MID, 0, BAR + PREV_H - 44);   // low, off the words a page fits between the corners
        lv_obj_add_flag(hold_tip, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(scan_msg, LV_OBJ_FLAG_HIDDEN);   // until a status
        lv_obj_add_flag(scan_sub, LV_OBJ_FLAG_HIDDEN);
    }
    if (mode == SCAN_WALLET) {
        pass_asked = false;
        scan_hints = text(scr, ms_scan ? "The wallet's QR\nfrom your wallet app" : "Transactions, addresses\nand multisig wallets",
                          &inter_15, TEXT_2, LV_TEXT_ALIGN_CENTER);
        lv_obj_align(scan_hints, LV_ALIGN_TOP_MID, 0, BAR + PREV_H + 16);
    }

    scan_bar = lv_bar_create(scr);
    lv_obj_set_size(scan_bar, CW, 4);
    lv_bar_set_range(scan_bar, 0, 100);
    lv_obj_set_style_bg_color(scan_bar, SURFACE_2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(scan_bar, ACCENT, LV_PART_INDICATOR);
    lv_obj_align(scan_bar, LV_ALIGN_BOTTOM_MID, 0, -14);
    lv_obj_add_flag(scan_bar, LV_OBJ_FLAG_HIDDEN);

    show(scr);
    // often: the camera has the next frame under way, the tick only collects it
    scan_timer = lv_timer_create(scan_tick, 30, nullptr);
}

// ---------------------------------------------------------------- seed screens
// Small quiet text button, e.g. for destructive actions that shouldn't compete
// with the main action. Red only appears on the confirmation screen.
static lv_obj_t *quiet_link(lv_obj_t *parent, const char *s, lv_event_cb_t cb, void *ud) {
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, LV_SIZE_CONTENT, 36);
    lv_obj_set_style_pad_hor(b, 12, 0);
    lv_obj_set_style_radius(b, 10, 0);
    lv_obj_set_style_bg_color(b, SURFACE_2, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    lv_obj_t *l = text(b, s, &inter_13, TEXT_3);
    lv_obj_center(l);
    return b;
}

// Home once a seed is loaded, with the same shape as Home before one: the
// logo and a title on top, the fingerprint to check against the wallet app,
// the everyday action as the primary button at the bottom, everything else
// one step away.
static void build_wallet() {
    lv_obj_t *scr = screen();
    bool pass = wallet_has_passphrase();
    const MsInfo *ms = multisig_info();   // a multisig wallet is loaded for this seed
    uint8_t wfp[4];
    wallet_fingerprint(wfp);
    bool child = loaded_child[0] && !memcmp(wfp, loaded_child_fp, 4);
    const char *note = fresh_backup ? (pass ? "Backup checked. The card has no passphrase."
                                            : "Backup checked. Write the fingerprint on your card.")
                                    : nullptr;
    fresh_backup = false;
    // Chips and a backup note together don't fit under the logo: drop it.
    int y = (pass || ms || child) && note ? -44 : 0;
    if (!y) {
        lv_obj_t *logo = lv_image_create(scr);
        lv_image_set_src(logo, &goldfish_logo);
        lv_obj_align(logo, LV_ALIGN_TOP_MID, 0, 18);
    }
    lv_obj_align(text(scr, "Ready to sign", &rethink_24, TEXT), LV_ALIGN_TOP_MID, 0, y + 80);
    char fp[9], spaced[12];
    wallet_fingerprint_hex(fp);
    snprintf(spaced, sizeof(spaced), "%.4s %.4s", fp, fp + 4);
    lv_obj_align(fingerprint_pill(scr, spaced), LV_ALIGN_TOP_MID, 0, y + 118);

    // What the fingerprint stands for, when it isn't just the seed; otherwise
    // what happens to it.
    y += 160;
    if (pass || ms || child) {
        lv_obj_t *row = lv_obj_create(scr);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, 6, 0);
        if (child) {
            char tag[24];
            snprintf(tag, sizeof(tag), ICON_KEY " CHILD #%s", loaded_child);
            chip(row, tag, ACCENT, ACCENT_DIM);
        }
        if (pass) chip(row, ICON_SHIELD " PASSPHRASE", ACCENT, ACCENT_DIM);
        if (ms) {
            char tag[24];
            snprintf(tag, sizeof(tag), ICON_USERS " %d OF %d", ms->m, ms->n);
            chip(row, tag, ACCENT, ACCENT_DIM);
        }
        lv_obj_align(row, LV_ALIGN_TOP_MID, 0, y - 4);
        y += 28;
    } else if (!note) {
        note = "Forgotten when you unplug.";
    }
    if (note) lv_obj_align(para(scr, note, &inter_13, TEXT_3), LV_ALIGN_TOP_MID, 0, y);

    lv_obj_t *opts = btn_ghost(scr, ICON_WALLET "   Wallet options", go_cb, GO(UI_WALLET_OPTIONS), TEXT);
    lv_obj_set_height(opts, 48);
    lv_obj_set_style_bg_opa(opts, LV_OPA_COVER, 0);
    lv_obj_align(opts, LV_ALIGN_BOTTOM_MID, 0, -M - 48 - 8);
    lv_obj_align(btn_primary(scr, ICON_CAMERA "   Scan QR", go_cb, GO(UI_SCAN)), LV_ALIGN_BOTTOM_MID, 0, -M);
    show(scr);
}

// ---------------------------------------------------------------- passphrase
// BIP-39 passphrase, typed after the seed is loaded. The keyboard only has
// printable ASCII, which NFKD leaves as it is, so the bytes go to PBKDF2 as
// typed. The text lives in pass_buf until OK or until the screen is left
// (ui_goto wipes it); after that only the derived key remains.
constexpr int PASS_MAX = 64, PASS_COLS = 18;   // 4 lines of mono_16 in the field
constexpr int PASS_COLS_TURNED = 26;           // turned: the confirmation is wider, 3 lines
static char pass_buf[PASS_MAX + 1];
static char txt_pass[PASS_MAX + 8];            // as shown: line breaks and the cursor
static char txt_ask[PASS_MAX + 8];             // as shown on the confirmation: line breaks only
static bool pass_hidden;
static int pass_layer;                         // index into pass_maps
static lv_obj_t *pass_field, *pass_note, *pass_kb, *pass_toggle, *pass_clear;
static lv_obj_t *pass_line;                    // turned: the one line the text runs in,
static int pass_room;                          // and the field's width inside
static const char *const pass_maps[4][36] = {
    {"q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
     "a", "s", "d", "f", "g", "h", "j", "k", "l", "\n",
     "z", "x", "c", "v", "b", "n", "m", "Del", "\n",
     "ABC", "123", "space", "OK", ""},
    {"Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "\n",
     "A", "S", "D", "F", "G", "H", "J", "K", "L", "\n",
     "Z", "X", "C", "V", "B", "N", "M", "Del", "\n",
     "abc", "123", "space", "OK", ""},
    {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
     "-", "/", ":", ";", "(", ")", "$", "&", "@", "\"", "\n",
     ".", ",", "?", "!", "'", "#", "_", "Del", "\n",
     "abc", "#+=", "space", "OK", ""},
    {"[", "]", "{", "}", "<", ">", "\n",
     "%", "^", "*", "+", "=", "\n",
     "|", "\\", "~", "`", "Del", "\n",
     "abc", "123", "space", "OK", ""},
};

static void pass_wipe() {
    secure_zero(pass_buf, sizeof(pass_buf));
    secure_zero(txt_pass, sizeof(txt_pass));
    secure_zero(txt_ask, sizeof(txt_ask));
    pass_layer = 0;                            // pass_hidden stays as the user set it
}

static void pass_refresh() {
    int n = (int)strlen(pass_buf), o = 0;
    for (int i = 0; i <= n; i++) {             // one cell per character, then the cursor
        if (i && i % PASS_COLS == 0 && !landscape) txt_pass[o++] = '\n';
        txt_pass[o++] = i == n ? '_' : pass_hidden ? '*' : pass_buf[i];
    }
    txt_pass[o] = 0;
    lv_label_set_text_static(pass_field, txt_pass);
    if (landscape) {
        // One line beside Clear (and "Full"): its end stays in view, the start runs out on the left.
        lv_obj_remove_flag(pass_line, LV_OBJ_FLAG_HIDDEN);
        int room = pass_room - (n == PASS_MAX ? 76 : n ? 44 : 0);
        lv_obj_set_width(pass_line, room);
        bool fits = lv_text_get_width(txt_pass, o, &mono_16, 0) <= room;
        lv_obj_align(pass_field, fits ? LV_ALIGN_LEFT_MID : LV_ALIGN_RIGHT_MID, 0, 0);
        if (n == PASS_MAX) lv_label_set_text(pass_note, "Full");
        // Empty: only what OK would do; what can be typed the keys already show (it took two lines here).
        else lv_label_set_text(pass_note, n || !wallet_has_passphrase() ? "" : "Leave empty to remove it");
        lv_obj_set_width(pass_note, n ? LV_SIZE_CONTENT : pass_room - 14);   // empty: after the cursor
        lv_obj_align(pass_note, n ? LV_ALIGN_RIGHT_MID : LV_ALIGN_LEFT_MID, n ? -44 : 14, 0);
        if (n) lv_obj_remove_flag(pass_clear, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(pass_clear, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(lv_obj_get_child(pass_toggle, 0), pass_hidden ? ICON_EYE_OFF : ICON_EYE);
        return;
    }
    // Bottom line of the field: what an empty passphrase does, or that it's full.
    if (n == PASS_MAX) lv_label_set_text(pass_note, "Full");   // short: it shares the last line with Clear
    else lv_label_set_text(pass_note, n ? "" : wallet_has_passphrase() ? "Leave empty to remove it"
                                                                        : "Letters, digits and symbols");
    lv_obj_align(pass_note, n ? LV_ALIGN_BOTTOM_RIGHT : LV_ALIGN_BOTTOM_LEFT, n ? -48 : 0, 0);
    if (n) lv_obj_remove_flag(pass_clear, LV_OBJ_FLAG_HIDDEN);   // beside it, right of the last line
    else lv_obj_add_flag(pass_clear, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(lv_obj_get_child(pass_toggle, 0), pass_hidden ? ICON_EYE_OFF : ICON_EYE);
}

static void pass_set_layer(int layer) {
    pass_layer = layer;
    const char *const *map = pass_maps[layer];
    lv_buttonmatrix_set_map(pass_kb, map);
    // Wider keys for everything that isn't a single character; OK looks like a
    // primary button. Every key acts on release and none repeats while held: a
    // repeating letter would add characters unnoticed, a repeating Del would
    // take more than was meant (Clear empties the field), a repeating layer
    // key would flip layers, and an OK touched by mistake can be slid off.
    // Every key gets the popover (KB_CHAR).
    static lv_buttonmatrix_ctrl_t ctrl[36];
    int b = 0;
    for (int i = 0; map[i][0]; i++) {
        if (!strcmp(map[i], "\n")) continue;
        bool key = map[i][1] != 0;
        int c = !key ? 1 : !strcmp(map[i], "space") ? 4 : !strcmp(map[i], "OK") ? 2 | LV_BUTTONMATRIX_CTRL_CHECKED : 2;
        c |= KB_CHAR;
        ctrl[b++] = lv_buttonmatrix_ctrl_t(c);
    }
    lv_buttonmatrix_set_ctrl_map(pass_kb, ctrl);
}

// "Use" / "Remove" on the confirmation: derive the key.
static void pass_apply() {
    if (ui_current() != UI_PASSPHRASE) return;
    secure_zero(txt_ask, sizeof(txt_ask));
    loading_show();
    if (wallet_set_passphrase(pass_buf)) { ui_goto(pass_back()); return; }   // wipes pass_buf
    loading_hide();
    pass_refresh();                            // the old key is still loaded: say so, keep the text
    lv_label_set_text(pass_note, "Couldn't apply it. Try again.");
    if (landscape) lv_obj_set_width(pass_note, pass_room);   // two lines
    lv_obj_align(pass_note, landscape ? LV_ALIGN_LEFT_MID : LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_add_flag(pass_clear, LV_OBJ_FLAG_HIDDEN);   // the note takes the whole line; a key brings Clear back
    if (landscape) lv_obj_add_flag(pass_line, LV_OBJ_FLAG_HIDDEN);   // and the text's, which is the only one
}

void ui_passphrase_key(const char *k) {
    if (ui_current() != UI_PASSPHRASE) return;
    size_t n = strlen(pass_buf);
    if (!strcmp(k, "OK")) {
        if (!n && !wallet_has_passphrase()) { ui_goto(pass_back()); return; }   // nothing to change
        // Every passphrase is valid and gives a wallet, so a typo can't be told
        // from the right one afterwards: the text to check, shown whatever
        // the eye says, before the key is derived.
        if (!n) { ask("Remove the passphrase?", "Back to the wallet of the seed alone.", "Remove", pass_apply); return; }
        int o = 0, cols = landscape ? PASS_COLS_TURNED : PASS_COLS;
        for (size_t i = 0; i < n; i++) {
            if (i && i % cols == 0) txt_ask[o++] = '\n';
            txt_ask[o++] = pass_buf[i];
        }
        txt_ask[o] = 0;
        char body[96];
        snprintf(body, sizeof(body), "%d character%s. A typo gives another wallet, with nothing in it.", (int)n, n == 1 ? "" : "s");
        ask("Use this passphrase?", body, "Use", pass_apply, false, txt_ask);
        return;
    }
    if (!strcmp(k, "Del")) { if (n) pass_buf[n - 1] = 0; }
    else if (!strcmp(k, "Clear")) secure_zero(pass_buf, sizeof(pass_buf));
    else if (!strcmp(k, "abc")) pass_set_layer(0);
    else if (!strcmp(k, "ABC")) pass_set_layer(1);
    else if (!strcmp(k, "123")) pass_set_layer(2);
    else if (!strcmp(k, "#+=")) pass_set_layer(3);
    else if (n < PASS_MAX) {
        char c = !strcmp(k, "space") ? ' ' : k[1] ? 0 : k[0];
        if (c >= 0x20 && c <= 0x7E) { pass_buf[n] = c; pass_buf[n + 1] = 0; }
    }
    pass_refresh();
}

static void pass_kb_cb(lv_event_t *) {
    uint32_t b = lv_buttonmatrix_get_selected_button(pass_kb);
    if (b != LV_BUTTONMATRIX_BUTTON_NONE && !kb_sliding) ui_passphrase_key(lv_buttonmatrix_get_button_text(pass_kb, b));
}
static void pass_clear_cb(lv_event_t *) { ui_passphrase_key("Clear"); }
static void pass_toggle_cb(lv_event_t *) {
    pass_hidden = !pass_hidden;
    pass_refresh();
}


static void build_passphrase() {
    lv_obj_t *scr = screen();
    // Turned, there is no height for a title and four lines: the field is one
    // line in the bar, between the back arrow and the eye.
    lv_obj_t *bar = topbar(scr, landscape ? "" : "Passphrase", pass_from_scan ? to_scan_cb : to_menu_cb);
    lv_obj_set_width(bar, scr_w());
    lv_obj_align(lv_obj_get_child(bar, 0), LV_ALIGN_LEFT_MID, 50, 2);   // the title: centred, it would run under the eye
    menu_dots(bar);   // Turn screen
    // An eye beside it: open while the passphrase is shown, crossed out while it is hidden.
    constexpr int FIELD_X = 50, TOGGLE_W = 36;   // FIELD_X: past the back arrow
    pass_toggle = lv_button_create(bar);
    lv_obj_remove_style_all(pass_toggle);
    lv_obj_set_size(pass_toggle, TOGGLE_W, 44);
    lv_obj_align(pass_toggle, LV_ALIGN_RIGHT_MID, -2 - TURN_W, 2);
    lv_obj_add_event_cb(pass_toggle, pass_toggle_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_center(text(pass_toggle, ICON_EYE, &icons_17, TEXT_2));

    pass_room = scr_w() - FIELD_X - TOGGLE_W - TURN_W - 2 - 2 * 10;
    lv_obj_t *f = landscape ? card(bar, pass_room + 2 * 10, 40) : card(scr, CW, 86);
    lv_obj_set_style_pad_ver(f, landscape ? 0 : 6, 0);
    if (landscape) lv_obj_set_style_pad_hor(f, 10, 0);
    if (landscape) lv_obj_align(f, LV_ALIGN_LEFT_MID, FIELD_X, 2);
    else lv_obj_align(f, LV_ALIGN_TOP_MID, 0, BAR);
    pass_line = f;
    if (landscape) {
        // The back arrow's touch area reaches under the field's start: touches there are the arrow's.
        lv_obj_remove_flag(f, LV_OBJ_FLAG_CLICKABLE);
        pass_line = lv_obj_create(f);
        lv_obj_remove_style_all(pass_line);
        lv_obj_remove_flag(pass_line, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(pass_line, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_height(pass_line, 40);
        lv_obj_align(pass_line, LV_ALIGN_LEFT_MID, 0, 0);
    }
    pass_field = text(pass_line, "", &mono_16, TEXT, LV_TEXT_ALIGN_LEFT);
    lv_obj_align(pass_field, LV_ALIGN_TOP_LEFT, 0, 0);
    pass_note = text(f, "", &inter_13, TEXT_3, LV_TEXT_ALIGN_LEFT);
    pass_clear = lv_button_create(f);            // the whole text at once: Del takes one character a tap
    lv_obj_remove_style_all(pass_clear);
    lv_obj_set_ext_click_area(pass_clear, 12);
    lv_obj_add_event_cb(pass_clear, pass_clear_cb, LV_EVENT_CLICKED, nullptr);
    text(pass_clear, "Clear", &inter_13, TEXT_2);
    lv_obj_align(pass_clear, landscape ? LV_ALIGN_RIGHT_MID : LV_ALIGN_BOTTOM_RIGHT, 0, 0);

    pass_kb = lv_buttonmatrix_create(scr);
    lv_obj_set_size(pass_kb, scr_w(), landscape ? scr_h() - BAR : 4 * 44 + 8);
    lv_obj_align(pass_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    kb_style(pass_kb);
    lv_obj_set_style_bg_color(pass_kb, TEXT, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(pass_kb, BG, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(pass_kb, TEXT_2, LV_PART_ITEMS | LV_STATE_CHECKED | LV_STATE_PRESSED);
    lv_obj_add_event_cb(pass_kb, pass_kb_cb, LV_EVENT_VALUE_CHANGED, nullptr);
    pass_set_layer(pass_layer);
    pass_refresh();
    show(scr);
}

static void backup_options_cb(lv_event_t *);

// Groups by what a row works on and how often: the wallet (Connect wallet once
// per wallet, Passphrase every time one is used, as nothing is saved), then
// the seed itself (backed up once, so below the fold), then the rare ones:
// Network and Forget seed. Only Connect wallet, the step every setup needs,
// has an orange icon; the rest are grey. Every row says what it does. The list
// scrolls, so more options can join it.
static void build_wallet_options() {
    lv_obj_t *scr = screen();
    topbar(scr, "Options", to_wallet_cb);

    lv_obj_t *list = lv_obj_create(scr);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, W, H - BAR);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, BAR);
    lv_obj_set_style_pad_hor(list, M, 0);
    lv_obj_set_style_pad_top(list, 2, 0);
    lv_obj_set_style_pad_bottom(list, M, 0);
    lv_obj_set_style_pad_row(list, 12, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_style_width(list, 3, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(list, TEXT_3, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(list, LV_OPA_COVER, LV_PART_SCROLLBAR);

    // Same row shape everywhere, so titles and sublines line up.
    const int RH = 60;
    char ms_sub[24] = "Not in use";
    if (const MsInfo *ms = multisig_info()) snprintf(ms_sub, sizeof(ms_sub), "%d of %d in use", ms->m, ms->n);
    struct Row { const char *icon, *title, *sub; lv_event_cb_t cb; void *ud; };
    const Row rows[] = {
        {ICON_WALLET, "Connect wallet", "Set up watch-only", go_cb, GO(UI_EXPORT_XPUB)},
        {ICON_SHIELD, "Passphrase", wallet_has_passphrase() ? "On, tap to change" : "Optional extra word", go_cb,
         GO(UI_PASSPHRASE)},
        {ICON_USERS, "Multisig", ms_sub, go_cb, GO(UI_MULTISIG_OPTIONS)},
        {ICON_QR, "Back up", "Back up your seed", backup_options_cb, nullptr},
        {ICON_KEY, "Child seed", "Derived from this one", child_start_cb, nullptr},
        {ICON_COINS, "Network", wallet_testnet() ? "Testnet" : "Mainnet", go_cb, GO(UI_NETWORK)},
        {ICON_TRASH, "Forget seed", "Unplugging does it too", go_cb, GO(UI_WIPE_CONFIRM)},
    };
    const int groups[] = {3, 2, 2};
    int at = 0;
    for (int g = 0; g < 3; g++) {
        int n = groups[g];
        lv_obj_t *c = card(list, CW, n * RH + n - 1 + 2);
        lv_obj_set_style_pad_all(c, 0, 0);
        lv_obj_set_style_clip_corner(c, true, 0);
        for (int i = 0; i < n; i++, at++) {
            if (i) divider(c, i * (RH + 1) - 1);
            const Row &d = rows[at];
            lv_obj_t *r = list_row(c, d.icon, d.title, d.sub, d.cb, d.ud);
            lv_obj_set_height(r, RH);
            lv_obj_align(r, LV_ALIGN_TOP_MID, 0, i * (RH + 1));
            if (at) {   // all but Connect wallet: the icon in grey
                lv_obj_t *ic = lv_obj_get_child(r, 0);
                lv_obj_set_style_bg_color(ic, SURFACE_2, 0);
                lv_obj_set_style_text_color(lv_obj_get_child(ic, 0), TEXT_2, 0);
            }
        }
    }
    show(scr);
}

static int address_chunks(lv_obj_t *parent, const char *a);

// A public key as a QR, and under it what's in it: the start and end of the
// key, to compare with what the wallet app imported, and "Tap for extra
// details". A tap anywhere under the bar swaps the QR for everything in it:
// fingerprint, path and the whole key. Connect
// wallet's single-key key and the Multisig screen's key both look like this.
static bool key_details;   // the card shows the text instead of the QR
static char xpub[180];     // the key shown: Connect wallet's or Multisig's, one at a time

void ui_key_details() {
    if (ui_current() != UI_EXPORT_XPUB && ui_current() != UI_MULTISIG_KEY) return;
    key_details = !key_details;
    ui_goto(ui_current());
}
static void key_details_cb(lv_event_t *) { ui_key_details(); }

static void build_key(const char *bar, lv_event_cb_t back, const char *xpub) {
    lv_obj_t *scr = screen();
    // In the details, Back returns to the QR.
    topbar(scr, bar, key_details ? key_details_cb : back);

    // "[fingerprint/path]key": split into its parts for the screen.
    size_t n = strlen(xpub);
    const char *close = strchr(xpub, ']');
    const char *key = close ? close + 1 : xpub;
    char fp[9] = "", path[40] = "m";
    if (close && close - xpub > 9) {
        memcpy(fp, xpub + 1, 8);
        size_t o = 1;
        for (const char *c = xpub + 9; c < close && o + 2 < sizeof(path); c++) path[o++] = *c == 'h' ? '\'' : *c;
        path[o] = 0;
    }

    if (key_details) {
        lv_obj_t *c = card(scr, CW, LV_SIZE_CONTENT);
        lv_obj_align(c, LV_ALIGN_TOP_MID, 0, BAR + 2);
        lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(c, key_details_cb, LV_EVENT_CLICKED, nullptr);
        // Fingerprint and path as rows, a rule, then the key in groups of
        // four spread over the card's width.
        char fps[10];
        snprintf(fps, sizeof(fps), "%.4s %.4s", fp, fp + 4);
        int y = 0;
        if (fp[0]) {   // a key without its origin has neither
            y = kv(c, 0, "Fingerprint", fps);
            y += 8 + kv(c, y + 8, "Path", path) + 12;
            divider(c, y);
        } else {
            y = -12;
        }
        lv_obj_t *box = lv_obj_create(c);   // address_chunks keeps 20 px for a caption at the top
        lv_obj_remove_style_all(box);
        lv_obj_set_size(box, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_align(box, LV_ALIGN_TOP_LEFT, 0, y + 12 - 20);
        address_chunks(box, key);
        lv_obj_t *grid = lv_obj_get_child(box, -1);
        lv_obj_set_style_flex_main_place(grid, LV_FLEX_ALIGN_SPACE_BETWEEN, 0);
        lv_obj_set_style_pad_row(grid, 6, 0);
        // All groups as wide as a full one, so a short last group keeps the columns.
        uint32_t groups = lv_obj_get_child_count(grid);   // none when there's no key
        int cw = groups ? lv_obj_get_width(lv_obj_get_child(grid, 0)) : 0;
        for (uint32_t i = 0; i < groups; i++) lv_obj_set_width(lv_obj_get_child(grid, i), cw);
        show(scr);
        return;
    }

    // A tap anywhere under the bar opens the details: on the QR, the lines
    // under it or beside them.
    lv_obj_t *tap = lv_obj_create(scr);
    lv_obj_remove_style_all(tap);
    lv_obj_set_size(tap, W, H - BAR);
    lv_obj_set_pos(tap, 0, BAR);
    lv_obj_add_event_cb(tap, key_details_cb, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *qr;
    lv_obj_t *qc = qr_card(scr, BAR + 2, &qr);
    if (n) qr_set(qr, xpub);
    lv_obj_add_flag(qc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(qc, key_details_cb, LV_EVENT_CLICKED, nullptr);

    // The start and end of the key, then a line that says a tap shows all of it.
    char shortkey[24] = "";
    if (n && strlen(key) >= 12) snprintf(shortkey, sizeof(shortkey), "%.8s\xE2\x80\xA6%s", key, key + strlen(key) - 4);
    lv_obj_t *sk = text(scr, shortkey, &mono_16, TEXT_2);
    lv_obj_align(sk, LV_ALIGN_TOP_MID, 0, BAR + 2 + QR_CARD + 12);
    lv_obj_align_to(text(scr, "Tap for extra details", &inter_13, TEXT_3), sk, LV_ALIGN_OUT_BOTTOM_MID, 0, 4);
    show(scr);
}

// Connect wallet: this seed's single-key wallet, on the network from Wallet
// options. A multisig key is on the Multisig screen.
static void build_export_xpub() {
    if (!wallet_export_xpub(xpub, sizeof(xpub))) xpub[0] = 0;
    build_key("Your public key", to_menu_cb, xpub);
}

// ---------------------------------------------------------------- multisig screen
// Multisig, from Wallet options: a screen, not a mode. With no wallet loaded,
// the two ways in: scan the wallet app's descriptor, or show this seed's key
// to add to a new wallet (the standard BIP-48 one, on the Network setting's
// network). With one in use: its details again, our key in it (at the path
// the descriptor gives, whatever the Network setting says), and Leave.
static void ms_scan_cb(lv_event_t *) {
    ms_scan = true;
    ui_goto(UI_SCAN);
}

// Leave multisig: forget the descriptor, keep the seed. Until now only Forget
// seed or unplugging did that.
static void ms_leave_apply() {
    multisig_clear();
    ui_goto(UI_MULTISIG_OPTIONS);
}
static void ms_leave_cb(lv_event_t *) {
    if (!multisig_loaded() && !multisig_other_key()) return;
    ask("Leave the multisig wallet?",
        "Its transactions and addresses are refused until you scan its descriptor again. The seed stays loaded.",
        "Leave", ms_leave_apply);
}

static void build_multisig_key() {
    const MsInfo *ms = multisig_info();
    if (ms) {
        if (!multisig_export_key(xpub, sizeof(xpub))) xpub[0] = 0;
        build_key("Your public key", go_cb_multisig, xpub);
        return;
    }
    if (!wallet_export_xpub(xpub, sizeof(xpub), true)) xpub[0] = 0;
    build_key("Your public key", go_cb_multisig, xpub);
}

// Fingerprints with "This seed" marked, and the first receive address: the
// check screen's details, below `y` in `parent`. Returns the height used.
static int ms_details(lv_obj_t *parent, int y);

static void build_multisig_options() {
    lv_obj_t *scr = screen();
    const MsInfo *ms = multisig_info();
    const int RH = 60;
    struct Row { const char *icon, *title, *sub; lv_event_cb_t cb; void *ud; };
    if (!ms) {
        topbar(scr, "Multisig", to_menu_cb);
        // A wallet held for another passphrase is still one at a time: Leave
        // it, rather than load another over it.
        const bool held = multisig_other_key();
        const Row rows[] = {
            held ? Row{ICON_USERS, "Leave multisig", "Forget this wallet", ms_leave_cb, nullptr}
                 : Row{ICON_CAMERA, "Load multisig", "Scan descriptor QR", ms_scan_cb, nullptr},
            {ICON_QR, "Show public key", "To add to a new wallet", go_cb, GO(UI_MULTISIG_KEY)},
        };
        const int n = 2;
        lv_obj_t *c = card(scr, CW, n * RH + n - 1 + 2);
        lv_obj_set_style_pad_all(c, 0, 0);
        lv_obj_set_style_clip_corner(c, true, 0);
        lv_obj_align(c, LV_ALIGN_TOP_MID, 0, BAR + 8);
        for (int i = 0; i < n; i++) {
            if (i) divider(c, i * (RH + 1) - 1);
            lv_obj_t *r = list_row(c, rows[i].icon, rows[i].title, rows[i].sub, rows[i].cb, rows[i].ud);
            lv_obj_set_height(r, RH);
            lv_obj_align(r, LV_ALIGN_TOP_MID, 0, i * (RH + 1));
        }
        // A wallet loaded under another passphrase waits, unused, until it's back.
        if (held)
            lv_obj_align(para(scr, "A wallet is loaded for another passphrase.", &inter_13, TEXT_3), LV_ALIGN_TOP_MID, 0,
                         BAR + 8 + n * RH + n - 1 + 2 + 16);
        show(scr);
        return;
    }
    char title[24];
    snprintf(title, sizeof(title), "%d of %d multisig", ms->m, ms->n);
    topbar(scr, title, to_menu_cb);
    lv_obj_t *area = scroll_area(scr, BAR + 2);
    lv_obj_set_height(area, H - BAR - 2);
    lv_obj_set_style_pad_bottom(area, M, 0);
    int y = ms_details(area, 0) + 8;
    const Row rows[] = {
        {ICON_QR, "Show public key", "Your key in this wallet", go_cb, GO(UI_MULTISIG_KEY)},
        {ICON_USERS, "Leave multisig", "Forget this wallet", ms_leave_cb, nullptr},
    };
    lv_obj_t *c = card(area, CW, 2 * RH + 1 + 2);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_set_style_clip_corner(c, true, 0);
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, y);
    for (int i = 0; i < 2; i++) {
        if (i) divider(c, i * (RH + 1) - 1);
        lv_obj_t *r = list_row(c, rows[i].icon, rows[i].title, rows[i].sub, rows[i].cb, rows[i].ud);
        lv_obj_set_height(r, RH);
        lv_obj_align(r, LV_ALIGN_TOP_MID, 0, i * (RH + 1));
    }
    show(scr);
}

// ---------------------------------------------------------------- network
// Which network Connect wallet's key is for, from Wallet options. Signing and
// Verify address read the network from what they scan, not from this.
static bool network_to;
static void network_apply() {
    wallet_set_testnet(network_to);
    ui_goto(UI_WALLET_OPTIONS);
}
static void network_cb(lv_event_t *e) {
    network_to = lv_event_get_user_data(e) != nullptr;
    if (network_to == wallet_testnet()) { ui_goto(UI_WALLET_OPTIONS); return; }   // as it is
    if (network_to)
        ask("Switch to Testnet?", "Connect wallet will show this seed's testnet key. Testnet coins are worth nothing.",
            "Switch", network_apply);
    else
        ask("Switch to Mainnet?", "Connect wallet will show this seed's mainnet key, for real bitcoin.", "Switch",
            network_apply);
}

static void build_network() {
    lv_obj_t *scr = screen();
    topbar(scr, "Network", to_menu_cb);
    bool tn = wallet_testnet();
    lv_obj_t *c = card(scr, CW, 2 * 62 + 1 + 2);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_set_style_clip_corner(c, true, 0);
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, BAR + 8);
    lv_obj_t *r1 = list_row(c, nullptr, "Mainnet", "Real bitcoin", network_cb, nullptr);
    lv_obj_align(r1, LV_ALIGN_TOP_MID, 0, 0);
    divider(c, 62);
    lv_obj_t *r2 = list_row(c, nullptr, "Testnet", "Also signet", network_cb, (void *)1);
    lv_obj_align(r2, LV_ALIGN_TOP_MID, 0, 63);
    // A radio on each row, so the two read as a choice.
    lv_obj_t *rows[] = {r1, r2};
    for (lv_obj_t *r : rows) {
        const bool on = (r == r2) == tn;
        lv_obj_t *ring = lv_obj_create(r);
        lv_obj_remove_style_all(ring);
        lv_obj_remove_flag(ring, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(ring, 20, 20);
        lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(ring, 2, 0);
        lv_obj_set_style_border_color(ring, on ? ACCENT : TEXT_3, 0);
        lv_obj_align(ring, LV_ALIGN_RIGHT_MID, -16, 0);
        if (!on) continue;
        lv_obj_t *dot = lv_obj_create(ring);
        lv_obj_remove_style_all(dot);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(dot, 10, 10);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, ACCENT, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_center(dot);
    }
    lv_obj_align(para(scr, "For the watch-only key. Signing reads the network from the transaction.",
                      &inter_13, TEXT_3),
                 LV_ALIGN_TOP_MID, 0, BAR + 8 + 127 + 16);
    show(scr);
}

static void wipe_cb(lv_event_t *) {
    psbt_clear();
    multisig_clear();
    wallet_wipe();
    loaded_child[0] = 0;
    ui_goto(UI_HOME);
}

static void build_wipe_confirm() {
    lv_obj_t *scr = screen();
    lv_obj_align(icon_badge(scr, ICON_TRASH, RED, RED_DIM, 64), LV_ALIGN_TOP_MID, 0, 44);
    lv_obj_align(text(scr, "Forget seed?", &rethink_24, TEXT), LV_ALIGN_TOP_MID, 0, 126);
    char fp[9], msg[128];
    wallet_fingerprint_hex(fp);
    snprintf(msg, sizeof(msg), "Removes " ICON_FINGERPRINT " %.4s %.4s until you load it again.", fp, fp + 4);
    lv_obj_align(para(scr, msg), LV_ALIGN_TOP_MID, 0, 162);
    bottom_pair(btn_ghost(scr, "Cancel", go_cb, GO(UI_WALLET_OPTIONS), TEXT), btn_danger(scr, "Forget", wipe_cb));
    show(scr);
}

// ---------------------------------------------------------------- update
// The ROM bootloader instead of a BOOT button. Only reached from Home, so no
// seed is in RAM; restarting clears RAM anyway.
static void reboot_cb(lv_event_t *) { platform_reboot_to_bootloader(); }

static void build_update() {
    lv_obj_t *scr = screen();
    lv_obj_align(text(scr, "Update firmware?", &rethink_24, TEXT), LV_ALIGN_TOP_MID, 0, 60);
    lv_obj_align(para(scr, "It restarts as a USB drive for firmware.uf2 or the flasher page. Unplug to cancel."),
                 LV_ALIGN_TOP_MID, 0, 100);
    bottom_pair(btn_ghost(scr, "Cancel", go_cb, GO(UI_HOME), TEXT), btn_primary(scr, "Restart", reboot_cb));
    show(scr);
}

// ---------------------------------------------------------------- new seed, restore, backup
// New seed is a tool: entropy only ever comes from the user (dice, coins, or
// words drawn by hand with coin flips for the last word, see seed_create.h),
// then the user writes down the words. Seed
// ready's Use it loads the new seed; its Enter words drops it, to be typed in
// from the backup, which tests it. Enter words loads straight away. Back up, SeedQR runs the card
// flow for the loaded seed.
static int new_words = 12;               // 12 or 24: picked on New seed, or before Enter words
static char entropy_in[257];             // dice '1'..'6' or coins '1'/'0' so far
static int entropy_n;
static bool entropy_dice;
static uint16_t word_idx[24];
static int word_n;
static int word_have;                    // words entered so far, of which word_n are behind the screen shown
static char word_prefix[9];
static uint8_t last_ok[256];             // bitmap: valid last words for word_idx
static SeedEntropy pending;              // len 0: none
static uint8_t qr_buf[qrcodegen_BUFFER_LEN_FOR_VERSION(2)];   // the pending seed's SeedQR
static int qr_n;                         // modules per side, 0: none
static int block_i;
static bool backup_existing;             // backing up the loaded seed, not a new one
static int backup_kind;                  // what the warning leads to: 0 the words, 1 the QR card, 2 word numbers, 3 hole punch
static bool backup_menu;                 // started from the Back up menu: Cancel and the last step go back there
static int punch_step, punch_i;          // hole punch: which page before the washers, which washer
static bool punch_back;                  // its back, after its front
// What a washer drawing shows, read when it is drawn. number: the front, with the
// 12 o'clock dot; 0 with mark: that dot alone; back: that many dots.
static struct PunchView { int16_t number, back; bool mark, arrow; float px; } punch_view;
static char ready_fp[12];                // Seed ready's fingerprint, kept while that seed is backed up; empty: not worked out
static bool drawing;                     // Draw words: n-1 words by hand, then coins for the last
static bool final_flips;                 // the coin screen is collecting the last word's bits
static bool child_seed;                  // pending is a BIP-85 child of the loaded seed
static bool child_out;                   // Export: the warning leads to the child's QR, not its words
static bool child_compact;               // that QR as Compact (signing devices), not Standard (phones)
static UiScreen backup_cancel = UI_NEW_SEED;   // where Cancel/Discard on the warning goes
static bool child_failed;                // the last Continue couldn't derive a child
static char child_num[11] = "0";         // child number; reset when a length is picked, not by new_seed_wipe
// Seed material shown on screen. lv_label_set_text would copy it into the LVGL
// heap, which is freed without wiping; these labels point at static buffers
// (lv_label_set_text_static) that new_seed_wipe() zeroes.
static char txt_words[24][12], txt_field[16], txt_sugg[2][12], txt_tail[40];

// ---------------------------------------------------------------- written page
// Written words on Scan seed: one still of the written backup (platform_camera_still), its
// words found by page_reader in reading order, each word's strip cut from a
// sharper picture taken in bands of rows (platform_camera_band), then each
// read by word_reader, then one list of the words ("slots") to check against
// the backup. The strips are kept in the still's memory until the list is
// done, to show each word's own picture; they and the words are wiped by
// page_flow_wipe().
struct PageCand { int16_t word; bool ok, cut; uint8_t piece; int16_t y0, y1; };
// word -1: unknown; piece -1: no picture; guess: an unknown word's best reading,
// not sure enough to fill in (often right in poor light), -1 if none
struct Slot { int16_t word; int16_t piece; bool typed; int16_t guess = -1; };
#define MAX_SLOTS 48
static Page page;
static uint8_t *page_still;   // the still, then the strips' store (page_room bytes)
static int page_w, page_h;
static size_t page_room;
// A word's strip in the store: its first sw columns (the word), the rest paper of shade med.
struct StoredStrip { uint32_t off; uint8_t sw, med; };   // sw 0: the store was full
static StoredStrip stored[PAGE_MAX_WORDS];
static size_t store_used;
static uint8_t *band_buf;   // one band of the sharper picture, band_rows x page_w * CAM_ZOOM
static int band_rows;
enum PageStep { PAGE_FIND, PAGE_BANDS, PAGE_READ,
#ifdef HALLER_READER
                PAGE_HALLER,
#endif
};
static PageStep page_step;
static const char *page_err;   // the sharp picture failed: why, shown on Words found
static bool page_averaged;     // dim light: the still is the mean of several frames, the strips come from it
// More words found than a seed and a few strays can be: in dim light noise
// reads as ink, and the rows break into dozens of narrow boxes. No picture
// is taken; Scan seed asks for more light instead.
#define PAGE_CROWDED 40   // a numbered 24-word page finds up to ~26
static bool page_crowded;
// Why the captured page produced no word boxes; shown on the retake screen.
static char page_empty_detail[48];
static PageCand cands[PAGE_MAX_WORDS];
static int ncands, read_i;
static Slot slots[MAX_SLOTS];
static int nslots, open_slot;
// Check words' scroll, kept while a word is fixed: back on the list where it was left.
static lv_obj_t *page_review_list;
static int32_t page_review_y;

static int edit_slot = -1;   // the keyboard is filling (or inserting at) this slot
static bool edit_insert;
// "Remove extra word": the list waits for a tap on the word to drop (only the
// user can tell a heading or a passphrase line from a seed word).
static bool page_picking_extra;
// The last word's checksum-fitting suggestion, and the slot it was worked out for (-1: none).
static int page_suggest = -1, page_suggest_slot = -1;
static lv_timer_t *suggest_timer;
static lv_image_dsc_t page_strip_dsc;

// page_strip_buf as an image source, its old picture dropped from LVGL's cache.
static const lv_image_dsc_t *page_strip_src() {
    page_strip_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    page_strip_dsc.header.cf = LV_COLOR_FORMAT_L8;
    page_strip_dsc.header.w = WR_W;
    page_strip_dsc.header.h = WR_H;
    page_strip_dsc.header.stride = WR_W;
    page_strip_dsc.data_size = sizeof(page_strip_buf);
    page_strip_dsc.data = page_strip_buf;
    lv_image_cache_drop(&page_strip_dsc);
    return &page_strip_dsc;
}
#ifdef HALLER_READER
static void haller_flow_wipe();
#endif


static void page_flow_wipe() {
#ifdef HALLER_READER
    haller_flow_wipe();
#endif
    if (page_timer) { lv_timer_delete(page_timer); page_timer = nullptr; }
    if (suggest_timer) { lv_timer_delete(suggest_timer); suggest_timer = nullptr; }
    page_suggest = page_suggest_slot = -1;
    page_averaged = false;
    if (band_buf) { secure_zero(band_buf, (size_t)band_rows * page_w * CAM_ZOOM); free(band_buf); }
    band_buf = nullptr;
    if (page_still) { platform_camera_stop(); platform_camera_still_free(); }
    secure_zero(preview_buf, sizeof(preview_buf));   // Words found's copy of the photo
    page_still = nullptr;
    secure_zero(stored, sizeof(stored));
    store_used = 0;
    word_reader_free();
    secure_zero(&page, sizeof(page));
    secure_zero(cands, sizeof(cands));
    secure_zero(slots, sizeof(slots));
    secure_zero(page_strip_buf, sizeof(page_strip_buf));
    page_picking_extra = false;
    page_err = nullptr;
    page_crowded = false;
    page_empty_detail[0] = 0;
    ncands = read_i = nslots = open_slot = 0;
    edit_slot = -1;
}

static void new_seed_wipe() {
    page_flow_wipe();
    seedqr_wipe(&pending);
    secure_zero(entropy_in, sizeof(entropy_in));
    secure_zero(word_idx, sizeof(word_idx));
    secure_zero(word_prefix, sizeof(word_prefix));
    secure_zero(last_ok, sizeof(last_ok));
    secure_zero(qr_buf, sizeof(qr_buf));
    secure_zero(txt_words, sizeof(txt_words));
    secure_zero(txt_field, sizeof(txt_field));
    secure_zero(txt_sugg, sizeof(txt_sugg));
    secure_zero(txt_tail, sizeof(txt_tail));
    entropy_n = word_n = word_have = qr_n = block_i = 0;
    backup_existing = backup_menu = drawing = final_flips = child_seed = child_out = child_compact = false;
    backup_kind = 0;
    punch_step = punch_i = 0;
    punch_back = false;
    secure_zero(&punch_view, sizeof(punch_view));
    ready_fp[0] = 0;
    backup_cancel = UI_NEW_SEED;
}

void ui_seed_entry(UiScreen method, int words, bool draw) {
    new_seed_wipe();
    new_words = words == 24 ? 24 : 12;
    drawing = draw;
    ui_goto(method);
}

// New seed makes 12 words unless its menu was set to 24; Home starts at
// 12, Back keeps what was picked. Enter words starts at 12 (from Seed ready, at
// the new seed's length); its menu
// changes it at any word (words_length_cb).
static void method_cb(lv_event_t *e) { ui_seed_entry((UiScreen)(intptr_t)lv_event_get_user_data(e), new_words); }
static void draw_cb(lv_event_t *) { ui_seed_entry(UI_ENTER_WORDS, new_words, true); }
static void to_new_seed_cb(lv_event_t *) { ui_seed_entry(UI_NEW_SEED, new_words); }
static void new_seed_cb(lv_event_t *) { ui_seed_entry(UI_NEW_SEED, 12); }
static void restore_cb(lv_event_t *) { ui_seed_entry(UI_ENTER_WORDS, 12); }
// Seed ready's Enter words: the backup just written has new_words words, so it starts there.
static void retype_cb(lv_event_t *) { ui_seed_entry(UI_ENTER_WORDS, new_words); }
// Seed words 12 | 24 in New seed's menu: 12 is the default and enough, so 24
// stays out of the way, in the menu, for those who want it.
static void new_length_cb(lv_event_t *) {
    new_words = new_words == 12 ? 24 : 12;
    ui_goto(UI_NEW_SEED);
}

// The Back up menu is reached two ways: from Wallet options for the loaded
// seed (a copy of it goes into `pending` for as long as the menu and what it
// leads to are open), and from Seed ready for a seed just made, which is in
// `pending` already and stays there.
static bool backup_take_loaded() {
    new_seed_wipe();
    if (!wallet_entropy(&pending)) return false;
    new_words = wallet_word_count();
    backup_existing = true;
    return true;
}
void ui_backup_options() {
    if (backup_take_loaded()) ui_goto(UI_BACKUP_OPTIONS);
}
static void backup_options_cb(lv_event_t *) { ui_backup_options(); }
static void backup_start(int kind) {
    if (!pending.len) return;
    backup_kind = kind;
    punch_step = punch_i = 0;
    punch_back = false;
    backup_menu = true;
    ui_goto(UI_BACKUP_WARNING);
}
void ui_backup_loaded() {
    if (backup_take_loaded()) backup_start(1);
}
void ui_backup_numbers() {
    if (backup_take_loaded()) backup_start(2);
}
void ui_backup_punch() {
    if (backup_take_loaded()) backup_start(3);
}
static void backup_words_cb(lv_event_t *) { backup_start(0); }
static void backup_existing_cb(lv_event_t *) { backup_start(1); }
static void backup_numbers_cb(lv_event_t *) { backup_start(2); }
static void backup_punch_cb(lv_event_t *) { backup_start(3); }
// Leaving a backup: back to where the Back up menu was opened from.
static void backup_exit_cb(lv_event_t *) { ui_goto(backup_existing ? UI_WALLET_OPTIONS : UI_SEED_READY); }

static void build_new_seed() {
    lv_obj_t *scr = screen();
    menu_dots(topbar(scr, "New seed", to_home_cb));   // Seed words 12 | 24

    lv_obj_t *c = card(scr, CW, 3 * 62 + 2 + 2);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_set_style_clip_corner(c, true, 0);
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, BAR + 4);
    char dice[24], coins[24];
    snprintf(dice, sizeof(dice), "%d rolls of one die", seed_dice_rolls(new_words));
    snprintf(coins, sizeof(coins), "%d coin flips", seed_coin_flips(new_words));
    lv_obj_t *r1 = list_row(c, ICON_DICE, "Dice rolls", dice, method_cb, GO(UI_ENTROPY_DICE));
    lv_obj_align(r1, LV_ALIGN_TOP_MID, 0, 0);
    divider(c, 62);
    lv_obj_t *r2 = list_row(c, ICON_COINS, "Coin flips", coins, method_cb, GO(UI_ENTROPY_COINS));
    lv_obj_align(r2, LV_ALIGN_TOP_MID, 0, 63);
    divider(c, 125);
    char draw[32];
    snprintf(draw, sizeof(draw), "%d from a hat", new_words);
    lv_obj_t *r3 = list_row(c, ICON_KEYBOARD, "Draw words", draw, draw_cb);
    lv_obj_align(r3, LV_ALIGN_TOP_MID, 0, 126);
    show(scr);
}

// ---------------------------------------------------------------- dice / coins
static lv_obj_t *ent_count, *ent_tail, *ent_bar;

static int entropy_needed() {
    if (final_flips) return seed_final_word_flips(new_words);
    return entropy_dice ? seed_dice_rolls(new_words) : seed_coin_flips(new_words);
}

static void entropy_refresh() {
    int need = entropy_needed();
    lv_label_set_text_fmt(ent_count, "%d of %d", entropy_n, need);
    lv_bar_set_value(ent_bar, entropy_n * 100 / need, LV_ANIM_OFF);
    // The most recent entries, so a mistyped one is easy to spot and undo.
    char *t = txt_tail;
    int show_n = entropy_dice ? 10 : 16, from = entropy_n > show_n ? entropy_n - show_n : 0, o = 0;
    for (int i = from; i < entropy_n; i++) {
        if (i > from && (entropy_dice || (i % 4) == 0)) t[o++] = ' ';
        t[o++] = entropy_in[i];
    }
    t[o] = 0;
    lv_label_set_text_static(ent_tail, t);
}

void ui_entropy_input(char c) {
    if ((ui_current() != UI_ENTROPY_DICE && ui_current() != UI_ENTROPY_COINS) || entropy_n >= entropy_needed()) return;
    entropy_in[entropy_n++] = c;
    if (entropy_n < entropy_needed()) { entropy_refresh(); return; }
    entropy_in[entropy_n] = 0;
    // Advisory only, and only once everything is in: the seed is derived from
    // exactly what was typed either way. The last word's few flips are too few to judge.
    if (!final_flips && entropy_check(entropy_in, entropy_n, entropy_dice)) { ui_goto(UI_ENTROPY_SUSPECT); return; }
    ui_entropy_accept();
}

void ui_entropy_accept() {
    UiScreen s = ui_current();
    if ((s != UI_ENTROPY_SUSPECT && s != UI_ENTROPY_DICE && s != UI_ENTROPY_COINS) || entropy_n != entropy_needed()) return;
    bool ok = final_flips   ? seed_final_word(word_idx, new_words, entropy_in, &pending)
              : entropy_dice ? seed_from_dice(entropy_in, entropy_n, new_words, &pending)
                             : seed_from_coins(entropy_in, entropy_n, new_words, &pending);
    secure_zero(entropy_in, sizeof(entropy_in));
    secure_zero(word_idx, sizeof(word_idx));
    entropy_n = word_n = 0;
    final_flips = false;
    ui_goto(ok ? UI_BACKUP_WARNING : UI_NEW_SEED);
}

void ui_entropy_restart() {
    if (ui_current() != UI_ENTROPY_SUSPECT) return;
    secure_zero(entropy_in, sizeof(entropy_in));
    entropy_n = 0;
    ui_goto(entropy_dice ? UI_ENTROPY_DICE : UI_ENTROPY_COINS);
}

static void entropy_accept_cb(lv_event_t *) { ui_entropy_accept(); }
static void entropy_restart_cb(lv_event_t *) { ui_entropy_restart(); }

// Every roll is in and they look invented (entropy_check.h). Nothing is said
// while typing, so nobody "fixes" their numbers along the way.
static void build_entropy_suspect() {
    lv_obj_t *scr = screen();
    lv_obj_align(icon_badge(scr, ICON_WARNING, AMBER, AMBER_DIM, 56), LV_ALIGN_TOP_MID, 0, 20);
    lv_obj_t *t = text(scr, entropy_dice ? "These rolls look made up" : "These flips look made up", &rethink_24, TEXT);
    lv_obj_set_width(t, CW);
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 86);
    lv_obj_align(para(scr, entropy_dice ? "Real dice rarely fall like this. Anyone who guesses your rolls can take your bitcoin."
                                        : "Real coins rarely fall like this. Anyone who guesses your flips can take your bitcoin."),
                 LV_ALIGN_TOP_MID, 0, 150);
    lv_obj_align(quiet_link(scr, entropy_dice ? "I really rolled these" : "I really flipped these", entropy_accept_cb, nullptr),
                 LV_ALIGN_BOTTOM_MID, 0, -M - 52);
    place_bottom(btn_primary(scr, "Start over", entropy_restart_cb));
    show(scr);
}

static void entropy_key_cb(lv_event_t *e) { ui_entropy_input((char)(intptr_t)lv_event_get_user_data(e)); }
static void entropy_undo_cb(lv_event_t *) {
    if (entropy_n) entropy_in[--entropy_n] = 0;
    entropy_refresh();
}

// A keypad key: dice, coins and the child number keypad. Its pressed colour
// stays for a moment after the finger lifts, which until then covers the key:
// the colour goes on at once and comes off late.
constexpr uint32_t KEY_LINGER_MS = 500, KEY_FADE_MS = 100;
static const lv_style_prop_t key_tr_props[] = {LV_STYLE_BG_COLOR, 0};
static const lv_style_transition_dsc_t key_tr_on = {key_tr_props, nullptr, lv_anim_path_linear, 0, 0};
static const lv_style_transition_dsc_t key_tr_off = {key_tr_props, nullptr, lv_anim_path_linear, KEY_FADE_MS, KEY_LINGER_MS};
static lv_obj_t *key_button(lv_obj_t *scr, int x, int y, int w, int h, lv_event_cb_t cb, intptr_t v) {
    lv_obj_t *b = lv_button_create(scr);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, w, h);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_style_radius(b, 14, 0);
    lv_obj_set_style_bg_color(b, SURFACE, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(b, BORDER, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_bg_color(b, ACCENT_DIM, LV_STATE_PRESSED);
    lv_obj_set_style_transition(b, &key_tr_on, LV_STATE_PRESSED);
    lv_obj_set_style_transition(b, &key_tr_off, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)v);
    return b;
}

static lv_obj_t *entropy_key(lv_obj_t *scr, int x, int y, int w, int h, const char *icon, const char *small, char v) {
    lv_obj_t *b = key_button(scr, x, y, w, h, entropy_key_cb, v);
    if (!small) {
        lv_obj_center(text(b, icon, &icons_40, TEXT));   // a die face
        return b;
    }
    // A coin: round, with the side's picture, and its value underneath.
    lv_obj_t *coin = lv_obj_create(b);
    lv_obj_remove_style_all(coin);
    lv_obj_remove_flag(coin, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(coin, 68, 68);
    lv_obj_set_style_radius(coin, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(coin, ACCENT_DIM, 0);
    lv_obj_set_style_bg_opa(coin, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(coin, ACCENT, 0);
    lv_obj_set_style_border_width(coin, 2, 0);
    lv_obj_align(coin, LV_ALIGN_CENTER, 0, -12);
    lv_obj_center(text(coin, icon, &icons_40, ACCENT));
    lv_obj_align(text(b, small, &inter_13, TEXT_3), LV_ALIGN_CENTER, 0, 40);
    return b;
}

static void word_recall();

// From the last word's coin flips, back to the drawn words.
static void final_flips_back_cb(lv_event_t *) {
    final_flips = false;
    secure_zero(entropy_in, sizeof(entropy_in));
    entropy_n = 0;
    word_n--;
    word_recall();
    ui_goto(UI_ENTER_WORDS);
}

static void build_entropy(bool dice) {
    entropy_dice = dice;
    lv_obj_t *scr = screen();
    topbar(scr, final_flips ? "Last word" : dice ? "Dice rolls" : "Coin flips",
           final_flips ? final_flips_back_cb : to_new_seed_cb);
    ent_count = text(scr, "", &rethink_24, TEXT);
    lv_obj_align(ent_count, LV_ALIGN_TOP_MID, 0, BAR + 2);
    ent_bar = lv_bar_create(scr);
    lv_obj_set_size(ent_bar, CW, 4);
    lv_bar_set_range(ent_bar, 0, 100);
    lv_obj_set_style_bg_color(ent_bar, SURFACE_2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(ent_bar, ACCENT, LV_PART_INDICATOR);
    lv_obj_align(ent_bar, LV_ALIGN_TOP_MID, 0, BAR + 36);
    ent_tail = text(scr, "", &mono_16, TEXT_2);
    lv_obj_align(ent_tail, LV_ALIGN_TOP_MID, 0, BAR + 50);
    lv_obj_align(text(scr, dice ? "Roll one die, tap what it shows" : "Flip a coin, tap what it shows",
                      &inter_13, TEXT_3),
                 LV_ALIGN_TOP_MID, 0, BAR + 76);

    const int y0 = BAR + 104;
    if (dice) {
        static const char *faces[] = {ICON_DICE_1, ICON_DICE_2, ICON_DICE_3, ICON_DICE_4, ICON_DICE_5, ICON_DICE_6};
        const int kw = (CW - 16) / 3, kh = 56;
        for (int i = 0; i < 6; i++)
            entropy_key(scr, M + (i % 3) * (kw + 8), y0 + (i / 3) * (kh + 8), kw, kh, faces[i], nullptr, char('1' + i));
    } else {
        const int kw = (CW - 8) / 2;
        entropy_key(scr, M, y0, kw, 120, ICON_HEADS, "Heads = 1", '1');
        entropy_key(scr, M + kw + 8, y0, kw, 120, ICON_TAILS, "Tails = 0", '0');
    }
    lv_obj_align(quiet_link(scr, "Undo", entropy_undo_cb, nullptr), LV_ALIGN_BOTTOM_MID, 0, -8);
    entropy_refresh();
    show(scr);
}

// ---------------------------------------------------------------- enter words
static lv_obj_t *word_field, *word_kb, *word_sugg[2];
static int sugg_idx[2];
static const char *kb_map[] = {"q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
                               "a", "s", "d", "f", "g", "h", "j", "k", "l", "\n",
                               "z", "x", "c", "v", "b", "n", "m", "Del", ""};
// A word by its number, its place in the BIP-39 word list counted from 1 (0001
// to 2048): read back from a metal backup of word numbers or punched washers.
// Type by abc | 123 in Enter words' menu switches to it.
static const char *num_map[] = {"1", "2", "3", "4", "\n", "5", "6", "7", "8", "\n", "9", "0", "Del", ""};
static bool word_numbers;   // the keyboard has digits: the field holds a word's number

static bool word_is_last() { return !drawing && word_n == new_words - 1; }
static bool word_allowed(int i) { return !word_is_last() || ((last_ok[i >> 3] >> (i & 7)) & 1); }

// Words the user may pick with this prefix: count, and the first `max` of them.
static int word_matches(const char *prefix, int *out, int max) {
    int first, cnt = seed_words_with_prefix(prefix, &first), n = 0;
    for (int i = first; cnt && i < first + cnt; i++) {
        if (!word_allowed(i)) continue;
        if (n < max) out[n] = i;
        n++;
    }
    return n;
}

// Whether a word may be picked whose number starts with these digits (up to four).
static bool number_leads(const char *digits) {
    int l = strlen(digits), lo = atoi(digits), span = 1;
    for (int k = l; k < 4; k++) { lo *= 10; span *= 10; }
    for (int v = lo < 1 ? 1 : lo; v < lo + span && v <= 2048; v++)
        if (word_allowed(v - 1)) return true;
    return false;
}

static void words_refresh() {
    snprintf(txt_field, sizeof(txt_field), "%s_", word_prefix);
    lv_label_set_text_static(word_field, txt_field);
    int n = 0;
    if (word_numbers) {   // four digits: the one word with that number
        int v = atoi(word_prefix);
        if (strlen(word_prefix) == 4 && v >= 1 && v <= 2048 && word_allowed(v - 1)) sugg_idx[n++] = v - 1;
    } else if (word_prefix[0]) {
        n = word_matches(word_prefix, sugg_idx, 2);
    }
    for (int i = 0; i < 2; i++) {
        if (i < n) {
            lv_obj_remove_flag(word_sugg[i], LV_OBJ_FLAG_HIDDEN);
            snprintf(txt_sugg[i], sizeof(txt_sugg[i]), "%s", seed_word(sugg_idx[i]));
            lv_label_set_text_static(lv_obj_get_child(word_sugg[i], 0), txt_sugg[i]);
        } else {
            lv_obj_add_flag(word_sugg[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    // Only letters (or digits) that still lead to a word (on the last word: one with a valid checksum).
    size_t l = strlen(word_prefix);
    for (uint32_t b = 0, keys = word_numbers ? 11 : 27; b < keys; b++) {
        const char *k = lv_buttonmatrix_get_button_text(word_kb, b);
        if (k[1]) continue;   // Del
        char p[10];
        memcpy(p, word_prefix, l);
        p[l] = k[0];
        p[l + 1] = 0;
        bool ok = word_numbers ? l < 4 && number_leads(p)
                               : l + 1 < sizeof(word_prefix) && word_matches(p, nullptr, 0) > 0;
        if (ok) lv_buttonmatrix_clear_button_ctrl(word_kb, b, LV_BUTTONMATRIX_CTRL_DISABLED);
        else lv_buttonmatrix_set_button_ctrl(word_kb, b, LV_BUTTONMATRIX_CTRL_DISABLED);
    }
}

static bool load_words();
static bool page_set_word(int idx);

// The word entered on the screen about to show, if there was one (Back, and
// forward again over words already entered): in the field, to accept as it is
// or change. Without it Back showed an empty field, and one lost one's place.
static void word_recall() {
    word_prefix[0] = 0;
    if (word_n < word_have && word_allowed(word_idx[word_n])) {
        if (word_numbers) snprintf(word_prefix, sizeof(word_prefix), "%04d", word_idx[word_n] + 1);
        else snprintf(word_prefix, sizeof(word_prefix), "%s", seed_word(word_idx[word_n]));
    }
}

static void last_ok_fill() {
    memset(last_ok, 0, sizeof(last_ok));
    uint16_t last[128];
    int n = seed_valid_last_words(word_idx, new_words, last);
    for (int i = 0; i < n; i++) last_ok[last[i] >> 3] |= 1 << (last[i] & 7);
    secure_zero(last, sizeof(last));
}

// Seed words 12 | 24 in Enter words' menu: the length can change at any word and
// the words entered stay (a backup's first words are the same either way).
// Back to 12 from word 13 or later goes to word 12, and the words after it
// stay too, so a tap by mistake is undone by tapping 24 (load_words takes
// the first 12 and wipes the rest).
static void words_length_cb(lv_event_t *) {
    new_words = new_words == 12 ? 24 : 12;
    const bool moved = word_n > new_words - 1;
    if (moved) word_n = new_words - 1;
    if (word_is_last()) last_ok_fill();
    // Letters typed stay if this is still the same word and they still lead to
    // one (the last word takes only those that fit the checksum).
    if (moved || !word_prefix[0] || !word_matches(word_prefix, nullptr, 0)) word_recall();
    ui_goto(UI_ENTER_WORDS);
}

static bool word_accept(int idx) {
    if (edit_slot >= 0) return page_set_word(idx);   // the keyboard was opened from the list
    if (idx < 0 || !word_allowed(idx)) return false;
    word_idx[word_n++] = uint16_t(idx);
    if (word_n > word_have) word_have = word_n;
    word_prefix[0] = 0;
    if (drawing && word_n == new_words - 1) {   // the last word comes from coin flips
        final_flips = true;
        entropy_n = 0;
        ui_goto(UI_ENTROPY_COINS);
        return true;
    }
    if (word_n == new_words) return load_words();
    if (word_is_last()) last_ok_fill();
    word_recall();
    ui_goto(UI_ENTER_WORDS);
    return true;
}

// All of word_idx in: load the seed (or back to the start if the checksum is wrong).
static bool load_words() {
    SeedEntropy e;
    bool ok = seed_from_words(word_idx, word_n, &e);
    secure_zero(word_idx, sizeof(word_idx));
    word_n = word_have = 0;
    if (ok) loading_show();
    ok = ok && wallet_load(e);
    seedqr_wipe(&e);
    ui_goto(ok ? UI_WALLET : UI_HOME);
    return ok;
}

bool ui_enter_word(const char *w) {
    int first;
    if (ui_current() != UI_ENTER_WORDS || !seed_words_with_prefix(w, &first) || strcmp(seed_word(first), w)) return false;
    return word_accept(first);
}

static void sugg_cb(lv_event_t *e) { word_accept(sugg_idx[(intptr_t)lv_event_get_user_data(e)]); }

void ui_word_key(const char *k) {
    if (ui_current() != UI_ENTER_WORDS) return;
    size_t l = strlen(word_prefix);
    if (!strcmp(k, "Del")) { if (l) word_prefix[l - 1] = 0; }
    else if (l + 1 < sizeof(word_prefix)) { word_prefix[l] = k[0]; word_prefix[l + 1] = 0; }
    words_refresh();
}

// Type by abc | 123: the other keyboard, with this word (if entered before) in its terms.
void ui_words_numbers(bool on) {
    if (ui_current() != UI_ENTER_WORDS || word_numbers == on) return;
    word_numbers = on;
    if (edit_slot >= 0) word_prefix[0] = 0;
    else word_recall();
    ui_goto(UI_ENTER_WORDS);
}

static void kb_cb(lv_event_t *e) {
    uint32_t b = lv_buttonmatrix_get_selected_button(word_kb);
    if (b != LV_BUTTONMATRIX_BUTTON_NONE && !kb_sliding) ui_word_key(lv_buttonmatrix_get_button_text(word_kb, b));
}

static void words_leave() {
    if (drawing) to_new_seed_cb(nullptr);
    else ui_goto(UI_HOME);
}
static void words_back_cb(lv_event_t *) {
    if (edit_slot >= 0) { edit_slot = -1; word_prefix[0] = 0; ui_goto(UI_PAGE_REVIEW); return; }   // back to the list
    if (!word_n) {
        if (word_have) ask("Discard these words?", "The words entered so far are forgotten.", "Discard", words_leave, true);
        else words_leave();
        return;
    }
    word_n--;
    word_recall();
    ui_goto(UI_ENTER_WORDS);
}

// The menu under the three dots at the right of New seed's, Enter words' and
// Passphrase's bars: Turn screen on the two with a keyboard, Seed words 12 | 24
// on New seed and Enter words, and Type by abc | 123 (letters or word numbers)
// on Enter words. A pair shows which is in use.
static void words_menu_cb(lv_event_t *e) {
    const intptr_t what = (intptr_t)lv_event_get_user_data(e);
    const bool new_seed = ui_current() == UI_NEW_SEED;
    ask_close();
    if (what == 0) ui_turn();
    else if (what == 1 || what == 2) ui_words_numbers(what == 2);
    else if (new_words != what) new_seed ? new_length_cb(nullptr) : words_length_cb(nullptr);
}
void ui_words_menu() {
    const bool new_seed = ui_current() == UI_NEW_SEED, words = ui_current() == UI_ENTER_WORDS;
    if (!new_seed && !words && ui_current() != UI_PASSPHRASE) return;
    ask_close();
    menu_scrim = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(menu_scrim);
    lv_obj_set_size(menu_scrim, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(menu_scrim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(menu_scrim, LV_OPA_30, 0);
    lv_obj_add_flag(menu_scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(menu_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(menu_scrim, [](lv_event_t *) { ask_close(); }, LV_EVENT_CLICKED, nullptr);   // a tap beside it closes it
    constexpr int IN = 184, ROW = 44, SEG = 40;
    lv_obj_t *c = card(menu_scrim, IN + 16, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(c, 8, 0);
    lv_obj_set_style_pad_row(c, 0, 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_align(c, LV_ALIGN_TOP_RIGHT, -6, BAR - 4);
    // Turn screen (not on New seed): the whole row is the button.
    if (!new_seed) {
        lv_obj_t *turn = lv_button_create(c);
        lv_obj_remove_style_all(turn);
        lv_obj_set_size(turn, IN, ROW);
        lv_obj_set_style_radius(turn, 10, 0);
        lv_obj_set_style_bg_color(turn, SURFACE_2, LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(turn, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_add_event_cb(turn, words_menu_cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_align(text(turn, "Turn screen", &inter_15, TEXT), LV_ALIGN_LEFT_MID, 6, 0);
    }
    // A row with two choices, the one in use highlighted.
    auto pair = [&](const char *label, const char *a, const char *b, intptr_t va, intptr_t vb, bool second) {
        lv_obj_t *row = lv_obj_create(c);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, IN, ROW);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_align(text(row, label, &inter_15, TEXT), LV_ALIGN_LEFT_MID, 6, 0);
        lv_obj_t *sw = lv_obj_create(row);
        lv_obj_remove_style_all(sw);
        lv_obj_remove_flag(sw, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(sw, 2 * SEG + 4, 32);
        lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -2, 0);
        lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(sw, SURFACE_2, 0);
        lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, 0);
        for (int i = 0; i < 2; i++) {
            const bool on = (i == 1) == second;
            lv_obj_t *k = lv_button_create(sw);
            lv_obj_remove_style_all(k);
            lv_obj_set_size(k, SEG, 28);
            lv_obj_align(k, i ? LV_ALIGN_RIGHT_MID : LV_ALIGN_LEFT_MID, i ? -2 : 2, 0);
            lv_obj_set_ext_click_area(k, 6);
            lv_obj_set_style_radius(k, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(k, ACCENT_DIM, 0);
            lv_obj_set_style_bg_opa(k, on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
            lv_obj_add_event_cb(k, words_menu_cb, LV_EVENT_CLICKED, (void *)(i ? vb : va));
            lv_obj_center(text(k, i ? b : a, &inter_13, on ? ACCENT : TEXT_2));
        }
    };
    if (new_seed || (words && !drawing && edit_slot < 0)) pair("Seed words", "12", "24", 12, 24, new_words == 24);   // not for a drawn seed, nor while fixing one word of a page
    if (words) pair("Type by", "abc", "123", 1, 2, word_numbers);
}

static void build_enter_words() {
    lv_obj_t *scr = screen();
    char title[24];
    snprintf(title, sizeof(title), "Word %d of %d", (edit_slot >= 0 ? edit_slot : word_n) + 1,
             drawing ? new_words - 1 : new_words);
    // Turned: the field is in the bar, with which word this is ("3 of 12") at
    // its right in place of the title; under it one row with the two
    // suggestions and, at its right, what upright goes around them.
    constexpr int FIELD_X = 50, ROW_Y = BAR + 2, ROW_H = 38, COUNT_W = 58;
    lv_obj_t *bar = topbar(scr, landscape ? "" : title, words_back_cb);
    lv_obj_set_width(bar, scr_w());
    menu_dots(bar);
    if (landscape) lv_obj_align(text(bar, title + 5, &inter_13, TEXT_3), LV_ALIGN_RIGHT_MID, -2 - TURN_W - 4, 2);   // past "Word "
    lv_obj_t *f = landscape ? card(bar, scr_w() - FIELD_X - TURN_W - 4 - COUNT_W, 40) : card(scr, CW, 40);
    lv_obj_set_style_pad_ver(f, 0, 0);
    if (landscape) lv_obj_align(f, LV_ALIGN_LEFT_MID, FIELD_X, 2);
    else lv_obj_align(f, LV_ALIGN_TOP_MID, 0, BAR + 2);
    // The back arrow's touch area reaches under the field's start: touches there are the arrow's.
    if (landscape) lv_obj_remove_flag(f, LV_OBJ_FLAG_CLICKABLE);
    word_field = text(f, "", &mono_22, TEXT, LV_TEXT_ALIGN_LEFT);
    lv_obj_align(word_field, LV_ALIGN_LEFT_MID, 0, 0);
    if (landscape) {
        if (word_is_last()) {
            lv_obj_t *l = text(scr, "fits the checksum", &inter_13, TEXT_3, LV_TEXT_ALIGN_RIGHT);
            lv_obj_set_width(l, 76);   // two lines
            lv_obj_align(l, LV_ALIGN_TOP_RIGHT, -M, ROW_Y + 3);
        }
    } else if (word_is_last()) {
        lv_obj_align(text(f, "fits the checksum", &inter_13, TEXT_3), LV_ALIGN_RIGHT_MID, 0, 0);
    }

    for (int i = 0; i < 2; i++) {
        lv_obj_t *s = lv_button_create(scr);
        lv_obj_remove_style_all(s);
        lv_obj_set_size(s, (CW - 8) / 2, landscape ? ROW_H : 40);
        lv_obj_set_pos(s, M + i * ((CW - 8) / 2 + 8), landscape ? ROW_Y : BAR + 50);
        lv_obj_set_style_radius(s, 12, 0);
        lv_obj_set_style_bg_color(s, ACCENT_DIM, 0);
        lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(s, ACCENT, LV_STATE_PRESSED);
        lv_obj_add_event_cb(s, sugg_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_center(text(s, "", &inter_17_semi, ACCENT));
        word_sugg[i] = s;
    }

    word_kb = lv_buttonmatrix_create(scr);
    lv_buttonmatrix_set_map(word_kb, word_numbers ? num_map : kb_map);
    lv_obj_set_size(word_kb, scr_w(), landscape ? scr_h() - ROW_Y - ROW_H - 2 : 3 * 44 + 8);
    lv_obj_align(word_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    kb_style(word_kb);
    lv_obj_set_style_bg_opa(word_kb, LV_OPA_30, LV_PART_ITEMS | LV_STATE_DISABLED);
    lv_obj_set_style_text_color(word_kb, TEXT_3, LV_PART_ITEMS | LV_STATE_DISABLED);
    const int keys = word_numbers ? 11 : 27;
    lv_buttonmatrix_set_button_width(word_kb, keys - 1, 2);   // "Del" spans two keys
    for (int b = 0; b < keys; b++) lv_buttonmatrix_set_button_ctrl(word_kb, b, lv_buttonmatrix_ctrl_t(KB_CHAR));   // Del too
    lv_obj_add_event_cb(word_kb, kb_cb, LV_EVENT_VALUE_CHANGED, nullptr);
    words_refresh();
    show(scr);
}


// ---------------------------------------------------------------- written page screens
// A box over word candidate i on the photo under the top bar (amber: a gap
// where a word should be). Shared styles: a page can have 160 boxes, each a bare object.
static lv_style_t box_style, gap_style;
static lv_obj_t *word_box(lv_obj_t *scr, int i) {
    static bool styled;
    if (!styled) {
        lv_style_init(&box_style);
        lv_style_set_border_width(&box_style, 1);
        lv_style_set_border_color(&box_style, ACCENT);
        lv_style_set_bg_opa(&box_style, LV_OPA_TRANSP);
        lv_style_init(&gap_style);
        lv_style_set_border_color(&gap_style, AMBER);
        styled = true;
    }
    float xy[8], x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    page_corners(&page, cands[i].piece, xy);
    for (int k = 0; k < 4; k++) {
        x0 = fminf(x0, xy[2 * k]); x1 = fmaxf(x1, xy[2 * k]);
        y0 = fminf(y0, xy[2 * k + 1]); y1 = fmaxf(y1, xy[2 * k + 1]);
    }
    int bx = (W - PREV_VIEW_W) / 2 + int(x0 * PREV_VIEW_W / page_w) - 1;
    int by = int(y0 * PREV_VIEW_H / page_h) - 1;
    lv_obj_t *o = lv_obj_create(scr);
    lv_obj_remove_style_all(o);
    lv_obj_add_style(o, &box_style, 0);
    if (page.words[cands[i].piece].guessed) lv_obj_add_style(o, &gap_style, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(o, bx, BAR + by);
    lv_obj_set_size(o, (W - PREV_VIEW_W) / 2 + int(x1 * PREV_VIEW_W / page_w) + 2 - bx,
                   int(y1 * PREV_VIEW_H / page_h) + 2 - by);
    return o;
}

// Taking the picture on Scan seed: the frozen photo dimmed under an accent
// frame, so it reads as taken, not hung; then each word found boxed, grey
// until its sharper strip is cut, accent once it is (a gap stays amber): the
// only motion while the camera holds the screen.
static lv_obj_t *page_boxes[PAGE_MAX_WORDS];

bool ui_page_read() {
    int w, h;
    uint8_t *g = platform_camera_still(&w, &h, &page_room);
    if (!g) { scan_status("No picture yet", "Hold still and try again", AMBER); return false; }
    // The camera stays on for the sharper bands, and this screen stays up with the
    // preview frozen until Words found: about a second, the user holding still.
    if (scan_timer) { lv_timer_delete(scan_timer); scan_timer = nullptr; }
    qrscan_free();   // the QR scanner's buffers: the sharp picture and the reader need the RAM
    qr_w = qr_h = 0;
    page_still = g; page_w = w; page_h = h;
    ncands = 0;
    read_i = 0;
    lv_obj_t *taken = lv_obj_create(lv_obj_get_screen(preview_img));   // Scan seed, even mid fade-in
    lv_obj_remove_style_all(taken);
    lv_obj_remove_flag(taken, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(taken, (W - PREV_VIEW_W) / 2, BAR);
    lv_obj_set_size(taken, PREV_VIEW_W, PREV_VIEW_H);
    lv_obj_set_style_bg_color(taken, BG, 0);
    lv_obj_set_style_bg_opa(taken, LV_OPA_40, 0);
    lv_obj_set_style_border_color(taken, ACCENT, 0);
    lv_obj_set_style_border_width(taken, 2, 0);
    scan_status("Hold still", "Taking the picture" "\xE2\x80\xA6", TEXT);
    lv_refr_now(nullptr);   // before the first slow step, or the tap seems to do nothing
    page_step = PAGE_FIND;   // finding the words is the timer's first step, not this tap's:
                             // slow work inside a tap leaves LVGL waiting for a release, and it ate the next tap
    if (page_timer) lv_timer_delete(page_timer);
    page_timer = lv_timer_create(page_tick, 10, nullptr);
    return true;
}

// The words on the page, as candidates to read. False if there are none.
static bool page_find_words() {
    page_empty_detail[0] = 0;
    if (page_find_legacy(preview_buf, PREV_W, PREV_H, &page)) {
        // Rows the page reader only guessed (a gap in a column) count only if
        // words are missing: a complete page gets no extra "?" rows.
        // Unsure pieces (often strays) are read but not counted.
        int found = 0;
        for (int i = 0; i < page.n; i++) {
            found += !page.words[i].guessed && !page.words[i].unsure;
        }
        if (found > PAGE_CROWDED) {
            // Report the exact production detector result on the retake tip.
            // This distinguishes a genuinely crowded layout from a native/board
            // image-path mismatch without changing the acceptance threshold.
            snprintf(seed_crowded_detail, sizeof(seed_crowded_detail),
                     "More light %d/%d %s", found, page.n,
                     page_averaged ? "averaged" : "single frame");
            page_crowded = true;
            return false;
        }
        // nothing typed yet: 12 or 24 words, from how many are on the page
        // (strays and a few unfound words either way)
        if (!word_n) new_words = found > 16 ? 24 : 12;
        for (int i = 0; i < page.n && ncands < PAGE_MAX_WORDS; i++)
            if (!page.words[i].guessed || word_n + found < new_words) {
                int y0, y1;
                page_strip_rows(&page, i, CAM_ZOOM, PAGE_SHIFT * CAM_ZOOM, &y0, &y1);   // room to look for where it moved
                cands[ncands++] = {-1, false, false, uint8_t(i), int16_t(y0), int16_t(y1)};
            }
    } else {
        snprintf(page_empty_detail, sizeof(page_empty_detail), "No word regions found");
    }
    if (!ncands && !page_crowded && !page_empty_detail[0]) {
        int found = 0;
        for (int i = 0; i < page.n; i++) found += !page.words[i].guessed && !page.words[i].unsure;
        snprintf(page_empty_detail, sizeof(page_empty_detail), "0 boxes: %d/%d", found, page.n);
    }
    return ncands > 0;
}

// The band: as many rows as the tallest word needs, or more (fewer pictures),
// as far as RAM allows; a word taller than that is cut from what the band has.
static bool page_band_alloc() {
    int zw = page_w * CAM_ZOOM, zh = page_h * CAM_ZOOM, need = 1;
    for (int i = 0; i < ncands; i++) need = cands[i].y1 - cands[i].y0 > need ? cands[i].y1 - cands[i].y0 : need;
    band_rows = 96 * 1024 / zw > need ? 96 * 1024 / zw : need;
    if (band_rows > zh) band_rows = zh;
    for (; band_rows >= 16 && !(band_buf = (uint8_t *)malloc((size_t)band_rows * zw)); band_rows /= 2) {}
    return band_buf != nullptr;
}

// A strip, cut into page_strip_buf, into the store (the still's memory: the
// still itself isn't needed once the words are found).
static void page_store(int piece, int sw) {
    size_t n = (size_t)WR_H * sw;
    if (store_used + n > page_room) { stored[piece] = {0, 0, 0}; return; }
    stored[piece] = {uint32_t(store_used), uint8_t(sw), page_strip_buf[WR_W - 1]};
    for (int y = 0; y < WR_H; y++) memcpy(page_still + store_used + y * sw, page_strip_buf + y * WR_W, sw);
    store_used += n;
}

static void page_restore(int piece) {
    const StoredStrip &st = stored[piece];
    for (int y = 0; y < WR_H; y++) {
        memcpy(page_strip_buf + y * WR_W, page_still + st.off + y * st.sw, st.sw);
        memset(page_strip_buf + y * WR_W + st.sw, st.sw ? st.med : 230, WR_W - st.sw);
    }
}


#ifdef HALLER_READER
static void page_reading_back_cb(lv_event_t *);
// ---- Haller-2 lite (haller/README.md): the whole page read from one picture,
// in the memory the signer doesn't use while it reads (haller_glue.h): the
// camera's frame (the still), one block of the heap and the preview buffer.
// The words then go to the same list as the word reader's, to be checked
// against the backup; Haller never skips that. The picture is the camera's
// JPEG, kept in the UR decoder's memory and decoded a band of rows at a time
// as the reading asks for them, or the whole picture where the platform has no
// JPEG. Where it has neither (the board, for now), the signer's own reader
// reads the page.
static bool hl_active;          // the page is Haller's: reading, or its words on Check words
static const char *hl_msg, *hl_sub;   // no words to check: why, on "Not read"
static const char *hl_last_stage;      // no seed data: last stage before failure
static char hl_memory_detail[160];
static haller_status hl_status;
static haller_line hl_fp;
static char hl_fp_text[9];
static int hl_count;
static int16_t hl_words[HALLER_MAX_WORDS];   // the words read, for "Verified" while the list is unchanged
static uint32_t hl_doubtful;   // bit k: Haller was not sure of word k (shown amber until changed)
static uint32_t hl_read_ms;
static unsigned hl_band_rows, hl_memo_kib;
// Aggregate timings only: no words, fingerprints or image data are logged on the board.
static uint32_t hl_phase_ms[3], hl_phase_tick, hl_jpeg_ms;
#ifdef HALLER_LAYER_PROFILE
static uint32_t hl_detector_us[2][15];
#endif
static uint32_t haller_now_ms() {
#ifdef SIM_X11
    return (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
#else
    return lv_tick_get();
#endif
}
static unsigned hl_phase;
static int hl_progress_percent, hl_progress_word;
static lv_obj_t *hl_bar, *hl_stage, *hl_detail;
// The picture the reading takes: the camera's JPEG re-encoded as a gray JPEG
// with a restart marker per row of blocks (src/haller/jpeg_regray.c), in the
// UR decoder's memory (≈ 41 KB): a seed is scanned with no seed loaded, so no
// animated QR is in progress and no signed PSBT is kept there. Quality 90 reads
// as well as the raw picture; 80 when 90 doesn't fit (a page with much
// detail). Wiped when the reading ends.
static uint8_t *const hl_jpeg = reinterpret_cast<uint8_t *>(&scan_buffers);
static size_t hl_jpeg_n;
static int hl_jpeg_q;
#ifdef SIM_X11
static jpeg_regray_use hl_regray;   // what the re-encode used, for the reports
#define HL_REGRAY_USE (&hl_regray)
#else
#define HL_REGRAY_USE nullptr
#endif

static void haller_flow_wipe() {
    if (hl_jpeg_n) ur_decoder_reset(&ur_dec);
    hl_jpeg_n = 0;
    hl_active = false;
    hl_msg = hl_sub = nullptr;
    hl_status = HALLER_NOT_FOUND;
    hl_fp = HALLER_LINE_ABSENT;
    hl_count = 0;
    hl_doubtful = 0;
    hl_read_ms = hl_band_rows = hl_jpeg_ms = hl_memo_kib = 0;
    memset(hl_phase_ms, 0, sizeof(hl_phase_ms));
#ifdef HALLER_LAYER_PROFILE
    memset(hl_detector_us, 0, sizeof(hl_detector_us));
#endif
    secure_zero(hl_fp_text, sizeof(hl_fp_text));
    secure_zero(hl_words, sizeof(hl_words));
    hl_bar = hl_stage = hl_detail = nullptr;
}

// A word Haller was not sure of, still as it read it.
static bool haller_doubtful(int i) {
    return hl_active && !slots[i].typed && slots[i].piece >= 0 && slots[i].piece < HALLER_MAX_WORDS &&
           ((hl_doubtful >> slots[i].piece) & 1) && slots[i].word == hl_words[slots[i].piece];
}

// Verified: the fingerprint written on the page is the words' own, and the
// list is still exactly the words read.
static bool haller_verified() {
    if (!hl_active || hl_status != HALLER_VERIFIED || nslots != hl_count) return false;
    for (int i = 0; i < nslots; i++)
        if (slots[i].word != hl_words[i]) return false;
    return true;
}

static const char *haller_stage_text(haller_stage s) {
    switch (s) {
        case HALLER_STAGE_LOAD:
        case HALLER_STAGE_FIND: return "Finding the words";
        case HALLER_STAGE_CLOSER: return "Looking closer";
        case HALLER_STAGE_LINES: return "Finding the lines";
        case HALLER_STAGE_NUMBERS: return "Reading the numbers";
        case HALLER_STAGE_ORDER: return "Putting the words in order";
        case HALLER_STAGE_WORDS: return "Reading the words";
        case HALLER_STAGE_REREAD: return "Reading again";
        case HALLER_STAGE_FINGERPRINT: return "Checking the fingerprint";
        case HALLER_STAGE_CODE: return "Checking the Word Check Code";
    }
    return "";
}

// Called by the engine during the reading (at most every 0.1 s, and at each
// stage): the bar and the stage, drawn at once (the reading holds the timer).
static void haller_profile_tick(unsigned phase) {
    const uint32_t now = haller_now_ms();
    hl_phase_ms[hl_phase] += now - hl_phase_tick;
    hl_phase_tick = now;
    hl_phase = phase;
}
static int haller_timed_rows(void *user, int y0, int y1, uint8_t *out) {
    const uint32_t started = haller_now_ms();
    const int rc = jpeg_rows_read(user, y0, y1, out);
    hl_jpeg_ms += haller_now_ms() - started;
    return rc;
}
static void haller_progress_cb(const haller_progress *p, void *) {
    const unsigned phase = p->stage == HALLER_STAGE_FINGERPRINT || p->stage == HALLER_STAGE_CODE ? 2
                         : p->stage == HALLER_STAGE_WORDS || p->stage == HALLER_STAGE_REREAD ? 1 : 0;
    haller_profile_tick(phase);
    const char *stage = haller_stage_text(p->stage);
    const bool stage_changed = hl_last_stage != stage;
    hl_last_stage = stage;
    const int percent = int(p->fraction * 100);
    const int word = p->stage == HALLER_STAGE_WORDS ? p->word : -1;
    if (!hl_bar) {
        // Avoid redundant SPI transfers (especially repeated 0% track clears).
        if (percent != hl_progress_percent) platform_haller_wait_progress((unsigned)percent);
    } else {
        // Refresh only when something on the LCD actually changed.
        if (percent != hl_progress_percent) lv_bar_set_value(hl_bar, percent, LV_ANIM_OFF);
        if (stage_changed) lv_label_set_text(hl_stage, stage);
        if (word != hl_progress_word) {
            if (word >= 0) lv_label_set_text_fmt(hl_detail, "Word %d", word + 1);
            else lv_label_set_text(hl_detail, "");
        }
        if (percent != hl_progress_percent || stage_changed || word != hl_progress_word) lv_refr_now(nullptr);
        platform_haller_progress(p);
    }
    hl_progress_percent = percent;
    hl_progress_word = word;
}

static void build_haller_scene(lv_obj_t *scr) {
    lv_obj_align(caption(scr, "READING"), LV_ALIGN_TOP_LEFT, M, BAR + 10);
    lv_obj_t *fish = lv_image_create(scr);
    lv_image_set_src(fish, &goldfish_reading);
    lv_obj_set_pos(fish, W - M - goldfish_reading.header.w, BAR + (79 - goldfish_reading.header.h) / 2);
    // under the fish: the stage, a bar, the word being read
    hl_stage = text(scr, "Finding the words", &inter_17_semi, TEXT, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_width(hl_stage, CW);
    lv_label_set_long_mode(hl_stage, LV_LABEL_LONG_DOT);
    lv_obj_align(hl_stage, LV_ALIGN_TOP_LEFT, M, BAR + 88);
    hl_bar = lv_bar_create(scr);
    lv_obj_set_size(hl_bar, CW, 6);
    lv_bar_set_range(hl_bar, 0, 100);
    lv_obj_set_style_bg_color(hl_bar, SURFACE_2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(hl_bar, ACCENT, LV_PART_INDICATOR);
    lv_obj_align(hl_bar, LV_ALIGN_TOP_MID, 0, BAR + 118);
    hl_detail = text(scr, "", &inter_13, TEXT_3, LV_TEXT_ALIGN_LEFT);
    lv_obj_align(hl_detail, LV_ALIGN_TOP_LEFT, M, BAR + 132);
    lv_obj_t *note = text(scr, "The whole page is read at once.\nYou check every word next.", &inter_13, TEXT_2,
                          LV_TEXT_ALIGN_CENTER);
    lv_obj_set_width(note, CW);
    lv_obj_align(note, LV_ALIGN_TOP_MID, 0, BAR + 170);
}

// The still was just taken: Haller reads the page if the platform has its
// picture. False: the signer's own reader goes on.
static bool haller_page_start() {
    if (!page_still || page_w <= 0 || page_h <= 0) return false;
    ur_decoder_reset(&ur_dec);
    hl_jpeg_n = 0;
    const int zw = page_w * CAM_ZOOM, zh = page_h * CAM_ZOOM;
    constexpr int rows_per_band = 32;   // four JPEG MCU rows; 15,360 bytes at 480 px
    const size_t band_n = (size_t)rows_per_band * zw;
    uint8_t *band = (uint8_t *)lv_malloc(band_n);
    jpeg_gray_enc *enc = (jpeg_gray_enc *)lv_malloc(sizeof(jpeg_gray_enc));
    if (!band || !enc) { if (band) lv_free(band); if (enc) lv_free(enc); return false; }
    bool camera_ok = true;
    const int qualities[] = {90, 80};
    for (int q : qualities) {
        secure_zero(enc, sizeof(*enc));
        jpeg_gray_begin(enc, zw, zh, q, hl_jpeg, sizeof(ur_dec));
        camera_ok = true;
        for (int y0 = 0; y0 < zh; y0 += rows_per_band) {
            const int rows = zh - y0 < rows_per_band ? zh - y0 : rows_per_band;
            if (!platform_camera_band(y0, rows, band)) { camera_ok = false; break; }
            for (int y = 0; y < rows; y += 8) {
                const int n = rows - y < 8 ? rows - y : 8;
                jpeg_gray_rows(enc, band + (size_t)y * zw, zw, n);
            }
        }
        if (camera_ok) hl_jpeg_n = jpeg_gray_end(enc);
        secure_zero(enc, sizeof(*enc));
        if (hl_jpeg_n) { hl_jpeg_q = q; break; }
        ur_decoder_reset(&ur_dec);
        if (!camera_ok) break;
    }
    secure_zero(band, band_n);
    lv_free(enc);
    lv_free(band);
    platform_camera_stop();   // the still remains held; only the high-resolution capture stops
    if (!hl_jpeg_n) { ur_decoder_reset(&ur_dec); return false; }
    hl_active = true;
    page_step = PAGE_HALLER;
    if (page_timer) { lv_timer_delete(page_timer); page_timer = nullptr; }
    ui_goto(UI_PAGE_READING);
    return true;
}

// A word's picture for Check words: cut from the picture into the still's
// memory (the strips' store), as wide as the word for its height. From the
// JPEG, its rows are decoded into preview_buf first (free until the list).
static void haller_store_word(const HallerPicture &pic, const haller_result *r, int k) {
    const haller_point *o = r->words[k].outline;
    float a = hypotf(o[1].x - o[0].x, o[1].y - o[0].y), b = hypotf(o[2].x - o[1].x, o[2].y - o[1].y);
    int sw = b > 0 ? int(WR_H * a / b + 0.5f) : WR_W;
    sw = sw < 16 ? 16 : sw > WR_W ? WR_W : sw;
    memset(page_strip_buf, r->words[k].paper, sizeof(page_strip_buf));
    const size_t n = (size_t)WR_H * sw;
    // Keep the temporary strip at the end of the camera buffer, disjoint
    // from the strips already stored at its start.
    if (store_used + n <= page_room - n &&
        haller_page_word_image(pic, r, k, page_still + page_room - n, sw, WR_H,
                               {preview_buf, sizeof(preview_buf)})) {
        for (int y = 0; y < WR_H; y++) memcpy(page_strip_buf + y * WR_W, page_still + page_room - n + y * sw, sw);
        page_store(k, sw);
    } else {
        stored[k] = {0, 0, 0};
    }
    secure_zero(page_strip_buf, sizeof(page_strip_buf));
}

static void haller_fail(const char *msg, const char *sub) {
    hl_msg = msg;
    hl_sub = sub;
    ncands = 0;
    ui_goto(UI_PAGE_FOUND);
}

// The reading, in one tick: it holds the screen (about 11 to 15 s on the board,
// estimated), the bar drawn by its progress.
static void haller_page_tick() {
    lv_timer_delete(page_timer);
    page_timer = nullptr;
    // Neither the QR scanner nor the legacy word reader is needed now.
    // Release their heap even if the latter did not borrow preview_buf.
    qrscan_free();
    word_reader_free();
    hl_last_stage = nullptr;
    const uint32_t read_started = haller_now_ms();
    hl_read_ms = hl_band_rows = hl_jpeg_ms = hl_memo_kib = 0;
    memset(hl_phase_ms, 0, sizeof(hl_phase_ms));
#ifdef HALLER_LAYER_PROFILE
    memset(hl_detector_us, 0, sizeof(hl_detector_us));
#endif
    hl_progress_percent = hl_progress_word = -1;
    // Reserve the largest block first. If the general heap cannot give us
    // one contiguous 75 KiB block, switch pools: the three much smaller
    // JPEG/result allocations go to the general heap, and the scratch block
    // comes from the now mostly empty LVGL pool. Both paths have the same
    // recognizer/search capacity; only the row cache and live progress differ.
    constexpr size_t scratch_n = HALLER_SCRATCH_BYTES + 15;
    void *scratch_raw = nullptr;
#ifdef SIM_X11
    if (!getenv("SIM_HALLER_UI_SCRATCH"))
#endif
        scratch_raw = malloc(scratch_n);
    const bool ui_scratch = !scratch_raw;
    auto alloc_aux = [ui_scratch](size_t n) -> void * { return ui_scratch ? malloc(n) : lv_malloc(n); };
    auto free_aux = [ui_scratch](void *p) { if (ui_scratch) free(p); else lv_free(p); };

    HallerPicture pic = {};
    jpeg_rows *jr = hl_jpeg_n ? (jpeg_rows *)alloc_aux(sizeof(jpeg_rows)) : nullptr;
    if (jr && jpeg_rows_open(jr, hl_jpeg, hl_jpeg_n) == 0) {
        pic.rows = haller_timed_rows;
        pic.rows_user = jr;
        pic.w = jr->width, pic.h = jr->height;
    } // haller_page_start only enters this step after the band JPEG was created.
    // Only bytes [0, hl_jpeg_n) of the contiguous scan buffers are live.
    // The rest of the UR decoder, plus the preview, motion reference and
    // strip scratch, are unused until the engine returns. Start at the next
    // aligned byte AFTER the JPEG and keep the model/context at the far end.
    // The engine cache is lossless; enlarging it avoids rerunning inference.
    const size_t small_n = haller_small_bytes();  // already a multiple of 16
    constexpr size_t preview_n = sizeof(preview_buf) & ~(size_t)15;
    static_assert(preview_n > MEMO_FLOOR, "Haller preview must hold its memo floor");
    size_t loan_start = (hl_jpeg_n + 15) & ~(size_t)15;
    size_t loan_end = sizeof(scan_buffers) & ~(size_t)15;
#ifdef SIM_X11
    if (getenv("SIM_HALLER_PREVIEW_MEMO")) {
        // Exact baseline for the differential test, not used on the signer.
        loan_start = offsetof(ScanBuffers, preview);
        loan_end = loan_start + preview_n;
    }
#endif
    const size_t loan_n = hl_jpeg_n && hl_jpeg_n <= sizeof(ur_dec) &&
                          loan_start >= hl_jpeg_n && loan_start <= loan_end ? loan_end - loan_start : 0;
    const size_t memo_n = small_n && loan_n >= MEMO_FLOOR && small_n <= loan_n - MEMO_FLOOR
                          ? loan_n - small_n : 0;
    uint8_t *memo = memo_n ? hl_jpeg + loan_start : nullptr;
    void *small = memo_n ? memo + memo_n : nullptr;
    hl_memo_kib = (unsigned)(memo_n / 1024);
    haller_result *r = (haller_result *)alloc_aux(sizeof(haller_result));
    if (r) memset(r, 0, sizeof(*r));
    if (pic.rows) {
#ifdef SIM_X11
        // Test-only fixed row-cache size for the memory/latency sweep.
        const char *band_rows_env = getenv("SIM_HALLER_BAND_ROWS");
        if (band_rows_env && *band_rows_env) {
            char *end;
            const long rows = strtol(band_rows_env, &end, 10);
            if (!*end && rows >= 16 && rows <= 96) {
                pic.band.n = (size_t)rows * pic.w;
                pic.band.p = (uint8_t *)alloc_aux(pic.band.n);
            }
        }
#endif
        if (ui_scratch && r && !pic.band.p) {
            // The scratch block is in LVGL, so use otherwise idle C heap for
            // a much bigger row cache. Hold 16 KiB aside until selection is
            // done for libwally/fingerprint work, then return it. The old
            // 16-row path remains available even if the heap is fragmented.
            void *volatile reserve = nullptr;
#ifdef SIM_X11
            if (!getenv("SIM_HALLER_MIN_BAND"))
#endif
                reserve = malloc(16 * 1024);
            if (reserve) {
                // A 32-row cache matches the 96-row latency on the tested pages,
                // while returning 30 KiB to the LVGL pool.
                pic.band.n = (size_t)32 * pic.w;
                pic.band.p = (uint8_t *)alloc_aux(pic.band.n);
                free(reserve);
            }
        }
        if (!pic.band.p) {
            pic.band.n = (size_t)(ui_scratch ? 16 : HALLER_BAND_ROWS) * pic.w;
            pic.band.p = (uint8_t *)alloc_aux(pic.band.n);
        }
        if (pic.band.p) hl_band_rows = (unsigned)(pic.band.n / (size_t)pic.w);
    }
    if (ui_scratch && pic.rows && pic.band.p && r && small) {
        // Reclaim the progress widgets and draw one static message before
        // borrowing the large LVGL block. No LVGL operations while Haller
        // holds it: the progress callback still records the last stage, but
        // returns before changing any labels or refreshing the display.
        lv_obj_t *scr = lv_screen_active();
        hl_bar = hl_stage = hl_detail = nullptr;
        lv_obj_clean(scr);
        lv_obj_t *wait = text(scr, "Reading words...\nPlease wait", &inter_17_semi, TEXT, LV_TEXT_ALIGN_CENTER);
        lv_obj_set_width(wait, CW);
        lv_obj_center(wait);
        lv_refr_now(nullptr);
        platform_haller_wait_progress(0);
        hl_progress_percent = 0;
        scratch_raw = lv_malloc(scratch_n);
    }
    HallerUse use = {};
    size_t search_room = page_room;
#ifdef SIM_X11
    // Exercise the real engine's memory failure path in the end-to-end test.
    if (getenv("SIM_HALLER_SMALL_SEARCH") && search_room > 1024) search_room = 1024;
    lv_mem_monitor_t pool;   // the LVGL pool left during the reading, for the reports
    lv_mem_monitor(&pool);
    const uint32_t jpeg_guard = hl_jpeg_n ? ur_checksum(hl_jpeg, hl_jpeg_n) : 0;
#endif
    hl_phase = 0;
    hl_phase_tick = haller_now_ms();
    int err = !jr ? HALLER_ERR_MEMORY
              : !pic.rows ? HALLER_ERR_ARGUMENT
              : !small || !r || !pic.band.p || !scratch_raw ? HALLER_ERR_MEMORY
              : haller_page_read(pic, small, {memo, memo_n}, {page_still, search_room},
                                 {(uint8_t *)scratch_raw, scratch_n}, haller_progress_cb, nullptr, r, &use);
    haller_profile_tick(hl_phase);
#ifdef HALLER_LAYER_PROFILE
    memcpy(hl_detector_us, use.detector_us, sizeof(hl_detector_us));
#endif
    // Return the scratch block before constructing any review/error UI.
    const bool scratch_available = scratch_raw != nullptr;
    if (scratch_raw) {
        secure_zero(scratch_raw, scratch_n);
        if (ui_scratch) lv_free(scratch_raw); else free(scratch_raw);
        scratch_raw = nullptr;
    }
    hl_bar = hl_stage = hl_detail = nullptr;
#ifdef SIM_X11
    if (err != HALLER_ERR_ARGUMENT) {   // for the reports: what the reading used of each block, and its result
        uint32_t hash = 2166136261u;
        for (size_t j = 0; r && j < sizeof(*r); j++) hash = (hash ^ ((const uint8_t *)r)[j]) * 16777619u;
        fprintf(stderr, "haller: error %d status %d words %d fingerprint %d '%s' code %d result %08x read %u memo %zu/%zu "
                "scratch %zu/%zu search %zu/%zu model/context %zu parallel jobs %u reader runs %u columns %u\n",
                err, err == HALLER_OK ? (int)r->status : -1, err == HALLER_OK ? r->count : 0,
                err == HALLER_OK ? (int)r->fingerprint : -1, err == HALLER_OK ? r->fingerprint_text : "",
                err == HALLER_OK ? (int)r->check_code : -1, hash, (unsigned)(haller_now_ms() - read_started), use.memo, use.memo_n, use.scratch, use.scratch_n,
                use.search, use.search_n, small_n, use.parallel_jobs, use.reader_runs, use.reader_columns);
        fprintf(stderr, "haller: picture %s %dx%d jpeg %zu q%d band %zu rows decoded %ld; scratch %s; LVGL pool free %zu, largest %zu\n",
                pic.rows ? "jpeg" : "whole", pic.w, pic.h, pic.rows ? hl_jpeg_n : (size_t)0, hl_jpeg_q, pic.band.n,
                jr ? jr->decoded_rows : 0L, ui_scratch ? "UI" : "heap",
                (size_t)pool.free_size, (size_t)pool.free_biggest_size);
        fprintf(stderr, "haller: JPEG preserved %d; profile milliseconds find/layout %u words %u verify %u JPEG %u (overlap)\n",
                !hl_jpeg_n || jpeg_guard == ur_checksum(hl_jpeg, hl_jpeg_n),
                (unsigned)hl_phase_ms[0], (unsigned)hl_phase_ms[1], (unsigned)hl_phase_ms[2], (unsigned)hl_jpeg_ms);
    }
#endif
    store_used = 0;
    secure_zero(stored, sizeof(stored));
    // what follows from the reading, decided before its memory goes back to LVGL (the next screen needs it)
    const char *msg = nullptr, *sub = nullptr;
    if (err == HALLER_OK && r->status != HALLER_NOT_FOUND && (r->count == 12 || r->count == 24)) {
        hl_status = r->status;
        hl_fp = r->fingerprint;
        memcpy(hl_fp_text, r->fingerprint_text, sizeof(hl_fp_text));
        hl_count = r->count;
        new_words = r->count;
        nslots = 0;
        page_review_y = 0;
        for (int k = 0; k < r->count; k++) {
            const haller_word &w = r->words[k];
            hl_words[k] = int16_t(w.word);
            haller_store_word(pic, r, k);
            // every word goes on the list; a doubtful one is shown amber, to compare first
            slots[nslots++] = {int16_t(w.word), int16_t(k), false};
            if (w.doubtful) hl_doubtful |= 1u << k;
        }
        secure_zero(word_idx, sizeof(word_idx));
        word_n = 0;
    } else if (err == HALLER_ERR_MEMORY) {
        msg = "This page needs more memory than this device has";
        // Show the last phase and non-secret counts, not the scanned words.
        // Buffer usage is an estimate from the bytes written before wiping.
        const char *step = !jr ? "JPEG decoder allocation"
                           : !small ? "model/context reserve"
                           : !r ? "result allocation"
                           : !pic.band.p ? "JPEG band allocation"
                           : !scratch_available ? "both scratch pools exhausted"
                           : hl_last_stage ? hl_last_stage
                           : use.memory_step ? use.memory_step : "reading setup";
        if (hl_last_stage) {
            snprintf(hl_memory_detail, sizeof(hl_memory_detail),
                     "Memory: %s\nWritten/available KiB (est.)\nSearch %u/%u, work %u/%u\nCache %u/%u\nRetake or type the words.",
                     step, (unsigned)((use.search + 1023) / 1024), (unsigned)(use.search_n / 1024),
                     (unsigned)((use.scratch + 1023) / 1024), (unsigned)((use.scratch_n + 1023) / 1024),
                     (unsigned)((use.memo + 1023) / 1024), (unsigned)((use.memo_n + 1023) / 1024));
        } else if (!small) {
            snprintf(hl_memory_detail, sizeof(hl_memory_detail),
                     "Memory: %s\nNeed %u bytes; reserve %u\nRetake or type the words.",
                     step, (unsigned)small_n, (unsigned)(loan_n >= MEMO_FLOOR ? loan_n - MEMO_FLOOR : 0));
        } else {
            lv_mem_monitor_t pool;
            lv_mem_monitor(&pool);
            // Measure the biggest remaining general-heap allocation too;
            // a failed 75,008-byte request can mean fragmentation, not low total RAM.
            unsigned lo = 0, hi = 96;
            while (lo < hi) {
                const unsigned kb = (lo + hi + 1) / 2;
                void *volatile probe = malloc((size_t)kb * 1024);
                if (probe) { free(probe); lo = kb; }
                else hi = kb - 1;
            }
            snprintf(hl_memory_detail, sizeof(hl_memory_detail),
                     "Memory: %s\nHeap block ~%u KiB\nUI free %u, largest %u B\nRetake or type the words.",
                     step, lo, (unsigned)pool.free_size, (unsigned)pool.free_biggest_size);
        }
        sub = hl_memory_detail;
    } else if (err == HALLER_OK && r->status != HALLER_NOT_FOUND) {
        msg = "Goldfish takes 12 or 24 words";
        sub = "Type the words";
    } else if (err == HALLER_OK) {
        const bool cut = r->failure == HALLER_FAILURE_WORDS_CUT_OFF || r->failure == HALLER_FAILURE_CARD_CUT_OFF;
        const bool small_words = r->failure == HALLER_FAILURE_TOO_SMALL;
        msg = cut ? "Some words are cut off" : small_words ? "The words are too small" : "No seed found on the page";
        sub = cut ? "Move back a little, or type the words" : small_words ? "Move closer, or type the words"
                                                                         : "Retake, or type the words";
    } else {
        msg = "The page could not be read";
        sub = "Retake, or type the words";
    }
    if (r) { secure_zero(r, sizeof(*r)); free_aux(r); }
    if (pic.band.p) { secure_zero(pic.band.p, pic.band.n); free_aux(pic.band.p); }
    if (jr) { secure_zero(jr, sizeof(*jr)); free_aux(jr); }
    // All result crops have now been stored. Wipe the JPEG, the expanded
    // memo, metadata, padding and temporary picture buffers, even on error.
    secure_zero(&scan_buffers, sizeof(scan_buffers));
    hl_jpeg_n = 0;
    hl_read_ms = haller_now_ms() - read_started;
    if (msg) haller_fail(msg, sub);
    else ui_goto(UI_PAGE_REVIEW);
}

static void haller_type_cb(lv_event_t *) { ui_seed_entry(UI_ENTER_WORDS, hl_count == 24 ? 24 : 12); }
#endif


// One band: from the highest word not cut yet down, every word that fits is
// cut from it. False if the camera gave no picture. In dim light the still is
// the mean of several frames and a band would be one frame's noise: the band
// is the still (its copy in preview_buf) at CAM_ZOOM times the size instead.
static bool page_band() {
    int start = -1;
    for (int i = 0; i < ncands; i++)
        if (!cands[i].cut && (start < 0 || cands[i].y0 < start)) start = cands[i].y0;
    int zw = page_w * CAM_ZOOM, zh = page_h * CAM_ZOOM, b0 = start + band_rows > zh ? zh - band_rows : start;
    if (page_averaged) {
        for (int y = 0; y < band_rows; y++)
            for (int x = 0; x < zw; x++)
                band_buf[y * zw + x] = preview_buf[((b0 + y) * PREV_H / zh) * PREV_W + x * PREV_W / zw];
    } else if (!platform_camera_band(b0, band_rows, band_buf)) return false;
    for (int i = 0; i < ncands; i++) {
        PageCand &c = cands[i];
        if (c.cut || !(c.y0 == start || (c.y0 >= b0 && c.y1 <= b0 + band_rows))) continue;
        // where the word is in this later, sharper frame: matched against the
        // photo as shown (preview_buf, a copy of the still: the still's memory
        // is filling up with strips)
        int dx, dy;
        page_band_shift(preview_buf, PREV_W, PREV_H, band_buf, b0, band_rows, CAM_ZOOM, &page, c.piece, &dx, &dy);
        // the letters the photo missed: the box (here and on Words found) grows to them
        // On a tilted page the grown end can leave the band (its rows were picked
        // for the box as found): then the box stays as it was.
        auto outside = [&]() {
            int r0, r1;
            page_strip_rows(&page, c.piece, CAM_ZOOM, 0, &r0, &r1);
            return (b0 > r0 + dy ? b0 - r0 - dy : 0) + (r1 + dy > b0 + band_rows ? r1 + dy - b0 - band_rows : 0);
        };
        PageWord was = page.words[c.piece];
        int out = outside();
        page_band_refine(band_buf, b0, band_rows, CAM_ZOOM, dx, dy, &page, c.piece);
        if (outside() > out) page.words[c.piece] = was;
        lv_obj_delete(page_boxes[i]);
        page_boxes[i] = word_box(lv_obj_get_screen(preview_img), i);
        page_store(c.piece, page_strip_band(band_buf, b0, band_rows, CAM_ZOOM, dx, dy, &page, c.piece, page_strip_buf));
        c.cut = true;
        if (!page.words[c.piece].guessed) lv_obj_set_style_border_color(page_boxes[i], ACCENT, 0);
    }
    return true;
}



// ---- the reading scene: the strip the word reader gets, the fish above
// it, and the words read line up below as they come. No animation: a read
// holds the screen for about a second on the board, so it couldn't run.
constexpr int ST_H = (WR_H * CW + WR_W - 1) / WR_W;      // the strip, scaled to fill a CW-wide pill
constexpr int LIST_ROWS = 3;                             // the last words read, as rows
static int st_y;                                         // st_y: under the fish
static lv_obj_t *page_strip_img, *page_count, *page_of;
static bool page_cut;   // the current word's strip is cut and shown, not read yet

// One word read, added to the list as a row like those on Check words
// (page_row and page_row_draw_cb): number, word (or "?"), and a check or a
// warning. Only the last LIST_ROWS stay: a page can have many stray pieces.
static lv_obj_t *page_box;
static void page_list_add(int n, bool ok, int word) {
    int rows = lv_obj_get_child_count(page_box);
    if (rows) {   // the card's divider, under every row but the last
        lv_obj_t *prev = lv_obj_get_child(page_box, -1);
        lv_obj_set_style_border_side(prev, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(prev, 1, 0);
        lv_obj_set_style_border_color(prev, BORDER, 0);
    }
    if (rows == LIST_ROWS) { lv_obj_delete(lv_obj_get_child(page_box, 0)); rows--; }
    for (int i = 0; i < rows; i++) lv_obj_set_y(lv_obj_get_child(page_box, i), i * 36);
    lv_obj_t *l = text(page_box, ok ? seed_word(word) : "?", &mono_22, ok ? TEXT : AMBER, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_size(l, CW - 2, 36);
    lv_obj_set_pos(l, 0, rows * 36);
    lv_obj_set_style_pad_left(l, 46, 0);
    lv_obj_set_style_pad_top(l, 5, 0);
    // placed from the row's corner, as page_row_draw_cb draws them (children start inside the padding)
    lv_obj_t *num = text(l, "", &inter_13, TEXT_3, LV_TEXT_ALIGN_RIGHT);
    lv_label_set_text_fmt(num, "%d", n);
    lv_obj_set_width(num, 26);
    lv_obj_set_pos(num, 4 - 46, 11 - 5);
    lv_obj_t *mark = text(l, ok ? ICON_CHECK : ICON_WARNING, &inter_13, ok ? GREEN : AMBER, LV_TEXT_ALIGN_RIGHT);
    lv_obj_set_width(mark, 40 - CARD_PX);
    lv_obj_set_pos(mark, CW - 2 - 40 - 46, 11 - 5);
    lv_obj_set_height(page_box, (rows + 1) * 36 + 2);
    lv_obj_remove_flag(page_box, LV_OBJ_FLAG_HIDDEN);
}

static void build_page_scene(lv_obj_t *scr) {
    // where it is: "Word 7 of 24", left of the fish
    lv_obj_align(caption(scr, "READING"), LV_ALIGN_TOP_LEFT, M, BAR + 10);
    page_count = text(scr, "", &rethink_32, TEXT, LV_TEXT_ALIGN_LEFT);
    lv_obj_align(page_count, LV_ALIGN_TOP_LEFT, M, BAR + 28);
    page_of = text(scr, "", &inter_13, TEXT_3, LV_TEXT_ALIGN_LEFT);
    lv_obj_align(page_of, LV_ALIGN_TOP_LEFT, M, BAR + 64);

    // The fish sits right of the count, centred in a 79px band so the strip
    // below starts where it always has.
    lv_obj_t *fish = lv_image_create(scr);
    lv_image_set_src(fish, &goldfish_reading);
    lv_obj_set_pos(fish, W - M - goldfish_reading.header.w, BAR + (79 - goldfish_reading.header.h) / 2);
    st_y = BAR + 79 + 8;

    // the strip the word reader gets
    lv_obj_t *frame = lv_obj_create(scr);
    lv_obj_remove_style_all(frame);
    lv_obj_set_size(frame, CW, ST_H);
    lv_obj_align(frame, LV_ALIGN_TOP_MID, 0, st_y);
    lv_obj_set_style_radius(frame, 10, 0);
    lv_obj_set_style_clip_corner(frame, true, 0);
    lv_obj_set_style_bg_color(frame, SURFACE_2, 0);
    lv_obj_set_style_bg_opa(frame, LV_OPA_COVER, 0);
    lv_obj_remove_flag(frame, LV_OBJ_FLAG_SCROLLABLE);
    page_strip_img = lv_image_create(frame);
    lv_image_set_src(page_strip_img, page_strip_src());
    lv_image_set_pivot(page_strip_img, 0, 0);
    lv_image_set_scale(page_strip_img, (LV_SCALE_NONE * CW + WR_W - 1) / WR_W);
    lv_obj_set_size(page_strip_img, CW, ST_H);
    lv_image_set_inner_align(page_strip_img, LV_IMAGE_ALIGN_TOP_LEFT);
    lv_obj_add_flag(page_strip_img, LV_OBJ_FLAG_HIDDEN);

    // the last words read, in a card like Check words
    page_box = card(scr, CW, 38);
    lv_obj_align(page_box, LV_ALIGN_TOP_MID, 0, st_y + ST_H + 14);
    lv_obj_set_style_pad_all(page_box, 0, 0);
    lv_obj_set_style_clip_corner(page_box, true, 0);
    lv_obj_remove_flag(page_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(page_box, LV_OBJ_FLAG_HIDDEN);   // until the first word
}

// Every piece found, in reading order (the camera is only offered before the
// first word), but no more than the seed's words where the extra ones can't
// be words of it (page_fit_slots).
static void page_make_slots() {
    uint8_t pieces[PAGE_MAX_WORDS], at[PAGE_MAX_WORDS];
    bool ok[PAGE_MAX_WORDS], keep[PAGE_MAX_WORDS];
    int n = 0;
    for (int i = 0; i < ncands; i++)
        if (cands[i].ok || !page.words[cands[i].piece].unsure) {   // an unsure piece not read: a stray, no row
            at[n] = uint8_t(i);
            pieces[n] = cands[i].piece;
            ok[n++] = cands[i].ok;
        }
    page_fit_slots(&page, pieces, ok, n, new_words, keep);
    nslots = 0;
    page_review_y = 0;
    for (int k = 0; k < n && nslots < MAX_SLOTS; k++) {
        if (!keep[k]) continue;
        const PageCand &c = cands[at[k]];
        slots[nslots++] = {int16_t(c.ok ? c.word : -1), int16_t(c.piece), false, int16_t(c.ok ? -1 : c.word)};
    }
    secure_zero(word_idx, sizeof(word_idx));
    secure_zero(cands, sizeof(cands));
    word_n = 0;
}

static void page_fail(const char *msg, const char *sub) {
    page_flow_wipe();
    page_retake = true;
    ui_goto(UI_SCAN_SEED);
    scan_status(msg, sub, AMBER);
}

// A cheap preview prefilter only: the still is passed through Haller's full-frame
// detector and layout engine after capture. Do not run rectangle detection on the preview.
static bool page_probe(const uint8_t *frame, int w, int h) {
    qrscan_free();
    qr_w = qr_h = 0;
    seed_miss = SEED_MISSED;
    if (!frame || w < 8 || h < 8) return false;

    const int step = w * h > 50000 ? 2 : 1;
    int lo = 255, hi = 0;
    for (int y = 0; y < h; y += step)
        for (int x = 0; x < w; x += step) {
            const int v = frame[y * w + x];
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }

    // Only reject a truly flat frame here. The page may occupy a small part
    // of the view, so Haller—not a preview contrast heuristic—decides if it
    // contains words after the still is taken.
    return hi - lo >= 24;
}

// Out of memory: which step, and the largest block left (found by trying),
// so a report from a board says where RAM ran out.
static void page_oom(const char *what) {
    static char sub[64];
    // the largest block, then everything allocatable, block by block, then all given back
    void *held[24];
    int nh = 0, largest = 0, total = 0;
    for (int kb = 160; kb > 0 && nh < 24;) {
        void *volatile p = malloc((size_t)kb * 1024);   // volatile: the compiler may not drop a malloc it can see freed
        if (p) { held[nh++] = p; total += kb; if (!largest) largest = kb; }
        else kb -= 2;
    }
    for (int i = 0; i < nh; i++) free(held[i]);
    snprintf(sub, sizeof(sub), "Out of memory (%s %d/%d KB)", what, largest, total);
    page_fail(sub, "Restart the device");
}

// One step per tick, so the screen keeps up: find the words, then one band
// at a time (the user holds still until the camera is done), then, after
// Words found, each word in two ticks: show its strip, then read it and add
// it to the list (a word can take a second on the board).
static void page_tick(lv_timer_t *t) {
#ifdef HALLER_READER
    if (page_step == PAGE_HALLER) { haller_page_tick(); return; }
    if (page_step == PAGE_FIND && !hl_active) {
        // If the preview is dim, average it before switching to the sharper
        // bands: those are single frames and would throw away the extra light.
        page_averaged = platform_camera_still_average();
        if (!page_averaged && haller_page_start()) return;
    }
#endif
    if (page_step == PAGE_FIND) {
        // dim light: more frames into the still, here and not in the tap that
        // took it (slow work there ate the next tap), under "Hold still"
        if (!page_averaged) page_averaged = platform_camera_still_average();
        // Words found shows the photo as the preview did; kept in preview_buf
        // (idle now), as the still's memory becomes the strips' store.
        for (int y = 0; y < PREV_H; y++)
            for (int x = 0; x < PREV_W; x++)
                preview_buf[y * PREV_W + x] = page_still[(y * page_h / PREV_H) * page_w + x * page_w / PREV_W];
        lv_obj_invalidate(preview_img);   // the still, frozen on Scan seed
        if (page_find_words()) {
            page_step = PAGE_BANDS;   // the sharp picture right away, while the user holds still
            for (int i = 0; i < ncands; i++) {
                page_boxes[i] = word_box(lv_obj_get_screen(preview_img), i);
                if (!page.words[cands[i].piece].guessed) lv_obj_set_style_border_color(page_boxes[i], TEXT_3, 0);
            }
            lv_refr_now(nullptr);   // each band holds the screen: show the boxes first
        } else if (page_crowded) {   // the still had far more than the live look: the live camera again, and why
            page_flow_wipe();
            page_retake = true;
            ui_goto(UI_SCAN_SEED);
            seed_miss = seed_crowded_detail[0] ? seed_crowded_detail : SEED_CROWDED;
            hold_missed = true;
            shutter_show(seed_miss);
        } else { platform_camera_stop(); ui_goto(UI_PAGE_FOUND); }   // nothing found: the photo, to see why
        return;
    }
    if (page_step == PAGE_BANDS) {
        if (!band_buf && !page_band_alloc()) { page_oom("Camera"); return; }
        if (!page_band()) {   // Words found says why, over the photo (Scan seed has no room for it)
            const char *err = platform_camera_error();
            page_err = err ? err : "Hold still and try again";
            platform_camera_stop();
            ui_goto(UI_PAGE_FOUND);
            return;
        }
        int cut = 0;
        for (int i = 0; i < ncands; i++) cut += cands[i].cut;
        if (cut < ncands) { lv_refr_now(nullptr); return; }
        platform_camera_stop();   // the still stays: it's the strips' store now
        secure_zero(band_buf, (size_t)band_rows * page_w * CAM_ZOOM);
        free(band_buf);
        band_buf = nullptr;
        page_step = PAGE_READ;   // once the user says so: the camera is done, they can move
        ui_goto(UI_PAGE_FOUND);
        return;
    }
    if (read_i < ncands && !page_cut) {
        page_restore(cands[read_i].piece);
        lv_obj_remove_flag(page_strip_img, LV_OBJ_FLAG_HIDDEN);
        lv_image_set_src(page_strip_img, page_strip_src());
        lv_label_set_text_fmt(page_count, "%d", read_i + 1);
        lv_label_set_text_fmt(page_of, "of %d", ncands);   // pieces found: strays and guessed rows too
        page_cut = true;
        lv_timer_set_period(t, LV_DEF_REFR_PERIOD + 5);   // let the strip show before the read holds the screen
        return;
    }
    if (read_i < ncands) {
        // preview_image() took the reader's memory back: say so, not a list of unread words
        if (!word_reader_holds(preview_buf)) { page_fail("Reading stopped", "Hold still and try again"); return; }
        WordResult r;
        cands[read_i].ok = word_reader_read(page_strip_buf, nullptr, &r);
        cands[read_i].word = int16_t(r.word);
        page_list_add(read_i + 1, cands[read_i].ok, r.word);
        read_i++;
        page_cut = false;
        lv_timer_set_period(t, LV_MIN(120, 2400 / ncands));   // a moment on the result, ~2.4 s at most in all
        return;
    }
    lv_timer_delete(page_timer);
    page_timer = nullptr;
    secure_zero(page_strip_buf, sizeof(page_strip_buf));
    word_reader_free();
    page_make_slots();
    ui_goto(UI_PAGE_REVIEW);
}

// Back while reading, or Retake: stop, and take another picture.
static void page_reading_back_cb(lv_event_t *) {
    page_flow_wipe();
    page_retake = true;
    ui_goto(UI_SCAN_SEED);
}

bool ui_page_found_read() {
    if (ui_current() != UI_PAGE_FOUND || !ncands || page_err) return false;
    lv_obj_add_flag(preview_img, LV_OBJ_FLAG_HIDDEN);   // the reader takes preview_buf; the fade still draws this screen
    if (!word_reader_init(preview_buf)) { page_oom("Reader"); return false; }
    page_cut = false;
    ui_goto(UI_PAGE_READING);
    return true;
}
static void page_found_read_cb(lv_event_t *) { ui_page_found_read(); }

// The photo as the preview showed it, each word found boxed (amber: a gap
// where a word should be), so a bad picture is retaken before the slow part.
static void build_page_found() {
    lv_obj_t *scr = screen();
#ifdef HALLER_READER
    if (hl_msg) {
        topbar(scr, "Not read", page_reading_back_cb);
        lv_obj_t *m = text(scr, hl_msg, &inter_17_semi, AMBER, LV_TEXT_ALIGN_CENTER);
        lv_obj_set_width(m, CW);
        lv_obj_align(m, LV_ALIGN_TOP_MID, 0, BAR + 40);
        lv_obj_t *sub = text(scr, hl_sub, &inter_15, TEXT_2, LV_TEXT_ALIGN_CENTER);
        lv_obj_set_width(sub, CW);
        lv_obj_align_to(sub, m, LV_ALIGN_OUT_BOTTOM_MID, 0, 12);
        bottom_pair(btn_ghost(scr, ICON_CAMERA, page_reading_back_cb, nullptr, TEXT),
                    btn_primary(scr, "Type words", haller_type_cb));
        show(scr);
        return;
    }
#endif
    topbar(scr, page_err ? "No picture" : ncands ? "Words found" : "No words found", page_reading_back_cb);
    preview_image(scr);   // filled when the words were found
    for (int i = 0; i < ncands; i++) word_box(scr, i);
    lv_obj_t *msg = text(scr, "", &inter_13, ncands && !page_err ? TEXT_2 : AMBER, LV_TEXT_ALIGN_CENTER);
    if (page_err) lv_label_set_text(msg, page_err);
    else if (ncands) lv_label_set_text_fmt(msg, "%d found: one box per word?", ncands);
    else lv_label_set_text(msg, page_empty_detail[0] ? page_empty_detail : "Fill the view, words level");
    lv_obj_set_width(msg, CW);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_DOT);
    lv_obj_align(msg, LV_ALIGN_TOP_MID, 0, BAR + PREV_H + 6);
    if (ncands && !page_err) bottom_pair(btn_ghost(scr, "Retake", page_reading_back_cb, nullptr, TEXT),
                            btn_primary(scr, "Read", page_found_read_cb));
    else place_bottom(btn_primary(scr, ICON_CAMERA "   Retake", page_reading_back_cb));
    show(scr);
}

static void build_page_reading() {
    lv_obj_t *scr = screen();
    topbar(scr, "Reading words", page_reading_back_cb);
#ifdef HALLER_READER
    if (hl_active) build_haller_scene(scr);
    else
#endif
    build_page_scene(scr);
#ifdef HALLER_READER
    // The previous scanning screen must be deleted before Haller can borrow
    // the UI pool. Load without animation for this one screen.
    show(scr, hl_active);
#else
    show(scr);
#endif
    if (page_timer) lv_timer_delete(page_timer);
    page_timer = lv_timer_create(page_tick, 10, nullptr);
}

// ---- the list
static int page_unknown() {
    int n = 0;
    for (int i = 0; i < nslots; i++) n += slots[i].word < 0;
    return n;
}

// Exactly the backup's words, all known, and a valid checksum.
static bool page_checksum_ok() {
    if (nslots != new_words || page_unknown()) return false;
    uint16_t idx[24];
    for (int i = 0; i < nslots; i++) idx[i] = uint16_t(slots[i].word);
    SeedEntropy e;
    bool ok = seed_from_words(idx, nslots, &e);
    seedqr_wipe(&e);
    secure_zero(idx, sizeof(idx));
    return ok;
}

static bool page_set_word(int idx) {
    if (idx < 0 || edit_slot < 0 || (edit_insert && nslots >= MAX_SLOTS)) return false;
    if (edit_insert && nslots < MAX_SLOTS) {
        memmove(&slots[edit_slot + 1], &slots[edit_slot], sizeof(Slot) * (nslots - edit_slot));
        slots[edit_slot] = {int16_t(idx), -1, true};
        nslots++;
    } else if (!edit_insert) {
        slots[edit_slot] = {int16_t(idx), slots[edit_slot].piece, true};
    }
    edit_slot = -1;
    word_prefix[0] = 0;
    page_suggest_slot = -1;
    ui_goto(UI_PAGE_REVIEW);
    return true;
}

int ui_page_count() { return nslots; }
int ui_page_slot(int i) { return i >= 0 && i < nslots ? slots[i].word : -1; }
void ui_page_open(int i) {
    if (i < 0 || i >= nslots) return;
    open_slot = i;
    ui_goto(UI_PAGE_WORD);
}
static void page_keyboard(int slot, bool insert) {
    edit_slot = slot;
    edit_insert = insert;
    word_prefix[0] = 0;
    ui_goto(UI_ENTER_WORDS);
}
void ui_page_type() { if (ui_current() == UI_PAGE_WORD) page_keyboard(open_slot, false); }
void ui_page_insert() { if (ui_current() == UI_PAGE_WORD && nslots < MAX_SLOTS) page_keyboard(open_slot, true); }
void ui_page_add() { if (ui_current() == UI_PAGE_REVIEW && nslots < MAX_SLOTS) page_keyboard(nslots, true); }
void ui_page_remove() {
    if (ui_current() != UI_PAGE_WORD) return;
    memmove(&slots[open_slot], &slots[open_slot + 1], sizeof(Slot) * (nslots - open_slot - 1));
    secure_zero(&slots[--nslots], sizeof(Slot));
    page_suggest_slot = -1;
    ui_goto(UI_PAGE_REVIEW);
}
bool ui_page_confirm() {
    if (ui_current() != UI_PAGE_REVIEW || !page_checksum_ok()) return false;
    for (int i = 0; i < nslots; i++) word_idx[i] = uint16_t(slots[i].word);
    word_n = nslots;
    page_flow_wipe();
    return load_words();
}

static void page_row_cb(lv_event_t *e) {
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (!page_picking_extra) { ui_page_open(i); return; }
    page_picking_extra = false;
    memmove(&slots[i], &slots[i + 1], sizeof(Slot) * (nslots - i - 1));
    secure_zero(&slots[--nslots], sizeof(Slot));
    page_suggest_slot = -1;
    ui_goto(UI_PAGE_REVIEW);
}
static void page_pick_extra_cb(lv_event_t *) { page_picking_extra = true; ui_goto(UI_PAGE_REVIEW); }
static void page_cancel_pick_cb(lv_event_t *) { page_picking_extra = false; ui_goto(UI_PAGE_REVIEW); }
static void page_add_cb(lv_event_t *) { ui_page_add(); }
static void page_confirm_cb(lv_event_t *) { ui_page_confirm(); }
static void page_back_cb(lv_event_t *) {
    if (page_picking_extra) { page_picking_extra = false; ui_goto(UI_PAGE_REVIEW); return; }   // cancel picking
    page_flow_wipe();
    ui_goto(UI_ENTER_WORDS);
}
static void page_list_cb(lv_event_t *) { ui_goto(UI_PAGE_REVIEW); }
static void page_type_cb(lv_event_t *) { ui_page_type(); }
static void page_insert_cb(lv_event_t *) { ui_page_insert(); }
static void page_remove_cb(lv_event_t *) { ui_page_remove(); }

// One row of the list: a single clickable label ("12  vendor"). One object
// per row, not a button with three labels: a 24-word list plus the screen
// fading out plus a pressed button's layer ran LVGL's 96 KB heap out, and its
// allocator hung.
// A row's number (small, grey) and status (read from the photo, typed, or
// unread), drawn onto the row label instead of being objects of their own:
// one object per row keeps a 24-word list well inside LVGL's heap.
static void page_row_draw_cb(lv_event_t *e) {
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= nslots) return;
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(lv_event_get_target_obj(e), &a);
    char num[4];
    snprintf(num, sizeof(num), "%d", i + 1);
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.font = &inter_13;
    d.color = TEXT_3;
    d.align = LV_TEXT_ALIGN_RIGHT;
    d.text = num;
    d.text_local = 1;   // copied: drawing may happen after this returns
    lv_area_t na = {a.x1 + 4, a.y1 + 11, a.x1 + 30, a.y2};
    lv_draw_label(layer, &d, &na);
    const Slot &sl = slots[i];
    d.align = LV_TEXT_ALIGN_RIGHT;
    d.text = sl.word < 0 ? ICON_WARNING : sl.typed || sl.piece < 0 ? ICON_KEYBOARD : ICON_CHECK;
    d.color = sl.word < 0 ? AMBER : sl.typed || sl.piece < 0 ? TEXT_3 : GREEN;
    lv_area_t ia = {a.x2 - 40, a.y1 + 11, a.x2 - CARD_PX, a.y2};
    lv_draw_label(layer, &d, &ia);
}

static lv_obj_t *page_row(lv_obj_t *parent, int y, const char *word, lv_color_t c, bool rule, lv_event_cb_t cb,
                          void *ud, bool marks) {
    lv_obj_t *l = text(parent, word, &mono_22, c, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_size(l, CW - 2, 36);
    lv_obj_set_pos(l, 0, y);
    lv_obj_set_style_pad_left(l, 46, 0);
    lv_obj_set_style_pad_top(l, 5, 0);
    lv_obj_set_style_bg_color(l, SURFACE_2, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(l, LV_OPA_COVER, LV_STATE_PRESSED);
    if (rule) {   // the card's divider, as a border on the row itself: no extra object
        lv_obj_set_style_border_side(l, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(l, 1, 0);
        lv_obj_set_style_border_color(l, BORDER, 0);
    }
    lv_obj_add_flag(l, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(l, cb, LV_EVENT_CLICKED, ud);
    if (marks) lv_obj_add_event_cb(l, page_row_draw_cb, LV_EVENT_DRAW_MAIN_END, ud);
    return l;
}

static int page_first_unknown() {
    for (int i = 0; i < nslots; i++) if (slots[i].word < 0) return i;
    return -1;
}
static void page_fix_cb(lv_event_t *) { ui_page_open(page_first_unknown()); }

static void build_page_review() {
    lv_obj_t *scr = screen();
    topbar(scr, "Check words", page_back_cb);
    int unknown = page_unknown(), first = page_first_unknown();
    bool ready = page_checksum_ok();

    // The status says what's wrong; the button below says (and does) the next
    // step, so it's clear without scrolling to the rows that need fixing.
    char status[64], action[40];
    lv_color_t sc = AMBER;
    lv_event_cb_t act = nullptr;
    if (unknown) {
        snprintf(status, sizeof(status), unknown == 1 ? "1 word couldn't be read" : "%d words couldn't be read", unknown);
        snprintf(action, sizeof(action), "Fix word %d", first + 1);
        act = page_fix_cb;
    } else if (nslots < new_words) {
        snprintf(status, sizeof(status), "%d of %d words found", nslots, new_words);
        snprintf(action, sizeof(action), ICON_KEYBOARD "   Add word %d", nslots + 1);
        act = page_add_cb;
    } else if (nslots > new_words && page_picking_extra) {
        snprintf(status, sizeof(status), "Tap the word to remove");
        snprintf(action, sizeof(action), "Cancel");
        act = page_cancel_pick_cb;
        sc = TEXT_2;
    } else if (nslots > new_words) {
        snprintf(status, sizeof(status), "%d words, backup has %d", nslots, new_words);
        snprintf(action, sizeof(action), ICON_TRASH "   Remove extra word");
        act = page_pick_extra_cb;
    } else if (!ready) {
        snprintf(status, sizeof(status), "A word may be misread");
        snprintf(action, sizeof(action), "Invalid checksum");
    } else {
        // all in and the checksum fits: say so, and whether the photo read them all
        bool typed = false;
        for (int i = 0; i < nslots; i++) typed |= slots[i].typed || slots[i].piece < 0;
        if (typed) snprintf(status, sizeof(status), ICON_CHECK "  %d words \xC2\xB7 valid seed", nslots);
        else snprintf(status, sizeof(status), ICON_CHECK "  All %d read \xC2\xB7 valid seed", nslots);
        snprintf(action, sizeof(action), "Matches my backup");
        act = page_confirm_cb;
        sc = GREEN;
    }
    // the status in a tinted pill as wide as the list, centred over it
    lv_obj_t *pill = lv_obj_create(scr);
    lv_obj_remove_style_all(pill);
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(pill, CW, 30);
    lv_obj_set_style_bg_color(pill, lv_color_eq(sc, GREEN) ? GREEN_DIM : lv_color_eq(sc, AMBER) ? AMBER_DIM : SURFACE_2, 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_center(text(pill, status, &inter_15, sc));
    lv_obj_align(pill, LV_ALIGN_TOP_MID, 0, BAR);
#ifdef HALLER_READER
    int list_y = BAR + 38;
    if (hl_active) {
        char line[64];
        lv_color_t lc = TEXT_2;
        if (haller_verified()) {
            snprintf(line, sizeof(line), ICON_CHECK "  Verified: fingerprint %s", hl_fp_text);
            lc = GREEN;
        } else if (hl_fp == HALLER_LINE_MISMATCH && nslots == hl_count) {
            snprintf(line, sizeof(line), "Fingerprint doesn't match: check each word");
            lc = AMBER;
        } else {
            snprintf(line, sizeof(line), "Not verified: check each word");
        }
        lv_obj_t *l = text(scr, line, &inter_13, lc, LV_TEXT_ALIGN_CENTER);
        lv_obj_set_width(l, CW);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        lv_obj_align(l, LV_ALIGN_TOP_MID, 0, BAR + 34);
        list_y += 20;
        if (hl_read_ms >= 1000) {
            // Elapsed time and cache size, so the board's performance is
            // visible without exposing any words or connecting USB.
            snprintf(line, sizeof(line), "Read in %u s \xC2\xB7 %u-row cache",
                     (unsigned)((hl_read_ms + 500) / 1000), hl_band_rows);
            lv_obj_t *perf = text(scr, line, &inter_13, TEXT_3, LV_TEXT_ALIGN_CENTER);
            lv_obj_set_width(perf, CW);
            lv_obj_align(perf, LV_ALIGN_TOP_MID, 0, BAR + 54);
            snprintf(line, sizeof(line), "Find/words/check %u/%u/%u s",
                     (unsigned)((hl_phase_ms[0] + 500) / 1000),
                     (unsigned)((hl_phase_ms[1] + 500) / 1000),
                     (unsigned)((hl_phase_ms[2] + 500) / 1000));
            lv_obj_t *phases = text(scr, line, &inter_13, TEXT_3, LV_TEXT_ALIGN_CENTER);
            lv_obj_set_width(phases, CW);
            lv_obj_align(phases, LV_ALIGN_TOP_MID, 0, BAR + 72);
            snprintf(line, sizeof(line), "JPEG %u s · memo %u KiB", (unsigned)((hl_jpeg_ms + 500) / 1000), hl_memo_kib);
            lv_obj_t *jpeg_timing = text(scr, line, &inter_13, TEXT_3, LV_TEXT_ALIGN_CENTER);
            lv_obj_set_width(jpeg_timing, CW);
            lv_obj_align(jpeg_timing, LV_ALIGN_TOP_MID, 0, BAR + 90);
            list_y += 54;
#ifdef HALLER_LAYER_PROFILE
            char detector[192];
            snprintf(detector, sizeof(detector),
                     "P1 e1-e8/d4 (10ms): %u/%u/%u/%u/%u/%u/%u/%u/%u\n"
                     "P2 e1-e3/e1*/d3-d1/head (10ms): %u/%u/%u/%u/%u/%u/%u/%u\n"
                     "Rows P1/P2 (10ms): %u/%u",
                     (unsigned)((hl_detector_us[0][0] + 5000) / 10000),
                     (unsigned)((hl_detector_us[0][1] + 5000) / 10000),
                     (unsigned)((hl_detector_us[0][2] + 5000) / 10000),
                     (unsigned)((hl_detector_us[0][3] + 5000) / 10000),
                     (unsigned)((hl_detector_us[0][4] + 5000) / 10000),
                     (unsigned)((hl_detector_us[0][5] + 5000) / 10000),
                     (unsigned)((hl_detector_us[0][6] + 5000) / 10000),
                     (unsigned)((hl_detector_us[0][7] + 5000) / 10000),
                     (unsigned)((hl_detector_us[0][8] + 5000) / 10000),
                     (unsigned)((hl_detector_us[1][0] + 5000) / 10000),
                     (unsigned)((hl_detector_us[1][1] + 5000) / 10000),
                     (unsigned)((hl_detector_us[1][2] + 5000) / 10000),
                     (unsigned)((hl_detector_us[1][12] + 5000) / 10000),
                     (unsigned)((hl_detector_us[1][9] + 5000) / 10000),
                     (unsigned)((hl_detector_us[1][10] + 5000) / 10000),
                     (unsigned)((hl_detector_us[1][11] + 5000) / 10000),
                     (unsigned)((hl_detector_us[1][13] + 5000) / 10000),
                     (unsigned)((hl_detector_us[0][14] + 5000) / 10000),
                     (unsigned)((hl_detector_us[1][14] + 5000) / 10000));
            lv_obj_t *detector_profile = text(scr, detector, &inter_13, TEXT_3, LV_TEXT_ALIGN_CENTER);
            lv_obj_set_width(detector_profile, CW);
            lv_obj_align(detector_profile, LV_ALIGN_TOP_MID, 0, BAR + 108);
            list_y += 72;
#endif
        }
    }
#endif

    // the words in a card, like the menus: rows with a rule between them
#ifdef HALLER_READER
    lv_obj_t *list = page_review_list = scroll_area(scr, list_y);
#else
    lv_obj_t *list = page_review_list = scroll_area(scr, BAR + 38);
#endif
    lv_obj_set_style_pad_bottom(list, M - 4, 0);   // scrolled to the end: a gap above the button
    int rows = nslots + (nslots < new_words);
    lv_obj_t *box = card(list, CW, rows * 36 + 2);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_style_clip_corner(box, true, 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    int y = 0;
    for (int i = 0; i < nslots; i++, y += 36) {
        bool known = slots[i].word >= 0;
#ifdef HALLER_READER
        lv_color_t wc = known && !haller_doubtful(i) ? TEXT : AMBER;
        page_row(box, y, known ? seed_word(slots[i].word) : "?", wc, i + 1 < rows, page_row_cb,
                 (void *)(intptr_t)i, true);
#else
        page_row(box, y, known ? seed_word(slots[i].word) : "?", known ? TEXT : AMBER, i + 1 < rows, page_row_cb,
                 (void *)(intptr_t)i, true);
#endif
    }
    if (nslots < new_words) page_row(box, y, "+ add a word", TEXT_3, false, page_add_cb, nullptr, false);
    lv_obj_update_layout(list);
    lv_obj_scroll_to_y(list, page_review_y, LV_ANIM_OFF);   // bounded: a shorter list stops at its end

    lv_obj_t *btn = page_picking_extra ? btn_ghost(scr, action, act, nullptr, TEXT) : btn_primary(scr, action, act ? act : page_list_cb);
    place_bottom(btn);
    if (!act) {
        lv_obj_add_state(btn, LV_STATE_DISABLED);
        lv_obj_set_style_bg_opa(btn, LV_OPA_30, LV_STATE_DISABLED);
    }
    show(scr);
}

// ---- one word: its picture, and what to do with it
static uint8_t page_last_ok[256];   // bitmap: last words that fit the other words' checksum

static bool page_last_allowed(int i) { return (page_last_ok[i >> 3] >> (i & 7)) & 1; }

// The last word, when it's unread but every other word is known: its picture
// read again among only the words that fit the checksum (8 for 24 words, 128
// for 12), offered only if one leads clearly; never put in by itself. A last
// word read for sure (or typed) gets no offer: then a misread sits elsewhere,
// and a word that fits would turn one wrong word into a valid seed with two.
static int page_last_suggestion(const Slot &sl) {
    if (open_slot != new_words - 1 || nslots != new_words || sl.piece < 0 || sl.word >= 0) return -1;
    for (int i = 0; i < nslots - 1; i++) if (slots[i].word < 0) return -1;
    uint16_t idx[24], last[128];
    for (int i = 0; i < nslots; i++) idx[i] = uint16_t(slots[i].word < 0 ? 0 : slots[i].word);
    int n = seed_valid_last_words(idx, new_words, last);
    memset(page_last_ok, 0, sizeof(page_last_ok));
    for (int i = 0; i < n; i++) page_last_ok[last[i] >> 3] |= 1 << (last[i] & 7);
    secure_zero(idx, sizeof(idx));
    secure_zero(last, sizeof(last));
    WordResult r;
    int w = -1;
    if (word_reader_init(preview_buf)) {   // idle here: no screen shows it
        if (word_reader_read(page_strip_buf, page_last_allowed, &r)) w = r.word;
        word_reader_free();
    }
    secure_zero(page_last_ok, sizeof(page_last_ok));
    return w;
}

// The re-read takes a moment on the board: done by a timer once the word's
// screen shows, never inside the tap that opened it.
static void page_suggest_tick(lv_timer_t *) {
    lv_timer_delete(suggest_timer);
    suggest_timer = nullptr;
    if (ui_current() != UI_PAGE_WORD) return;
    page_suggest = page_last_suggestion(slots[open_slot]);
    page_suggest_slot = open_slot;
    if (page_suggest >= 0) ui_goto(UI_PAGE_WORD);
}

int ui_page_suggestion() { return ui_current() == UI_PAGE_WORD ? page_suggest : -1; }
void ui_page_use_suggestion() {
    if (ui_current() != UI_PAGE_WORD || page_suggest < 0) return;
    slots[open_slot].word = int16_t(page_suggest);
    slots[open_slot].typed = true;
    ui_goto(UI_PAGE_REVIEW);
}
static void page_suggest_cb(lv_event_t *) { ui_page_use_suggestion(); }

// An unread word's best guess, offered on its screen (the checksum's suggestion comes first).
int ui_page_guess() {
    if (ui_current() != UI_PAGE_WORD || page_suggest >= 0) return -1;
    const Slot &sl = slots[open_slot];
    return sl.word < 0 && sl.piece >= 0 ? sl.guess : -1;
}
void ui_page_use_guess() {
    int g = ui_page_guess();
    if (g < 0) return;
    slots[open_slot].word = int16_t(g);
    slots[open_slot].typed = true;   // the user's pick, like a typed word
    ui_goto(UI_PAGE_REVIEW);
}
static void page_guess_cb(lv_event_t *) { ui_page_use_guess(); }

static void build_page_word() {
    const Slot &sl = slots[open_slot];
    lv_obj_t *scr = screen();
    char title[24];
    snprintf(title, sizeof(title), "Word %d of %d", open_slot + 1, new_words);
    topbar(scr, title, page_list_cb);

    int y = BAR + 8;
    if (sl.piece >= 0) {   // the word's own picture, as cut from the photo
        page_restore(sl.piece);
        lv_obj_t *frame = card(scr, CW, WR_H + 16);
        lv_obj_set_style_pad_all(frame, 8, 0);
        lv_obj_align(frame, LV_ALIGN_TOP_MID, 0, y);
        lv_obj_t *img = lv_image_create(frame);
        lv_image_set_src(img, page_strip_src());
        lv_obj_center(img);
        y += WR_H + 28;
    } else {
        lv_obj_align(text(scr, "Typed", &inter_13, TEXT_3), LV_ALIGN_TOP_MID, 0, y + 12);
        y += 40;
    }
    if (sl.word >= 0) lv_obj_align(text(scr, seed_word(sl.word), &mono_22, TEXT), LV_ALIGN_TOP_MID, 0, y + 8);
    else lv_obj_align(text(scr, "Couldn't read it", &inter_17_semi, AMBER), LV_ALIGN_TOP_MID, 0, y + 10);
#ifdef HALLER_READER
    if (haller_doubtful(open_slot))
        lv_obj_align(text(scr, "Not sure of this one: compare it", &inter_13, AMBER), LV_ALIGN_TOP_MID, 0, y + 36);
#endif
    if (page_suggest_slot != open_slot) {
        page_suggest = -1;
        if (open_slot == new_words - 1 && !suggest_timer) suggest_timer = lv_timer_create(page_suggest_tick, 50, nullptr);
    }
    int guess = ui_page_guess();
    if (page_suggest >= 0 || guess >= 0) {
        lv_obj_align(text(scr, page_suggest >= 0 ? "This one fits the checksum:" : "Best guess, if it matches:",
                          &inter_13, TEXT_3), LV_ALIGN_TOP_MID, 0, y + 44);
        lv_obj_t *b = page_suggest >= 0 ? btn_ghost(scr, seed_word(page_suggest), page_suggest_cb, nullptr, ACCENT)
                                        : btn_ghost(scr, seed_word(guess), page_guess_cb, nullptr, ACCENT);
        lv_obj_set_style_bg_color(b, ACCENT_DIM, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_align(b, LV_ALIGN_TOP_MID, 0, y + 64);
    }

    lv_obj_align(quiet_link(scr, "Add a word before this", page_insert_cb, nullptr), LV_ALIGN_BOTTOM_MID, 0, -M - 52);
    bottom_pair(btn_ghost(scr, ICON_TRASH, page_remove_cb, nullptr, TEXT),
                btn_primary(scr, sl.word >= 0 ? ICON_KEYBOARD "   Change" : ICON_KEYBOARD "   Type it", page_type_cb));
    show(scr);
}

// ---------------------------------------------------------------- backup
// A card is a Compact SeedQR (byte mode, ECC L): 21x21 for 12 words, 25x25 for
// 24, the fewest squares to copy by hand. A child for another wallet is a
// Standard SeedQR (numeric, ECC L, 25x25 for its 12 words): phone wallets
// such as BlueWallet read that one and skip Compact.
static bool backup_make_qr(bool standard = false) {
    static uint8_t tmp[sizeof(qr_buf)], seg_buf[sizeof(qr_buf)];
    char digits[97];   // on the stack: the heap has no room to spare
    qrcodegen_Segment seg;
    if (standard) {
        seedqr_standard(pending, digits);
        seg = qrcodegen_makeNumeric(digits, seg_buf);
    } else {
        seg = qrcodegen_makeBytes(pending.bytes, pending.len, seg_buf);
    }
    bool ok = qrcodegen_encodeSegmentsAdvanced(&seg, 1, qrcodegen_Ecc_LOW, 1, 2, qrcodegen_Mask_AUTO, false, tmp, qr_buf);
    secure_zero(tmp, sizeof(tmp));
    secure_zero(seg_buf, sizeof(seg_buf));
    secure_zero(digits, sizeof(digits));
    qr_n = ok ? qrcodegen_getSize(qr_buf) : 0;
    return ok && qr_n == (standard || new_words == 24 ? 25 : 21);
}

// Cancel/Discard: wipe the seed and go back to where the flow started.
static void backup_cancel_cb(lv_event_t *) {
    UiScreen to = backup_cancel;
    new_seed_wipe();
    ui_goto(to);
}

static void build_backup_warning() {
    lv_obj_t *scr = screen();
    lv_obj_align(icon_badge(scr, ICON_WARNING, AMBER, AMBER_DIM, 64), LV_ALIGN_TOP_MID, 0, 36);
    lv_obj_align(text(scr, child_out ? "Keep it private" : "Keep it offline", &rethink_24, TEXT), LV_ALIGN_TOP_MID, 0, 118);
    lv_obj_align(para(scr, child_out ? "Anyone with this QR can take the child's bitcoin.\nScan it only with the wallet you'll use."
                           : backup_kind == 3 ? "Anyone with these dots can take your bitcoin.\nNever photograph them or draw them anywhere else."
                           : backup_kind == 2 ? "Anyone with these numbers can take your bitcoin.\nNever photograph them or type them anywhere else."
                           : backup_kind == 1 ? "Anyone with this QR can take your bitcoin.\nNever photograph it or scan it anywhere else."
                                              : "Anyone with these words can take your bitcoin.\nNever photograph them or type them anywhere else."),
                 LV_ALIGN_TOP_MID, 0, 154);
    // A child goes back to the Export list, still there: Child #n makes it again anyway.
    // From the Back up menu: Cancel goes back to it, and the seed stays as it is.
    // A new seed's first warning: Discard wipes it.
    bottom_pair(child_seed ? btn_ghost(scr, "Cancel", go_cb, GO(UI_CHILD_EXPORT), TEXT)
                : backup_menu ? btn_ghost(scr, "Cancel", go_cb, GO(UI_BACKUP_OPTIONS), TEXT)
                              : btn_ghost(scr, "Discard", backup_cancel_cb, nullptr, TEXT),
                btn_primary(scr, "I understand", go_cb,
                            GO(child_out ? UI_CHILD_QR : backup_kind == 3 ? UI_BACKUP_PUNCH_INTRO : backup_kind == 2 ? UI_BACKUP_NUMBERS
                               : backup_kind == 1 ? UI_BACKUP_QR : UI_BACKUP_WORDS)));
    show(scr);
}

// Blocks of 5 modules; a remainder joins the last block instead of making a
// sliver (21 = 5+5+5+6). Lines on screen and on the card sit on these edges.
static int blocks_per_side() { return qr_n / 5; }
static bool block_edge(int m) { return m == qr_n || (m % 5 == 0 && m / 5 < blocks_per_side()); }
static int block_len(int b) { return b + 1 < blocks_per_side() ? 5 : qr_n - 5 * b; }

// Modules a SeedQR card template already has printed, the same in every QR of
// its size: the three finder squares with their light border, the timing
// lines (row 7, column G), the dark module beside the lower finder (I14 on
// 21x21), and on 25x25 the alignment square.
static bool preprinted(int x, int y) {
    int far = qr_n - 8;
    if ((x <= 7 || x >= far) && (y <= 7 || y >= far) && !(x >= far && y >= far)) return true;
    if ((y == 6 && x > 7 && x < far) || (x == 6 && y > 7 && y < far)) return true;
    if (x == 8 && y == far) return true;
    return qr_n == 25 && x >= 16 && x <= 20 && y >= 16 && y <= 20;
}

// Part of the SeedQR, drawn module by module: dark squares, light grid lines
// (darker every 5 modules, like the lines on the paper card). With `ring`,
// the view is the active part plus one module around it: neighbours greyed,
// pre-printed modules hatched, the part itself framed.
struct GridView { int c0, r0, cols, rows, cell; bool ring; int ac0, ar0, acols, arows; bool lines = true; };
static GridView whole_view, block_view;

static void grid_draw_cb(lv_event_t *e) {
    const GridView *g = (const GridView *)lv_event_get_user_data(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords((lv_obj_t *)lv_event_get_target(e), &a);
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_opa = LV_OPA_COVER;
    d.radius = 0;
    const int o = g->ring ? 1 : 0;   // room for the part's frame at the edge
    auto rect = [&](int x1, int y1, int x2, int y2, lv_color_t c) {
        lv_area_t r = {a.x1 + o + x1, a.y1 + o + y1, a.x1 + o + x2, a.y1 + o + y2};
        d.bg_color = c;
        lv_draw_rect(layer, &d, &r);
    };
    lv_draw_line_dsc_t ld;
    lv_draw_line_dsc_init(&ld);
    ld.width = 1;
    auto line = [&](int x1, int y1, int x2, int y2, lv_color_t c) {
        ld.color = c;
        ld.p1.x = a.x1 + o + x1; ld.p1.y = a.y1 + o + y1;
        ld.p2.x = a.x1 + o + x2; ld.p2.y = a.y1 + o + y2;
        lv_draw_line(layer, &ld);
    };
    const lv_color_t ghost = LV_COLOR_MAKE(0xC4, 0xC0, 0xB8);
    const lv_color_t major = LV_COLOR_MAKE(0x9A, 0x96, 0x8E), minor = LV_COLOR_MAKE(0xD4, 0xD0, 0xC8);
    const int s = g->cell;
    for (int r = 0; r < g->rows; r++)
        for (int c = 0; c < g->cols; c++) {
            int x = g->c0 + c, y = g->r0 + r, x1 = c * s, y1 = r * s;
            if (!qrcodegen_getModule(qr_buf, x, y)) continue;
            bool active = x >= g->ac0 && x < g->ac0 + g->acols && y >= g->ar0 && y < g->ar0 + g->arows;
            if (g->ring && preprinted(x, y)) {
                // Already on the card: diagonal hatch, not a square to fill.
                for (int k = 4; k < 2 * s; k += 6)
                    line(x1 + LV_MIN(k, s), y1 + LV_MAX(0, k - s), x1 + LV_MAX(0, k - s), y1 + LV_MIN(k, s), major);
            } else {
                rect(x1, y1, x1 + s, y1 + s, active ? lv_color_black() : ghost);
            }
        }
    if (!g->ring) {
        if (!g->lines) return;   // a QR to scan, not to copy: no grid across it
        for (int i = 0; i <= g->cols; i++)
            if (block_edge(g->c0 + i)) rect(i * s, 0, i * s, g->rows * s, major);
        for (int i = 0; i <= g->rows; i++)
            if (block_edge(g->r0 + i)) rect(0, i * s, g->cols * s, i * s, major);
        return;
    }
    const lv_color_t faint = LV_COLOR_MAKE(0xE6, 0xE2, 0xDA);
    for (int i = 0; i <= g->cols; i++) rect(i * s, 0, i * s, g->rows * s, faint);
    for (int i = 0; i <= g->rows; i++) rect(0, i * s, g->cols * s, i * s, faint);
    int ax = (g->ac0 - g->c0) * s, ay = (g->ar0 - g->r0) * s, aw = g->acols * s, ah = g->arows * s;
    for (int i = 1; i < g->acols; i++) rect(ax + i * s, ay, ax + i * s, ay + ah, minor);
    for (int i = 1; i < g->arows; i++) rect(ax, ay + i * s, ax + aw, ay + i * s, minor);
    const lv_color_t frame = LV_COLOR_MAKE(0x3A, 0x37, 0x32);
    rect(ax - 1, ay - 1, ax + aw + 1, ay, frame);
    rect(ax - 1, ay + ah, ax + aw + 1, ay + ah + 1, frame);
    rect(ax - 1, ay - 1, ax, ay + ah + 1, frame);
    rect(ax + aw, ay - 1, ax + aw + 1, ay + ah + 1, frame);
}

static lv_obj_t *grid(lv_obj_t *parent, GridView *g) {
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, g->cols * g->cell + 1 + (g->ring ? 2 : 0), g->rows * g->cell + 1 + (g->ring ? 2 : 0));
    lv_obj_add_event_cb(o, grid_draw_cb, LV_EVENT_DRAW_MAIN, g);
    return o;
}

static lv_obj_t *white_card(lv_obj_t *parent, int w, int h) {
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_bg_color(c, LV_COLOR_MAKE(0xF6, 0xF3, 0xEC), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 14, 0);
    return c;
}

static void to_warning_cb(lv_event_t *) { ui_goto(UI_BACKUP_WARNING); }
static void to_whole_qr_cb(lv_event_t *) { ui_goto(UI_BACKUP_QR); }


static void block_start_cb(lv_event_t *) { block_i = 0; ui_goto(UI_BACKUP_BLOCK); }

static void build_backup_qr() {
    lv_obj_t *scr = screen();
    if (!backup_make_qr()) {
        lv_obj_align(icon_badge(scr, ICON_WARNING, RED, RED_DIM, 64), LV_ALIGN_TOP_MID, 0, 44);
        lv_obj_align(text(scr, "No QR code", &rethink_24, TEXT), LV_ALIGN_TOP_MID, 0, 126);
        lv_obj_align(para(scr, "The QR code couldn't be made. Nothing was backed up."),
                     LV_ALIGN_TOP_MID, 0, 162);
        place_bottom(btn_primary(scr, "Continue", backup_exit_cb));
        show(scr);
        return;
    }
    topbar(scr, "Back up", to_warning_cb);
    const int cell = 180 / qr_n;
    whole_view = {0, 0, qr_n, qr_n, cell, false, 0, 0, qr_n, qr_n};
    lv_obj_t *c = white_card(scr, qr_n * cell + 17, qr_n * cell + 17);
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, BAR + 2);
    lv_obj_center(grid(c, &whole_view));
    place_bottom(btn_primary(scr, "Start copying", block_start_cb));
    show(scr);
}

// Columns A..Y: a Compact SeedQR is at most 25 modules wide.
static void col_label(int col, char out[4]) { snprintf(out, 4, "%c", 'A' + col); }

const uint8_t *ui_backup_qr() { return qr_n ? qr_buf : nullptr; }

void ui_backup_next() {
    int n = blocks_per_side() * blocks_per_side();
    if (block_i + 1 < n) { block_i++; ui_goto(UI_BACKUP_BLOCK); }
    else ui_goto(UI_BACKUP_SCAN);
}
static void block_next_cb(lv_event_t *) { ui_backup_next(); }
static void block_prev_cb(lv_event_t *) {
    if (block_i > 0) { block_i--; ui_goto(UI_BACKUP_BLOCK); }
    else ui_goto(UI_BACKUP_QR);
}
static void block_gesture_cb(lv_event_t *) {
    lv_dir_t d = lv_indev_get_gesture_dir(lv_indev_active());
    if (d == LV_DIR_LEFT) ui_backup_next();
    else if (d == LV_DIR_RIGHT) block_prev_cb(nullptr);
}

// One 5x5 block at a time, labelled with the card's column letters and row
// numbers, inside one module of its neighbours. Every part of the card's grid
// is shown, also the corners that are all pre-printed (all hatched).
static void build_backup_block() {
    lv_obj_t *scr = screen();
    int bs = blocks_per_side(), n = bs * bs;
    char title[32];
    snprintf(title, sizeof(title), "Part %d of %d", block_i + 1, n);
    lv_obj_t *bar = topbar(scr, title, to_whole_qr_cb);

    // Where this block sits in the QR: one square per block, this one lit,
    // the ones already copied dimmed.
    const int sq = bs > 4 ? 6 : 7, gap = 2, side = bs * sq + (bs - 1) * gap;
    lv_obj_t *map = lv_obj_create(bar);
    lv_obj_remove_style_all(map);
    lv_obj_set_size(map, side, side);
    lv_obj_align(map, LV_ALIGN_RIGHT_MID, -14, 2);
    for (int b = 0; b < n; b++) {
        lv_obj_t *q = lv_obj_create(map);
        lv_obj_remove_style_all(q);
        lv_obj_set_size(q, sq, sq);
        lv_obj_set_pos(q, (b % bs) * (sq + gap), (b / bs) * (sq + gap));
        lv_obj_set_style_radius(q, 1, 0);
        lv_obj_set_style_bg_color(q, b == block_i ? ACCENT : b < block_i ? TEXT_3 : SURFACE_2, 0);
        lv_obj_set_style_bg_opa(q, LV_OPA_COVER, 0);
    }

    // The part plus one module around it (at most 7x7, also for the 6-wide
    // last part, which has no neighbour past the edge). One cell size for
    // every part, so squares don't change size between parts.
    const int cell = 25;
    int ac0 = (block_i % bs) * 5, ar0 = (block_i / bs) * 5;
    int acols = block_len(block_i % bs), arows = block_len(block_i / bs);
    int c0 = LV_MAX(ac0 - 1, 0), r0 = LV_MAX(ar0 - 1, 0);
    int c1 = LV_MIN(ac0 + acols, qr_n - 1), r1 = LV_MIN(ar0 + arows, qr_n - 1);
    block_view = {c0, r0, c1 - c0 + 1, r1 - r0 + 1, cell, true, ac0, ar0, acols, arows};
    const int gx = 22, gy = 18;
    lv_obj_t *c = white_card(scr, CW, gy + 7 * cell + 4);   // clears the buttons
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, BAR + 2);
    lv_obj_set_pos(grid(c, &block_view), gx - 1, gy - 1);
    const lv_color_t lab = LV_COLOR_MAKE(0x6E, 0x6A, 0x62), lab_dim = LV_COLOR_MAKE(0xB4, 0xB0, 0xA8);
    for (int i = 0; i < block_view.cols; i++) {
        char l[4];
        int col = c0 + i;
        col_label(col, l);
        lv_obj_t *t = text(c, l, &inter_13, col >= ac0 && col < ac0 + acols ? lab : lab_dim, LV_TEXT_ALIGN_CENTER);
        lv_obj_set_width(t, cell);
        lv_obj_set_pos(t, gx + i * cell, 1);
    }
    for (int i = 0; i < block_view.rows; i++) {
        char l[12];
        int row = r0 + i;
        snprintf(l, sizeof(l), "%d", row + 1);
        lv_obj_t *t = text(c, l, &inter_13, row >= ar0 && row < ar0 + arows ? lab : lab_dim, LV_TEXT_ALIGN_RIGHT);
        lv_obj_set_width(t, 18);
        lv_obj_set_pos(t, 0, gy + i * cell + cell / 2 - 8);
    }
    lv_obj_add_event_cb(scr, block_gesture_cb, LV_EVENT_GESTURE, nullptr);
    bool last = block_i + 1 == n;
    // The seed is already backed up elsewhere (wallet, or the written words), so checking is optional.
    lv_obj_t *secondary = last ? btn_ghost(scr, "Done", backup_exit_cb, nullptr, TEXT)
                                                  : btn_ghost(scr, ICON_LEFT, block_prev_cb, nullptr, TEXT);
    bottom_pair(secondary, btn_primary(scr, last ? "Check card" : "Next part", block_next_cb));
    show(scr);
}

// ---------------------------------------------------------------- write down words
// All the words on one list. "Written down" only works once the list has been
// scrolled to its end, so no word is skipped.
static lv_obj_t *words_done_btn;

static void words_done_cb(lv_event_t *) {
    if (backup_existing) { ui_goto(UI_WALLET_OPTIONS); return; }   // the loaded seed's, from the Back up menu
    loading_show();                          // Seed ready works out the fingerprint first
    ui_goto(UI_SEED_READY);
}
static void backup_words_back_cb(lv_event_t *) { ui_goto(UI_BACKUP_WARNING); }

static void words_scroll_cb(lv_event_t *e) {
    if (lv_obj_get_scroll_bottom((lv_obj_t *)lv_event_get_target(e)) <= 2)
        lv_obj_remove_state(words_done_btn, LV_STATE_DISABLED);
}

static void build_backup_words() {
    lv_obj_t *scr = screen();
    char title[32];
    snprintf(title, sizeof(title), "Your %d words", new_words);
    topbar(scr, title, backup_words_back_cb);
    uint16_t idx[24];
    seed_word_indexes(pending, idx);
    lv_obj_t *list = scroll_area(scr, BAR + 4);
    lv_obj_set_style_pad_bottom(list, M - 4, 0);   // scrolled to the end: a gap above the button
    lv_obj_t *c = card(list, CW, new_words * 44 + 16);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    for (int w = 0; w < new_words; w++) {
        char num[12];
        snprintf(num, sizeof(num), "%d", w + 1);
        lv_obj_t *n = text(c, num, &inter_15, TEXT_3, LV_TEXT_ALIGN_RIGHT);
        lv_obj_set_width(n, 26);
        lv_obj_align(n, LV_ALIGN_TOP_LEFT, 0, w * 44 + 6);   // on the word's baseline
        bool last = w == new_words - 1;
        snprintf(txt_words[w], sizeof(txt_words[w]), "%s", seed_word(idx[w]));
        lv_obj_t *t = text(c, "", &mono_22, last && drawing ? ACCENT : TEXT, LV_TEXT_ALIGN_LEFT);
        lv_label_set_text_static(t, txt_words[w]);
        lv_obj_align(t, LV_ALIGN_TOP_LEFT, 40, w * 44 + 2);
        if (w) divider(c, w * 44 - 6);
    }
    secure_zero(idx, sizeof(idx));
    words_done_btn = btn_primary(scr, "Written down", words_done_cb);
    place_bottom(words_done_btn);
    lv_obj_add_state(words_done_btn, LV_STATE_DISABLED);
    lv_obj_set_style_bg_opa(words_done_btn, LV_OPA_30, LV_STATE_DISABLED);
    lv_obj_add_event_cb(list, words_scroll_cb, LV_EVENT_SCROLL, nullptr);
    lv_obj_update_layout(list);
    lv_obj_send_event(list, LV_EVENT_SCROLL, nullptr);   // a list that fits needs no scrolling
    show(scr);
}

// ---------------------------------------------------------------- backup options
// Wallet options -> Back up, and Seed ready -> More ways to back up: the ways
// to copy the seed off the device. Nothing secret is shown here; each way
// starts with the offline warning.
static void build_backup_options() {
    lv_obj_t *scr = screen();
    backup_kind = 0;
    topbar(scr, "Back up", backup_exit_cb);
    const int RH = 58;
    struct Row { const char *icon, *title, *sub; lv_event_cb_t cb; };
    const Row rows[] = {
        {ICON_SIGN, "Words", "On paper or in metal", backup_words_cb},
        {ICON_QR, "SeedQR", "Copy it onto a card", backup_existing_cb},
        {ICON_HASH, "Word numbers", "For a metal backup", backup_numbers_cb},
        {ICON_WASHER, "Hole punch", "Dots in steel washers", backup_punch_cb},
    };
    const int n = 4;
    lv_obj_t *c = card(scr, CW, n * RH + n - 1);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_set_style_clip_corner(c, true, 0);
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, BAR + 8);
    for (int i = 0; i < n; i++) {
        if (i) divider(c, i * (RH + 1) - 1);
        lv_obj_t *r = list_row(c, rows[i].icon, rows[i].title, rows[i].sub, rows[i].cb, nullptr);
        lv_obj_set_height(r, RH);
        lv_obj_align(r, LV_ALIGN_TOP_MID, 0, i * (RH + 1));
    }
    show(scr);
}

// Each word as its place in the BIP-39 word list, counted from 1 (abandon is 0001,
// zoo is 2048) and always four digits, for number punches on metal. The word
// is beside it to check against. Not the SeedQR's numbers: those count from 0.
static void to_backup_options_cb(lv_event_t *) { ui_goto(UI_BACKUP_OPTIONS); }
static void build_backup_numbers() {
    lv_obj_t *scr = screen();
    topbar(scr, "Word numbers", to_backup_options_cb);
    uint16_t idx[24];
    seed_word_indexes(pending, idx);
    lv_obj_t *list = scroll_area(scr, BAR + 4);
    lv_obj_set_style_pad_bottom(list, M - 4, 0);
    lv_obj_align(para(list, "Each word's place in the BIP-39 word list, 1 to 2048.", &inter_13, TEXT_3), LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_t *c = card(list, CW, new_words * 44 + 16);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, 44);
    for (int w = 0; w < new_words; w++) {
        char num[12];
        snprintf(num, sizeof(num), "%d", w + 1);
        lv_obj_t *n = text(c, num, &inter_15, TEXT_3, LV_TEXT_ALIGN_RIGHT);
        lv_obj_set_width(n, 26);
        lv_obj_align(n, LV_ALIGN_TOP_LEFT, 0, w * 44 + 6);
        snprintf(txt_words[w], sizeof(txt_words[w]), "%04d", idx[w] + 1);
        lv_obj_t *t = text(c, "", &mono_22, TEXT, LV_TEXT_ALIGN_LEFT);
        lv_label_set_text_static(t, txt_words[w]);
        lv_obj_align(t, LV_ALIGN_TOP_LEFT, 40, w * 44 + 2);
        lv_obj_align(text(c, seed_word(idx[w]), &inter_13, TEXT_3, LV_TEXT_ALIGN_RIGHT), LV_ALIGN_TOP_RIGHT, 0, w * 44 + 8);
        if (w) divider(c, w * 44 - 6);
    }
    secure_zero(idx, sizeof(idx));
    place_bottom(btn_primary(scr, "Done", backup_exit_cb));
    show(scr);
}

// ---------------------------------------------------------------- hole punch
// Back up -> Hole punch: the seed as center punch dots in steel washers, one
// washer per word (washer.h has the layout). A few pages first say what it
// takes and how it works, word -> number -> four digits -> dots in four
// quarters; then each washer's front and back are drawn to copy, so nobody has
// to work the dots out. The cross on the screen is the one drawn on paper.
static void punch_draw_cb(lv_event_t *e) {
    const PunchView *v = (const PunchView *)lv_event_get_user_data(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords((lv_obj_t *)lv_event_get_target(e), &a);
    const int cx = (a.x1 + a.x2) / 2, cy = (a.y1 + a.y2) / 2;
    auto px = [&](float hundredths) { return (int)lroundf(hundredths * v->px / 100.0f); };
    const lv_color_t line = LV_COLOR_MAKE(0xC4, 0xCE, 0xD6), edge = LV_COLOR_MAKE(0x8A, 0x97, 0x9E);
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_opa = LV_OPA_COVER;
    auto bar = [&](int x1, int y1, int x2, int y2) {
        lv_area_t r = {x1, y1, x2, y2};
        d.radius = 0; d.border_width = 0; d.bg_color = line;
        lv_draw_rect(layer, &d, &r);
    };
    auto disc = [&](int x, int y, int r, lv_color_t fill, lv_color_t border, int bw) {
        lv_area_t c = {cx + x - r, cy + y - r, cx + x + r, cy + y + r};
        d.radius = LV_RADIUS_CIRCLE; d.bg_color = fill;
        d.border_width = bw; d.border_color = border; d.border_opa = LV_OPA_COVER;
        lv_draw_rect(layer, &d, &c);
    };
    // the paper's cross, to the edges; then the washer, its rim (kept clear) paler than where the dots go
    bar(a.x1, cy, a.x2, cy);
    bar(cx, a.y1, cx, a.y2);
    disc(0, 0, px(WASHER_R), LV_COLOR_MAKE(0xEC, 0xEF, 0xF1), edge, 1);
    disc(0, 0, px(WASHER_CLEAR), LV_COLOR_MAKE(0xD3, 0xDB, 0xE0), LV_COLOR_MAKE(0xB4, 0xBE, 0xC5), 1);
    disc(0, 0, px(WASHER_HOLE), lv_color_white(), edge, 1);
    bar(cx - px(WASHER_HOLE) + 1, cy, cx + px(WASHER_HOLE) - 1, cy);
    bar(cx, cy - px(WASHER_HOLE) + 1, cx, cy + px(WASHER_HOLE) - 1);
    WasherDot dots[WASHER_FRONT_MAX];
    int n = v->number ? washer_front(v->number, dots) : v->back ? washer_back(v->back, dots) : 0;
    if (!n && v->mark) n = washer_front(1, dots) ? 1 : 0;   // the 12 o'clock dot alone
    const int r = LV_MAX(1, (int)(62 * v->px / 100.0f));
    for (int i = 0; i < n; i++)
        disc(px(dots[i].x), px(dots[i].y), r, i == 0 && !v->back ? ACCENT : TEXT, TEXT, 0);
    secure_zero(dots, sizeof(dots));
    if (v->arrow) {   // clockwise, outside the first quarter
        lv_draw_arc_dsc_t arc;
        lv_draw_arc_dsc_init(&arc);
        arc.color = ACCENT; arc.width = 2; arc.center.x = cx; arc.center.y = cy;
        arc.radius = px(WASHER_R) + 7; arc.start_angle = 288; arc.end_angle = 340;
        lv_draw_arc(layer, &arc);
        lv_draw_line_dsc_t ld;
        lv_draw_line_dsc_init(&ld);
        ld.color = ACCENT; ld.width = 2;
        const int ex = cx + (int)lroundf((arc.radius - 1) * 0.94f), ey = cy - (int)lroundf((arc.radius - 1) * 0.342f);
        ld.p1.x = ex; ld.p1.y = ey; ld.p2.x = ex - 7; ld.p2.y = ey - 2; lv_draw_line(layer, &ld);
        ld.p2.x = ex + 2; ld.p2.y = ey - 7; lv_draw_line(layer, &ld);
    }
}

// A white band across the screen with the washer in its middle; punch_view says what is on it.
static lv_obj_t *punch_band(lv_obj_t *scr, int y, int h, float px) {
    punch_view.px = px;
    lv_obj_t *b = lv_obj_create(scr);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, W, h);
    lv_obj_set_pos(b, 0, y);
    lv_obj_set_style_bg_color(b, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(b, BORDER, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_border_side(b, (lv_border_side_t)(LV_BORDER_SIDE_TOP | LV_BORDER_SIDE_BOTTOM), 0);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(b, punch_draw_cb, LV_EVENT_DRAW_MAIN, &punch_view);
    if (punch_view.mark) {
        lv_obj_t *f = text(b, "first", &inter_13, ACCENT, LV_TEXT_ALIGN_LEFT);
        lv_obj_align(f, LV_ALIGN_CENTER, 24, -(int)lroundf(WASHER_R * px / 100.0f) + 4);
    }
    return b;
}

// The number's digits, each in the corner of its quarter (clockwise from the top right). `buf`: four strings that outlive the screen.
static void punch_corners(lv_obj_t *band, int number, char buf[][12], const lv_font_t *f) {
    const int digits[4] = {number / 1000, number / 100 % 10, number / 10 % 10, number % 10};
    const lv_align_t where[4] = {LV_ALIGN_TOP_RIGHT, LV_ALIGN_BOTTOM_RIGHT, LV_ALIGN_BOTTOM_LEFT, LV_ALIGN_TOP_LEFT};
    for (int q = 0; q < 4; q++) {
        snprintf(buf[q], 12, "%d", digits[q]);
        lv_obj_t *t = text(band, "", f, TEXT, LV_TEXT_ALIGN_CENTER);
        lv_label_set_text_static(t, buf[q]);
        lv_obj_align(t, where[q], q < 2 ? -12 : 12, q == 0 || q == 3 ? 4 : -4);
    }
}

// "crew -> 0 4 1 1": the word, then its number with a box per digit. `word` and `buf` (four strings) outlive the screen.
static lv_obj_t *punch_chain(lv_obj_t *scr, const char *word, int number, char buf[][12]) {
    lv_obj_t *row = lv_obj_create(scr);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_SIZE_CONTENT, 28);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 4, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *w = text(row, "", &inter_15, TEXT_2, LV_TEXT_ALIGN_LEFT);
    lv_label_set_text_static(w, word);
    lv_obj_set_style_pad_hor(text(row, ICON_ARROW_RIGHT, &inter_15, TEXT_3), 4, 0);
    const int digits[4] = {number / 1000, number / 100 % 10, number / 10 % 10, number % 10};
    for (int q = 0; q < 4; q++) {
        lv_obj_t *box = lv_obj_create(row);
        lv_obj_remove_style_all(box);
        lv_obj_set_size(box, 22, 26);
        lv_obj_set_style_radius(box, 6, 0);
        lv_obj_set_style_bg_color(box, SURFACE_2, 0);
        lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
        snprintf(buf[q], 12, "%d", digits[q]);
        lv_obj_t *t = text(box, "", &mono_16, TEXT);
        lv_label_set_text_static(t, buf[q]);
        lv_obj_center(t);
    }
    return row;
}

void ui_punch_next() {
    if (ui_current() == UI_BACKUP_PUNCH_INTRO) {
        if (punch_step < 4) { punch_step++; ui_goto(UI_BACKUP_PUNCH_INTRO); }
        else { punch_i = 0; punch_back = false; ui_goto(UI_BACKUP_PUNCH); }
    } else if (ui_current() == UI_BACKUP_PUNCH) {
        if (!punch_back) { punch_back = true; ui_goto(UI_BACKUP_PUNCH); }
        else if (punch_i + 1 < new_words) { punch_i++; punch_back = false; ui_goto(UI_BACKUP_PUNCH); }
        else ui_goto(backup_existing ? UI_WALLET_OPTIONS : UI_SEED_READY);
    }
}
void ui_punch_prev() {
    if (ui_current() == UI_BACKUP_PUNCH_INTRO) {
        if (punch_step > 0) { punch_step--; ui_goto(UI_BACKUP_PUNCH_INTRO); }
        else ui_goto(UI_BACKUP_OPTIONS);
    } else if (ui_current() == UI_BACKUP_PUNCH) {
        if (punch_back) { punch_back = false; ui_goto(UI_BACKUP_PUNCH); }
        else if (punch_i > 0) { punch_i--; punch_back = true; ui_goto(UI_BACKUP_PUNCH); }
        else { punch_step = 4; ui_goto(UI_BACKUP_PUNCH_INTRO); }
    }
}
static void punch_next_cb(lv_event_t *) { ui_punch_next(); }
static void punch_prev_cb(lv_event_t *) { ui_punch_prev(); }

// Before the first washer, once: what it takes, where a word's number comes from, how it becomes dots, the
// 12 o'clock dot (first, and alone at the edge), and the back. The example is
// the list's last word, never the seed's.
static void build_punch_intro() {
    static char ex[4][12], corner[4][12];
    lv_obj_t *scr = screen();
    punch_view = {};
    if (punch_step == 0) {
        topbar(scr, "You need", punch_prev_cb);
        static char washers[24];
        snprintf(washers, sizeof(washers), "%d steel washers", new_words);
        struct Row { const char *title, *sub; };
        const Row rows[] = {
            {washers, "Stainless, M8 or larger"},
            {"A center punch", "Automatic: press until it clicks"},
            {"Paper and a pen", "For a cross to work on"},
        };
        const int RH = 56;
        lv_obj_t *c = card(scr, CW, 3 * RH + 2);
        lv_obj_set_style_pad_all(c, 0, 0);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_align(c, LV_ALIGN_TOP_MID, 0, BAR + 8);
        for (int i = 0; i < 3; i++) {
            if (i) divider(c, i * (RH + 1) - 1);
            lv_obj_set_pos(text(c, rows[i].title, &inter_17_semi, TEXT, LV_TEXT_ALIGN_LEFT), CARD_PX, i * (RH + 1) + 9);
            lv_obj_set_pos(text(c, rows[i].sub, &inter_13, TEXT_3, LV_TEXT_ALIGN_LEFT), CARD_PX, i * (RH + 1) + 31);
        }
    } else if (punch_step == 1) {
        topbar(scr, "Word numbers", punch_prev_cb);
        lv_obj_align(para(scr, "Every seed word has a number: its place in the BIP-39 word list.", &inter_13, TEXT_2),
                     LV_ALIGN_TOP_MID, 0, BAR + 4);
        struct Row { const char *number, *word; };
        const Row rows[] = {{"0001", "abandon"}, {"0002", "ability"}, {"0003", "able"}, {"...", ""}, {"2048", "zoo"}};
        const int RH = 28;
        lv_obj_t *c = card(scr, CW, 5 * RH + 12);
        lv_obj_set_style_pad_all(c, 0, 0);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_align(c, LV_ALIGN_TOP_MID, 0, BAR + 46);
        for (int i = 0; i < 5; i++) {
            lv_obj_set_pos(text(c, rows[i].number, &mono_16, TEXT, LV_TEXT_ALIGN_LEFT), CARD_PX, 6 + i * RH + 4);
            lv_obj_set_pos(text(c, rows[i].word, &inter_15, TEXT_2, LV_TEXT_ALIGN_LEFT), CARD_PX + 64, 6 + i * RH + 4);
        }
    } else if (punch_step == 2) {
        topbar(scr, "How it works", punch_prev_cb);
        lv_obj_align(punch_chain(scr, "zoo", 2048, ex), LV_ALIGN_TOP_MID, 0, BAR + 2);
        punch_view.number = 2048; punch_view.mark = true; punch_view.arrow = true;
        lv_obj_t *b = punch_band(scr, BAR + 34, 150, 5.4f);
        lv_obj_delete(lv_obj_get_child(b, 0));       // "first" is the next page's; the arrow goes there
        punch_corners(b, 2048, corner, &mono_22);
        lv_obj_align(text(scr, "Its number, one digit per quarter", &inter_13, TEXT_2), LV_ALIGN_TOP_MID, 0, BAR + 188);
    } else if (punch_step == 3) {
        topbar(scr, "Start at the top", punch_prev_cb);
        punch_view.mark = true;
        punch_band(scr, BAR + 4, 144, 5.2f);
        lv_obj_align(para(scr, "Punch the top dot first. It marks the front and 12 o'clock.\nNo other dot near the edge.",
                          &inter_13, TEXT_2), LV_ALIGN_TOP_MID, 0, BAR + 153);
    } else {
        topbar(scr, "The back", punch_prev_cb);
        punch_view.back = 3;
        punch_band(scr, BAR + 4, 112, 4.1f);
        lv_obj_align(para(scr, "Turn the washer over and punch which word it is: one dot for the first, as many as "
                               "there are words for the last.", &inter_13, TEXT_2), LV_ALIGN_TOP_MID, 0, BAR + 124);
    }
    place_bottom(btn_primary(scr, punch_step == 4 ? "Start" : "Next", punch_next_cb));
    show(scr);
}

// One side of one washer. Front: the word, its number digit by digit, and the
// dots, each quarter's digit in its corner. Back: the word's place as dots.
static void build_punch() {
    lv_obj_t *scr = screen();
    char title[32];
    snprintf(title, sizeof(title), "Washer %d of %d", punch_i + 1, new_words);
    topbar(scr, title, to_backup_options_cb);
    uint16_t idx[24];
    seed_word_indexes(pending, idx);
    const int number = idx[punch_i] + 1;
    punch_view = {};
    if (!punch_back) {
        snprintf(txt_tail, sizeof(txt_tail), "%d. %s", punch_i + 1, seed_word(idx[punch_i]));
        lv_obj_align(punch_chain(scr, txt_tail, number, txt_words), LV_ALIGN_TOP_MID, 0, BAR + 2);
        punch_view.number = number; punch_view.mark = true;
        punch_corners(punch_band(scr, BAR + 34, 166, 6.1f), number, txt_words + 4, &mono_22);
    } else {
        snprintf(txt_tail, sizeof(txt_tail), "Back: word %d, %d %s", punch_i + 1, punch_i + 1, punch_i ? "dots" : "dot");
        lv_obj_t *t = text(scr, "", &inter_15, TEXT_2);
        lv_label_set_text_static(t, txt_tail);
        lv_obj_align(t, LV_ALIGN_TOP_MID, 0, BAR + 7);
        punch_view.back = punch_i + 1;
        punch_band(scr, BAR + 34, 166, 6.1f);
    }
    secure_zero(idx, sizeof(idx));
    bool last = punch_back && punch_i + 1 == new_words;
    lv_obj_t *prev = btn_ghost(scr, ICON_LEFT, punch_prev_cb, nullptr, TEXT);
    bottom_pair(prev, btn_primary(scr, last ? "Done" : punch_back ? "Next washer" : "Back side", punch_next_cb));
    lv_obj_set_width(prev, 48);
    lv_obj_set_width(lv_obj_get_child(scr, -1), CW - 48 - 8);
    show(scr);
}

// "Use it" on Child (or on its Seed ready after Words): the child replaces the
// loaded seed, like Forget seed and then loading the child by hand. The seed,
// its passphrase and its multisig wallet are gone until the seed is loaded again.
// "Use it" on a new seed's Seed ready loads it the same way (nothing is loaded then).
void ui_seed_use() {
    if (ui_current() != UI_SEED_READY && (ui_current() != UI_CHILD_READY || !child_seed)) return;
    bool child = child_seed;
    psbt_clear();
    multisig_clear();
    ms_confirmed = false;
    bool ok = wallet_load(pending);
    if (ok && child) {
        snprintf(loaded_child, sizeof(loaded_child), "%s", child_num);
        wallet_fingerprint(loaded_child_fp);
    }
    new_seed_wipe();
    ui_goto(ok ? UI_WALLET : UI_HOME);
}
static void seed_use_cb(lv_event_t *e) {
    lv_label_set_text(lv_obj_get_child(lv_event_get_target_obj(e), 0), "Loading" "\xE2\x80\xA6");
    lv_refr_now(nullptr);
    ui_seed_use();
}

static void go_cb_child_index(lv_event_t *) { ui_goto(UI_CHILD_INDEX); }

// ---------------------------------------------------------------- seed ready
// The end of New seed. Use it loads the seed; Enter words wipes it and types
// it in again from the backup, which tests what was written down.
// The fingerprint (PBKDF2) is worked out before the screen is built, so
// "Seed ready" never shows without it; coming back from the Back up menu it
// is the one already worked out. A new seed's screen sits a little higher,
// for the link to that menu: the same one as in Wallet options, for this seed.
static void build_seed_ready() {
    if (!ready_fp[0]) {
        char fp[9];
        seed_fingerprint_hex(pending, fp);
        snprintf(ready_fp, sizeof(ready_fp), "%.4s %.4s", fp, fp + 4);
    }
    const char *spaced = ready_fp;
    const int up = child_seed ? 0 : 16;
    lv_obj_t *scr = screen();
    lv_obj_align(icon_badge(scr, ICON_CHECK, GREEN, GREEN_DIM, 52), LV_ALIGN_TOP_MID, 0, 28 - up);
    char title[32];
    if (child_seed) snprintf(title, sizeof(title), "Child #%s ready", child_num);
    else snprintf(title, sizeof(title), "Seed ready");
    lv_obj_align(text(scr, title, &rethink_24, TEXT), LV_ALIGN_TOP_MID, 0, 92 - up);
    lv_obj_align(fingerprint_pill(scr, spaced), LV_ALIGN_TOP_MID, 0, 136 - up);
    char note[128];
    if (child_seed) snprintf(note, sizeof(note), "Note #%s and this fingerprint with your main seed's backup.", child_num);
    else snprintf(note, sizeof(note), "Write this fingerprint on your backup. Use it now, or enter your words to test your backup.");
    lv_obj_align(para(scr, note, &inter_13, TEXT_3), LV_ALIGN_TOP_MID, 0, 180 - up);
    if (child_seed) bottom_pair(btn_ghost(scr, "Done", to_home_cb, nullptr, TEXT), btn_primary(scr, "Use it", seed_use_cb));
    else {
        lv_obj_align(quiet_link(scr, "More ways to back up", go_cb, GO(UI_BACKUP_OPTIONS)), LV_ALIGN_TOP_MID, 0, 222);
        // "Enter words" needs more than the usual narrow left button; "Use it" needs little.
        lv_obj_t *words = btn_ghost(scr, "Enter words", retype_cb, nullptr, TEXT), *use = btn_primary(scr, "Use it", seed_use_cb);
        bottom_pair(words, use);
        lv_obj_set_width(words, 120);
        lv_obj_set_width(use, CW - 120 - 8);
    }
    show(scr);
}

// Export on Child #n: a list of where the child goes. Words first, as every
// wallet takes them: the New seed flow. A wallet on a phone scans a
// Standard SeedQR (BlueWallet skips Compact), a signing device such as
// SeedSigner or Jade a Compact one. Each goes through the warning first.
void ui_child_export(ChildExport how) {
    if (ui_current() != UI_CHILD_EXPORT || !child_seed) return;
    child_out = how != CHILD_WORDS;
    child_compact = how == CHILD_DEVICE;
    ui_goto(UI_BACKUP_WARNING);
}
static void to_child_ready_cb(lv_event_t *) { ui_goto(UI_CHILD_READY); }
static void to_child_export_cb(lv_event_t *) { ui_goto(UI_CHILD_EXPORT); }
static void child_export_cb(lv_event_t *e) { ui_child_export((ChildExport)(intptr_t)lv_event_get_user_data(e)); }

static void build_child_export() {
    lv_obj_t *scr = screen();
    char title[32];
    snprintf(title, sizeof(title), "Export child #%s", child_num);
    if (lv_text_get_width(title, strlen(title), &inter_17_semi, 0) > W - 2 * 52) snprintf(title, sizeof(title), "Export child");
    topbar(scr, title, to_child_ready_cb);
    const int RH = 60;
    struct Row { const char *icon, *title, *sub; ChildExport how; };
    const Row rows[] = {
        {ICON_KEY, "Words", "Write them down", CHILD_WORDS},   // first: every wallet takes them
        {ICON_WALLET, "Phone wallet", "Standard SeedQR", CHILD_PHONE},
        {ICON_SIGN, "Signing device", "Compact SeedQR", CHILD_DEVICE},
    };
    lv_obj_t *c = card(scr, CW, 3 * RH + 2 + 2);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_set_style_clip_corner(c, true, 0);
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, BAR + 2);
    for (int i = 0; i < 3; i++) {
        if (i) divider(c, i * (RH + 1) - 1);
        lv_obj_t *r = list_row(c, rows[i].icon, rows[i].title, rows[i].sub, child_export_cb, (void *)(intptr_t)rows[i].how);
        lv_obj_set_height(r, RH);
        lv_obj_align(r, LV_ALIGN_TOP_MID, 0, i * (RH + 1));
    }
    show(scr);
}

// The child as the QR its row asked for, titled with the row's name.
static void build_child_qr() {
    lv_obj_t *scr = screen();
    topbar(scr, child_compact ? "Signing device" : "Phone wallet", to_child_export_cb);
    if (!backup_make_qr(!child_compact)) {
        lv_obj_align(para(scr, "The QR code couldn't be made. Export the words instead."), LV_ALIGN_TOP_MID, 0, BAR + 60);
    } else {
        const int cell = 180 / qr_n;
        whole_view = {0, 0, qr_n, qr_n, cell, false, 0, 0, qr_n, qr_n, false};
        lv_obj_t *c = white_card(scr, qr_n * cell + 17, qr_n * cell + 17);
        lv_obj_align(c, LV_ALIGN_TOP_MID, 0, BAR + 2);
        lv_obj_center(grid(c, &whole_view));
    }
    place_bottom(btn_primary(scr, "Done", to_home_cb));
    show(scr);
}

// Child #n, right after the keypad: its fingerprint, then Use it to sign with
// it here, or Export to hand it to another wallet (as a QR, or its words).
// Signing here needs no words: the seed and the number make the child again.
// Like Seed ready, the fingerprint is worked out before the screen is built.
static void build_child_ready() {
    char fp[9], spaced[12];
    seed_fingerprint_hex(pending, fp);
    snprintf(spaced, sizeof(spaced), "%.4s %.4s", fp, fp + 4);
    lv_obj_t *scr = screen();
    char title[24];
    snprintf(title, sizeof(title), "Child #%s", child_num);
    topbar(scr, title, go_cb_child_index);
    lv_obj_align(fingerprint_pill(scr, spaced), LV_ALIGN_TOP_MID, 0, BAR + 28);
    char note[96];
    snprintf(note, sizeof(note), "Your seed and #%s make this child again. No words to write down.", child_num);
    lv_obj_align(para(scr, note, &inter_13, TEXT_2), LV_ALIGN_TOP_MID, 0, BAR + 84);
    lv_obj_align(para(scr, "Use it replaces your seed. To go back, load your seed again.", &inter_13, TEXT_3),
                 LV_ALIGN_TOP_MID, 0, BAR + 136);
    bottom_pair(btn_ghost(scr, "Export", go_cb, GO(UI_CHILD_EXPORT), TEXT), btn_primary(scr, "Use it", seed_use_cb));
    show(scr);
}

static void handle_confirm_payload(QrPayload &p) {
    SeedEntropy e;
    SeedQrResult r = seedqr_decode(p.data, p.len, p.mode == QR_MODE_BYTE, &e);
    memset(&p, 0, sizeof(p));
    bool same = r == SEEDQR_OK && e.len == pending.len && memcmp(e.bytes, pending.bytes, e.len) == 0;
    seedqr_wipe(&e);
    if (same && !backup_existing) {          // a seed just made: it isn't loaded, so back to Seed ready
        scan_stop();
        ui_goto(UI_SEED_READY);
        return;
    }
    if (same) {
        scan_stop();
        new_seed_wipe();
        fresh_backup = true;
        ui_goto(UI_WALLET);
        return;
    }
    if (r == SEEDQR_OK) scan_status("Wrong seed", "This card has another seed", RED);
    else if (r == SEEDQR_BAD_CHECKSUM || r == SEEDQR_BAD_WORD_INDEX) scan_status("Damaged QR", "Check the squares again", RED);
    else scan_status("No seed found", "Some squares look off", AMBER);
}

// ---------------------------------------------------------------- BIP-85 child seed
// A child of the loaded seed (bip85.h), handed out like a new seed: the same
// warning, words and Seed ready. Same seed and number, same child.
// Always 12 words, like New seed.
static void child_start_cb(lv_event_t *) {
    strcpy(child_num, "0");
    child_failed = false;
    ui_goto(UI_CHILD_INDEX);
}

static lv_obj_t *child_num_lbl;

void ui_child_digit(int k) {
    size_t n = strlen(child_num);
    if (k < 0) {                                     // Del
        if (n > 1) child_num[n - 1] = 0;
        else strcpy(child_num, "0");
    } else {
        char next[12];
        snprintf(next, sizeof(next), "%s%c", strcmp(child_num, "0") ? child_num : "", char('0' + k));
        // Hardened index: a digit that would pass 2147483647 is ignored.
        if (strlen(next) <= 10 && strtoull(next, nullptr, 10) <= BIP85_MAX_INDEX) strcpy(child_num, next);
    }
    if (ui_current() != UI_CHILD_INDEX) return;
    if (child_failed) { child_failed = false; ui_goto(UI_CHILD_INDEX); }   // drop the failure note
    else lv_label_set_text(child_num_lbl, child_num);
}
const char *ui_child_number() { return child_num; }
static void digit_cb(lv_event_t *e) { ui_child_digit((int)(intptr_t)lv_event_get_user_data(e)); }

static void digit_key(lv_obj_t *scr, int x, int y, int w, int h, const char *s, int k) {
    lv_obj_center(text(key_button(scr, x, y, w, h, digit_cb, k), s, k < 0 ? &inter_15 : &mono_22, TEXT));
}

static void child_continue_cb(lv_event_t *) { ui_child_seed((uint32_t)strtoul(child_num, nullptr, 10)); }

static void build_child_index() {
    lv_obj_t *scr = screen();
    topbar(scr, "Child number", to_menu_cb);
    // The number and what it does (or why it failed), then a phone-style keypad
    // whose last key is OK, so no separate button has to squeeze in below.
    child_num_lbl = text(scr, child_num, &mono_26, TEXT);
    lv_obj_align(child_num_lbl, LV_ALIGN_TOP_MID, 0, BAR + 4);
    lv_obj_align(text(scr, child_failed ? "Couldn't make it. Try again." : "Each number, another seed",
                      &inter_13, child_failed ? RED : TEXT_3),
                 LV_ALIGN_TOP_MID, 0, BAR + 40);
    const int GAP = 8, KW = (CW - 2 * GAP) / 3, KH = 40, Y0 = H - M - 4 * KH - 3 * GAP;
    for (int i = 0; i < 9; i++) {
        char d[2] = {char('1' + i), 0};
        digit_key(scr, M + (i % 3) * (KW + GAP), Y0 + (i / 3) * (KH + GAP), KW, KH, d, i + 1);
    }
    const int Y3 = Y0 + 3 * (KH + GAP);
    digit_key(scr, M, Y3, KW, KH, "Del", -1);
    digit_key(scr, M + KW + GAP, Y3, KW, KH, "0", 0);
    lv_obj_t *ok = key_button(scr, M + 2 * (KW + GAP), Y3, KW, KH, child_continue_cb, 0);
    lv_obj_set_style_bg_color(ok, TEXT, 0);
    lv_obj_set_style_border_width(ok, 0, 0);
    lv_obj_set_style_bg_color(ok, TEXT_2, LV_STATE_PRESSED);
    lv_obj_center(text(ok, "OK", &inter_17_semi, BG));
    show(scr);
}

void ui_child_seed(uint32_t index) {
    new_seed_wipe();
    new_words = 12;
    if (!wallet_has_seed() || !bip85_bip39_entropy(*wallet_root(), new_words, index, &pending)) {
        seedqr_wipe(&pending);
        child_failed = true;
        ui_goto(UI_CHILD_INDEX);
        return;
    }
    snprintf(child_num, sizeof(child_num), "%u", unsigned(index));
    child_seed = true;
    backup_cancel = UI_CHILD_INDEX;
    ui_goto(UI_CHILD_READY);
}

// ---------------------------------------------------------------- transaction
static void discard_psbt_cb(lv_event_t *) {
    psbt_clear();
    ui_goto(UI_WALLET);
}

static void scan_descriptor_cb(lv_event_t *) {
    psbt_clear();
    ui_goto(UI_SCAN);
}

static void build_psbt_error() {
    lv_obj_t *scr = screen();
    bool sus = review.error == PSBT_SUSPICIOUS, desc = review.error == PSBT_NEEDS_DESCRIPTOR;
    lv_obj_align(icon_badge(scr, ICON_WARNING, sus ? RED : AMBER, sus ? RED_DIM : AMBER_DIM, 64), LV_ALIGN_TOP_MID, 0, 44);
    lv_obj_align(text(scr, sus ? "Don't sign this" : desc ? "Scan the wallet" : "Can't sign this", &rethink_24, TEXT),
                 LV_ALIGN_TOP_MID, 0, 126);
    lv_obj_align(para(scr, psbt_error_text(review.error)), LV_ALIGN_TOP_MID, 0, 162);
    // The Sign scanner takes the descriptor too.
    if (desc) bottom_pair(btn_ghost(scr, "Back", discard_psbt_cb, nullptr, TEXT), btn_primary(scr, "Scan it", scan_descriptor_cb));
    else place_bottom(btn_primary(scr, "Back to wallet", discard_psbt_cb));
    show(scr);
}

static int recipient_count() {
    int n = 0;
    for (int i = 0; i < review.n_outputs; i++)
        if (!review.outputs[i].is_change && !review.outputs[i].is_self) n++;
    return n;
}

static lv_color_t fee_color(lv_color_t normal) {
    return review.fee_level == FEE_VERY_HIGH ? RED : review.fee_level == FEE_HIGH ? AMBER : normal;
}

// What tripped the fee level: its share of the amount if that did, else the rate.
static void fee_warning(char *out, size_t cap, uint64_t send) {
    const char *pre = review.fee_level == FEE_VERY_HIGH ? ICON_WARNING "  Fee is" : "High fee:";
    uint64_t share = review.fee_level == FEE_VERY_HIGH ? 2 : 10;
    if (!send) snprintf(out, cap, "%s more than the amount", pre);
    else if (review.fee * share >= send)
        snprintf(out, cap, "%s %llu%% of the amount", pre, (unsigned long long)(review.fee * 100 / send));
    else {
        char rate[24];
        fmt_btc(review.fee_rate, rate, sizeof(rate));
        snprintf(out, cap, "%s %s/vB", review.fee_level == FEE_VERY_HIGH ? ICON_WARNING "  Fee rate is" : "High fee rate:", rate);
    }
}

static void build_psbt_overview() {
    lv_obj_t *scr = screen();
    if (review.ms_m) {   // from the multisig wallet: "2 OF 3"
        char ms[16];
        snprintf(ms, sizeof(ms), "%d OF %d", review.ms_m, review.ms_n);
        topbar(scr, "Review", discard_psbt_cb, ms, ACCENT, ACCENT_DIM);
    } else {
        topbar(scr, "Review", discard_psbt_cb);
    }

    bool self_only = review.spend == 0;
    uint64_t headline = self_only ? review.self : review.spend;
    char cap[48];
    snprintf(cap, sizeof(cap), "%s%s", self_only ? "TO YOURSELF" : "YOU'RE SENDING", review.testnet ? "  \xC2\xB7  TESTNET" : "");
    lv_obj_t *cl = caption(scr, cap);
    if (review.testnet) lv_obj_set_style_text_color(cl, AMBER, 0);
    lv_obj_align(cl, LV_ALIGN_TOP_MID, 0, BAR + 12);
    lv_obj_align(amount(scr, headline, TEXT), LV_ALIGN_TOP_MID, 0, BAR + 32);

    int nrec = recipient_count();
    char rec[8], fee[40], chg[40];
    snprintf(rec, sizeof(rec), "%d", nrec);
    fmt_btc(review.fee, fee, sizeof(fee));
    fmt_btc(review.change, chg, sizeof(chg));
    // Amber if some of it is far down its list: its address screen says why.
    bool far_change = false;
    for (int i = 0; i < review.n_outputs; i++) far_change = far_change || (review.outputs[i].is_change && review.outputs[i].far);
    const KvRow rows[] = {
        {nrec == 1 ? "Recipient" : "Recipients", rec, TEXT, false},
        {"Fee", fee, fee_color(TEXT), true},
        {"Change", review.change ? chg : "None", review.change ? (far_change ? AMBER : GREEN) : TEXT_3, true},
    };
    kv_card(scroll_area(scr, BAR + 92), rows, 3);

    out_index = 0;
    place_bottom(btn_primary(scr, "Check addresses", go_cb, GO(UI_PSBT_OUTPUT)));
    show(scr);
}

// Address in groups of four, alternating brightness so it can be compared
// chunk by chunk against the wallet. Four groups per line. Returns the height.
static int address_chunks(lv_obj_t *parent, const char *a) {
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(box, 6, 0);
    lv_obj_set_style_pad_row(box, 4, 0);
    lv_obj_align(box, LV_ALIGN_TOP_LEFT, 0, 20);
    size_t n = strlen(a);
    for (size_t g = 0; g * 4 < n; g++) {
        char chunk[5];
        snprintf(chunk, sizeof(chunk), "%.4s", a + g * 4);
        text(box, chunk, &mono_16, (g % 2) ? TEXT_2 : TEXT, LV_TEXT_ALIGN_LEFT);
    }
    lv_obj_update_layout(box);
    return lv_obj_get_height(box);
}

void ui_next_output() {
    if (out_index + 1 < review.n_outputs) { out_index++; ui_goto(UI_PSBT_OUTPUT); }
    else ui_goto(UI_PSBT_SIGN);
}

static void next_output_cb(lv_event_t *) { ui_next_output(); }
static void prev_output_cb(lv_event_t *) {
    if (out_index > 0) { out_index--; ui_goto(UI_PSBT_OUTPUT); }
    else ui_goto(UI_PSBT_OVERVIEW);
}

static void build_psbt_output() {
    const PsbtOutput &o = review.outputs[out_index];
    lv_obj_t *scr = screen();
    char title[32];
    snprintf(title, sizeof(title), "Address %d of %d", out_index + 1, review.n_outputs);
    topbar(scr, title, prev_output_cb);

    bool ours = o.is_change || o.is_self;
    // Ours, but further down its list than a wallet app scans (psbt_review.h):
    // amber, with why and the path, and Cancel next to the way on.
    lv_color_t mine = o.far ? AMBER : GREEN, mine_dim = o.far ? AMBER_DIM : GREEN_DIM;
    const char *mark = o.far ? ICON_WARNING : ICON_CHECK;
    char label[40];
    snprintf(label, sizeof(label), "%s  %s", mark, o.is_change ? "YOUR CHANGE" : "YOUR ADDRESS");
    lv_obj_t *tag = ours ? chip(scr, label, mine, mine_dim) : chip(scr, "SENDING TO", TEXT_2, SURFACE_2);
    lv_obj_align(tag, LV_ALIGN_TOP_MID, 0, BAR + 8);
    lv_obj_align(amount(scr, o.amount, ours ? mine : TEXT), LV_ALIGN_TOP_MID, 0, BAR + 36);

    // The warning first, one short line so the address still shows without
    // scrolling. The path, which says how far down, follows the address.
    lv_obj_t *area = scroll_area(scr, BAR + 88);
    lv_obj_t *why = nullptr;
    if (o.far) {
        // plain text under the amber chip, its explanation: one warning, not two
        why = text(area, "Your wallet app may not find it", &inter_13, AMBER, LV_TEXT_ALIGN_CENTER);
        lv_obj_set_width(why, lv_pct(100));
        lv_obj_update_layout(why);
    }
    lv_obj_t *c = card(area, CW, 0);
    if (why) lv_obj_align(c, LV_ALIGN_TOP_LEFT, 0, lv_obj_get_height(why) + 8);
    // Ours: which of the wallet's two lists and where on it, as Verify address
    // says it, so it can't be read as the "Address 2 of 2" above.
    char cap[32] = "ADDRESS";
    if (ours) snprintf(cap, sizeof(cap), "%s ADDRESS #%u", o.is_change ? "CHANGE" : "RECEIVE", (unsigned)o.index);
    lv_obj_align(caption(c, cap), LV_ALIGN_TOP_LEFT, 0, 0);
    int h = 20 + address_chunks(c, o.address);
    if (o.far) {
        lv_obj_align(caption(c, "PATH"), LV_ALIGN_TOP_LEFT, 0, h + 10);
        lv_obj_t *path = para(c, o.path, &mono_16, TEXT);
        lv_obj_set_width(path, lv_pct(100));
        lv_obj_set_style_text_align(path, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_align(path, LV_ALIGN_TOP_LEFT, 0, h + 30);
        lv_obj_update_layout(path);
        h += 30 + lv_obj_get_height(path);
    }
    lv_obj_set_height(c, h + 2 * CARD_PY);

    bool last = out_index + 1 >= review.n_outputs;
    if (o.far) bottom_pair(btn_ghost(scr, "Cancel", discard_psbt_cb, nullptr, TEXT), btn_primary(scr, "Continue", next_output_cb));
    else place_bottom(btn_primary(scr, last ? "Continue" : "Next address", next_output_cb));
    show(scr);
}

// ---------------------------------------------------------------- sign
// The signed PSBT lives in the UR decoder's message: the decoder is done with
// it once a transaction is loaded (psbt_complete resets it), and is reset
// again only by the next scan, after Done has wiped the signed PSBT.
static uint8_t (&signed_buf)[sizeof(ur_dec.message)] = ur_dec.message;
static size_t signed_len;
static uint32_t signed_checksum;   // the UR message's, worked out once per signed PSBT
static lv_obj_t *swipe_hint;

bool ui_swipe_sign() {
    int n = psbt_sign();
    if (n <= 0) { review.error = n < 0 ? PSBT_TOO_BIG : PSBT_PARSE_FAILED; ui_goto(UI_PSBT_ERROR); return false; }
    signed_len = psbt_serialize(signed_buf, sizeof(signed_buf));
    psbt_clear();
    if (!signed_len) { review.error = PSBT_TOO_BIG; ui_goto(UI_PSBT_ERROR); return false; }
    ui_goto(UI_PSBT_SIGNED);
    return true;
}

static void swipe_cb(lv_event_t *e) {
    lv_obj_t *s = (lv_obj_t *)lv_event_get_target(e);
    int v = lv_slider_get_value(s);
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED) {
        int opa = 255 - v * 255 / 50;
        lv_obj_set_style_text_opa(swipe_hint, opa < 0 ? 0 : opa, 0);
        return;
    }
    if (v >= 96) ui_swipe_sign();
    else {
        lv_slider_set_value(s, 0, LV_ANIM_ON);   // not far enough: snap back
        lv_obj_set_style_text_opa(swipe_hint, LV_OPA_COVER, 0);
    }
}

// LVGL starts the fill inside the track's padding, which is there to keep the
// knob in; drawn as is, its round ends sit 28 px in from the track's and at
// the knob's centre. Widen it by the padding: track's edge to round the knob.
static void swipe_draw_cb(lv_event_t *e) {
    lv_draw_task_t *t = lv_event_get_draw_task(e);
    if (!t) return;                               // an empty fill: the bar still sends the event
    lv_draw_dsc_base_t *base = (lv_draw_dsc_base_t *)lv_draw_task_get_draw_dsc(t);
    if (base->part != LV_PART_INDICATOR || lv_draw_task_get_type(t) != LV_DRAW_TASK_TYPE_FILL) return;
    lv_draw_fill_dsc_t *f = lv_draw_task_get_fill_dsc(t);
    lv_area_t a;
    lv_draw_task_get_area(t, &a);                 // from inside the padding to the knob's centre
    lv_obj_t *sl = lv_event_get_target_obj(e);
    a.x1 -= lv_obj_get_style_pad_left(sl, LV_PART_MAIN);
    a.x2 += lv_obj_get_style_pad_right(sl, LV_PART_MAIN);
    lv_draw_rect_dsc_t r;
    lv_draw_rect_dsc_init(&r);
    r.bg_color = f->color;
    r.radius = f->radius;
    f->opa = LV_OPA_TRANSP;
    lv_draw_rect(base->layer, &r, &a);
}

static void back_to_outputs_cb(lv_event_t *) {
    out_index = review.n_outputs - 1;
    ui_goto(UI_PSBT_OUTPUT);
}

static void build_psbt_sign() {
    lv_obj_t *scr = screen();
    topbar(scr, "Confirm", back_to_outputs_cb);
    int top = BAR + 8;
    if (review.testnet) {
        lv_obj_align(chip(scr, "TESTNET", AMBER, AMBER_DIM), LV_ALIGN_TOP_MID, 0, BAR);
        top = BAR + 34;
    }

    uint64_t send = review.spend ? review.spend : review.self;
    char vals[3][40];
    fmt_btc(send, vals[0], sizeof(vals[0]));
    fmt_btc(review.fee, vals[1], sizeof(vals[1]));
    fmt_btc(send + review.fee, vals[2], sizeof(vals[2]));
    const KvRow rows[] = {
        {review.spend ? "Send" : "Move", vals[0], TEXT, false},
        {"Fee", vals[1], fee_color(TEXT_2), false},
        {"Total", vals[2], review.fee_level == FEE_VERY_HIGH ? RED : ACCENT, true},
    };
    lv_obj_t *c = kv_card(scr, rows, 3, &mono_16);
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, top);
    bool very_high = review.fee_level == FEE_VERY_HIGH;
    if (very_high) {
        lv_obj_set_style_border_color(c, RED, 0);
        lv_obj_set_style_border_width(c, 2, 0);
    }
    lv_obj_t *sl = lv_slider_create(scr);
    lv_obj_remove_style_all(sl);
    lv_obj_set_size(sl, CW, 56);
    lv_slider_set_range(sl, 0, 100);
    lv_obj_set_style_bg_color(sl, SURFACE_2, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(sl, 28, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(sl, 28, LV_PART_MAIN);          // knob stays inside the track
    lv_obj_set_style_bg_color(sl, very_high ? RED_DIM : ACCENT_DIM, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(sl, 28, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl, very_high ? RED : ACCENT, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(sl, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(sl, -4, LV_PART_KNOB);
    lv_obj_set_style_bg_image_src(sl, ICON_ARROW_RIGHT, LV_PART_KNOB);
    lv_obj_set_style_text_font(sl, &inter_17_semi, LV_PART_KNOB);
    lv_obj_set_style_text_color(sl, lv_color_white(), LV_PART_KNOB);
    lv_obj_add_event_cb(sl, swipe_cb, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(sl, swipe_cb, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_add_flag(sl, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS);
    lv_obj_add_event_cb(sl, swipe_draw_cb, LV_EVENT_DRAW_TASK_ADDED, nullptr);
    lv_obj_align(sl, LV_ALIGN_BOTTOM_MID, 0, -(M + 26));
    swipe_hint = text(sl, "Slide to sign", &inter_15, TEXT_2);
    lv_obj_align(swipe_hint, LV_ALIGN_CENTER, 14, 0);

    lv_obj_t *foot = text(scr, "This only signs. Your wallet sends it.", &inter_13, TEXT_3);
    lv_obj_align(foot, LV_ALIGN_BOTTOM_MID, 0, -M);

    // The fee note goes under the card; when long amounts stacked under their
    // labels leave no room above the slider, it takes the footer's line instead.
    if (review.fee_level != FEE_OK) {
        char warn[64];
        fee_warning(warn, sizeof(warn), psbt_fee_base(review));
        lv_obj_t *w = text(scr, warn, &inter_13, very_high ? RED : AMBER);
        lv_obj_align_to(w, c, LV_ALIGN_OUT_BOTTOM_MID, 0, 10);
        lv_obj_update_layout(scr);
        if (lv_obj_get_y2(w) + 8 > lv_obj_get_y(sl)) {
            lv_obj_delete(foot);
            lv_obj_align(w, LV_ALIGN_BOTTOM_MID, 0, -M);
        }
    }
    show(scr);
}

// ---------------------------------------------------------------- signed
static lv_timer_t *anim_timer;
static lv_obj_t *anim_qr;
static uint32_t anim_seq;
#define FRAGMENT_LEN 30   // SeedSigner's size: a 33-module QR, 5 px on the card, 6 px full screen
// A PSBT past 64 parts of 30 bytes (about 1.9 KB: several inputs with their
// previous transactions) goes in 256-byte parts instead, the most a part
// we read takes: a 69-module QR, 2 px on the card, 3 px full screen. A webcam
// held still at the screen reads every one (Sparrow at 480p too), so 5.8 KB
// comes in about 12 s in Sparrow and 8 s in Dove, against some 50 s at 64
// frames of 91 bytes (firmware/docs/dense-qr-test.md).
#define SIGNED_MAX_FRAMES 64
#define DENSE_FRAGMENT_LEN 256

// Tap the QR: it fills the screen's width on black (33 modules at 6 px in a 3-module
// light border); tap again to go back.
constexpr int QR_FULL = 212;   // drawn within QR_FIT, unless the zoom buttons ask for more
static lv_obj_t *qr_full, *qr_full_canvas;

// Full screen only, in the black above the QR: how fine the frames are, for a
// webcam that can't read what the Signed screen picked. One scale, shown as
// the pixels a module gets: the bytes in a part are set so that its QR is the
// largest version with modules of that many pixels across the screen (33,
// 41, 53, 69 and 105 modules), so every size fills the width, and stays
// that version as the part numbers in a frame grow (6 px: 24 bytes, where
// the card's 30 need a 37-module QR from part 24 on). Full screen
// opens on 6 px, or on 3 px for a long PSBT (signed_long: the card's
// 256-byte parts, which have 2 px there); zoom out goes down the scale, zoom
// in up it, each greyed at its end. Icons, not the pixel count: a number of
// pixels means nothing to someone holding the signer to a webcam. A size this
// PSBT is too long for (more than UR_MAX_FRAGMENTS parts) says so in the QR's
// place. 6 px parts are sent as
// ordinary ones, the others as dense ones (anim_tick). The card keeps its own
// parts whatever the zoom says, and isn't drawn while this view covers it:
// a 2 px part's QR would have 1 px there.
static const struct { uint16_t fragment; uint8_t px; } QR_SIZES[] = {
    {24, 6}, {62, 5}, {132, 4}, {DENSE_FRAGMENT_LEN, 3}, {690, 2},
};
static bool signed_long;   // past SIGNED_MAX_FRAMES ordinary parts
static uint8_t qr_size;
static const uint8_t QR_SIZE_LAST = sizeof(QR_SIZES) / sizeof(QR_SIZES[0]) - 1;
static lv_obj_t *qr_zoom_in_lbl, *qr_zoom_out_lbl, *qr_size_msg;
static void anim_tick(lv_timer_t *);

static void qr_zoom_shade() {
    if (qr_zoom_in_lbl) lv_obj_set_style_text_color(qr_zoom_in_lbl, qr_size ? lv_color_white() : TEXT_3, 0);
    if (qr_zoom_out_lbl) lv_obj_set_style_text_color(qr_zoom_out_lbl, qr_size < QR_SIZE_LAST ? lv_color_white() : TEXT_3, 0);
}

void ui_qr_zoom(bool in) {
    if (in ? qr_size == 0 : qr_size == QR_SIZE_LAST) return;
    qr_size += in ? -1 : 1;
    qr_zoom_shade();
    anim_seq = 0;
    anim_tick(nullptr);
}

// Above the QR, left of the way back: zoom out, then zoom in.
static lv_obj_t *qr_zoom_button(lv_obj_t *parent, int x, bool in) {
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, 44, 40);
    lv_obj_set_pos(b, x, 0);
    lv_obj_add_event_cb(b, [](lv_event_t *e) { ui_qr_zoom(lv_event_get_user_data(e) != nullptr); },
                        LV_EVENT_CLICKED, in ? (void *)1 : nullptr);
    lv_obj_t *l = text(b, in ? ICON_ZOOM_IN : ICON_ZOOM_OUT, &icons_17, lv_color_white());
    lv_obj_center(l);
    return l;
}

static void qr_full_close_cb(lv_event_t *) {
    lv_obj_delete(qr_full);
    anim_tick(nullptr);   // the card's own first part, before it shows again
}

static void qr_full_deleted_cb(lv_event_t *) {
    qr_full = qr_full_canvas = qr_zoom_in_lbl = qr_zoom_out_lbl = qr_size_msg = nullptr;
    anim_seq = 0;   // the card's own parts again, from the first
}

static void qr_full_open_cb(lv_event_t *) {
    if (qr_full) return;
    qr_full = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(qr_full);
    lv_obj_set_size(qr_full, W, H);
    lv_obj_set_pos(qr_full, 0, 0);
    lv_obj_set_style_bg_color(qr_full, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(qr_full, LV_OPA_COVER, 0);
    lv_obj_add_flag(qr_full, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(qr_full, qr_full_close_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(qr_full, qr_full_deleted_cb, LV_EVENT_DELETE, nullptr);
    lv_obj_t *sq = lv_obj_create(qr_full);   // the light quiet zone around it
    lv_obj_remove_style_all(sq);
    lv_obj_set_size(sq, W, W);
    lv_obj_set_style_bg_color(sq, QR_LIGHT, 0);
    lv_obj_set_style_bg_opa(sq, LV_OPA_COVER, 0);
    lv_obj_center(sq);
    lv_obj_remove_flag(sq, LV_OBJ_FLAG_CLICKABLE);
    static uint8_t buf_data[LV_DRAW_BUF_SIZE(QR_FULL, QR_FULL, LV_COLOR_FORMAT_I1)];
    static lv_draw_buf_t buf;
    qr_full_canvas = qr_canvas(sq, &buf, buf_data, sizeof(buf_data), QR_FULL);
    lv_obj_remove_flag(qr_full_canvas, LV_OBJ_FLAG_CLICKABLE);
    // in the QR's place, for a size this PSBT is too long for (anim_tick)
    qr_size_msg = text(sq, "", &inter_17_semi, lv_color_black());
    lv_obj_set_width(qr_size_msg, W - 48);
    lv_obj_set_style_text_align(qr_size_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(qr_size_msg);
    lv_obj_add_flag(qr_size_msg, LV_OBJ_FLAG_HIDDEN);
    qr_zoom_out_lbl = qr_zoom_button(qr_full, 2, false);
    qr_zoom_in_lbl = qr_zoom_button(qr_full, 46, true);
    qr_zoom_shade();
    // the way back, where the Signed screen has the way in (a tap anywhere does it too)
    lv_obj_align(text(qr_full, ICON_CLOSE, &inter_17_semi, lv_color_white()), LV_ALIGN_TOP_RIGHT, -14, 11);
    anim_seq = 0;   // this view's parts, from the first
    anim_tick(nullptr);
}

void ui_qr_full_screen() {
    if (qr_full) lv_obj_delete(qr_full);
    else qr_full_open_cb(nullptr);
}

static void anim_tick(lv_timer_t *) {
    // a part as text: two letters a byte. The camera's preview is idle here.
    char *part = (char *)preview_buf;
    static_assert(sizeof(preview_buf) >= 2 * UR_MAX_SEND_FRAGMENT + 128, "a part's text fits");
    anim_seq++;
    size_t frag = qr_full ? QR_SIZES[qr_size].fragment : signed_long ? DENSE_FRAGMENT_LEN : FRAGMENT_LEN;
    bool dense = frag > FRAGMENT_LEN;
    size_t n = ur_encode_part(signed_buf, signed_len, frag, anim_seq, signed_checksum, part, sizeof(preview_buf));
    // Dense parts with one fixed mask: choosing the best of the 8 is most of
    // a frame's time (153 of 212 ms at 256 bytes, against 19 for one), and
    // mask 0 read as well.
    if (n) qr_set(qr_full ? qr_full_canvas : anim_qr, part, nullptr,
                  dense ? qrcodegen_Mask_0 : qrcodegen_Mask_AUTO, qr_full ? QR_SIZES[qr_size].px : 0);
    // A size that would take more parts than a UR of ours has (UR_MAX_FRAGMENTS):
    // say so where the QR would be.
    if (qr_full) {
        lv_obj_update_flag(qr_full_canvas, LV_OBJ_FLAG_HIDDEN, !n);
        lv_obj_update_flag(qr_size_msg, LV_OBJ_FLAG_HIDDEN, n);
        if (!n)
            lv_label_set_text(qr_size_msg, "Too long to show this large.\nZoom out to see it.");
    }
    // Frames last 250 and 350 ms in turn, 300 on average: a wallet that samples
    // at a fixed period (Sparrow: every 200 ms) can't lock in step with them
    // and keep catching the change from one frame to the next. Dense ones 150
    // and 200 ms: shorter, and Sparrow starts missing them.
    if (anim_timer)
        lv_timer_set_period(anim_timer, dense ? (anim_seq & 1 ? 150 : 200) : (anim_seq & 1 ? 250 : 350));
}

static void signed_done_cb(lv_event_t *) {
    if (anim_timer) lv_timer_delete(anim_timer);
    anim_timer = nullptr;
    memset(signed_buf, 0, sizeof(signed_buf));
    signed_len = 0;
    ui_goto(UI_WALLET);
}

static void build_psbt_signed() {
    lv_obj_t *scr = screen();
    lv_obj_t *bar = topbar(scr, "Signed", nullptr);
    // Full screen: the button in the bar's right corner, or a tap on the QR.
    lv_obj_t *fb = lv_button_create(bar);
    lv_obj_remove_style_all(fb);
    lv_obj_set_size(fb, 44, 44);
    lv_obj_align(fb, LV_ALIGN_RIGHT_MID, -4, 2);
    lv_obj_set_ext_click_area(fb, 12);
    lv_obj_add_event_cb(fb, qr_full_open_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_center(text(fb, ICON_MAXIMIZE, &icons_17, TEXT_2));
    lv_obj_t *qc = qr_card(scr, BAR, &anim_qr);
    lv_obj_add_flag(qc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(qc, qr_full_open_cb, LV_EVENT_CLICKED, nullptr);
    place_bottom(btn_primary(scr, "Done", signed_done_cb));
    show(scr);
    if (word_reader_holds(preview_buf)) word_reader_free();   // anim_tick writes a part's text there
    signed_long = ur_part_count(signed_len, FRAGMENT_LEN) > SIGNED_MAX_FRAMES;
    qr_size = signed_long ? 3 : 0;   // full screen opens on 3 px, or 6 px
    signed_checksum = ur_checksum(signed_buf, signed_len);
    anim_seq = 0;
    anim_tick(nullptr);
    if (anim_timer) lv_timer_delete(anim_timer);
    anim_timer = lv_timer_create(anim_tick, 300, nullptr);
}

// ---------------------------------------------------------------- verify address
static lv_timer_t *verify_timer;
static lv_obj_t *verify_bar, *verify_lbl;

static void verify_tick(lv_timer_t *) {
    bool done = address_verify_step(&check, 25);
    lv_bar_set_value(verify_bar, check.checked * 100 / check.total, LV_ANIM_OFF);
    lv_label_set_text_fmt(verify_lbl, "%d of %d addresses", check.checked, check.total);
    if (done) {
        lv_timer_delete(verify_timer);
        verify_timer = nullptr;
        ui_goto(UI_VERIFY_RESULT);   // rebuild with the result
    }
}

// The address, plus the amount a BIP-21 URI asks for (if any). Returns its height.
static int address_card(lv_obj_t *parent, int y) {
    bool req = check.amount || check.amount_bad;
    lv_obj_t *c = card(parent, CW, 0);
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_align(caption(c, "ADDRESS"), LV_ALIGN_TOP_LEFT, 0, 0);
    int h = 20 + address_chunks(c, check.address);
    if (req) {
        char b[40] = "Not valid";
        if (!check.amount_bad) fmt_btc(check.amount, b, sizeof(b));
        divider(c, h + 8);
        h += 16 + kv(c, h + 16, "Requests", b, check.amount_bad ? AMBER : TEXT);
    }
    h += 2 * CARD_PY;
    lv_obj_set_height(c, h);
    return h;
}

bool verify_done() { return check.status != VERIFY_SEARCHING; }

static void build_verify() {
    lv_obj_t *scr = screen();
    if (check.status == VERIFY_SEARCHING) {
        topbar(scr, "Verify address");
        lv_obj_align(text(scr, "Checking" "\xE2\x80\xA6", &rethink_24, TEXT), LV_ALIGN_TOP_MID, 0, BAR + 12);
        int h = address_card(scr, BAR + 52);
        verify_bar = lv_bar_create(scr);
        lv_obj_set_size(verify_bar, CW, 6);
        lv_bar_set_range(verify_bar, 0, 100);
        lv_obj_set_style_bg_color(verify_bar, SURFACE_2, LV_PART_MAIN);
        lv_obj_set_style_bg_color(verify_bar, ACCENT, LV_PART_INDICATOR);
        lv_obj_align(verify_bar, LV_ALIGN_TOP_MID, 0, BAR + 52 + h + 24);
        verify_lbl = text(scr, "", &inter_13, TEXT_3);
        lv_obj_align(verify_lbl, LV_ALIGN_TOP_MID, 0, BAR + 52 + h + 40);
        show(scr);
        if (verify_timer) lv_timer_delete(verify_timer);
        verify_timer = lv_timer_create(verify_tick, 30, nullptr);
        return;
    }

    bool ok = check.status == VERIFY_FOUND;
    bool single = check.status == VERIFY_SINGLE_KEY;
    // A requested amount makes the card taller; the badge goes to make room.
    bool req = check.amount || check.amount_bad;
    int y = 16;
    if (!req) {
        lv_obj_align(icon_badge(scr, ok ? ICON_CHECK : ICON_WARNING, ok ? GREEN : single ? AMBER : RED,
                                ok ? GREEN_DIM : single ? AMBER_DIM : RED_DIM, 40),
                     LV_ALIGN_TOP_MID, 0, 14);
        y = 62;
    }
    lv_obj_align(text(scr, ok ? "Address verified" : single ? "Single-key address" : "Not from this seed",
                      &rethink_24, ok ? TEXT : single ? AMBER : RED),
                 LV_ALIGN_TOP_MID, 0, y);
    if (ok) {
        char tag[40];
        snprintf(tag, sizeof(tag), ICON_CHECK "  %s #%d%s", check.chain ? "CHANGE" : "RECEIVE", check.index,
                 check.testnet ? "  \xC2\xB7  TESTNET" : "");
        lv_obj_align(chip(scr, tag, GREEN, GREEN_DIM), LV_ALIGN_TOP_MID, 0, y + 34);
        address_card(scroll_area(scr, y + 66), 0);
    } else {
        char m[96];
        if (single) snprintf(m, sizeof(m), "Not your multisig wallet. This seed alone can spend it.");
        else snprintf(m, sizeof(m), "Checked %d addresses. Don't send here unless you're sure.", check.total);
        lv_obj_align(para(scr, m, &inter_13, TEXT_2), LV_ALIGN_TOP_MID, 0, y + 34);
        address_card(scroll_area(scr, y + 80), 0);
    }
    bottom_pair(btn_ghost(scr, "Scan", go_cb, GO(UI_SCAN), TEXT), btn_primary(scr, "Done", to_wallet_cb));
    show(scr);
}

// ---------------------------------------------------------------- multisig wallet
// A descriptor is only as good as where it came from, so before it is used the
// user checks it against the wallet app: M of N, every key's fingerprint, and
// the first receive address.
void ui_multisig_use() {
    if (ui_current() != UI_MULTISIG) return;
    ms_confirmed = true;
    ui_goto(ms_scan ? UI_MULTISIG_OPTIONS : UI_SCAN);
}
static void ms_use_cb(lv_event_t *) { ui_multisig_use(); }
static void ms_cancel_cb(lv_event_t *) { ui_goto(UI_SCAN); }   // leaving unconfirmed drops it

static int ms_details(lv_obj_t *parent, int y) {
    const MsInfo *ms = multisig_info();
    static char keys[MS_MAX_KEYS][20], fps[MS_MAX_KEYS][12];
    KvRow rows[MS_MAX_KEYS];
    for (int i = 0; i < ms->n; i++) {
        const uint8_t *f = ms->fingerprint[i];
        if (i == ms->ours) snprintf(keys[i], sizeof(keys[i]), ICON_FINGERPRINT "  This seed");
        else snprintf(keys[i], sizeof(keys[i]), ICON_FINGERPRINT "  Key %d", i + 1);
        snprintf(fps[i], sizeof(fps[i]), "%02x%02x %02x%02x", f[0], f[1], f[2], f[3]);
        rows[i] = {keys[i], fps[i], i == ms->ours ? GREEN : TEXT, i > 0};
    }
    lv_obj_t *kc = kv_card(parent, rows, ms->n, &mono_16);
    lv_obj_align(kc, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_update_layout(kc);
    y += lv_obj_get_height(kc) + 8;

    char first[96] = "";
    multisig_address(0, 0, first, sizeof(first));
    lv_obj_t *c = card(parent, CW, 0);
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_t *cap = caption(c, ms->testnet ? "FIRST  \xC2\xB7  TESTNET" : "FIRST ADDRESS");
    if (ms->testnet) lv_obj_set_style_text_color(cap, AMBER, 0);
    lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 0, 0);
    int ch = 20 + address_chunks(c, first) + 2 * CARD_PY;
    lv_obj_set_height(c, ch);
    return y + ch;
}

static void build_multisig() {
    const MsInfo *ms = multisig_info();
    lv_obj_t *scr = screen();
    char title[24];
    snprintf(title, sizeof(title), "%d of %d multisig", ms->m, ms->n);
    topbar(scr, title, ms_cancel_cb);
    // The fingerprints are only labels the descriptor sets: a wallet app can
    // put its own key under a cosigner's and this screen looks the same. Each
    // cosigner's device checks its own key, so the same first address on
    // N-M+1 devices (this one and N-M others) leaves the app fewer than M keys.
    const int others = ms->n - ms->m > 1 ? ms->n - ms->m : 1;
    char check[72];
    if (others == 1) snprintf(check, sizeof(check), "Check the first address in your app and on another cosigner.");
    else snprintf(check, sizeof(check), "Check the first address in your app and on %d other cosigners.", others);
    lv_obj_t *hint = para(scr, check, &inter_13, TEXT_3);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, BAR + 2);
    ms_details(scroll_area(scr, BAR + 44), 0);
    bottom_pair(btn_ghost(scr, "Cancel", ms_cancel_cb, nullptr, TEXT), btn_primary(scr, "Use wallet", ms_use_cb));
    show(scr);
}

// ---------------------------------------------------------------- navigation
// Making or entering a seed: only while none is loaded.
static bool seed_entry_screen(UiScreen s) {
    return s == UI_NEW_SEED || s == UI_ENTROPY_DICE || s == UI_ENTROPY_COINS || s == UI_ENTROPY_SUSPECT ||
           s == UI_ENTER_WORDS ||
           s == UI_PAGE_FOUND || s == UI_PAGE_READING || s == UI_PAGE_REVIEW || s == UI_PAGE_WORD;
}
// New seed's warning, words and Seed ready, and the QR card for the loaded seed.
static bool backup_screen(UiScreen s) {
    return s == UI_BACKUP_WARNING || s == UI_BACKUP_WORDS || s == UI_BACKUP_QR || s == UI_BACKUP_NUMBERS ||
           s == UI_BACKUP_PUNCH_INTRO || s == UI_BACKUP_PUNCH ||
           s == UI_BACKUP_OPTIONS ||
           s == UI_BACKUP_BLOCK || s == UI_BACKUP_SCAN || s == UI_SEED_READY || s == UI_CHILD_READY ||
           s == UI_CHILD_EXPORT || s == UI_CHILD_QR;
}

// ---------------------------------------------------------------- brightness
// Drag down from the top edge, on any screen: a panel with a brightness slider
// slides over it. Tap below it or drag it back up to close. RAM only, like
// everything else: full brightness again after unplugging.
constexpr int BRIGHT_MIN = 1;      // low enough that a webcam doesn't overexpose a QR in a dim room
constexpr int BRIGHT_EDGE = 24;    // a drag must start this close to the top
constexpr int BRIGHT_PULL = 32;    // and come down this far
constexpr int BRIGHT_H = 92;
static int brightness = 100;
// The slider has no padding to keep its knob inside the track: padding would
// also start the fill 14px in, a notch at the track's left end. Instead its
// value stops half a knob short of each end; the setting maps to that stretch.
constexpr int BRIGHT_SL_H = 28, BRIGHT_SPAN = 1000;
constexpr int BRIGHT_LO = BRIGHT_SPAN * (BRIGHT_SL_H / 2) / CW, BRIGHT_HI = BRIGHT_SPAN - BRIGHT_LO;
static lv_obj_t *bright_scrim, *bright_panel;
static lv_obj_t *saver;   // the screensaver, see below
static bool bright_closing;
static lv_point_t pull_from;
static lv_timer_t *pull_timer;
// The screensaver's level (or the setting, if lower), and the least the open
// brightness panel shows itself at: a setting too dark to see in daylight can
// always be undone, and takes effect when the panel closes.
constexpr int BRIGHT_SEEN = 10;

static void apply_backlight() {
    if (saver) return platform_backlight(LV_MIN(brightness, BRIGHT_SEEN));
    platform_backlight(bright_scrim ? LV_MAX(brightness, BRIGHT_SEEN) : brightness);
}

// The slider is quadratic, so the dim end (where a webcam reads a QR in a dark
// room) gets a fair share of its length: 1 to 5% is the first fifth.
static int bright_from_slider(int c) {
    float t = float(c - BRIGHT_LO) / (BRIGHT_HI - BRIGHT_LO);
    return BRIGHT_MIN + int(lroundf((100 - BRIGHT_MIN) * t * t));
}

static int bright_to_slider(int b) {
    return BRIGHT_LO + int(lroundf(sqrtf(float(b - BRIGHT_MIN) / (100 - BRIGHT_MIN)) * (BRIGHT_HI - BRIGHT_LO)));
}

static void bright_slider_cb(lv_event_t *e) {
    lv_obj_t *sl = (lv_obj_t *)lv_event_get_target(e);
    int v = lv_slider_get_value(sl), c = LV_CLAMP(BRIGHT_LO, v, BRIGHT_HI);
    if (c != v) lv_slider_set_value(sl, c, LV_ANIM_OFF);
    brightness = bright_from_slider(c);
    apply_backlight();
}

static void bright_slide(void *o, int32_t v) { lv_obj_set_y((lv_obj_t *)o, v); }
static void bright_closed(lv_anim_t *) {
    lv_obj_delete(bright_scrim);
    bright_scrim = bright_panel = nullptr;
    bright_closing = false;
    apply_backlight();
}

// Dragged back up: close.
static void bright_push_cb(lv_event_t *e) {
    static int32_t from;
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    if (lv_event_get_code(e) == LV_EVENT_PRESSED) from = p.y;
    else if (from - p.y > BRIGHT_PULL / 2) {
        lv_indev_wait_release(lv_indev_active());
        ui_brightness_panel(false);
    }
}

void ui_brightness_panel(bool open) {
    if (open == (bright_scrim != nullptr) || bright_closing) return;
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_exec_cb(&a, bright_slide);
    lv_anim_set_duration(&a, 160);
    if (!open) {
        lv_anim_set_var(&a, bright_panel);
        lv_anim_set_values(&a, lv_obj_get_y(bright_panel), -BRIGHT_H - 16);
        lv_anim_set_completed_cb(&a, bright_closed);
        bright_closing = true;   // one close only; taps meanwhile still land on the scrim
        lv_anim_start(&a);
        return;
    }
    bright_scrim = lv_obj_create(lv_layer_top());
    apply_backlight();
    lv_obj_remove_style_all(bright_scrim);
    lv_obj_set_size(bright_scrim, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(bright_scrim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(bright_scrim, LV_OPA_50, 0);
    lv_obj_add_flag(bright_scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(bright_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(bright_scrim, [](lv_event_t *) { ui_brightness_panel(false); }, LV_EVENT_CLICKED, nullptr);

    bright_panel = lv_obj_create(bright_scrim);
    lv_obj_remove_style_all(bright_panel);
    // Taller than shown by its radius, which sits off screen: only the bottom is rounded.
    lv_obj_set_size(bright_panel, LV_PCT(100), BRIGHT_H + 16);
    lv_obj_set_style_pad_top(bright_panel, 16, 0);
    lv_obj_set_style_bg_color(bright_panel, SURFACE, 0);
    lv_obj_set_style_bg_opa(bright_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(bright_panel, 16, 0);
    lv_obj_add_flag(bright_panel, LV_OBJ_FLAG_CLICKABLE);         // taps on it don't close it
    lv_obj_remove_flag(bright_panel, LV_OBJ_FLAG_SCROLLABLE);      // a scroll would eat the swipe up
    lv_obj_add_event_cb(bright_panel, bright_push_cb, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(bright_panel, bright_push_cb, LV_EVENT_PRESSING, nullptr);

    lv_obj_align(caption(bright_panel, "BRIGHTNESS"), LV_ALIGN_TOP_MID, 0, 12);
    lv_obj_t *sl = lv_slider_create(bright_panel);
    lv_obj_remove_style_all(sl);
    lv_obj_set_size(sl, CW, BRIGHT_SL_H);
    lv_slider_set_range(sl, 0, BRIGHT_SPAN);
    lv_slider_set_value(sl, bright_to_slider(brightness), LV_ANIM_OFF);
    lv_obj_set_style_bg_color(sl, SURFACE_2, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(sl, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sl, ACCENT_DIM, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(sl, 14, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl, ACCENT, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(sl, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(sl, 2, LV_PART_KNOB);
    lv_obj_set_ext_click_area(sl, 12);
    lv_obj_add_event_cb(sl, bright_slider_cb, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_align(sl, LV_ALIGN_TOP_MID, 0, 36);
    lv_obj_t *grip = lv_obj_create(bright_panel);                // says: drag back up
    lv_obj_remove_style_all(grip);
    lv_obj_remove_flag(grip, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(grip, 36, 4);
    lv_obj_set_style_radius(grip, 2, 0);
    lv_obj_set_style_bg_color(grip, TEXT_3, 0);
    lv_obj_set_style_bg_opa(grip, LV_OPA_COVER, 0);
    lv_obj_align(grip, LV_ALIGN_BOTTOM_MID, 0, -8);

    lv_anim_set_var(&a, bright_panel);
    lv_anim_set_values(&a, -BRIGHT_H - 16, -16);
    lv_anim_start(&a);
}

// A touch that starts at the top edge is followed until it comes down far
// enough or lets go, whatever screen is under it: a scrolling list or a button
// would otherwise take the drag for itself. (LVGL tells an input device's
// callbacks about the press, not the movement, so a timer follows it.)
static void pull_tick(lv_timer_t *t) {
    lv_indev_t *in = (lv_indev_t *)lv_timer_get_user_data(t);
    lv_point_t p;
    lv_indev_get_point(in, &p);
    bool down = lv_indev_get_state(in) == LV_INDEV_STATE_PRESSED;
    int dy = p.y - pull_from.y, dx = LV_ABS(p.x - pull_from.x);
    bool sideways = dx > dy && dx > BRIGHT_PULL / 2;
    if (down && !sideways && dy < BRIGHT_PULL) return;
    lv_timer_delete(t);
    pull_timer = nullptr;
    if (!down || sideways || bright_scrim) return;
    lv_indev_reset(in, nullptr);       // whatever was pressed doesn't get a click
    lv_indev_wait_release(in);
    ui_brightness_panel(true);
}

static void pull_cb(lv_event_t *e) {
    lv_indev_t *in = (lv_indev_t *)lv_event_get_target(e);
    lv_indev_get_point(in, &pull_from);
    if (pull_from.y >= BRIGHT_EDGE || bright_scrim || saver || pull_timer) return;
    pull_timer = lv_timer_create(pull_tick, 15, in);
}

// ---------------------------------------------------------------- screensaver
// A minute untouched on Home or Wallet: the goldfish swims about, with the
// backlight at BRIGHT_SEEN (or the setting, if lower), which also hides the fingerprint. A tap brings the screen back and does nothing else.
constexpr uint32_t SAVER_IDLE_MS = 60000;
constexpr int FISH_W = 84, FISH_H = 48, N_BUBBLES = 8;
// Where the fish swims (its top-left corner); bubbles go up off the screen.
constexpr int X_MIN = 8, X_MAX = W - FISH_W - 8, Y_MIN = 40, Y_MAX = H - FISH_H - 60;
static lv_timer_t *saver_timer, *idle_timer;
static lv_obj_t *saver_fish, *saver_thought, *saver_thought_l;
static struct Bubble { lv_obj_t *o; float x, y; int phase; } bubbles[N_BUBBLES];
static float fish_x, fish_y, fish_ty;
static int fish_dir;   // -1 swims left (the logo's own way), +1 right
static uint32_t saver_t0, saver_last, next_bubble, next_thought, thought_until;
static int thought_i;
// Goldfish memory meets bitcoin. One line each at inter_13, and nothing the device doesn't do.
static const char *const thoughts[] = {
    "Blub.",
    "Don't trust. Verify.",
    "Where was I?",
    "Not your keys... wait, whose?",
    "21 million bubbles. Max.",
    "Ooh, a castle!",
    "Tick tock, next block.",
    "Did I have a seed just now?",
    "Stay humble. Blow bubbles.",
    "Few understand. I forgot.",
    "Low time preference: 3 sec.",
    "No Wi-Fi. Just water.",
    "Unplug me and I forget.",
    "Sign and... what was it?",
};

// The logo turned to face right: the same pixels, each row reversed (RGB565 plane, then alpha).
// Built on the heap while the screensaver is up and freed when it closes, so the
// 12 KB are free again for reading words; without the memory the fish keeps facing left.
constexpr size_t FISH_BYTES = FISH_W * FISH_H * 3;
static uint8_t *fish_right_map;
static lv_image_dsc_t fish_right;
static const lv_image_dsc_t *fish_facing(int dir) {
    if (dir < 0 || goldfish_logo.header.w != FISH_W || goldfish_logo.header.h != FISH_H ||
        goldfish_logo.data_size != FISH_BYTES)
        return &goldfish_logo;
    if (!fish_right_map) {
        if (!(fish_right_map = (uint8_t *)malloc(FISH_BYTES))) return &goldfish_logo;
        const uint8_t *src = goldfish_logo.data;
        uint8_t *rgb = fish_right_map, *a = fish_right_map + FISH_W * FISH_H * 2;
        for (int y = 0; y < FISH_H; y++)
            for (int x = 0; x < FISH_W; x++) {
                int from = y * FISH_W + (FISH_W - 1 - x), to = y * FISH_W + x;
                rgb[to * 2] = src[from * 2];
                rgb[to * 2 + 1] = src[from * 2 + 1];
                a[to] = src[FISH_W * FISH_H * 2 + from];
            }
        fish_right = goldfish_logo;
        fish_right.data = fish_right_map;
    }
    return &fish_right;
}

static bool reached(uint32_t now, uint32_t at) { return (int32_t)(now - at) >= 0; }

static float wave(uint32_t t, int ms_per_turn, int phase_deg = 0) {
    return lv_trigo_sin((int16_t)((t % ms_per_turn) * 360 / ms_per_turn + phase_deg)) / 32767.0f;
}

static void saver_tick(lv_timer_t *) {
    uint32_t now = lv_tick_get(), t = now - saver_t0;
    float dt = LV_MIN(now - saver_last, 100u);
    saver_last = now;

    // Swim to one side, turn, and wander up and down on the way.
    fish_x += fish_dir * 0.03f * dt;
    if ((fish_dir > 0 && fish_x > X_MAX) || (fish_dir < 0 && fish_x < X_MIN)) {
        fish_dir = -fish_dir;
        lv_image_set_src(saver_fish, fish_facing(fish_dir));
        fish_ty = lv_rand(Y_MIN, Y_MAX);
    }
    fish_y += (fish_ty - fish_y) * 0.0015f * dt;
    float bob = 4 * wave(t, 2000);
    lv_obj_set_pos(saver_fish, (int)fish_x, (int)(fish_y + bob));
    lv_image_set_rotation(saver_fish, (int)(fish_dir * 30 * wave(t, 2000, 90)));   // nose follows the bob

    // Bubbles from the mouth, wobbling up.
    int mouth_x = fish_dir > 0 ? (int)fish_x + FISH_W - 8 : (int)fish_x + 8;
    if (reached(now, next_bubble)) {
        for (Bubble &b : bubbles) {
            if (!lv_obj_has_flag(b.o, LV_OBJ_FLAG_HIDDEN)) continue;
            int d = lv_rand(3, 7);
            lv_obj_set_size(b.o, d, d);
            b.x = mouth_x - d / 2;
            b.y = fish_y + bob + FISH_H / 3;
            b.phase = lv_rand(0, 359);
            lv_obj_remove_flag(b.o, LV_OBJ_FLAG_HIDDEN);
            break;
        }
        next_bubble = now + lv_rand(700, 2200);
    }
    for (Bubble &b : bubbles) {
        if (lv_obj_has_flag(b.o, LV_OBJ_FLAG_HIDDEN)) continue;
        b.y -= 0.035f * dt;
        if (b.y < -12) { lv_obj_add_flag(b.o, LV_OBJ_FLAG_HIDDEN); continue; }
        lv_obj_set_pos(b.o, (int)(b.x + 2 * wave(t, 1400, b.phase)), (int)b.y);
    }

    // Now and then, a thought, in a bubble over the fish.
    if (reached(now, next_thought)) {
        lv_label_set_text(saver_thought_l, thoughts[thought_i++ % (sizeof(thoughts) / sizeof(*thoughts))]);
        lv_obj_remove_flag(saver_thought, LV_OBJ_FLAG_HIDDEN);
        thought_until = now + 3000;
        next_thought = now + 10000;
    }
    if (reached(now, thought_until)) lv_obj_add_flag(saver_thought, LV_OBJ_FLAG_HIDDEN);
    lv_obj_update_layout(saver_thought);
    int tw = lv_obj_get_width(saver_thought), th = lv_obj_get_height(saver_thought);
    int ty = (int)fish_y - th - 6;
    if (ty < 4) ty = (int)fish_y + FISH_H + 6;
    lv_obj_set_pos(saver_thought, LV_CLAMP(4, (int)fish_x + FISH_W / 2 - tw / 2, W - tw - 4), ty);
}

static lv_obj_t *saver_part(lv_obj_t *o) {
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

void ui_screensaver(bool open) {
    if (open == (saver != nullptr)) return;
    if (!open) {
        lv_timer_delete(saver_timer);
        saver_timer = nullptr;
        lv_obj_delete(saver);
        saver = saver_fish = saver_thought = nullptr;
        free(fish_right_map);   // nothing shows it now
        fish_right_map = nullptr;
        apply_backlight();
        return;
    }
    saver = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(saver);
    lv_obj_set_size(saver, W, H);
    lv_obj_set_style_bg_opa(saver, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(saver, BG, 0);
    lv_obj_remove_flag(saver, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(saver, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(saver, [](lv_event_t *) {
        lv_indev_wait_release(lv_indev_active());   // the tap only wakes the screen
        ui_screensaver(false);
    }, LV_EVENT_PRESSED, nullptr);

    for (Bubble &b : bubbles) {
        b.o = saver_part(lv_obj_create(saver));
        lv_obj_remove_style_all(b.o);
        lv_obj_set_style_radius(b.o, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(b.o, 1, 0);
        lv_obj_set_style_border_color(b.o, lv_color_hex(0xB9C4CA), 0);
        lv_obj_add_flag(b.o, LV_OBJ_FLAG_HIDDEN);
    }

    fish_dir = -1;
    fish_x = X_MAX;
    fish_y = fish_ty = (Y_MIN + Y_MAX) / 2;
    saver_fish = saver_part(lv_image_create(saver));
    lv_image_set_src(saver_fish, fish_facing(fish_dir));
    lv_image_set_pivot(saver_fish, FISH_W / 2, FISH_H / 2);

    saver_thought = saver_part(lv_obj_create(saver));
    lv_obj_remove_style_all(saver_thought);
    lv_obj_set_size(saver_thought, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(saver_thought, SURFACE, 0);
    lv_obj_set_style_bg_opa(saver_thought, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(saver_thought, 1, 0);
    lv_obj_set_style_border_color(saver_thought, BORDER, 0);
    lv_obj_set_style_radius(saver_thought, 12, 0);
    lv_obj_set_style_pad_hor(saver_thought, 10, 0);
    lv_obj_set_style_pad_ver(saver_thought, 5, 0);
    saver_thought_l = text(saver_thought, "", &inter_13, TEXT);
    lv_obj_add_flag(saver_thought, LV_OBJ_FLAG_HIDDEN);

    saver_t0 = saver_last = lv_tick_get();
    next_bubble = saver_t0 + 300;
    next_thought = saver_t0 + 2000;
    thought_i = 0;
    saver_tick(nullptr);
    saver_timer = lv_timer_create(saver_tick, 30, nullptr);
    apply_backlight();
}

static void idle_tick(lv_timer_t *) {
    if (saver || bright_scrim || (current != UI_HOME && current != UI_WALLET)) return;
    if (lv_display_get_inactive_time(nullptr) >= SAVER_IDLE_MS) ui_screensaver(true);
}

void ui_goto(UiScreen s) {
    ask_close();
    ui_screensaver(false);
    if (ui_current() == UI_PAGE_REVIEW) page_review_y = lv_obj_get_scroll_y(page_review_list);
    // (Words found shows preview_buf: the photo, kept there; scanning stopped before it)
    // Reading words keeps the camera on: a camera just woken gave blank frames, and the
    // sharp picture comes right after the still (the reading step stops it).
    if (s != UI_SCAN_SEED && s != UI_SCAN && s != UI_BACKUP_SCAN && s != UI_PAGE_FOUND) scan_stop(s != UI_PAGE_READING);
    if (s != UI_PASSPHRASE) pass_wipe();
    if (s != UI_EXPORT_XPUB && s != UI_MULTISIG_KEY) key_details = false;
    if (s != UI_PASSPHRASE && s != UI_SCAN) pass_from_scan = false;
    // Load multisig's scanner comes back to Multisig only within that flow (not after a transaction).
    if (s != UI_SCAN && s != UI_MULTISIG && s != UI_PASSPHRASE && s != UI_MULTISIG_OPTIONS) ms_scan = false;
    // A scanned descriptor that wasn't confirmed on its screen is never used.
    if (s != UI_MULTISIG && !ms_confirmed) multisig_clear();
    if (s == UI_MULTISIG && !multisig_loaded()) s = UI_WALLET;
    // The new seed lives only inside its own flow: leaving it wipes everything.
    if (!seed_entry_screen(s) && !backup_screen(s)) new_seed_wipe();
    bool needs_pending = backup_screen(s) && s != UI_BACKUP_BLOCK && s != UI_BACKUP_SCAN;
    bool needs_qr = s == UI_BACKUP_BLOCK || s == UI_BACKUP_SCAN;
    if ((needs_pending && !pending.len) || (needs_qr && (!pending.len || !qr_n))) { new_seed_wipe(); s = UI_HOME; }
    if (s != UI_VERIFY_RESULT && verify_timer) { lv_timer_delete(verify_timer); verify_timer = nullptr; }
    if (s != UI_PAGE_READING && page_timer) { lv_timer_delete(page_timer); page_timer = nullptr; }
    if (s != UI_PSBT_SIGNED && anim_timer) { lv_timer_delete(anim_timer); anim_timer = nullptr; }
    bool no_seed_yet = s == UI_HOME || s == UI_UPDATE || s == UI_SCAN_SEED || seed_entry_screen(s);
    if (!no_seed_yet && !backup_screen(s) && !wallet_has_seed()) s = UI_HOME;
    if (no_seed_yet && wallet_has_seed()) { new_seed_wipe(); s = UI_WALLET; }
    current = s;
    orient(kb_landscape && (s == UI_ENTER_WORDS || s == UI_PASSPHRASE));
    switch (s) {
        case UI_HOME: build_home(); break;
        case UI_SCAN_SEED: build_scan(SCAN_SEED); break;
        case UI_WALLET: build_wallet(); break;
        case UI_PASSPHRASE: build_passphrase(); break;
        case UI_WALLET_OPTIONS: build_wallet_options(); break;
        case UI_SCAN: build_scan(SCAN_WALLET); break;
        case UI_VERIFY_RESULT: build_verify(); break;
        case UI_EXPORT_XPUB: build_export_xpub(); break;
        case UI_NETWORK: build_network(); break;
        case UI_WIPE_CONFIRM: build_wipe_confirm(); break;
        case UI_PSBT_ERROR: build_psbt_error(); break;
        case UI_PSBT_OVERVIEW: build_psbt_overview(); break;
        case UI_PSBT_OUTPUT: build_psbt_output(); break;
        case UI_PSBT_SIGN: build_psbt_sign(); break;
        case UI_PSBT_SIGNED: build_psbt_signed(); break;
        case UI_NEW_SEED: build_new_seed(); break;
        case UI_ENTROPY_DICE: build_entropy(true); break;
        case UI_ENTROPY_COINS: build_entropy(false); break;
        case UI_ENTROPY_SUSPECT: build_entropy_suspect(); break;
        case UI_ENTER_WORDS: build_enter_words(); break;
        case UI_BACKUP_WARNING: build_backup_warning(); break;
        case UI_BACKUP_WORDS: build_backup_words(); break;
        case UI_BACKUP_OPTIONS: build_backup_options(); break;
        case UI_BACKUP_NUMBERS: build_backup_numbers(); break;
        case UI_BACKUP_PUNCH_INTRO: build_punch_intro(); break;
        case UI_BACKUP_PUNCH: build_punch(); break;
        case UI_SEED_READY: build_seed_ready(); break;
        case UI_BACKUP_QR: build_backup_qr(); break;
        case UI_BACKUP_BLOCK: build_backup_block(); break;
        case UI_BACKUP_SCAN: build_scan(SCAN_CONFIRM); break;
        case UI_CHILD_INDEX: build_child_index(); break;
        case UI_CHILD_READY: build_child_ready(); break;
        case UI_CHILD_EXPORT: build_child_export(); break;
        case UI_CHILD_QR: build_child_qr(); break;
        case UI_MULTISIG: build_multisig(); break;
        case UI_MULTISIG_OPTIONS: build_multisig_options(); break;
        case UI_MULTISIG_KEY: build_multisig_key(); break;
        case UI_PAGE_FOUND: build_page_found(); break;
        case UI_PAGE_READING: build_page_reading(); break;
        case UI_PAGE_REVIEW: build_page_review(); break;
        case UI_PAGE_WORD: build_page_word(); break;
        case UI_UPDATE: build_update(); break;
    }
    apply_backlight();
    loading_hide();   // after the build: Seed ready's PBKDF2 would otherwise count as the cover's fade time
}

UiScreen ui_current() { return current; }

void ui_build() {
    for (lv_indev_t *in = lv_indev_get_next(nullptr); in; in = lv_indev_get_next(in)) {
        if (lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) continue;
        lv_indev_add_event_cb(in, pull_cb, LV_EVENT_PRESSED, nullptr);
    }
    idle_timer = lv_timer_create(idle_tick, 500, nullptr);
    ui_goto(UI_HOME);
}
