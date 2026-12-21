# Marketing

## Brand

**Goldfish**, tagline **Less to trust.** (the signer's home screen still says
"Sign and forget.", how it works rather than why to pick it). The mark is a fish built from QR
modules on a 9 × 5 grid, with a QR finder pattern for an eye. The SVGs in
`mascot/` are the source of truth; don't redraw it:

- `goldfish-mark.svg`: orange fish, ink eye, for light grounds (the device
  logo is rasterized from it with `firmware/src/app/images/svg2c.py`)
- `goldfish-icon.svg` / `goldfish-icon-dark.svg`: app tiles on orange and on ink
- `goldfish-lockup.svg` / `goldfish-lockup-dark.svg`: the mark and the name on one line, for
  light and for dark grounds; the name is outlines, in the site header's proportions.
  `goldfish-lockup-white.png` and `-ink.png` are the same on a ground with padding, for
  places that take no SVG. `make_lockup.py` makes all four

Colours: fish orange `#FF7A2F` (the mark and the orange case), orange text `#C2501A`, ink
`#14222B`, grey text `#5A6B75`, paper `#EDF2F4`, border `#D9E2E6`, white.
Case colours: orange `#FF7A2F` (the fish orange), black `#303030`, blue `#0A7ED0`, white
`#DAD7D0`, defined once in `landing/brand.css` for the site; the renders use the same four.
The eye must contrast with both the body and the ground. Type: Rethink Sans
for headings, Inter for device text, JetBrains Mono for numbers. The wordmark
is lowercase (`goldfish`, as in the site header and on the device).

### Companion app: Dove (draft)

**Dove** is the draft name for the watch-only companion app: like a carrier
pigeon, it carries the transaction to Goldfish and the signed one out, and never
holds the keys. Its mark is a standing pigeon (the rock dove) of the same QR
modules on a 9 × 9 grid, in the case blue `#0A7ED0`; the head is the Goldfish
eye in ink, and the feet are the only orange. The SVGs in `companion/` are the
source of truth; `companion/index.html` is the brand sheet (marks, icons, lockups, rules):

- `dove-mark.svg` / `dove-mark-dark.svg`: for light and for dark grounds (on ink the
  body is light blue `#4FA8EC`, as legible there as the fish orange)
- `dove-icon.svg` / `dove-icon-dark.svg`: app tiles on blue and on ink, the mark at
  scale 1 like `goldfish-icon.svg`, so both icons share one module size

Next to the fish, use the same module size. Nothing in its beak or on its legs.
The name hasn't been checked for app-store, domain or trademark clashes (Dove
soap is the obvious one). Earlier options, including the Bowl draft, are in
`companion/options/` (`options/index.html` compares them).

## Product renders

`renders/render.py` renders the device in Blender from the real printed case
(`case/exports/case.stl`) with the firmware's actual screens
(`firmware/docs/screens/*.png`, made by the simulator) on the display. When
the case or the UI changes, regenerate the inputs and render again:

```bash
cd firmware && SIM_SHOTS=docs/screens .pio/build/sim/program && cd ..   # screens (PPM; convert to PNG)
blender -b -P marketing/renders/render.py                               # all shots
ONLY=1,3 SAMPLES=64 PCT=50 blender -b -P marketing/renders/render.py    # quick preview of some
```

| Shot | Shows |
|---|---|
| `out/01_hero_review.png` | Reviewing a transaction |
| `out/02_back.png` | Back: camera, USB-C |
| `out/03_colorways.png` | Four colours across the flow: seed loaded, slide to sign, signed QR, address verified |
| `out/04_edge.png` | USB-C tunnel |
| `out/05_wallet_topdown.png` | Wallet menu |
| `out/06_lineup.png` | Four devices: start, new seed, wallet menu, connect wallet |
| `out/07_hero_home.png` | Start screen, whole device (README hero) |
| `out/08_slide_to_sign.png` | Confirm and slide to sign |
| `out/09_new_seed_dice.png` | New seed from dice rolls |
| `out/14_sign_flow.png` | Three devices: ready to sign, slide to sign, signed QR |

### Lifestyle scenes

`renders/scenes.py` puts the same device in context:

```bash
blender -b -P marketing/renders/scenes.py            # all scenes
ONLY=a SAMPLES=64 PCT=50 blender -b -P marketing/renders/scenes.py
```

