// OV5640 camera: SCCB setup on I2C1, 8-bit DVP capture with PIO + DMA.
// Ported from Waveshare's C/02-CAM demo (cam.c, ov5640.c, picampinos.pio): same
// clock, PLL and window, but the sensor outputs Y8 instead of RGB565, so a
// frame is already the grayscale image quirc wants.
#include <Arduino.h>
#include <Wire.h>
#include <string.h>
#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "hardware/sync.h"
#include "hardware/pio.h"
#include "hardware/pio_instructions.h"
#include "hardware/pwm.h"
#include "board_pins.h"
#include "display.h"
#include "../app/qrscan.h"

#define CAM_ADDR 0x3C
#define CAM_W 240
#define CAM_H 320
// The app gets the middle rows: 240x180, the size of the scan preview.
#define OUT_H 180
#define OUT_Y ((CAM_H - OUT_H) / 2)

// Lens position for autofocus modules, as a 10-bit VCM DAC code (0 = resting,
// focused far away). No autofocus firmware is loaded; the lens is parked at
// one distance. TODO: tune on hardware until a QR at ~12cm is sharp.
// Fixed-focus modules have no VCM and ignore this.
#define CAM_FOCUS 400

#define DELAY 0xFFFF
static const uint16_t init_regs[][2] = {
    // Waveshare's sensor_default_regs
    {0x3008, 0x82}, {DELAY, 10}, {0x3008, 0x42}, {0x3103, 0x13}, {0x3017, 0xff}, {0x3018, 0xff},
    {0x302c, 0xc3}, {0x4740, 0x21}, {0x4713, 0x02}, {0x5001, 0x83}, {0x3000, 0x20}, {DELAY, 10},
    {0x3002, 0x1c}, {0x3004, 0xff}, {0x3006, 0xc3}, {0x5000, 0xa7}, {0x5001, 0xa3}, {0x5003, 0x08},
    {0x370c, 0x02}, {0x3634, 0x40}, {0x3a02, 0x03}, {0x3a03, 0xd8}, {0x3a08, 0x01}, {0x3a09, 0x27},
    {0x3a0a, 0x00}, {0x3a0b, 0xf6}, {0x3a0d, 0x04}, {0x3a0e, 0x03}, {0x3a0f, 0x30}, {0x3a10, 0x28},
    {0x3a11, 0x60}, {0x3a13, 0x43}, {0x3a14, 0x03}, {0x3a15, 0xd8}, {0x3a18, 0x00}, {0x3a19, 0xf8},
    {0x3a1b, 0x30}, {0x3a1e, 0x26}, {0x3a1f, 0x14}, {0x3600, 0x08}, {0x3601, 0x33}, {0x3c01, 0xa4},
    {0x3c04, 0x28}, {0x3c05, 0x98}, {0x3c06, 0x00}, {0x3c07, 0x08}, {0x3c08, 0x00}, {0x3c09, 0x1c},
    {0x3c0a, 0x9c}, {0x3c0b, 0x40}, {0x460c, 0x22}, {0x4001, 0x02}, {0x4004, 0x02}, {0x5180, 0xff},
    {0x5181, 0xf2}, {0x5182, 0x00}, {0x5183, 0x14}, {0x5184, 0x25}, {0x5185, 0x24}, {0x5186, 0x09},
    {0x5187, 0x09}, {0x5188, 0x09}, {0x5189, 0x75}, {0x518a, 0x54}, {0x518b, 0xe0}, {0x518c, 0xb2},
    {0x518d, 0x42}, {0x518e, 0x3d}, {0x518f, 0x56}, {0x5190, 0x46}, {0x5191, 0xf8}, {0x5192, 0x04},
    {0x5193, 0x70}, {0x5194, 0xf0}, {0x5195, 0xf0}, {0x5196, 0x03}, {0x5197, 0x01}, {0x5198, 0x04},
    {0x5199, 0x12}, {0x519a, 0x04}, {0x519b, 0x00}, {0x519c, 0x06}, {0x519d, 0x82}, {0x519e, 0x38},
    {0x5381, 0x1e}, {0x5382, 0x5b}, {0x5383, 0x08}, {0x5384, 0x0a}, {0x5385, 0x7e}, {0x5386, 0x88},
    {0x5387, 0x7c}, {0x5388, 0x6c}, {0x5389, 0x10}, {0x538a, 0x01}, {0x538b, 0x98}, {0x5300, 0x10},
    {0x5301, 0x10}, {0x5302, 0x18}, {0x5303, 0x19}, {0x5304, 0x10}, {0x5305, 0x10}, {0x5306, 0x08},
    {0x5307, 0x16}, {0x5308, 0x40}, {0x5309, 0x10}, {0x530a, 0x10}, {0x530b, 0x04}, {0x530c, 0x06},
    {0x5480, 0x01}, {0x5481, 0x00}, {0x5482, 0x1e}, {0x5483, 0x3b}, {0x5484, 0x58}, {0x5485, 0x66},
    {0x5486, 0x71}, {0x5487, 0x7d}, {0x5488, 0x83}, {0x5489, 0x8f}, {0x548a, 0x98}, {0x548b, 0xa6},
    {0x548c, 0xb8}, {0x548d, 0xca}, {0x548e, 0xd7}, {0x548f, 0xe3}, {0x5490, 0x1d}, {0x5580, 0x04},
    {0x5583, 0x40}, {0x5584, 0x10}, {0x5586, 0x20}, {0x5587, 0x00}, {0x5588, 0x01}, {0x5589, 0x10},
    {0x558a, 0x00}, {0x558b, 0xf8}, {0x501d, 0x40}, {0x3008, 0x02}, {0x3c00, 0x04}, {DELAY, 300},
    // Window: sensor rows/columns (352,26)..(1792,1946), binned and scaled to 240x320
    {0x3800, 0x01}, {0x3801, 0x60}, {0x3802, 0x00}, {0x3803, 0x1a},
    {0x3804, 0x07}, {0x3805, 0x00}, {0x3806, 0x07}, {0x3807, 0x9a},
    {0x3808, CAM_W >> 8}, {0x3809, CAM_W & 0xff}, {0x380a, CAM_H >> 8}, {0x380b, CAM_H & 0xff},
    // HTS 1896, VTS 984: the 1920 rows, skipped 2:1, are 960 lines. Linux's
    // ov5640.c subsampled DVP modes and OmniVision's app note use the same.
    // Waveshare had the full-size 2592x1944: 122ms frames, 8fps; this is 45ms, 22fps.
    {0x380c, 0x07}, {0x380d, 0x68}, {0x380e, 0x03}, {0x380f, 0xd8},
    {0x3810, 0x00}, {0x3811, 0x10}, {0x3812, 0x00}, {0x3813, 0x0e}, {DELAY, 50},
    // Binning
    {0x3820, 0x01}, {0x3821, 0x00},  // bit 0 binning; flip and mirror (bits 1-2) are set by orient()
    {0x4514, 0xaa}, {0x4520, 0x0b}, {0x3814, 0x31}, {0x3815, 0x31},
    {DELAY, 50},
    // PLL for the 37.5MHz XCLK: about 20MHz PCLK
    {0x3039, 0x00}, {0x3034, 0x1a}, {0x3035, 0x11}, {0x3036, 0x0b}, {0x3037, 0x01}, {0x3108, 0x16},
    {0x3824, 0x04}, {0x460c, 0x22}, {0x3103, 0x13}, {DELAY, 50},
    // Banding filter for this line time (SCLK 41.25MHz / HTS 1896 = 46us), as
    // ov5640_set_bandingfilter: 50Hz step 217 lines (10ms), 60Hz 180.
    // Waveshare's 295/246 were for other clocks.
    // Short shutter for animated QRs (Sparrow shows a new one every 200ms):
    // auto exposure may use at most one band, 10ms, and makes up the rest with
    // gain (up to 15.5x, 0x3a18/19). Not shorter: paper in room light needs
    // the light, and below one step mains flicker stripes it. Scan seed allows
    // four (platform_camera_long_exposure): a seed holds still.
    // The band count (0x3a0e, 0x3a0d) is what limits it: in the dark, auto
    // exposure jumps straight to that many bands, past the max exposure
    // registers 0x3a02/03 and 0x3a14/15 (measured on the board: 868 lines with
    // 4 bands and those at 217), so they stay at Waveshare's VTS.
    {0x3a08, 0x00}, {0x3a09, 0xd9}, {0x3a0a, 0x00}, {0x3a0b, 0xb4}, {0x3a0e, 0x01}, {0x3a0d, 0x01},
    // Output format Y8: one byte per pixel (Waveshare uses RGB565: 0x501f=0x01, 0x4300=0x61)
    {0x501f, 0x00}, {0x4300, 0x10}, {DELAY, 50},
};

