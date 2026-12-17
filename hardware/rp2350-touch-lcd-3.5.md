# Hardware: Waveshare RP2350-Touch-LCD-3.5-C

This is an additional experimental target; the original
`rp2350_touch_lcd_2` build remains the default-supported board.

## Build

```sh
cd firmware
pio run -e rp2350_touch_lcd_3_5
```

The resulting image is
`.pio/build/rp2350_touch_lcd_3_5/firmware.uf2`. GitHub Actions also publishes
it as the `firmware-rp2350-touch-lcd-3-5` workflow artifact.

## Hardware configuration

The target is configured for the Waveshare RP2350-Touch-LCD-3.5-C:
320x480 ST7796 display over SPI0, FT6336U capacitive touch over I2C1, and
OV5640 DVP camera (GPIO0..11) with SCCB on I2C1 (GPIO34/35).

This is an initial port. The display init sequence is shared with the Waveshare
3.5-inch demo; touch register handling follows the FT6336U demo. Camera capture
retains Goldfish's existing 240x320 Y8 pipeline and requires on-device
verification. Touch orientation, panel colour order, camera timing/focus and
memory headroom must be checked on the physical board before treating this
build as supported or using it to sign transactions.
