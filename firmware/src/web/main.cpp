// Browser simulator: the app compiled to WebAssembly (web/Makefile), drawn on
// a <canvas> by firmware/web/sim.js, in the landing page's hero. Pointer = touch.
//
// Camera: the page hands over one grayscale picture at a time (the sample for
// the current scan) through web_camera_buffer / web_camera_set.
// From it, exactly like the desktop simulator's image file (src/sim/fit.h):
// the board's 240x180 view, and twice that for the sharper bands.
#include <lvgl.h>
#include <emscripten.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../app/qrscan.h"
#include "../app/theme.h"
#include "../app/ui.h"
#include "../app/wallet.h"
#include "../sim/fit.h"

// ------------------------------------------------------------ camera
#define CAM_W FIT_W
#define CAM_H FIT_H
static uint8_t cam_frame[CAM_W * CAM_H];
static uint8_t *src;          // the page's picture, src_w x src_h, 8-bit gray
static int src_w, src_h;
static size_t src_room;
static bool src_ok, frame_stale, camera_open;
#define CHECK_SLIDE_MS 2500u
static uint32_t check_started;   // when Check card's camera opened
static bool turned;              // the rotate button: the picture upside down

// The board's rotate button switches between mirroring left to right and top
// to bottom (src/board/camera.cpp), so the picture turns half a turn.
static void turn(uint8_t *p, size_t n) {
    if (!turned) return;
    for (size_t i = 0, j = n - 1; i < j; i++, j--) { uint8_t t = p[i]; p[i] = p[j]; p[j] = t; }
}

extern "C" {

// Room for a w x h picture; the page writes it, then calls web_camera_set.
EMSCRIPTEN_KEEPALIVE uint8_t *web_camera_buffer(int w, int h) {
    size_t need = (size_t)w * h;
    if (need > src_room) {
        if (src) { memset(src, 0, src_room); free(src); }
        src = (uint8_t *)malloc(need);
        src_room = src ? need : 0;
    }
    return src;
}

EMSCRIPTEN_KEEPALIVE void web_camera_set(int w, int h) {
    src_ok = src && w > 0 && h > 0 && (size_t)w * h <= src_room;
    src_w = w; src_h = h;
    frame_stale = true;
}

}   // extern "C"

const uint8_t *platform_camera_frame(int *width, int *height) {
    *width = CAM_W;
    *height = CAM_H;
    // A scanner opened again with the camera still on (Retake, or Back from
    // Words found) brings its sample in again, as a fresh start would.
    static UiScreen open_on;
    if (camera_open && ui_current() != open_on) camera_open = false;
    if (!camera_open) {
        camera_open = true;
        open_on = ui_current();
        if (ui_current() == UI_BACKUP_SCAN) {
            check_started = lv_tick_get();
        } else if (ui_current() == UI_SCAN_SEED) {
            EM_ASM({ Module.showSample('seed'); });
            // One empty frame before the card enters view also re-arms Retake.
            memset(cam_frame, 128, sizeof(cam_frame));
            return cam_frame;
        } else if (ui_scanning_multisig()) {
            EM_ASM({ Module.showSample('multisig'); });
        } else {
            // The sample transaction spends a coin of the demo seed, with no
            // passphrase: any other wallet would only refuse it.
            char fp[9];
            wallet_fingerprint_hex(fp);
            if (strcmp(fp, "963ee9d9") == 0) EM_ASM({ Module.showSample('transaction'); });
            else EM_ASM({ Module.showSample('idle'); });
        }
    }
    if (ui_current() == UI_BACKUP_SCAN) {
        // The code the device just drew slides into view, so the visitor sees
        // it before the check reads it: cut off, it doesn't decode.
        const uint8_t *qr = ui_backup_qr();
        if (!qr) return nullptr;
        uint32_t t = lv_tick_elaps(check_started);
        fit_qr(qr, cam_frame, t < CHECK_SLIDE_MS ? int(CAM_W * (CHECK_SLIDE_MS - t) / CHECK_SLIDE_MS) : 0);
        turn(cam_frame, sizeof(cam_frame));
        return cam_frame;
    }
    if (!src_ok) return nullptr;
    if (frame_stale) {
        fit(src, src_w, src_h, cam_frame, CAM_W, CAM_H);
        turn(cam_frame, sizeof(cam_frame));
        frame_stale = false;
    }
    return cam_frame;
}

// The browser uses local demo pictures.
const char *platform_camera_error() { return nullptr; }

void platform_camera_stop() {
    EM_ASM({ if (Module.stopSample) Module.stopSample(); });
    if (src_ok) memset(src, 0, src_room);
    memset(cam_frame, 0, sizeof(cam_frame));
    camera_open = src_ok = false;
}

void platform_backlight(int) {}   // the canvas has no backlight

void platform_camera_long_exposure(bool) {}
void platform_camera_zoom(bool) {}
void platform_camera_rotate() { turned = !turned; frame_stale = true; }
bool platform_camera_still_average() { return false; }

// The board reboots into its USB drive to take new firmware; here, start over.
void platform_reboot_to_bootloader() { EM_ASM({ if (Module.onReboot) Module.onReboot(); }); }

