# Goldfish's word reader and Haller-2 lite on the same pictures

This folder holds the script I use to compare Goldfish's handwriting reader with Haller-2 lite. Anyone can run it:
every input comes from a public repository, release or web page.

## What it compares

Both readers get exactly the same pixels. For each page, the script frames the words with Goldfish's own rule
(`handwriting/eval_pages.py`, `framing()`), then makes the board's 480 x 360 picture with Goldfish's camera model
(`src/sim/fit.h`).

- **Goldfish**: `handwriting/out/board_cli`, its board reading path, built by its own `handwriting/build.sh`
  (getAlby/goldfish `cf808b7`).
- **Haller-2 lite**: the engine copied in this branch (`lib/haller/native`, commit `eb0df12` of
  haller-project/goldfish `haller-2-lite`), built for a computer with the board's memory options and the 8-bit
  networks, beam width 64 as on the board.
- **Haller-2, full engine** (reference line): haller-project/seedsigner-haller `handwritten-seed` `fe8ad574`, on
  the same picture and on the page at its own resolution.

`haller_cli.cpp` runs the Haller engine on Goldfish's picture. It is built inside Goldfish's `firmware/handwriting`
and uses Goldfish's own image loader and `fit()`, so the picture cannot differ.

Test sets:

| Set | Source |
|---|---|
| `gptimage2-val` | Goldfish's own test set, made by its `handwriting/fetch_gptimage2.py` (3.4 GB download) |
| `supports` | pages made by Goldfish's `handwriting/support_pages.py` on the blank supports of the haller-1 release |
| `library` | the public test library of [hallerseed.org](https://hallerseed.org/library/index.json): generated pages and real photos shared for it |
| `regression` | the public regression cases of the Haller engine (`tests/handwriting_regression` of seedsigner-haller) |

## What you need

`git`, a C and C++ compiler, `make`, `curl`, Python 3 with [uv](https://docs.astral.sh/uv/), PlatformIO (`pio`,
used only to download Goldfish's libraries), and several GB of disk for all four sets (gptimage2 alone is 3.4 GB; the `supports` set installs torchvision
to download EMNIST). No GPU and no board.

## How to run it

```bash
firmware/haller/comparison/run_comparison.sh WORKDIR [JOBS]
SETS="library regression" firmware/haller/comparison/run_comparison.sh WORKDIR [JOBS]
```

`WORKDIR` receives the clones, the downloads, the prepared sets (`sets/`) and the readings (`res/`, one JSON line per
page). `JOBS` is the number of parallel readers (default 8). `SETS` picks some of the sets; the second line above
skips the 3.4 GB download.

To print the tables again from saved readings:

```bash
python3 firmware/haller/comparison/compare.py score WORKDIR/sets/regression \
  goldfish=WORKDIR/res/regression.goldfish.jsonl lite=WORKDIR/res/regression.lite.jsonl --pair goldfish lite
```

## What it prints

For each set and each reader (the full definitions are in the docstring of `compare.py`):

- **exact**: pages where the reader lists exactly the seed, every word right and in order, with its 95 % interval;
- words right, words wrong, wrong words shown without a doubt flag, pages with no result;
- for Haller: pages marked **Verified** (the words agree with the fingerprint written on the page) and wrong
  Verified, which must be 0;
- exact pages by writing style (capitals, lowercase, cursive, or mixed for the `supports` pages);
- for the `library` pages that carry a deliberate error (scored apart): how many Haller marked Verified, which must be 0;
- a paired comparison of Goldfish and Haller-2 lite: pages exact by both, by one only, by neither, the difference
  with its 95 % interval, and the McNemar p-value.

The `library` and `regression` pages have no word boxes, so Goldfish's rule frames the whole photo. For these two
sets the script also reports two closer framings: around the words found on the whole photo by the full Haller-2
engine, and around the words found by Goldfish's `page_cli`.

## Caveats

- All the pictures come from the Haller project's data: Goldfish's own `gptimage2-val` is built from a Haller
  dataset, and the `supports` pages use Haller's blank supports. A test set made apart from both projects could give
  different results.
- No board shots: Goldfish's pictures taken with the board's camera are not public, so both readers see pictures
  made by the camera model, not real camera frames.
- Haller-2 lite has not run on a board yet. The script runs the same C code on a computer; only the 8-bit networks
  have been checked bit for bit against an emulated Cortex-M33 (`haller/selftest/`).
- Cost is not compared: reading time, memory and flash size differ a lot between the two readers and are not
  measured here.
