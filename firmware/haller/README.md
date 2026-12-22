# Haller-2 lite on Goldfish (experimental)

[Haller](https://github.com/haller-project/haller) reads handwritten BIP39 seed words from a picture taken by the
camera of a signing device: it finds the words on the page, reads them, and can check the result against a
fingerprint or a Word Check Code written on the same page. Haller-2 is its current model. Goldfish already reads
handwritten words with its own word reader; this folder and `lib/haller/` are an experiment to see whether Haller-2
can run on the Goldfish board (Waveshare RP2350-Touch-LCD-2: RP2350A, 520 KB of SRAM, no PSRAM, 16 MB of flash).

"Haller-2 lite" is Haller-2 with 8-bit integer networks and memory-saving options in the engine, so that it fits
in the memory a microcontroller can spare. The `waveshare-haller-handwriting` branch enables the whole-page
reader in the 2-inch and 3.5-inch signer builds. Goldfish keeps its existing camera, word-review interface,
BIP39 checksum validation and seed construction; every recognized word still goes through user review.

## Status

The 3.5-inch signer has now recognized a physical handwritten backup completely, with the UI-scratch fallback.
The first successful reading took over three minutes. The following performance changes preserve the recognizer
and its memory floors; their physical-device speedup still needs measuring. Where each statement comes from:

- **Same bits on the computer and on a Cortex-M33** (tested here, `haller/selftest/`): the 8-bit detector and
  reader give the same output bits on a computer and on an emulated Cortex-M33 (QEMU, machine `mps2-an505`, with the
  memory map of the RP2350), on one core and with the work split in two halves as the two cores of the board would
  do. The self test feeds pseudo-random pictures and strips: it shows that the bits match, not how well Haller reads.
  The detector takes the picture one row at a time from a callback, as a camera would deliver it, and holds only its
  own work area (about 61 KB at the board's picture size).
- **Accuracy** (measured on my test sets with the desktop build of the same engine; these results are not
  published yet): the memory-saving options give the same readings, page for page, as the engine without them. The
  8-bit networks and the board's smaller picture keep the number of seeds read exactly within about 1 % of the full
  engine, and no wrong seed was ever marked "Verified" (Verified: the words agree with the fingerprint or the Word
  Check Code written on the page). The evaluation of the full Haller-2 engine is published with the
  [haller-2 release](https://github.com/haller-project/haller/releases/tag/haller-2) (`EVALUATION.md`).
- **Time to read a page**: an estimate from the emulator (instruction counts and cycle costs of the Cortex-M33):
  about 11 to 15 s for a 24-word page on both cores at 150 MHz, not a hardware measurement. The whole-page
  adapter previously did not register the second-core worker unless the legacy reader had been opened first.
  It now explicitly splits detector and reader work on every scan, and the fallback selects the largest
  JPEG band up to 96 rows while reserving 16 KiB of general heap for other work. The review screen shows
  actual elapsed time and the chosen row cache. The fallback's progress bar is written directly to the LCD
  without allocating from LVGL. The signer also uses a compact 6-bit JPEG Huffman lookup (no larger work pool),
  compiles the Haller engine at `-O3` with fast math disabled and FP contraction off, and reports estimated
  find/layout, word-reading, fingerprint/code and overlapping JPEG decode times on the review screen. The model,
  detector dimensions, beam width, verification and memory floors are unchanged. Actual board timing must be measured.
- **Memory** (measured with the engine's memory counters on my test sets, and in the simulator): Haller needs no
  memory of its own. During a reading it borrows three blocks that Goldfish does not use at that time, and wipes them
  before it gives them back:
  - the camera frame, for what the reading finds on the page: 86,400 bytes on the 2-inch board and 118,784 bytes on
    the 3.5-inch board. In the test sets, the peak was 67 KB on a typical page, 81 KB for 99 % of pages, and 106 KB
    at most; 128 KB held all of them. The larger 3.5-inch buffer reuses 20 KiB saved by its single 16-line LCD draw
    buffer (the LCD flush is blocking), without reducing the app or core heap budgets. The signer now uses
    four LCD rows per draw buffer instead of 16, donating another 7 KiB to LVGL without reducing this arena. If the reading still runs out
    of memory, the error screen reports its last phase and estimates of the bytes written in the three blocks.
    A page that cannot be read never produces a partial seed.
    At the end of a reading, once what it found is no longer needed, the frame also holds the analysis of the words
    read (about 74 KB for 24 words);
  - one contiguous block for the work of one step (75,008 bytes); the general heap is tried first.
    If it cannot satisfy this request on real hardware, the JPEG decoder, adaptive row cache (up to 96 rows,
    never below 16), and result are allocated from its available smaller blocks instead. A minimal static
    reading message replaces the live LVGL progress UI so LVGL can lend the large scratch block; direct
    LCD progress uses no UI allocations while it is held. The entire scratch block is wiped and returned before showing results. Both memory paths run
    the same recognizer and preserve the same search arena. The LVGL pool on Haller signers is 103 KiB:
    the original 96 KiB left only 72,976 contiguous bytes in the forced-fallback simulator test, despite
    84,664 bytes being free. The larger pool is funded by the synchronous display-buffer savings, not
    the application heap or search arena;
  - the idle scan buffers, placed contiguously: the UR decoder's unused tail **after** the compressed JPEG, the
    preview (43,200 bytes), motion reference (2,700 bytes), and word-review strip (6,144 bytes). During the
    synchronous Haller read no screen uses them. Their aligned tail holds the small model metadata and context;
    everything between the JPEG and that tail is the lossless cache of network outputs (at least 36 KiB,
    MEMO_FLOOR for a table of 32 entries). This can nearly double the former preview-only memo depending on JPEG
    size, without taking RAM away from the row cache, scratch or search. The caller wipes all four buffers after
    storing the review crops. A simulator-only switch tests the old preview-only memo against the expanded loan,
    comparing the full recognition result and JPEG checksum and counting actual neural reader calls/columns.
    HW_UNPACKED is required: on ARM the model opener otherwise tries to
    reorder and copy the unused int16 weights into RAM, even though recognition uses the int8 networks in flash.
    The simulator exercises the scalar model-open path as well, where this option matters. No model or
    context allocation is made from the LVGL pool.

- **The picture**: the engine never holds the whole 480 x 360 picture (172,800 bytes). It asks for rows
  as it needs them, 16 at a time, and keeps the last ones in a band of 32 rows (15,360 bytes), or up to 96 rows
  when the fallback can borrow extra idle C heap. On this branch the
  existing grayscale camera driver supplies the 480 x 360 view in 32-row bands. Those bands are encoded directly
  by `src/haller/jpeg_gray.c` into a grayscale JPEG of quality 90, with a restart marker after each row of 8 x 8
  blocks; quality 80 is retried if the JPEG does not fit in the idle UR decoder buffer (41,884 bytes). The JPEG
  rows are decoded on demand by `src/haller/jpeg_rows.c` and TJpgDec. The encoder band is returned to LVGL before
  the Haller read begins. The camera captures successive bands from successive frames while the user holds the
  page still, so motion/exposure consistency must be checked on the physical device.

- **Reading a page in the simulator**: with `sim_haller`, Scan seed takes the picture as usual (the simulator encodes
  it as a color JPEG, as the board's camera will, of quality `SIM_CAMERA_QUALITY` (95), and the app re-encodes it;
  `SIM_HALLER_PICTURE=whole` gives the raw picture instead), Haller reads the whole page from it, then the words go to the same Check words list as with the Goldfish word reader. Words Haller
  is not sure of are shown in amber. The list says "Verified" only when the fingerprint written on the page matches
  the words, and only while the list is still the words read; otherwise it says "Not verified: check each word".
  In every case you compare the words with your backup and confirm them: Haller never skips that. When Haller reads
  no seed, or a page needs more memory than the device has, the screen says why and offers to type the words. The
  readings in the simulator are the same, bit for bit, as those of the engine built for a computer on the same
  picture. A JPEG is not the raw picture, so a page can read differently from it: on the regression page with a
  fingerprint after the last word, the raw picture is "Verified" and the quality-90 JPEG of the simulator reads one
  digit of the fingerprint wrong ("Not verified").
- **Not done yet**:
  - physical validation of the 3.5-inch and 2-inch board paths: the 480 x 360 grayscale page is assembled from
    successive camera-band captures, so movement, lighting and exposure consistency need real-device testing;
  - measured read time and peak LVGL/heap usage on the RP2350B 3.5-inch target;
  - the fingerprint on Goldfish's own word card is written one digit per box; Haller does not read that layout, so
    a reading of that card is never "Verified".


## Layout

All paths are relative to `firmware/`.

| Path | What it is |
|---|---|
| `lib/haller/native/` | the Haller engine, copied unchanged from [seedsigner-haller](https://github.com/haller-project/seedsigner-haller), branch `haller-2-lite` (`lib/haller/SOURCE`) |
| `lib/haller/library.json` | PlatformIO library: the whole engine; the env that uses it sets the engine's options (`[haller]` in `platformio.ini`) |
| `src/haller/` | the reading in Goldfish: the blocks lent to the engine, the fingerprint check, the weights in flash |
| board envs `rp2350_touch_lcd_2`, `rp2350_touch_lcd_3_5` | Goldfish with Haller reading the page (`-DHALLER_READER`) |
| `e2e/test_haller_reading.py` | end-to-end tests of the reading in the simulator |
| `src/haller/jpeg_rows.c`, `src/haller/tjpgd/` | rows of a JPEG picture decoded on demand: the reading's picture (TJpgDec R0.03 by ChaN, as shipped with LVGL, with its grayscale output restored) |
| `src/haller/jpeg_gray.c` | encodes the existing grayscale camera bands as the row-addressable JPEG used by Haller |
| `src/haller/jpeg_gray.c` | a small baseline JPEG encoder for gray pictures, a row of blocks at a time; also the simulator's stand-in for the camera's color JPEG |
| `haller/tests/test_jpeg_regray.py` | the re-encode equals decoding the luma whole then encoding it, for 4:2:2 and 4:2:0 camera JPEGs; its work is wiped |
| `haller/tests/test_jpeg_rows.py` | every band of rows equals the whole picture decoded at once, with and without restart markers |
| `haller/vendor.sh` | makes the copy and records the git tree id of the copied directory |
| `haller/weights.py` | downloads, checks and converts the weights (below) |
| `haller/pio_weights.py` | PlatformIO pre-build script of the envs `haller_selftest`, `sim_haller` and `rp2350_haller`: makes the weights at build time |
| `haller/selftest/` | self test of the networks, shared by the computer, QEMU and board builds; `expected.txt` holds its hashes |
| `src/haller_selftest/`, env `haller_selftest` | the self test as a board program |
| `haller/tests/` | tests run on a computer |
| `haller/comparison/` | a script that runs Goldfish's word reader and Haller-2 lite on the same pictures ([README](comparison/README.md)) |

**Why a copy and not a submodule or a subtree**: Goldfish builds with PlatformIO from its own tree, and the engine
lives in a subdirectory of a much larger repository (a fork of SeedSigner). A plain copy keeps the firmware build
self-contained. `haller/vendor.sh` records the git tree id of the copied directory. A tree id depends only on the
files, so `git rev-parse <commit>:src/seedsigner/helpers/haller/native` in seedsigner-haller gives the same id for
the commit the copy comes from, and `haller/tests/test_vendored.py` fails if a vendored file is edited here. Changes
to the engine are made in seedsigner-haller and copied again, never edited in place.

## Weights

No weights are committed. `haller/weights.py` downloads `haller-2.bin` and `SHA256SUMS` from the
[haller-2 release](https://github.com/haller-project/haller/releases/tag/haller-2), checks `SHA256SUMS` against a
hash written in the script and the weights against `SHA256SUMS`, then converts them with the vendored
`lib/haller/native/int8/hw8_ref.py`: 8-bit packing (`w8 = clip(round_half_even(w16 / 16), ±127)`), then the 16-bit
pairs read by the board's kernels. Both results are checked against hashes written in the script. Output:
`.pio/haller/`.

## Build and test

All commands run from `firmware/`.

On a computer (C compiler, `make`, `git`, Python 3 with numpy and pytest; the tests download the weights
themselves):

```bash
python -m pytest haller/tests                   # weights checks, self test, vendored copy unchanged
```

On an emulated Cortex-M33 (Arm GNU Toolchain `arm-none-eabi-gcc` with newlib-nano and rdimon, `make`,
`qemu-system-arm`):

```bash
python haller/weights.py                        # weights into .pio/haller
haller/selftest/run_qemu.sh                     # builds, runs under QEMU, compares with expected.txt
```

Goldfish with Haller reading the page:

```bash
pio run -e sim_haller && .pio/build/sim_haller/program     # the simulator (needs libx11-dev)
uv run --with-requirements e2e/requirements.txt pytest e2e/test_haller_reading.py
# the "Verified" test and screenshot use a synthetic page of the Haller regression cases (seedsigner-haller):
HALLER_REGRESSION_DIR=.../tests/handwriting_regression uv run --with-requirements e2e/requirements.txt pytest e2e/test_haller_reading.py
SIM_SHOTS=DIR .pio/build/sim_haller/program              # screenshots of the reading (PPM) into DIR
pio run -e rp2350_touch_lcd_2
pio run -e rp2350_touch_lcd_3_5
```

On the board:

```bash
pio run -e haller_selftest                      # makes the weights, builds the test program
```

This replaces the signer on the board until you flash the signer again. Hold BOOT while plugging the board in, copy
`.pio/build/haller_selftest/firmware.uf2` to the drive that appears, and open the USB serial port: the program runs
the networks on one core, then on both, and prints the hash lines of `haller/selftest/expected.txt` with the work
size and the time of each step. The same hashes as `expected.txt` mean that the board computes the same bits as
the computer. To go back to the signer, build it with `pio run` and copy `.pio/build/rp2350_touch_lcd_2/firmware.uf2`
the same way.

## Licenses

Goldfish is MIT licensed (`LICENSE`, Alby Inc.). The Haller engine in `lib/haller/native` is MIT licensed
(`lib/haller/LICENSE.md`, the license of the repository it is copied from); the correctly rounded math functions
in it come from CORE-MATH (MIT, notices in their files). The Haller-2 weights are published under the MIT license
with the haller-2 release. The self test and the scripts of this folder are MIT licensed, as the rest of Goldfish.

### RP2350B SRAM kernel A/B experiment

This experimental branch is based directly on PR #10 (`55ab2c161b49`). Only the normal 3.5-inch build places the shared `wide_2xg` inner convolution routine in SRAM, via a generated translation unit; the upstream vendor tree is unchanged. Its default 8 KiB weight blocks, direct grayscale camera path, timing counters, model, and verification algorithm are identical to PR #10. The linker must report the routine in main SRAM and the ordinary heap floor must pass. Compare the normal firmware artifact with PR #10's normal artifact on the same test card, preferably alternating several runs. The 2-inch and profile targets remain the PR #10 baseline configurations. Do not merge until the comparison demonstrates a benefit.

### Experimental 3.5-inch performance build (haller2lite-optimizations)

Both 3.5-inch targets place the shared `wide_2xg` DSP kernel and the
persistent second-core worker/dispatcher in SRAM, with the existing
post-link heap budget still enforced. Moving every hot kernel into SRAM was
tested but rejected: the normal firmware was 11,248 bytes below the required
heap floor. The remaining kernels stay in XIP flash. Only
`rp2350_touch_lcd_3_5_profile` displays aggregate layer/phase times and the
read-only QMI timing and transfer-format registers; the normal review screen
continues to show only the total duration.

`haller/hw8_batch.py` generates the experimental engine translation unit at
build time, without modifying the recorded vendored tree or the pinned model.
The widened 3x3 reader layers b3/b4 and detector Pass 1 layers e5–d4 process a
weight block across full tensors before advancing to the next weight block;
both cores work on the same block. Early detector layers stream to a full e4
tensor. Late layers reuse disjoint regions of the existing shared work area.
If the tensors do not fit or widened weights are missing, the original
streaming path is used. Pass 2 is unchanged (its row source is allowed to
provide a distinct capture).

At 288x224 the advertised detector work size is unchanged at 61,216 bytes,
within the existing 75,008-byte scratch budget. `haller/tests/test_batch.py`
checks the actual generated engine using the pinned weights at 288x224 and
480x384, including concurrent split jobs and the streaming fallback. The
reference hashes must be unchanged. Wall-clock improvement and final SRAM
margin must still be measured on hardware; the estimates in the optimization
proposal are not measurements.


The next experiment caches the **resampled** detector input while computing
its median, not the camera JPEG. The high-level detector's row source is a
single immutable photo. If the cache fits beyond the allocated map store,
it borrows that search space; if not, it borrows the unused tail of the memo
arena. In the latter case the memo allocations themselves are unchanged.
When neither fits, the original three resampling passes are used. The cached
photo is wiped immediately after detection and tracked by the arena's
high-water mark for the normal reading cleanup. The resampler's scratch is
reusable while the cached rows are supplied to the two detector passes.
`haller/tests/test_input_cache.py` checks both arenas, exact-size fallback,
padding and byte-identical streamed/cached rows, with a real row source.
The generated overlays also build in `sim_haller` for end-to-end coverage.

Pass 2 additionally dry-runs candidate strip schedules against the work
capacity actually provided by the caller. If the input cache releases the
resampler scratch, the detector can use the existing 75,008-byte work block
rather than the minimum 61,216 bytes. At 288x224 the selected schedule
currently uses 72,592 bytes: d3 remains single-row, d2 and d1 use two-row
strips, with a synchronization barrier between weight blocks. The planner
selects by estimated widened-weight traffic and falls back to the original
one-row plan whenever no candidate fits. This path still supports different
Pass 1/Pass 2 captures and is tested at the exact minimum and full scratch
capacities, including a guard beyond the work area.

The same-photo path may additionally borrow a full e3 tensor (44,352 bytes
at 288x224) from the other unused arena tail, disjoint from both the cached
input and network scratch. This entry point is available only to the
high-level detector reading an immutable photo; the public two-capture API
always recomputes its encoder. When e3 fits, Pass 1 retains it, Pass 2 uses it
and reuses e1 directly rather than a redundant e1-skip copy. If no external
buffer fits, the ordinary two-pass path is preserved. Both external
temporaries are wiped before map decoding starts. The new exact-map tests
compare each float against the standard API for the same image at minimum
and full scratch limits, also checking concurrent execution, portable
weights, insufficient cache capacity, and both orientations.

When the selected detector plan leaves sufficient unused scratch at its end,
the batched layers reconstruct one output-channel block from its original
int8 weights into the tail, using exactly the existing widened layout. Both
cores consume that SRAM block and finish before it can be reused. This
halves the weight bytes needed to fill a staged block and removes its XIP
loads from the inner DSP loop; if a block does not fit, its pre-widened flash
weights are used unchanged. No new permanent buffer, DMA, model blob change
or reader-work-size change is introduced. `test_weight_stage.py` compares
each staged block byte-for-byte against the pinned model's wide weights,
including decoder skip branches and insufficient-buffer fallback.