static void wr(uint16_t reg, uint8_t v) {
    Wire1.beginTransmission(CAM_ADDR);
    Wire1.write(reg >> 8);
    Wire1.write(reg & 0xFF);
    Wire1.write(v);
    Wire1.endTransmission();
}

static bool rd(uint16_t reg, uint8_t *out) {
    Wire1.beginTransmission(CAM_ADDR);
    Wire1.write(reg >> 8);
    Wire1.write(reg & 0xFF);
    if (Wire1.endTransmission() != 0) return false;
    if (Wire1.requestFrom(CAM_ADDR, 1) != 1) return false;
    *out = Wire1.read();
    return true;
}

static enum { CAM_OFF, CAM_FAILED, CAM_IDLE, CAM_BUSY } state = CAM_OFF;
// Only the preview's rows are captured, into two slots. When one is full the
// DMA interrupt starts the next frame into the other, so the camera takes
// every frame however slow the loop is (animated QRs change every 200ms).
// The app copies a frame as soon as it has it (preview, quirc), and the slot
// it was given is written again no sooner than the rows above the preview's
// of a later frame.
#define SLOT (CAM_W * OUT_H)
#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
// The synchronous LCD flush on this target needs only one 16-line draw
// buffer (display.cpp), freeing another 20 KiB for Haller. Keep the two
// camera slots at 86,400 bytes; only the still/search arena uses the tail.
alignas(16) static uint8_t frame[116 * 1024];
#else
static uint8_t frame[2 * SLOT];
#endif
static volatile int filling;     // the slot the DMA writes while CAM_BUSY
static volatile int ready = -1;  // a whole frame the app hasn't had yet
static int shown = -1;           // the slot last given to the app
static PIO pio;
static uint sm, prog_offset;
static int dma_ch;
static bool still_held;        // the app has `frame` as its still: stopping leaves it be
static bool zoomed;            // the sensor outputs CAM_W * CAM_ZOOM x CAM_H * CAM_ZOOM
static volatile uint32_t armed_ms;
static bool asleep;
static bool long_exp;          // Scan seed: up to 4 bands of exposure, not 1
static bool qr_zoom;           // Scan QR: frames are the middle of the zoomed picture
static char cam_err[40];   // shown on the scan screen, see platform_camera_error()

