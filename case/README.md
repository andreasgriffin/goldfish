# Case

One-piece printed case for the Waveshare RP2350-Touch-LCD-2, modelled in
[gcad](https://github.com/v0l/gcad). Outside: 37.1 × 58.7 × 16.9 mm, 18 mm with the glass on.

![Case](renders/case.png)

No screws or other parts. The cover glass sits on top of the case, flush with
its outline; the LCD and PCB behind it drop into a pocket in the rim. The
board's four M2 standoffs press into sockets in the posts, where crush ribs
(`rw`) grip them.

## Files

- `parts/case.gcad`: the case
- `parts/board.gcad`: stand-in model of the board and camera, for fit checks
- `stateless-signer.gasm`: case + board, with an interference check
- `exports/`: STL for printing, STEP of the whole assembly.
- `renders/`: engineering views from gcad

```bash
gcad check stateless-signer.gasm                 # fit check, with the kit's camera
gcad check stateless-signer.gasm --set fd5640=1  # and with the FD5640 from Amazon
gcad export parts/case.gcad exports/case.stl
```

## Printing

Flat on its back, no supports. PLA works. The long walls beside the LCD/PCB pocket are only 0.75 mm thick.
How hard the standoffs grip depends on the print; tune `rw` after a test fit.

## Where the dimensions come from

From Waveshare's [outline drawing](https://www.waveshare.com/img/devkit/RP2350-Touch-LCD-2/RP2350-Touch-LCD-2-details-size.jpg):
glass 37.1 × 58.8 (measured 58.7, `gh`) R2.6 × 1.1, PCB 35 × 48.2, M2 standoffs on 29 × 42.2, 7.2 from
glass front to PCB back, 9.7 to the standoff ends, buttons 18.9 apart.

Measured off the photos in that drawing, good to about 0.3 mm:

- The LCD body behind the glass is about as long as the PCB (48 mm). Its
  width isn't given; the model assumes 35, the PCB's.
- The standoffs are round, 3.36 mm across (measured with calipers, `sock`).
- The standoffs end 8.9 mm behind the glass (measured; the drawing gives 8.6).
  Only the glass on the rim sets the height: the posts stop `lift` short of
  the PCB and the sockets run `deep` past the standoff ends.

- Header pins end 8.64 mm behind the PCB (standard 2.54 mm header). The case
  leaves 9.2 (`hdr`).
- The PCB sits centred on the glass along its length (`oy`). The photos
  suggested 0.3 toward the USB end; a print with that hung the glass 0.5 mm
  past the case at the USB end. A print at 0.2 away from it hung the glass
  about 0.2 mm past the far end.
- Where the PCB sits along the glass varies between boards: one measured
  0.2 mm toward the USB end, Waveshare's photos show 0.3 to 0.4 mm toward the
  far end. With 0.3 mm at the ends of the pocket, a board of the second kind
  landed on the pocket's far edge, held the glass up at that end and was
  pressed down on the screen, which damaged the LCD (issue #308). So the pocket
  leaves 0.8 mm at each end (`lc`). At the USB end the socket cover (`bk`)
  still stops 0.3 mm from the PCB.
- The USB-C socket ends about 3.7 mm inside the outer wall, so the plug's
  shell has to pass through the wall. A block behind the end wall, up to the
  glass and ending at the socket's face (`port`), turns the opening into a
  closed 13.6 × 8.6 mm tunnel up to the socket (`usbw`, `usbb`, `usbt`, `pd`
  long), about 1 mm round a measured 11.7 × 6.4 plug body, so the inside of
  the case doesn't show through it.
  A first print at 12.6 × 6.4 only took the plug with force: FDM holes come
  out undersize.
- The display's flex cable loops round the end of the LCD module at the USB
  end, from the glass to about 3.9 mm behind it: about 23.5 mm wide, sticking
  out about 0.9 mm past the PCB edge (`fw`, `fd`, `fb` in `board.gcad`,
  measured off Waveshare's drawing against the 35 mm PCB and the socket). A
  print with the USB block reaching to 0.3 mm from the PCB at full height
  dented it and lifted the glass at that end. So the block ends at the
  socket's face down to 0.3 mm below the cable (`cvt`, the tunnel's top), and
  below that a cover reaches to 0.3 mm from the PCB (`bk`), round the socket
  with an opening its shape (`sockway`, `hw`, `hr`), open upward for the
  socket to pass while the board goes in.
- BOOT and RST stay closed in. Unplugging resets, and the firmware restarts
  into the bootloader from its home screen, so they're only needed for the
  first flash, with the board out of the case. A printed flexing button in
  the end wall was tried and snapped: printed on its back, it bent across
  the layer lines.

## Camera

OV5640 module, 21 mm type, from the module's outline drawing: base
8.5 × 8.5 ±0.2, lens barrel Ø6 standing 1.19 above it, 5.03 tall overall,
9 mm of free flex between the base and the contact strip.

The module is not glued or taped: plugged in, it rests on the TF card slot on
the back of the board, and the length of its ribbon sets where it is, not the
case. As the board is pressed in, the frame on the case floor guides it over
the hole. Measured on an assembled board: centred
side to side (`camx`), its far edge 35.1 mm from the front of the USB-C
socket, and the front of the lens 15.05 mm behind the glass. Along the
length, a print with the camera 5.5 mm from the centre showed the lens 1 mm
toward the USB end, so `camy` is 4.5. That leaves the lens 1.35 mm above the case floor, looking through a 5 mm hole
(`lens`) countersunk to 7.8 mm on the outside so the floor stays out of the
picture. The hole is narrower than the Ø6 barrel, so from outside you see the
lens and not the module around it; it still clears a 75° lens by about 6° (estimated, not yet printed)
with the module ±0.25 mm off centre in its frame. A square frame on the floor (`camw`, with crush ribs `rib`)
surrounds the lens.

Not every OV5640 module has the same height. The one in Waveshare's -C kit, which `/parts` asks for (flex marked
`DC-5M21-5640-803-V1`, round lens holder), measures 5.90 mm overall, against 4.9 mm for the module the case was measured with (`FD5640 500W-V11`, square holder, 8.43 mm), so
its lens sits about 1 mm closer to the floor, 0.35 mm above it. A collar that once carried the bore up towards the
lens (Ø7.5, 1.05 tall) is gone for that reason: the taller module hit it and the board would not seat.

`board.gcad` models both modules; a change to the case should pass the fit check with each (the two
commands at the top), and a new module gets its own switch next to `fd5640`, from its measurements.
By default, and in the demo on `/assemble/`, it is the kit's module, the one `/parts` recommends: its back
where it rests on the card slot stays at −10.02, its lens front at −15.92. Measured: 5.90 overall and a 6.96 mm
square base, so in the 9 mm frame it can sit up to about 0.8 mm off centre; the frame stays that size for the
8.5 mm FD5640. Estimated from a photo, not measured: base 2.3 tall, round holder and lens 3.6 tall. The holder is about Ø6: the old collar's 5 mm bore was too narrow for it.
