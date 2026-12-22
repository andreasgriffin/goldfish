#pragma once

// Waveshare RP2350-Touch-LCD-2 (RP2350A) and RP2350-Touch-LCD-3.5-C
// (RP2350B) have different display/touch wiring. Keep the original target's
// pins as the default; the second PlatformIO environment selects the 3.5 map.

#ifdef GOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5

// ST7796 320x480 display, SPI0
#define PIN_LCD_SCK   18
#define PIN_LCD_MOSI  19
#define PIN_LCD_CS    21
#define PIN_LCD_DC    20
#define PIN_LCD_RST   23
#define PIN_LCD_BL    22
#define LCD_W         320
#define LCD_H         480

// FT6336U capacitive touch, I2C1
#define PIN_TOUCH_RST 24
#define PIN_TOUCH_INT 25
#define PIN_TOUCH_SDA 34
#define PIN_TOUCH_SCL 35
#define TOUCH_ADDR    0x38

// OV5640 DVP camera: GPIO0..7 data, 8 VSYNC, 9 HREF, 10 PCLK,
// GPIO11 XCLK. SCCB shares I2C1 with the touch controller.
#define PIN_CAM_D0    0
#define PIN_CAM_VSYNC 8
#define PIN_CAM_HREF  9
#define PIN_CAM_PCLK  10
#define PIN_CAM_XCLK  11
#define PIN_CAM_SDA   34
#define PIN_CAM_SCL   35

#else

// RP2350-Touch-LCD-2: 240x320 ST7789, CST816D touch, OV5640 DVP.
#define PIN_LCD_SCK   18
#define PIN_LCD_MOSI  19
#define PIN_LCD_CS    17
#define PIN_LCD_DC    16
#define PIN_LCD_RST   20
#define PIN_LCD_BL    15
#define LCD_W         240
#define LCD_H         320

#define PIN_I2C0_SDA  12
#define PIN_I2C0_SCL  13
#define PIN_TOUCH_INT 29
#define TOUCH_ADDR    0x15

#define PIN_CAM_D0    0
#define PIN_CAM_VSYNC 8
#define PIN_CAM_HREF  9
#define PIN_CAM_PCLK  10
#define PIN_CAM_XCLK  11
#define PIN_CAM_SDA   22
#define PIN_CAM_SCL   23

#define PIN_BAT_ADC   28
#define PIN_IMU_INT1  14

#endif