// Wait for the start of a frame, drop X + 1 bytes (none if X is 0: a band
// starts that far into the frame), then push one byte per PCLK while HREF is
// high. Dropping a byte takes as many cycles as pushing one.
static uint16_t prog_instr[11];
static const pio_program_t prog = {prog_instr, 11, -1};

static void dma_irq();
static void orient();

static bool camera_init() {
    // 37.5MHz XCLK at the 150MHz system clock, as in the Waveshare demo
    uint32_t top = clock_get_hz(clk_sys) / 37000000 - 1;
    gpio_set_function(PIN_CAM_XCLK, GPIO_FUNC_PWM);
    pwm_config pc = pwm_get_default_config();
    pwm_config_set_wrap(&pc, top);
    pwm_init(pwm_gpio_to_slice_num(PIN_CAM_XCLK), &pc, true);
    pwm_set_gpio_level(PIN_CAM_XCLK, (top + 1) / 2);
    delay(50);

    Wire1.setSDA(PIN_CAM_SDA);
    Wire1.setSCL(PIN_CAM_SCL);
    Wire1.setClock(100000);
    Wire1.begin();

    uint8_t hi = 0, lo = 0;
    bool ok = rd(0x300A, &hi) && rd(0x300B, &lo);
    if (!ok) {   // nothing answers on SCCB: the ribbon, most often
        snprintf(cam_err, sizeof(cam_err), "Not found: check its cable");
        return false;
    }
    if (hi != 0x56 || lo != 0x40) {
        snprintf(cam_err, sizeof(cam_err), "Not an OV5640 (id 0x%02X%02X)", hi, lo);
        return false;
    }

    for (size_t i = 0; i < sizeof(init_regs) / sizeof(init_regs[0]); i++) {
        if (init_regs[i][0] == DELAY) delay(init_regs[i][1]);
        else wr(init_regs[i][0], init_regs[i][1]);
    }
    if (long_exp) { wr(0x3a0e, 4); wr(0x3a0d, 4); }
    orient();

    // (jmp targets are relative to the program: adding it relocates them)
    prog_instr[0] = pio_encode_wait_gpio(false, PIN_CAM_VSYNC);
    prog_instr[1] = pio_encode_wait_gpio(true, PIN_CAM_VSYNC);
    prog_instr[2] = pio_encode_jmp_not_x(7);
    prog_instr[3] = pio_encode_wait_gpio(true, PIN_CAM_HREF);      // drop
    prog_instr[4] = pio_encode_wait_gpio(true, PIN_CAM_PCLK);
    prog_instr[5] = pio_encode_wait_gpio(false, PIN_CAM_PCLK) | pio_encode_delay(1);
    prog_instr[6] = pio_encode_jmp_x_dec(3);
    prog_instr[7] = pio_encode_wait_gpio(true, PIN_CAM_HREF);      // push: wrap target
    prog_instr[8] = pio_encode_wait_gpio(true, PIN_CAM_PCLK);
    prog_instr[9] = pio_encode_in(pio_pins, 8);
    // one extra cycle so HREF has settled when the loop checks it again
    prog_instr[10] = pio_encode_wait_gpio(false, PIN_CAM_PCLK) | pio_encode_delay(1);
    if (!pio_claim_free_sm_and_add_program(&prog, &pio, &sm, &prog_offset)) return false;

    for (int i = 0; i < 8; i++) pio_gpio_init(pio, PIN_CAM_D0 + i);
    pio_gpio_init(pio, PIN_CAM_VSYNC);
    pio_gpio_init(pio, PIN_CAM_HREF);
    pio_gpio_init(pio, PIN_CAM_PCLK);

    pio_sm_config c = pio_get_default_sm_config();
    sm_config_set_wrap(&c, prog_offset + 7, prog_offset + 10);
    sm_config_set_in_pins(&c, PIN_CAM_D0);
    sm_config_set_in_shift(&c, false, true, 8);   // autopush every byte
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_RX);
    pio_sm_init(pio, sm, prog_offset, &c);

    dma_ch = dma_claim_unused_channel(true);
    irq_add_shared_handler(DMA_IRQ_0, dma_irq, PICO_SHARED_IRQ_HANDLER_DEFAULT_ORDER_PRIORITY);
    irq_set_enabled(DMA_IRQ_0, true);
    return true;
}