| Scene | Shows |
|---|---|
| `out/10_desk.png` | On a desk with a USB-C cable, reviewing a transaction; a laptop behind shows the transaction QR |
| `out/11_flatlay.png` | Flat lay on slate: wallet menu, written word card, cable |
| `out/12_backup_closeup.png` | Seed loaded, next to the word card it was scanned from |
| `out/13_backup_copy.png` | Writing a new seed's words onto the word card |
| `out/16_kit.png` | The complete kit, flat lay for `/parts/` (`parts/img/16_kit.jpg`): board, case from the back, camera, coiled 1 m cable, die, blank word cards, sticker |
| `out/parts_board.png`, `out/parts_cable.png`, `out/parts_case.png` | The three parts on `/parts/` (`parts/img/part_*.jpg`), in the kit's light |

`renders/shot.py` composes one new picture from the command line, for a post or a page that
needs its own: any case colour, any firmware screen (a name in `firmware/docs/screens`, or the
path of a fresh simulator screenshot), props (dice showing random faces, word cards, the cable,
the laptop, a second Goldfish), a ground and an angle. A few seconds on a GPU. Options are in
the script's docstring.

```bash
blender -b -P marketing/renders/shot.py -- --screen 16_dice --color blue --ground linen \
  --props dice=3 --angle three-quarter --out /tmp/dice.png
```

`renders/metal.py` renders the steel backup for the `/metal/` page
(`out/15_metal_stack.png`): the device showing the words, nine stamped M8
washers on a bolt and three loose ones (twelve in all), and the printed box with its lid off. Real
part sizes; the stamped words are the screenshot seed's. A second picture of the same
scene without the box (`out/15_metal_dots.png`, for the page's Dots way) has the three loose washers punched
with dots instead: two fronts, the first on its paper cross, and one back, next to an
automatic center punch. `ONLY=letters` or `ONLY=dots` renders one of the two. `CPU=1` when the GPU is
busy. The box is the [Knurled Blockmit Stackbox](https://makerworld.com/en/models/196485)
by Printer_Gobrrr (CC BY-NC-SA), its body shortened to 45 mm for 12 washers
(`hardware/stackbox_12.scad`);
`renders/assets/stackbox_*.stl` are decimated copies.

```bash
blender -b -P marketing/renders/metal.py
```

### Turntable (landing hero)

`renders/turntable.py` renders the device standing upright, unplugged with its
screen off, turned a full circle in 36 frames, once per case colour (orange, black, blue,
white: `landing/brand.css`), on a transparent background; the page shows the live
firmware on the screen once it's plugged in. `turntable_pack.py` crops them all
to one box and packs one WebP sheet per colour into `landing/img/turn/`, which
the landing page's hero scrubs as you drag it. The raw frames
(`out/turntable/`) aren't committed. Render again when the case changes:

```bash
blender -b -P marketing/renders/turntable.py                     # ~10 min on the GPU
uv run --with pillow python marketing/renders/turntable_pack.py
```

The laptop shows a generic wallet window (`renders/assets/laptop_screen.png`,
drawn for these renders), not any real app's interface. The word cards
(`renders/assets/word_card*.png`, drawn by `make_word_card.py` in one of the
handwriting fonts `firmware/handwriting` trains on) are the real wallet word
card from `cards/`: `word_card.png` holds the project's demo seed "happy gold
fish swim round glass tank sign forget hello again satoshi", the seed the
screens show after the scan clip (fingerprint `963e e9d9`); `word_card_partial.png` has the first four words of the New seed
screen's seed, half written down. Shared device code lives in
`renders/device.py`.

The blue is sampled from a printed case; the other colours are plausible PLA
colours, not tested prints. Screens show example
data from SeedSigner's public test vectors; the transaction is SeedSigner's
test transaction redone on mainnet (`firmware/sim/make_mainnet_psbt.py`), with a
made-up coin.

## Link previews

Each site page has `og:` and `twitter:` tags pointing at its own 1200×630 card in `landing/img/social/` (served at `/img/social/`). `social/card.html` lays out one card per page (title, one line, and the picture that page is about: its own photo, drawing, real screens or a render); `social/make.sh` screenshots them all with headless Chrome. Rerun it after changing a page's title, a picture it uses, or the cards' layout in `cards/index.html` (the Backup cards card copies the real wallet-size cards from there). A new page gets an entry in `card.html`'s `PAGES`, in `make.sh`'s list, and the same tags in its `<head>`.

## Copy guidelines

Claims must match what the hardware and firmware actually do:

- "No Wi-Fi or Bluetooth hardware" is true for the RP2350 board.
- "Nothing is saved" is true: the seed lives in RAM only.
- Don't call it "air-gapped" without qualification while it's powered over
  USB, and don't claim audits, secure boot or wallet compatibility that hasn't
  been tested.