// A still: the board's sizes, as in src/sim/main.cpp.
static uint8_t *still, *zoomed;
static int still_w, still_h;

uint8_t *platform_camera_still(int *width, int *height, size_t *room) {
    platform_camera_still_free();
    if (!src_ok) return nullptr;
    still_w = CAM_W; still_h = CAM_H;
    const int zw = still_w * CAM_ZOOM, zh = still_h * CAM_ZOOM;
    zoomed = (uint8_t *)malloc((size_t)zw * zh);
    still = (uint8_t *)calloc(2, (size_t)still_w * still_h);   // the board lends both frame slots
    if (!zoomed || !still) { platform_camera_still_free(); return nullptr; }
    fit(src, src_w, src_h, zoomed, zw, zh);
    turn(zoomed, (size_t)zw * zh);
    fit_still(zoomed, still, still_w, still_h, CAM_ZOOM);
    *width = still_w;
    *height = still_h;
    *room = (size_t)still_w * still_h * 2;
    return still;
}

bool platform_camera_band(int y0, int rows, uint8_t *buf) {
    const int zw = still_w * CAM_ZOOM, zh = still_h * CAM_ZOOM;
    if (!zoomed || y0 < 0 || rows <= 0 || y0 + rows > zh) return false;
    memcpy(buf, zoomed + (size_t)y0 * zw, (size_t)rows * zw);
    return true;
}

void platform_camera_still_free() {
    if (still) { memset(still, 0, (size_t)still_w * still_h * 2); free(still); }
    if (zoomed) { memset(zoomed, 0, (size_t)still_w * still_h * CAM_ZOOM * CAM_ZOOM); free(zoomed); }
    still = zoomed = nullptr;
}

// ------------------------------------------------------------ display, touch
static uint16_t fb[th::W * th::H];

// Pointer events queue up: LVGL reads its input every 30 ms, and a quick click's
// press and release would otherwise both land between two reads and be lost.
struct Touch { int16_t x, y; bool down; };
static Touch touches[64], last;
static int touch_head, touch_count;

extern "C" {
EMSCRIPTEN_KEEPALIVE int web_width() { return th::W; }
EMSCRIPTEN_KEEPALIVE int web_height() { return th::H; }
EMSCRIPTEN_KEEPALIVE uint16_t *web_framebuffer() { return fb; }
EMSCRIPTEN_KEEPALIVE void web_touch(int x, int y, int down) {
    Touch t = {(int16_t)x, (int16_t)y, down != 0};
    if (touch_count && t.down && touches[(touch_head + touch_count - 1) % 64].down) {   // a move: replace
        touches[(touch_head + touch_count - 1) % 64] = t;
        return;
    }
    if (touch_count == 64) {   // full: keep the newest state, so a release is never lost
        touches[(touch_head + 63) % 64] = t;
        return;
    }
    touches[(touch_head + touch_count++) % 64] = t;
}
}

// The app turned its screen (H across, W down): it is drawn into `turned_fb`
// and copied into the framebuffer the way the board's panel shows it, the
// picture's top at the right edge. The page's canvas and its touches stay
// upright, so the page needs to know nothing of it; the touches are turned here.
static uint16_t turned_fb[th::H * th::W];
static bool landscape;
void platform_landscape(bool on) {
    landscape = on;
    lv_display_set_buffers(lv_display_get_default(), on ? (void *)turned_fb : (void *)fb, nullptr, sizeof(fb),
                           LV_DISPLAY_RENDER_MODE_DIRECT);
}

static void flush_cb(lv_display_t *d, const lv_area_t *a, uint8_t *) {
    if (landscape && lv_display_flush_is_last(d))
        for (int y = 0; y < th::H; y++)
            for (int x = 0; x < th::W; x++) fb[y * th::W + x] = turned_fb[(th::W - 1 - x) * th::H + y];
    if (lv_display_flush_is_last(d))
        EM_ASM({ Module.onFlush(); });
    lv_display_flush_ready(d);
}

static void touch_read(lv_indev_t *, lv_indev_data_t *data) {
    if (touch_count) {
        last = touches[touch_head];
        touch_head = (touch_head + 1) % 64;
        touch_count--;
    }
    data->point.x = landscape ? last.y : last.x;
    data->point.y = landscape ? (th::W - 1) - last.x : last.y;
    data->state = last.down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static uint32_t now_ms() { return (uint32_t)emscripten_get_now(); }

static void loop() { lv_timer_handler(); }

// The cable comes out: nothing runs any more. The page then zeroes all of this
// instance's memory and drops it; plugging back in starts a new one.
extern "C" EMSCRIPTEN_KEEPALIVE void web_unplug() { emscripten_cancel_main_loop(); }

int main() {
    lv_init();
    lv_tick_set_cb(now_ms);
    lv_display_t *d = lv_display_create(th::W, th::H);
    lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(d, fb, nullptr, sizeof(fb), LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(d, flush_cb);
    lv_indev_t *in = lv_indev_create();
    lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(in, touch_read);
    ui_build();
    emscripten_set_main_loop(loop, 0, false);
    return 0;
}
