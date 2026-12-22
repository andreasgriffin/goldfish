#include "display.h"
#include "touch.h"
#include <Arduino.h>
#include "hardware/spi.h"
#include "hardware/pwm.h"
#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
#include "hardware/dma.h"
#include "hardware/irq.h"
#endif
#include "board_pins.h"
#include "../app/ui.h"

// Panel init sequence copied from Waveshare's RP2350-Touch-LCD-2 demo
// (LCD_2in.cpp, MIT-style license). 0xFF marks a delay in ms, 0xFE a command.
// ST7789 (2-inch) and ST7796 (3.5-inch) share this sequence.
static const uint8_t INIT_SEQ[] = {
    0xFE, 0x11, 0xFF, 120,
    0xFE, 0x36, 0x48,                  // portrait, MX (columns mirrored on this panel), BGR
    0xFE, 0x3A, 0x05,                  // RGB565
    0xFE, 0xF0, 0xC3,
    0xFE, 0xF0, 0x96,
    0xFE, 0xB4, 0x01,
    0xFE, 0xB7, 0xC6,
    0xFE, 0xC0, 0x80, 0x45,
    0xFE, 0xC1, 0x13,
    0xFE, 0xC2, 0xA7,
    0xFE, 0xC5, 0x0A,
    0xFE, 0xE8, 0x40, 0x8A, 0x00, 0x00, 0x29, 0x19, 0xA5, 0x33,
    0xFE, 0xE0, 0xD0, 0x08, 0x0F, 0x06, 0x06, 0x33, 0x30, 0x33, 0x47, 0x17, 0x13, 0x13, 0x2B, 0x31,
    0xFE, 0xE1, 0xD0, 0x0A, 0x11, 0x0B, 0x09, 0x07, 0x2F, 0x33, 0x47, 0x38, 0x15, 0x16, 0x2C, 0x32,
    0xFE, 0xF0, 0x3C,
    0xFE, 0xF0, 0x69,
    0xFF, 120,
    0xFE, 0x21,                        // inversion on
    0xFE, 0x29,                        // display on
};

constexpr uint16_t BL_WRAP = 999;

void platform_backlight(int percent) {
    percent = constrain(percent, 0, 100);
    pwm_set_gpio_level(PIN_LCD_BL, uint16_t((BL_WRAP + 1) * percent / 100));
}

static inline void cs(bool on) { gpio_put(PIN_LCD_CS, on ? 0 : 1); }

#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
static int lcd_dma_ch = -1;
static lv_display_t *volatile lcd_dma_disp;
static volatile bool lcd_dma_active;

static void lcd_dma_irq() {
    if (!(dma_hw->ints0 & (1u << lcd_dma_ch))) return;
    dma_hw->ints0 = 1u << lcd_dma_ch;
    lcd_dma_active = false;
    lv_display_t *d = lcd_dma_disp;
    if (d) lv_display_flush_ready(d);
}

// Wait for any in-flight pixel DMA and SPI FIFO drain before changing CS/DC or
// sending 8-bit commands. Leaves SPI back in 8-bit mode.
static void flush_wait() {
    if (lcd_dma_ch < 0) return;
    while (lcd_dma_active || dma_channel_is_busy(lcd_dma_ch))
        tight_loop_contents();
    while (spi_is_busy(spi0))
        tight_loop_contents();
    cs(false);
    spi_set_format(spi0, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
}
#else
static inline void flush_wait() {}
#endif

static void cmd(uint8_t c) {
    flush_wait();
    gpio_put(PIN_LCD_DC, 0);
    cs(true);
    spi_write_blocking(spi0, &c, 1);
    cs(false);
}

static void data(const uint8_t *d, size_t n) {
    flush_wait();
    gpio_put(PIN_LCD_DC, 1);
    cs(true);
    spi_write_blocking(spi0, d, n);
    cs(false);
}

static void run_init() {
    size_t i = 0;
    while (i < sizeof(INIT_SEQ)) {
        uint8_t b = INIT_SEQ[i++];
        if (b == 0xFF) delay(INIT_SEQ[i++]);
        else if (b == 0xFE) {
            cmd(INIT_SEQ[i++]);
            size_t start = i;
            while (i < sizeof(INIT_SEQ) && INIT_SEQ[i] != 0xFE && INIT_SEQ[i] != 0xFF) i++;
            if (i > start) data(&INIT_SEQ[start], i - start);
        }
    }
}

static void set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1) {
    uint8_t xa[] = {uint8_t(x0 >> 8), uint8_t(x0), uint8_t(x1 >> 8), uint8_t(x1)};
    uint8_t ya[] = {uint8_t(y0 >> 8), uint8_t(y0), uint8_t(y1 >> 8), uint8_t(y1)};
    cmd(0x2A); data(xa, 4);
    cmd(0x2B); data(ya, 4);
    cmd(0x2C);
}