// Output size, scaled by the ISP from the same window: the same view, more or fewer pixels.
static void set_size(int w, int h) {
    wr(0x3808, w >> 8); wr(0x3809, w & 0xff);
    wr(0x380a, h >> 8); wr(0x380b, h & 0xff);
}

// Which way up the picture comes depends on the module. The camera in
// Waveshare's -C kit (DC-5M21-5640-803-V1) sends it mirrored left to right.
// Others (FD5640 500W-V11, from Amazon) sit the other way round in their
// holder and send it mirrored top to bottom. The sensor turns it the right
// way up: mirror (0x3821) for the kit's, flip (0x3820) for the other kind,
// bits 1-2 of each, as Linux's ov5640.c does; bit 0 is binning and stays on
// in 0x3820 only. The scan screens' rotate button switches between the two
// (platform_camera_rotate), for this session only: nothing is saved. Either
// way the preview's rows are the middle of the frame, the same rows.
static bool turned;   // false: the kit's camera

static void orient() {
    wr(0x3820, turned ? 0x07 : 0x01);
    wr(0x3821, turned ? 0x00 : 0x06);
}

void platform_camera_rotate() {
    turned = !turned;
    if (state != CAM_OFF && state != CAM_FAILED) orient();   // a frame under way may be half and half
}

