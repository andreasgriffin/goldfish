#include "touch.h"
#include <Arduino.h>
#include <Wire.h>
#include "board_pins.h"

#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5

// FT6336U on I2C1. Match Waveshare's register transaction sequence:
// select register and STOP, then issue a separate read request.
static bool ft_read(uint8_t reg, uint8_t *out, size_t n) {
    Wire1.beginTransmission(TOUCH_ADDR);
    Wire1.write(reg);
    if (Wire1.endTransmission() != 0) return false;
    if (Wire1.requestFrom((int)TOUCH_ADDR, (int)n) != (int)n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (Wire1.available() <= 0) return false;
        out[i] = (uint8_t)Wire1.read();
    }
    return true;
}

static bool ft_write(uint8_t reg, uint8_t value) {
    Wire1.beginTransmission(TOUCH_ADDR);
    Wire1.write(reg);
    Wire1.write(value);
    return Wire1.endTransmission() == 0;
}

static volatile bool touch_irq_pending;
static bool down;
static uint32_t seen;
static int32_t last_x, last_y;
static constexpr uint32_t UP_MS = 80;
static bool landscape;

void touch_landscape(bool on) { landscape = on; }

static void touch_irq_handler(uint gpio, uint32_t events) {
    if (gpio == PIN_TOUCH_INT && (events & GPIO_IRQ_EDGE_RISE)) {
        touch_irq_pending = true;
    }
}

static void read_cb(lv_indev_t *, lv_indev_data_t *data) {
    // Do all I2C work in the LVGL task, never in the GPIO interrupt handler.
    if (touch_irq_pending) {
        touch_irq_pending = false;
        uint8_t count = 0;
        if (ft_read(0x02, &count, 1)) {
            if ((count & 0x0F) == 0) {
                down = false;
                seen = millis();
            } else {
                uint8_t xy[4] = {};
                if (ft_read(0x03, xy, sizeof(xy))) {
                    int32_t x = ((xy[0] & 0x0F) << 8) | xy[1];
                    int32_t y = ((xy[2] & 0x0F) << 8) | xy[3];
                    x = LV_CLAMP(0, x, LCD_W - 1);
                    y = LV_CLAMP(0, y, LCD_H - 1);
                    last_x = landscape ? y : x;
                    last_y = landscape ? LCD_W - 1 - x : y;
                    down = true;
                    seen = millis();
                }
            }
        }
    }

    if (down && millis() - seen >= UP_MS) down = false;
    data->point.x = last_x;
    data->point.y = last_y;
    data->state = down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

lv_indev_t *touch_init() {
    // Waveshare configures the interrupt input with its internal pull-up.
    pinMode(PIN_TOUCH_INT, INPUT_PULLUP);

    Wire1.setSDA(PIN_TOUCH_SDA);
    Wire1.setSCL(PIN_TOUCH_SCL);
    Wire1.setClock(400000);
    Wire1.begin();

    // FT6336U reset sequence from Waveshare's FT6336U_Reset().
    pinMode(PIN_TOUCH_RST, OUTPUT);
    digitalWrite(PIN_TOUCH_RST, HIGH);
    delay(10);
    digitalWrite(PIN_TOUCH_RST, LOW);
    delay(10);
    digitalWrite(PIN_TOUCH_RST, HIGH);
    delay(300);

    // Point mode and chip-ID reads are idempotent. After reset, allow for
    // transient I2C failures without leaving the board permanently inputless.
    constexpr unsigned SETUP_ATTEMPTS = 5;
    constexpr unsigned SETUP_RETRY_MS = 20;
    bool configured = false;
    for (unsigned attempt = 0; attempt < SETUP_ATTEMPTS; ++attempt) {
        uint8_t chip_id = 0;
        if (ft_write(0xD0, 0x00) && ft_read(0xA3, &chip_id, 1) && chip_id == 0x64) {
            configured = true;
            break;
        }
        if (attempt + 1 < SETUP_ATTEMPTS) delay(SETUP_RETRY_MS);
    }
    if (!configured) return nullptr;

    lv_indev_t *t = lv_indev_create();
    if (!t) return nullptr;
    lv_indev_set_type(t, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(t, read_cb);

    // Register the interrupt only after both setup and input registration succeed.
    touch_irq_pending = false;
    gpio_set_irq_enabled_with_callback(PIN_TOUCH_INT, GPIO_IRQ_EDGE_RISE, true,
                                       touch_irq_handler);
    return t;
}

#else

// Register map and setup values from Waveshare's CST816D demo driver.
// Used by the original 2-inch target.
enum : uint8_t {
    REG_FINGERS = 0x02,
    REG_CHIP_ID = 0xA7,
    REG_IRQ_PULSE = 0xED,
    REG_SCAN_PERIOD = 0xEE,
    REG_IRQ_CTL = 0xFA,
    REG_DIS_AUTOSLEEP = 0xFE,
};

static void wr(uint8_t reg, uint8_t v) {
    Wire.beginTransmission(TOUCH_ADDR);
    Wire.write(reg);
    Wire.write(v);
    Wire.endTransmission();
}

static bool rd(uint8_t reg, uint8_t *out, size_t n) {
    Wire.beginTransmission(TOUCH_ADDR);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return false;
    if (Wire.requestFrom((int)TOUCH_ADDR, (int)n) != (int)n) return false;
    for (size_t i = 0; i < n; i++) out[i] = Wire.read();
    return true;
}

// A touch ends when no finger has been reported for UP_MS, not at the first
// read without one: on the board a finger held down and moved a little was
// seen to drop out for a moment, which ended the touch (and typed the held
// key). A read that fails doesn't end it either.
constexpr uint32_t UP_MS = 40;
static bool down;
static uint32_t seen;                // when a finger was last reported
static int32_t last_x, last_y;
static bool landscape;

void touch_landscape(bool on) { landscape = on; }

static void read_cb(lv_indev_t *, lv_indev_data_t *data) {
    uint8_t r[5];  // fingers, XH, XL, YH, YL
    if (rd(REG_FINGERS, r, sizeof(r)) && r[0] > 0) {
        int32_t x = ((r[1] & 0x0F) << 8) | r[2];
        int32_t y = ((r[3] & 0x0F) << 8) | r[4];
        // TODO: confirm orientation on hardware. The demo maps landscape as
        // (y, 240 - x), which implies the raw axes are native portrait.
        x = LV_CLAMP(0, x, LCD_W - 1);
        y = LV_CLAMP(0, y, LCD_H - 1);
        last_x = landscape ? y : x;                // as display.cpp turns the picture
        last_y = landscape ? LCD_W - 1 - x : y;
        down = true;
        seen = millis();
    } else if (down && millis() - seen >= UP_MS) {
        down = false;
    }
    data->point.x = last_x;
    data->point.y = last_y;
    data->state = down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

lv_indev_t *touch_init() {
    Wire.setSDA(PIN_I2C0_SDA);
    Wire.setSCL(PIN_I2C0_SCL);
    Wire.setClock(400000);
    Wire.begin();

    wr(REG_DIS_AUTOSLEEP, 0x01);
    wr(REG_IRQ_CTL, 0x41);        // point mode
    wr(REG_IRQ_PULSE, 0x01);
    wr(REG_SCAN_PERIOD, 0x01);

    lv_indev_t *t = lv_indev_create();
    if (!t) return nullptr;
    lv_indev_set_type(t, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(t, read_cb);
    return t;
}
#endif
