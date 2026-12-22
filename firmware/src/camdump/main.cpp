// camdump: a separate test firmware, never the signer. It sends the board
// camera's pictures to a PC over USB serial, so the handwriting reader can be
// tested on what the OV5640 really sees (handwriting/capture.py or the
// website's contribute/ page drives it).
// It links no app code: no seed, no wallet, no reader. Only src/board's
// camera and display, unchanged, so the pictures are the signer's.
//
// Serial protocol (lines from the PC):
//   id <text>   shown under the preview (the card and light being shot)
//   c           take a shot
//   b           reboot to the BOOT drive (to flash the signer back)
//   o <0-3>     which way up the picture comes, until camdump restarts: bit 0
//               flips it top to bottom, bit 1 mirrors it left to right. The
//               signer's two (camera.cpp, orient): 2 for the kit's camera, the
//               default, 1 for the other module (its scan screens' rotate button)
//   r           camera ID: "GFD id chip=<0x300A,0x300B> rev=<0x302A>\n", then
//               "GFD otp" and the OTP bytes 0x3D00-0x3D1F as hex, 4 per group
//               (to tell Waveshare's two OV5640 modules apart, issue #334);
//               a byte that couldn't be read prints as ??, never 00
//   e <lines>   longest exposure auto exposure may use, in lines of 46us,
//               rounded to whole 10ms bands of 217 lines (1..4: 217, 434, 651,
//               868 = 40ms, the most this frame timing allows). With the
//               banding filter on, the band count 0x3a0e/0x3a0d is the real
//               limit, not the max-exposure registers 0x3a02/03, 0x3a14/15.
//   f <code>    lens position, 0..1023 (the signer: CAM_FOCUS in camera.cpp);
//               camera.cpp sets its own on every capture start, so it's put
//               back after each frame
//   a <n>       frames to average per shot, 1..8: the still is the mean of n
//               preview frames, each band of the zoom the mean of n frames of
//               that band (the page holds still; noise falls by sqrt(n))
// A shot (also on a tap of the screen) is sent as:
//   GFD still 240 180 exp=<lines> gain=<x16> ... frames=<n>\n + 240*180 bytes  (what page_find sees)
//   GFD zoom 480 360\n + 480*360 bytes, in bands from later frames, as the app cuts strips
//   GFD done\n
#include <Arduino.h>
#include <Wire.h>
#include <lvgl.h>
#include "../board/display.h"
#include "../board/touch.h"
#include "../app/qrscan.h"

#define W 240
#define H 180
#define BAND 60

alignas(4) static uint8_t prev[W * H];
// the whole sharper picture: all bands are taken first, one per frame, as fast
// as the signer takes them, and only then sent (sending between bands took
// seconds, and a hand that moved meanwhile tore the picture)
alignas(4) static uint8_t zoom[W * CAM_ZOOM * H * CAM_ZOOM];
// running sums for averaging one band of the zoom; a still's are kept in
// zoom, idle until the bands are taken
static uint16_t sum[W * CAM_ZOOM * BAND];
static int frames = 1;
static lv_image_dsc_t prev_dsc;
static lv_obj_t *prev_img, *id_label, *info_label;
static volatile bool tapped;
static int shots;

static int reg_read(uint16_t r) {   // -1 if the read failed; camera.cpp has begun Wire1 by the time this runs
    Wire1.beginTransmission(0x3C);
    Wire1.write(r >> 8);
    Wire1.write(r & 0xFF);
    if (Wire1.endTransmission() != 0 || Wire1.requestFrom(0x3C, 1) != 1) return -1;
    return Wire1.read();
}

static uint8_t reg(uint16_t r) {
    int v = reg_read(r);
    return v < 0 ? 0 : v;
}

static void print_reg(uint16_t r) {   // two hex digits, or ?? if the read failed (not a real 00)
    int v = reg_read(r);
    if (v < 0) Serial.print("??");
    else Serial.printf("%02X", v);
}

static void set_reg(uint16_t r, uint8_t v) {
    Wire1.beginTransmission(0x3C);
    Wire1.write(r >> 8);
    Wire1.write(r & 0xFF);
    Wire1.write(v);
    Wire1.endTransmission();
}

static int max_exp;   // 0: the signer's own
static int focus = -1;   // -1: the signer's own

static void apply_focus() {
    if (focus < 0) return;
    set_reg(0x3602, (focus & 0x0F) << 4);
    set_reg(0x3603, (focus >> 4) & 0x3F);
}

// The AEC's limit: how many 10ms bands, for 50Hz (0x3a0e) and 60Hz (0x3a0d) banding.
static void apply_max_exp() {
    if (!max_exp) return;
    set_reg(0x3a0e, max_exp / 217);
    set_reg(0x3a0d, max_exp / 217);
}