static void set_focus(bool on) {
    // 0x3603: bit 7 power down, bits 5:0 D[9:4]. 0x3602: bits 7:4 D[3:0], low bits 0 = jump directly
    wr(0x3602, on ? (CAM_FOCUS & 0x0F) << 4 : 0x00);
    wr(0x3603, on ? (CAM_FOCUS >> 4) & 0x3F : 0x80);
}

// Restart at the next frame, dropping its first `skip` bytes. The count goes
// in through the TX FIFO, given back for a moment (the RX one has joined it).
static void restart_sm(uint32_t skip) {
    pio_sm_set_enabled(pio, sm, false);
    pio_sm_restart(pio, sm);
    hw_clear_bits(&pio->sm[sm].shiftctrl, PIO_SM0_SHIFTCTRL_FJOIN_RX_BITS);
    pio_sm_clear_fifos(pio, sm);
    pio_sm_put(pio, sm, skip ? skip - 1 : 0);
    pio_sm_exec(pio, sm, pio_encode_pull(false, true));
    pio_sm_exec(pio, sm, pio_encode_mov(pio_x, pio_osr));
    hw_set_bits(&pio->sm[sm].shiftctrl, PIO_SM0_SHIFTCTRL_FJOIN_RX_BITS);
    pio_sm_clear_fifos(pio, sm);
    pio_sm_exec(pio, sm, pio_encode_jmp(prog_offset));
}

// Capture the next frame's preview rows into `slot`, dropping the rows before them.
static void arm(int slot) {
    restart_sm(OUT_Y * CAM_W);
    dma_channel_config dc = dma_channel_get_default_config(dma_ch);
    channel_config_set_read_increment(&dc, false);
    channel_config_set_write_increment(&dc, true);
    channel_config_set_transfer_data_size(&dc, DMA_SIZE_8);
    channel_config_set_dreq(&dc, pio_get_dreq(pio, sm, false));
    dma_channel_configure(dma_ch, &dc, frame + slot * SLOT, &pio->rxf[sm], SLOT, true);

    pio_sm_set_enabled(pio, sm, true);
    armed_ms = millis();
    filling = slot;
    state = CAM_BUSY;
}

// A frame is complete: it's the app's next, and the next frame goes into the other slot.
static void dma_irq() {
    if (!dma_channel_get_irq0_status(dma_ch)) return;   // the IRQ is shared
    dma_channel_acknowledge_irq0(dma_ch);
    ready = filling;
    arm(1 - filling);
}

static void start_capture(int slot) {
    ready = -1;
    dma_channel_acknowledge_irq0(dma_ch);
    dma_channel_set_irq0_enabled(dma_ch, true);
    arm(slot);
}

// Also before a band or a still: those use the channel without the interrupt.
static void stop_capture() {
    dma_channel_set_irq0_enabled(dma_ch, false);
    dma_channel_abort(dma_ch);
    dma_channel_acknowledge_irq0(dma_ch);
    pio_sm_set_enabled(pio, sm, false);
    state = CAM_IDLE;
}

static bool wait_frames(int n);

