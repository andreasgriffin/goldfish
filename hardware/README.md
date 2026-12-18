# Hardware

No custom PCB: everything is off the shelf.

## Parts

| Part | Notes |
|---|---|
| Waveshare RP2350-Touch-LCD-2-C (SKU 30718) | RP2350A, 16MB flash, 2" 240×320 IPS with capacitive touch (CST816D), microSD, LiPo charger. The -C bundle includes an OV5640 camera. [Product page](https://www.waveshare.com/rp2350-touch-lcd-2.htm?sku=30718) |
| or: RP2350-Touch-LCD-2 (SKU 30711) + an OV5640 module | Base board without camera. The camera must use the 24-pin 0.5mm DVP connector (ESP32-CAM style). Check its pinout against the board's J1 before plugging in. A 60–75° lens suits QR scanning better than wide-angle ones. Some modules show the picture upside down: the rotate button on the scan screens fixes it until unplugged |
| Printed case | See [`../case`](../case). Glass sits on top; standoffs press-fit, no screws |
| USB-C data cable | Power and flashing |

No battery for now: the device runs from USB-C. The board has a PH1.25 2-pin
battery connector and an ETA6098 charger if that changes later.

## Where to buy

Waveshare sells the board direct and ships worldwide from China. Resellers
found in November 2026 (prices and stock change, check the listing):

| Region | Seller | Version | Notes |
|---|---|---|---|
| Worldwide | [Waveshare](https://www.waveshare.com/rp2350-touch-lcd-2.htm?sku=30718) | -C and base | $19.99 with camera, $14.99 without |
| Worldwide | [AliExpress](https://www.aliexpress.com/item/1005008720134956.html) | -C | Seller Sporpear; one bought in December 2026 came with the DC-5M21-5640-803-V1 camera |
| US | [Amazon](https://www.amazon.com/Waveshare-Capacitive-Display-Development-Interface/dp/B0F38FP89S), [Newegg](https://www.newegg.com/p/3D0-006J-002N4) | -C and base | |
| EU | [OpenELAB](https://openelab.io/products/waveshare-rp2350-2inch-capacitive-touch-display-dev-board-240x320) | base (30711) | ~€17, ships from Germany |
| EU | [Amazon](https://www.amazon.de/dp/B0F38FP89S) | -C | ~€34, takes ~3 weeks (sent by Waveshare) |
| UK | [The Pi Hut](https://thepihut.com/products/rp2350-2-capacitive-touch-display-dev-board-with-6-axis-imu) | base (30711) | |
| Australia | [Little Bird](https://littlebirdelectronics.com.au/products/rp2350-2-touchscreen-board-240x320-ips-camera-interface-ws-30711) | base (30711) | |
| Japan | [Switch Science](https://www.switch-science.com/products/10387) | -C | ¥4,059 |

No reseller found yet for India, Brazil or Africa; order from Waveshare
direct. With the base board, add an OV5640 module as described above.

Price and availability compared with SeedSigner, and candidate boards for
a second port: [sourcing-research.md](sourcing-research.md).

## Board notes

- No Wi-Fi or Bluetooth hardware on the board (the RP2350 has no radio).
- Pin map: [`../firmware/include/board_pins.h`](../firmware/include/board_pins.h),
  taken from Waveshare's demo code.
- The firmware has no USB stack: the running device doesn't show up on a
  computer. USB-C is power, plus flashing through the ROM bootloader.
- Buttons on the board: RST and BOOT only, closed in by the case. Unplugging
  resets; Update firmware on the home screen starts the UF2 bootloader. BOOT
  plus plugging in USB-C does the same with the board out of the case, for the
  first flash.
- Waveshare wiki: https://www.waveshare.com/wiki/RP2350-Touch-LCD-2