// Serial.write waits for as long as the PC doesn't read (a tap while nothing
// listens): give up after 2s without progress instead of hanging for good.
static bool send(const uint8_t *p, size_t n) {
    uint32_t t = millis();
    while (n) {
        size_t k = Serial.availableForWrite();
        if (!k) {
            if (millis() - t > 2000) return false;
            delay(1);
            continue;
        }
        k = Serial.write(p, k < n ? k : n);
        p += k;
        n -= k;
        t = millis();
    }
    return true;
}

static void info(const char *s) {
    lv_label_set_text(info_label, s);
    lv_timer_handler();
}

static void shot() {
    int w, h;
    size_t room;
    uint32_t exp = ((reg(0x3500) & 0x0F) << 16 | reg(0x3501) << 8 | reg(0x3502)) >> 4;
    uint32_t gain = (reg(0x350A) & 0x03) << 8 | reg(0x350B);
    // a fresh frame first: right after a shot the preview has none yet
    for (uint32_t t0 = millis(); millis() - t0 < 1500;) {
        const uint8_t *f = platform_camera_frame(&w, &h);
        apply_focus();
        if (f) { memcpy(prev, f, sizeof(prev)); break; }
    }
    // more preview frames, added up (the first is prev)
    int got = 1;
    uint16_t *ssum = (uint16_t *)zoom;
    static_assert(sizeof(zoom) >= W * H * sizeof(uint16_t), "a still's sums fit in zoom");
    if (frames > 1) {
        for (int i = 0; i < W * H; i++) ssum[i] = prev[i];
        for (uint32_t t0 = millis(); got < frames && millis() - t0 < 1500 * frames;) {
            const uint8_t *f = platform_camera_frame(&w, &h);
            apply_focus();
            if (!f || w != W || h != H) continue;
            for (int i = 0; i < W * H; i++) ssum[i] += f[i];
            got++;
        }
    }
    uint8_t *still = platform_camera_still(&w, &h, &room);
    if (still && got > 1)
        for (int i = 0; i < W * H; i++) still[i] = uint8_t((ssum[i] + got / 2) / got);
    if (!still) {
        Serial.printf("GFD done error=%s\n", platform_camera_error() ? platform_camera_error() : "no picture");
        info("No picture");
        return;
    }
    info("Sending...");
    Serial.printf("GFD still %d %d exp=%lu gain=%lu max_exp=%d focus=%d frames=%d\n", w, h, (unsigned long)exp,
                  (unsigned long)gain, max_exp ? max_exp : 217, focus, got);
    if (!send(still, w * h)) {
        platform_camera_still_free();
        info("Not sent: is the PC listening?");
        return;
    }
    Serial.printf("GFD zoom %d %d\n", w * CAM_ZOOM, h * CAM_ZOOM);
    bool ok = true;
    const int zw = w * CAM_ZOOM, zh = h * CAM_ZOOM;
    for (int y0 = 0; ok && y0 < zh; y0 += BAND) {
        uint8_t *b = zoom + y0 * zw;
        ok = platform_camera_band(y0, BAND, b);
        if (!ok || frames == 1) continue;
        for (int i = 0; i < zw * BAND; i++) sum[i] = b[i];
        for (int k = 1; ok && k < frames; k++) {
            ok = platform_camera_band(y0, BAND, b);
            for (int i = 0; ok && i < zw * BAND; i++) sum[i] += b[i];
        }
        for (int i = 0; ok && i < zw * BAND; i++) b[i] = uint8_t((sum[i] + frames / 2) / frames);
    }
    if (!ok) memset(zoom, 0, sizeof(zoom));   // keep the byte count; the host sees the error line
    if (!send(zoom, sizeof(zoom))) {
        platform_camera_still_free();
        info("Not sent: is the PC listening?");
        return;
    }
    Serial.printf(ok ? "GFD done\n" : "GFD done error=%s\n", platform_camera_error() ? platform_camera_error() : "zoom failed");
    Serial.flush();
    platform_camera_still_free();
    char s[48];
    snprintf(s, sizeof(s), ok ? "Shot %d sent" : "Shot %d: zoom failed", ++shots);
    info(s);
}

static char line[64];
static int line_n;