// Scan QR's zoom: the middle 180 rows of the zoomed (CAM_ZOOM times) picture
// at its full width fill both slots of `frame` exactly; its middle CAM_W
// columns are then the view's middle at twice the size. Waited for, like a band.
static const uint8_t *zoom_frame(int *width, int *height) {
    const int zw = CAM_W * CAM_ZOOM, zh = CAM_H * CAM_ZOOM;
    static_assert(CAM_W * CAM_ZOOM * OUT_H <= sizeof(frame), "the zoomed rows fit in frame");
    stop_capture();
    bool settle = !zoomed;
    if (!zoomed) {
        set_size(zw, zh);
        zoomed = true;
    }
    if (settle && !wait_frames(2)) {
        snprintf(cam_err, sizeof(cam_err), "No picture: check its cable");
        return nullptr;
    }
    restart_sm(uint32_t(zh - OUT_H) / 2 * zw);
    dma_channel_config dc = dma_channel_get_default_config(dma_ch);
    channel_config_set_read_increment(&dc, false);
    channel_config_set_write_increment(&dc, true);
    channel_config_set_transfer_data_size(&dc, DMA_SIZE_8);
    channel_config_set_dreq(&dc, pio_get_dreq(pio, sm, false));
    dma_channel_configure(dma_ch, &dc, frame, &pio->rxf[sm], (size_t)CAM_W * CAM_ZOOM * OUT_H, true);
    pio_sm_set_enabled(pio, sm, true);
    uint32_t t0 = millis();
    while (dma_channel_is_busy(dma_ch) && millis() - t0 < 1000) {}
    bool ok = !dma_channel_is_busy(dma_ch);
    dma_channel_abort(dma_ch);
    pio_sm_set_enabled(pio, sm, false);
    if (!ok) {
        snprintf(cam_err, sizeof(cam_err), "No picture: check its cable");
        return nullptr;
    }
    for (int y = 0; y < OUT_H; y++)   // each row moves down, never over one still to come
        memmove(frame + y * CAM_W, frame + y * zw + (zw - CAM_W) / 2, CAM_W);
    memset(frame + SLOT, 0, sizeof(frame) - SLOT);    // the rest of the picture and the Haller search tail
    shown = 0;
    cam_err[0] = 0;
    *width = CAM_W;
    *height = OUT_H;
    return frame;
}

void platform_camera_zoom(bool on) { qr_zoom = on; }

#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
uint8_t *camera_idle_frame(size_t *n) {
    if ((state == CAM_OFF || state == CAM_FAILED || asleep) && !still_held) {
        if (n) *n = sizeof(frame);
        return frame;
    }
    if (n) *n = 0;
    return nullptr;
}
#endif

const uint8_t *platform_camera_frame(int *width, int *height) {
    if (state == CAM_OFF) state = camera_init() ? CAM_IDLE : CAM_FAILED;
    if (state == CAM_FAILED) return nullptr;
#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
    display_release_shared_buf();
#endif

    if (asleep) {
        wr(0x3008, 0x02);
        asleep = false;
    }
    if (qr_zoom) return zoom_frame(width, height);
    if (zoomed) {   // back from reading a page; the first frame may be torn, the preview shrugs it off
        set_size(CAM_W, CAM_H);
        zoomed = false;
        cam_err[0] = 0;   // a band's error was the reading screen's to show, not the preview's
    }
    if (state == CAM_BUSY) {
        uint32_t s = save_and_disable_interrupts();
        int r = ready;
        ready = -1;
        uint32_t armed = armed_ms;
        restore_interrupts(s);
        if (r >= 0) {   // the DMA is on the other slot now
            shown = r;
            cam_err[0] = 0;
            *width = CAM_W;
            *height = OUT_H;
            return frame + r * SLOT;
        }
        if (millis() - armed < 1000) return nullptr;
        // no VSYNC/PCLK, or fewer bytes than expected
        snprintf(cam_err, sizeof(cam_err), "No picture: check its cable");
        stop_capture();
    }
    set_focus(true);
    start_capture(shown == 0 ? 1 : 0);
    return nullptr;
}

const char *platform_camera_error() { return cam_err[0] ? cam_err : nullptr; }

// The band count is the real limit on auto exposure (see init_regs); it takes
// effect within a frame or two, also while the camera runs.
void platform_camera_long_exposure(bool on) {
    long_exp = on;
    if (state == CAM_OFF || state == CAM_FAILED) return;   // camera_init applies it
    wr(0x3a0e, on ? 4 : 1);
    wr(0x3a0d, on ? 4 : 1);
}