// The app turned its screen (320x240): the panel takes columns as rows (MV),
// so the picture's top is the upright screen's right edge. MX off with it:
// the turn alone already undoes this panel's mirrored columns. LVGL draws
// the whole screen again after it.
void platform_landscape(bool on) {
    cmd(0x36);
    uint8_t v = on ? 0x28 : 0x48;
    data(&v, 1);
    touch_landscape(on);
}

static void flush_cb(lv_display_t *disp, const lv_area_t *a, uint8_t *px) {
    uint32_t n = lv_area_get_size(a);
#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
    // Wait for any previous strip to finish before starting the next window.
    // 16-bit MSB-first SPI DMA sends RGB565 big-endian with no CPU byte-swap
    // and overlaps SPI I/O with LVGL rendering into the other draw buffer.
    flush_wait();
    set_window(a->x1, a->y1, a->x2, a->y2);
    spi_set_format(spi0, 16, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    gpio_put(PIN_LCD_DC, 1);
    cs(true);
    lcd_dma_disp = disp;
    lcd_dma_active = true;
    dma_channel_config c = dma_channel_get_default_config(lcd_dma_ch);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_16);
    channel_config_set_read_increment(&c, true);
    channel_config_set_write_increment(&c, false);
    channel_config_set_dreq(&c, spi_get_dreq(spi0, true));
    dma_channel_configure(lcd_dma_ch, &c, &spi_get_hw(spi0)->dr, px, n, true);
#else
    lv_draw_sw_rgb565_swap(px, n);     // panel wants big-endian RGB565
    set_window(a->x1, a->y1, a->x2, a->y2);
    data(px, n * 2);
    lv_display_flush_ready(disp);
#endif
}

// The 3.5-inch panel has 1.33x the row width. Use smaller partial
// buffers there to keep the RP2350B heap budget intact; LVGL flushes the
// display in smaller strips. Keep the original 2-inch buffers unchanged.
#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
constexpr int DISPLAY_BUF_LINES = 24;
#else
constexpr int DISPLAY_BUF_LINES = 40;
#endif
alignas(LV_DRAW_BUF_ALIGN) static uint8_t buf1[LCD_W * DISPLAY_BUF_LINES * 2];
alignas(LV_DRAW_BUF_ALIGN) static uint8_t buf2[LCD_W * DISPLAY_BUF_LINES * 2];

lv_display_t *display_init() {
    // 62.5 MHz matches the 2-inch board and stays within the ST7796S spec
    // (66 MHz max; on 150 MHz RP2350 clk_peri, PL022 divides down to 37.5 MHz,
    // double the previous 18.75 MHz from the 20 MHz bring-up request).
    spi_init(spi0, 62500000);
    spi_set_format(spi0, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    gpio_set_function(PIN_LCD_SCK, GPIO_FUNC_SPI);
    gpio_set_function(PIN_LCD_MOSI, GPIO_FUNC_SPI);
    const uint pins[] = {PIN_LCD_CS, PIN_LCD_DC, PIN_LCD_RST, PIN_LCD_BL};
    for (uint p : pins) {
        gpio_init(p);
        gpio_set_dir(p, GPIO_OUT);
    }
    gpio_put(PIN_LCD_CS, 1);
    gpio_put(PIN_LCD_BL, 0);

    // Hardware reset (also resets the touch controller on the 2-inch board)
    gpio_put(PIN_LCD_RST, 1); delay(100);
    gpio_put(PIN_LCD_RST, 0); delay(100);
    gpio_put(PIN_LCD_RST, 1); delay(100);

    run_init();
#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
    lcd_dma_ch = dma_claim_unused_channel(true);
    dma_channel_set_irq0_enabled(lcd_dma_ch, true);
    irq_add_shared_handler(DMA_IRQ_0, lcd_dma_irq, PICO_SHARED_IRQ_HANDLER_DEFAULT_ORDER_PRIORITY);
    irq_set_enabled(DMA_IRQ_0, true);
#endif
    // Backlight on PWM (~37 kHz, above hearing and flicker) so QR screens can dim it.
    gpio_set_function(PIN_LCD_BL, GPIO_FUNC_PWM);
    uint slice = pwm_gpio_to_slice_num(PIN_LCD_BL);
    pwm_set_clkdiv(slice, 4.f);
    pwm_set_wrap(slice, BL_WRAP);
    pwm_set_enabled(slice, true);
    platform_backlight(100);

    lv_display_t *d = lv_display_create(LCD_W, LCD_H);
    lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(d, flush_cb);
    lv_display_set_buffers(d, buf1, buf2, sizeof(buf1), LV_DISPLAY_RENDER_MODE_PARTIAL);
    return d;
}