static void serial_in() {
    while (Serial.available()) {
        int c = Serial.read();
        if (c != '\n' && c != '\r') {
            if (line_n < (int)sizeof(line) - 1) line[line_n++] = c;
            continue;
        }
        line[line_n] = 0;
        line_n = 0;
        if (!strcmp(line, "c")) shot();
        else if (!strcmp(line, "b")) rp2040.rebootToBootloader();
        else if (!strncmp(line, "o ", 2)) {   // orientation: bit 0 flip top to bottom, bit 1 mirror left to right
            int v = atoi(line + 2) & 3;
            set_reg(0x3820, v & 1 ? 0x07 : 0x01);
            set_reg(0x3821, v & 2 ? 0x06 : 0x00);
            char s[40];
            snprintf(s, sizeof(s), "Orientation %d", v);
            info(s);
        }
        else if (!strcmp(line, "r")) {   // camera ID: chip id, revision, OTP 0x3D00-0x3D1F
            Serial.print("GFD id chip=");
            print_reg(0x300A);
            print_reg(0x300B);
            Serial.print(" rev=");
            print_reg(0x302A);
            Serial.println();
            set_reg(0x3D21, 0x01);
            delay(20);
            Serial.print("GFD otp");
            for (int r = 0x3D00; r < 0x3D20; r++) {
                if (!(r & 3)) Serial.print(" ");
                print_reg(r);
            }
            Serial.println();
            set_reg(0x3D21, 0x00);
        }
        else if (!strncmp(line, "id ", 3)) lv_label_set_text(id_label, line + 3);
        else if (!strncmp(line, "e ", 2)) {
            int v = atoi(line + 2);
            int bands = (v + 108) / 217;
            max_exp = 217 * (bands < 1 ? 1 : bands > 4 ? 4 : bands);
            apply_max_exp();
            char s[40];
            snprintf(s, sizeof(s), "Max exposure %d lines", max_exp);
            info(s);
        } else if (!strncmp(line, "a ", 2)) {
            int v = atoi(line + 2);
            frames = v < 1 ? 1 : v > 8 ? 8 : v;
            char s[40];
            snprintf(s, sizeof(s), "Averaging %d frames", frames);
            info(s);
        } else if (!strncmp(line, "f ", 2)) {
            int v = atoi(line + 2);
            focus = v < 0 ? 0 : v > 1023 ? 1023 : v;
            apply_focus();
            char s[40];
            snprintf(s, sizeof(s), "Focus %d", focus);
            info(s);
        }
    }
}

void setup() {
    Serial.begin(115200);
    lv_init();
    lv_tick_set_cb([]() -> uint32_t { return millis(); });
    display_init();
    const bool touch_ok = touch_init() != nullptr;
    if (!touch_ok) Serial.println("Touch initialization failed; use PC controls.");

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    prev_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    prev_dsc.header.cf = LV_COLOR_FORMAT_L8;
    prev_dsc.header.w = W;
    prev_dsc.header.h = H;
    prev_dsc.header.stride = W;
    prev_dsc.data_size = sizeof(prev);
    prev_dsc.data = prev;
    prev_img = lv_image_create(scr);
    lv_image_set_src(prev_img, &prev_dsc);
    lv_obj_set_pos(prev_img, 0, 0);

    lv_obj_t *title = lv_label_create(scr);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_label_set_text(title, "camdump: test firmware, not the signer");
    lv_obj_set_pos(title, 6, H + 8);
    id_label = lv_label_create(scr);
    lv_obj_set_style_text_color(id_label, lv_color_hex(0xFFD24A), 0);
    lv_label_set_text(id_label, "waiting for the PC");
    lv_obj_set_pos(id_label, 6, H + 34);
    info_label = lv_label_create(scr);
    lv_obj_set_style_text_color(info_label, lv_color_hex(0xA0A0A0), 0);
    lv_label_set_text(info_label, touch_ok ? "Tap or press Enter to shoot" : "Press Enter to shoot");
    lv_obj_set_pos(info_label, 6, H + 60);
    if (touch_ok) {
        lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(scr, [](lv_event_t *) { tapped = true; }, LV_EVENT_CLICKED, nullptr);
    } else {
        // Keep a separate warning visible when camera/serial commands replace info_label.
        lv_obj_t *warning = lv_label_create(scr);
        lv_obj_set_width(warning, W - 12);
        lv_label_set_long_mode(warning, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_color(warning, lv_color_hex(0xFFD24A), 0);
        lv_label_set_text(warning, "Touch initialization failed. Use PC controls; check connection before restart.");
        lv_obj_set_pos(warning, 6, H + 86);
    }
}

void loop() {
    int w, h;
    const uint8_t *f = platform_camera_frame(&w, &h);
    apply_focus();
    static bool applied;
    if (f && !applied) { apply_max_exp(); applied = true; }
    if (f && w == W && h == H) {
        memcpy(prev, f, sizeof(prev));
        lv_obj_invalidate(prev_img);
    } else if (!f && platform_camera_error()) {
        info(platform_camera_error());
    }
    serial_in();
    if (tapped) {
        tapped = false;
        delay(300);   // let the hand that tapped settle
        shot();
    }
    lv_timer_handler();
}