// One preview frame into dst, waited for (no interrupt), the right way up.
// 1, or 0 for a blank one (see platform_camera_band), -1 for none within 1s.
static int grab(uint8_t *dst) {
    restart_sm(OUT_Y * CAM_W);
    dma_channel_config dc = dma_channel_get_default_config(dma_ch);
    channel_config_set_read_increment(&dc, false);
    channel_config_set_write_increment(&dc, true);
    channel_config_set_transfer_data_size(&dc, DMA_SIZE_8);
    channel_config_set_dreq(&dc, pio_get_dreq(pio, sm, false));
    dma_channel_configure(dma_ch, &dc, dst, &pio->rxf[sm], SLOT, true);
    pio_sm_set_enabled(pio, sm, true);
    uint32_t t0 = millis();
    while (dma_channel_is_busy(dma_ch) && millis() - t0 < 1000) {}
    bool ok = !dma_channel_is_busy(dma_ch);
    dma_channel_abort(dma_ch);
    pio_sm_set_enabled(pio, sm, false);
    if (!ok) return -1;
    uint8_t lo = 255, hi = 0;
    for (int i = 0; i < SLOT; i += 7) { lo = dst[i] < lo ? dst[i] : lo; hi = dst[i] > hi ? dst[i] : hi; }
    if (hi - lo < 8 && hi < 40) return 0;
    return 1;
}

// Dim light: how many frames the still should be the mean of. One while the
// gain is below its cap (auto exposure still has room); at the cap, more the
// darker the picture, as noise falls with the square root of the count: on
// the board, paper at ~45 of 255 (40ms, 15.5x) read best from 8, at ~65 from 4.
static int still_frames(const uint8_t *f) {
    uint8_t hi = 0, lo = 0;
    if (!rd(0x350A, &hi) || !rd(0x350B, &lo) || ((hi & 0x03) << 8 | lo) < 0xF8) return 1;
    uint32_t sum = 0, k = 0;
    for (int i = 0; i < SLOT; i += 7, k++) sum += f[i];
    uint32_t mean = sum / k;
    if (mean < 46) return 8;
    int n = int(130 * 130 / (mean * mean));
    return n < 2 ? 2 : n > 8 ? 8 : n;
}

// A still: the last frame the preview showed, moved to the start of the frame
// buffer, which is lent to the app: there's no RAM for a copy. The capture
// under way into the other slot is dropped.
uint8_t *platform_camera_still(int *width, int *height, size_t *room) {
#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
    display_release_shared_buf();
#endif
    int slot = shown;
    if (state == CAM_BUSY) {
        stop_capture();
        // a newer whole frame than the preview's: the DMA was on the other slot
        if (ready >= 0) slot = ready;
    }
    ready = -1;
    if (slot < 0) return nullptr;
    still_held = true;
    memmove(frame, frame + slot * SLOT, SLOT);
    memset(frame + SLOT, 0, sizeof(frame) - SLOT);
    shown = -1;
    *width = CAM_W;
    *height = OUT_H;
    *room = sizeof(frame);
    return frame;
}

void platform_camera_still_free() {
    if (still_held) memset(frame, 0, sizeof(frame));
    still_held = false;
#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
    if (state == CAM_OFF || state == CAM_FAILED || asleep)
        display_use_shared_buf(frame, sizeof(frame));
#endif
}

// Dim light (still_frames): more frames into the other slot, waited for
// (~45ms each, at most 8), added to a running mean in the still. A camera
// that sends nothing ends it at once: retries are for blank frames only.
bool platform_camera_still_average() {
    if (!still_held || state == CAM_OFF || state == CAM_FAILED || asleep || zoomed) return false;
    int n = still_frames(frame);
    if (n < 2) return false;
    stop_capture();
    int k = 1;
    for (int tries = 0; k < n && tries < n + 2; tries++) {
        int r = grab(frame + SLOT);
        if (r < 0) break;
        if (!r) continue;
        k++;
        for (int i = 0; i < SLOT; i++) {   // the mean of k frames, rounded
            int d = frame[SLOT + i] - frame[i];
            frame[i] = uint8_t(frame[i] + (d >= 0 ? d + k / 2 : d - k / 2) / k);
        }
    }
    memset(frame + SLOT, 0, sizeof(frame) - SLOT);
    return k > 1;
}

// Waits for n frames to start (VSYNC rising), with a timeout.
static bool wait_frames(int n) {
    uint32_t t0 = millis();
    for (int i = 0; i < n; i++) {
        while (gpio_get(PIN_CAM_VSYNC)) if (millis() - t0 > 1500) return false;
        while (!gpio_get(PIN_CAM_VSYNC)) if (millis() - t0 > 1500) return false;
    }
    return true;
}

bool platform_camera_band(int y0, int rows, uint8_t *buf) {
    const int zw = CAM_W * CAM_ZOOM, zh = CAM_H * CAM_ZOOM;
    if (state == CAM_OFF || state == CAM_FAILED || y0 < 0 || rows <= 0 || y0 + rows > OUT_H * CAM_ZOOM) return false;
    y0 += OUT_Y * CAM_ZOOM;   // the still's rows are the preview's: the middle of the frame
    stop_capture();
    bool settle = asleep || !zoomed;
    if (asleep) {
        wr(0x3008, 0x02);
        asleep = false;
        set_focus(true);
    }
    if (!zoomed) {
        set_size(zw, zh);
        zoomed = true;
    }
    // the frame under way when the size or power changed can be torn: skip it
    if (settle && !wait_frames(2)) {
        snprintf(cam_err, sizeof(cam_err), "No picture: check its cable");
        return false;
    }
    // The sensor sends the rows the right way up (see orient): the PIO
    // program drops the rows before y0.
    // Now and then a whole frame comes out black (a full 480x640 of it,
    // measured on the board): that band is taken again, from the next frame.
    // Only dark and flat counts: plain, evenly lit paper is flat too, but bright.
    uint32_t n = uint32_t(rows) * zw;
    for (int tries = 1;; tries++) {
        restart_sm(uint32_t(y0) * zw);
        dma_channel_config dc = dma_channel_get_default_config(dma_ch);
        channel_config_set_read_increment(&dc, false);
        channel_config_set_write_increment(&dc, true);
        channel_config_set_transfer_data_size(&dc, DMA_SIZE_8);
        channel_config_set_dreq(&dc, pio_get_dreq(pio, sm, false));
        dma_channel_configure(dma_ch, &dc, buf, &pio->rxf[sm], n, true);
        pio_sm_set_enabled(pio, sm, true);
        uint32_t t0 = millis();
        while (dma_channel_is_busy(dma_ch) && millis() - t0 < 1000) {}
        bool ok = !dma_channel_is_busy(dma_ch);
        dma_channel_abort(dma_ch);
        pio_sm_set_enabled(pio, sm, false);
        if (!ok) {
            snprintf(cam_err, sizeof(cam_err), "No picture: check its cable");
            memset(buf, 0, n);
            return false;
        }
        uint8_t lo = 255, hi = 0;
        for (uint32_t i = 0; i < n; i += 7) { lo = buf[i] < lo ? buf[i] : lo; hi = buf[i] > hi ? buf[i] : hi; }
        if (hi - lo >= 8 || hi >= 40) break;
        if (tries == 3) {
            snprintf(cam_err, sizeof(cam_err), "Blank picture, 3 tries");
            return false;
        }
    }
    return true;
}

void platform_camera_stop() {
    if (state == CAM_OFF || state == CAM_FAILED || asleep) return;
    stop_capture();
    ready = -1;
    // the frame can be a picture of a seed QR (or the app's still: wiped when it's done)
    if (!still_held) memset(frame, 0, sizeof(frame));
    shown = -1;
    set_focus(false);
    wr(0x3008, 0x42);   // software power down
    asleep = true;
    state = CAM_IDLE;
#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
    if (!still_held) display_use_shared_buf(frame, sizeof(frame));
#endif
}
