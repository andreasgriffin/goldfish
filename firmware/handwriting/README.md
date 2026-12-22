# Handwriting: the whole-word reader's model and tools

The firmware reads a photo of a handwritten backup with `src/app/page_reader.cpp`
(finds the words) and `src/app/word_reader.cpp` (reads each one). The
network in `src/app/word_model.h` is generated here. None of this runs on the
device; it needs Python with PyTorch (a GPU helps, a CPU works).

## Files

| File | What it does |
|---|---|
| `strips.py` | Draws synthetic training strips: one word (optionally with a row number), from EMNIST handwritten letters or a handwriting font, capitals, lowercase or mixed, with ruled lines, neighbouring rows, tilt, blur, shadows, noise |
| `gen_strips.py` | Draws a set of strips once and saves it (`x.npy`, `y.npy`, `len.npy`), so training runs at GPU speed |
| `train_words.py` | Trains the strip reader (CTC); scores it on labelled photos; `--init` continues from a checkpoint |
| `export_words.py` | Folds batch norm, quantises to int8 weights / int16 activations, writes `src/app/word_model.h` and `test/fixtures/word_vectors.h`, and checks the integer model against the float one |
| `model/words.pt` | The checkpoint `word_model.h` was exported from: start fine-tuning here |
| `make_page.py` | The synthetic test page `sim/samples/handwritten_page.png` |
| `make_card.py` | The landing page's demo backup `sim/samples/handwritten_page_demo.png`: the project's word card (`cards/`), filled in |
| `board_cli.cpp`, `page_cli.cpp`, `build.sh` | The firmware's page + word reader, built natively: on the board's still and bands, or on one shrunk photo |
| `eval_pages.py` | Scores the firmware end to end (photo in, words out) on labelled photos |
| `fetch_fonts.sh` | Downloads the handwriting fonts into `data/` |
| `page_strips.py` | Cuts training strips from labelled page photos (e.g. `data/gptimage2/train`), several crops per word |
| `device_strips.py` | The same, but cut by the firmware's own page reader (`out/page_cli`), matched to the labelled boxes |
| `make_sheets.py` | Printable test cards (`data/sheets/sheets.pdf` + `key.json`): test seeds in handwriting fonts, styles varied per card, and blank cards to fill in yourself |
| `capture.py` | Shoots those cards with the board's own camera (the `camdump` test firmware), one folder per light setup, and scores them with `eval_pages.py` |
| `fetch_gptimage2.py` | Downloads Haller's gptimage2-v2 set (1,444 AI-generated photos of handwritten test seeds, MIT) into `data/gptimage2/`: `train/` and `val/` (Haller's split, ~90/10), and by style `caps/`, `lower/`, `cursive/` |
| `support_pages.py` | Board-like test pages: a random test seed written onto Haller's photos of blank paper, cards and sticky notes (phone and SeedSigner camera), through the sheet's perspective and under the hand in the picture; `labels.json` for `eval_pages.py`, split by ink, camera, support and seed length |

`data/` is not in git: downloads, generated strips, checkpoints and private photos go there.

## Run it

All from `firmware/handwriting`. Training and strip drawing can use a lot of
memory; run them capped so a mistake can't freeze the machine:

```bash
CAP="systemd-run --user --scope -q -p MemoryMax=16G -p MemorySwapMax=0 -- nice -n 10"
```

```bash
./fetch_fonts.sh
uv run --with-requirements requirements.txt python -c "import torchvision, numpy as np; ds = torchvision.datasets.EMNIST('data/emnist', split='byclass', train=True, download=True); np.savez_compressed('data/emnist_byclass_train.npz', x=ds.data.numpy().transpose(0, 2, 1), y=ds.targets.numpy())"
```

The larger test set (3.4 GB download): each page's true word list, plus word
boxes that Haller's own detector and readers placed. Those boxes leave out the
words Haller couldn't read clearly, so word-level scores on them run high;
`eval_pages.py` also scores the words offered against each page's list, which
doesn't depend on the boxes.

```bash
uv run python fetch_gptimage2.py
```

```bash
$CAP uv run --with-requirements requirements.txt python gen_strips.py --emnist data/emnist_byclass_train.npz --fonts data/fonts --n 500000 --out data/strips
$CAP uv run --with-requirements requirements.txt python train_words.py --data data/strips --out data/wordmodel --steps 20000 --init model/words.pt --eval data/gptimage2/val
$CAP uv run --with-requirements requirements.txt python export_words.py --ckpt data/wordmodel/words.pt --data data/strips --eval data/gptimage2/val
```

Then from `firmware/`: `pio test -e test -f test_word_reader`, and the end-to-end score:

```bash
handwriting/build.sh
B=handwriting/data/board
python3 handwriting/eval_pages.py $B/zoom/bright $B/zoom/daylight $B/zoom/dim-exp868 $B/zoom/dim2-exp868-a4 $B/zoom/dim2-exp868-a8 \
    $B/zoom/dim3-exp868-a4 $B/zoom/dim-lamp-exp868 $B/issues/*
python3 handwriting/eval_pages.py handwriting/data/gptimage2/val
```

The board-shot folders above are the ones in the table under "Where it
stands": the focus sweep (`*-f0000` to `*-f1023`, one card at eleven focus
settings) is left out, an issue folder needs its `labels.json` from
`capture.py --redraw`, and each folder mixes hand-written `F` cards with
printed `P` cards, which the table scores apart (split a folder's
`labels.json` by the file names' first letter).

This runs the board's own steps (`board_cli`): the camera frames the labelled
words with `--margin` (default 0.1) of their extent on each side, as held
close to the page; the words are found on its 240x180 still and cut from its
480x360 picture in bands, as `page_band` does, without hand movement. The
bands are 102 rows, what the board's heap gives (`page_band_alloc` asks for
96 KB and halves it: the simulator, with the board's heap, has 91 KB free
then). Rows the page finder only guessed are scored when the device would list
them (words missing), since it reads them too.
`--side N` (`page_cli`) instead shrinks each photo by a whole factor to at
most N pixels and finds and cuts the words on that one picture: far more
pixels per word than the board has, so it shows what a sharper camera would
read, not the device.

Train only on `data/gptimage2/train`; `val` is the test set.

Copy a checkpoint you keep over `model/words.pt`, next to the `word_model.h` it produced.

## Testing on the board's camera

`camdump` (`src/camdump/main.cpp`, env `camdump`) is a separate test
firmware, not the signer: it links only `src/board`'s camera, display and
touch, no app code, and turns USB serial on so the PC gets the camera's real
pictures: the 240x180 still `page_find` sees and the 480x360 picture strips
are cut from, taken in bands from later frames like the signer does.

```bash
./fetch_fonts.sh
uv run --with pillow --with numpy python make_sheets.py --fonts data/fonts --out data/sheets   # print at 100%
```

Write the `F` cards' words from the sheet's last page by hand. Then, from `firmware/`:

```bash
pio run -e camdump      # 2-inch board
pio run -e camdump_3_5  # 3.5-inch board; copy the matching .pio/build/<target>/firmware.uf2
uv run --with pyserial --with pillow python handwriting/capture.py --light desk-lamp
```

Hold each card under the camera as you would a backup, then press Enter (or
tap the board). Run it once per light setup (e.g. `daylight`, `desk-lamp`,
`dim`, `side-shadow`, `glare`). Each setup gets its own folder under
`data/board/still/` and `data/board/zoom/`, with the sensor's exposure and gain
per shot in `labels.json`, so `capture.py --score` prints one line per setup.
`capture.py --boot` reboots the board to its BOOT drive, to flash the signer back.

Contributors without this checkout use the website's `/contribute/` page
(`contribute/index.html`) instead: in Chrome or Edge it puts `camdump.uf2`
from the latest release on the board, prints one sheet of three fill cards
(numbered, lined, plain) whose words come from a random contributor code
(`card_seed("<code>-F01")` here gives the same words), shoots them over Web
Serial with `capture.py`'s drain and moved checks, and downloads a zip in the
same `still/<light>/`, `zoom/<light>/` layout with `labels.json` (plus
`lines`, `contributor`, `moved`). Unzip it into `data/board/` to score it.
Contributors can also shoot cards they already wrote (`lines: "own"`, ids
`<code>-O01`, …): the words they typed are the `seed` (`null` when they typed
none, so label those before scoring) and their `note` comes along.

To collect what goes wrong, run `capture.py --issues` and shoot any card,
typing its id and a note first (`P12 columns run together`). Each shot is
analyzed twice: the original 240x180 still (the full-frame Haller detection
input) gets `<name>_still_boxes.png`, and the 2x optical zoom used to cut word
strips gets `<name>_boxes.png`. The native reader uses the same 86,400-byte
Haller search workspace as the firmware. `issues.jsonl` reports
`preview_slots/preview_read` separately from `zoom_slots/zoom_read`; a good
zoom result must not hide a failure on the full-frame still. After a reader
change, `capture.py --redraw <that folder>` reads the shots again, redraws
them and writes a `labels.json`, so `eval_pages.py <that folder>` scores them.

## Where it stands

The number that counts is the board shots (`data/board/`, see `capture.py`
above): 12-word test cards shot with the board's own camera, read on the
board's path. The `F` and `W` cards (the issue shots are `W01`) are written by hand; the
`P` cards are printed in a handwriting font (`make_sheets.py`), so they are
scored apart. On current `master`, leaving out the focus sweep (one card at
eleven focus settings):

| | shots | words in their place | offered, not on the card | every word read |
|---|---|---|---|---|
| by hand, bright: block capitals (F01, F02, F05, F06, F07) | 20 | 228 of 240 (95%) | 0 | 12 |
| by hand, bright: joined-up lowercase (F03, F04) | 8 | 19 of 96 (20%) | 1 | 0 |
| by hand, daylight: block capitals (F01, F02, F05, F06, F07) | 5 | 58 of 60 (97%) | 0 | 4 |
| by hand, daylight: joined-up lowercase (F03, F04) | 2 | 7 of 24 (29%) | 0 | 0 |
| by hand, daylight: `cards/` word cards (W01, W02, capitals) | 2 | 19 of 24 (79%) | 0 | 1 |
| by hand, dim (four setups, capitals) | 19 | 77 of 228 (34%) | 0 | 0 |
| by hand, issue shots (2026-11-29, capitals) | 4 | 41 of 48 (85%) | 1 | 2 |
| **by hand, all** | 60 | 449 of 720 (62%) | 2 | 19 |
| printed font, bright | 24 | 214 of 288 (74%) | 2 | 6 |
| printed font, dim | 2 | 0 of 24 | 0 | 0 |

Since extra pieces no longer push words out of their slots
(`page_fit_slots`), the words lost on the `F` cards' capitals in bright light
and daylight are left blank, not misread or moved; on the `W` word cards 4 of
24 are moved, and in dim light 15 of 228. Nine hand-written
cards is a thin set: more come through `/contribute/`.

The numbers below that say "real photos" were measured on 9 web photos of
demo seeds (wallet tutorials and blog posts), which were dropped: they aren't
what anyone holds a Goldfish over, and the word boxes of 6 of them were drawn
on smaller copies of the photos, so the eval framed the wrong part.

`model/words.pt` was fine-tuned in two runs of 20k steps from the
synthetic-only model: 60% synthetic strips (run 2 adding the 402 Google
handwriting fonts Haller lists, and whole-word script drawing) and 40% strips
cut from the gptimage2 `train` pages (`page_strips.py`). Word level, int8, at
margin 5, on the earlier set of 18 real photos: 340 of 384, 0 wrong (was
314, 1 wrong); gptimage2 `val` 1,856 of 1,894, 0 wrong (was 1,483, 0 wrong). Haller-1's best reader gets 328
(2 wrong) and 1,748 (0 wrong) on the same boxes.

End to end on the board's path, the 9 real photos in `data/seedimgs`
(175 words) and `val`'s 1,894 boxed words:

| room around the words, per side | real photos | `val` boxed words |
|---|---|---|
| none | 100 (57%), 1 wrong | 1,229 (65%), 5 wrong |
| 0.1 (default) | 86 (49%), 0 wrong | 1,178 (62%), 2 wrong |
| 0.25 | 71 (41%), 0 wrong | 1,041 (55%), 2 wrong |

Pages where some listed words have no box (29 in `val`) are framed whole.
At 0.1, of `val`'s 2,232 listed words 1,292 are offered, and 26 offered words
aren't on the page (titles, fingerprints). On `val`, finding the words loses
more than reading them: 414 boxed words (22%) are never found, since the
240x180 still gives a word about 10 pixels of height. The real photos lose
13 words to finding and read 53% of the rest. The closer the page is held,
the more is read.

The strips wait in the still's memory (2x240x180 bytes) until all are read,
and on a 24-word page they often don't fit: the last ones are lost and left
to type. Without that limit the same runs read 116 real and 1,284 `val`.

The same photos shrunk to at most 1000 pixels (`--side 1000`, words found at about
twice the still's resolution) read 134 real (1 wrong) and 1,608
`val` (5 wrong). Haller-1 end to end on `val`, at its own resolution, fills
in 1,898 right and 55 wrong (1,319 it calls sure, 0 wrong); on the earlier
18 real photos 178 right and 122 wrong (24 sure).

A third run with 25% strips cut by the firmware's own page reader
(`device_strips.py`) read more words end to end at 1000 pixels, on the
earlier 18 photos (265 real, 1,565 `val`, against 257 of 384 and 1,533 then) but
kept the same 4 wrong and added a confidently wrong word on `val`, so it
wasn't kept.

Test only on the board shots and on `data/gptimage2/val`: the other gptimage2
pages are training data.

## Board-like test pages (blank supports)

The photos above are sharp and well lit; the board isn't. `support_pages.py`
writes test seeds onto real photos of blank writing supports from Haller-1
(`haller-blank-supports.tar`, MIT: 144 photos of lined, squared and plain
paper, notebooks, sticky notes and cards, 14 of them taken with SeedSigner's
camera, with each sheet's corners, its printed lines and a mask of the hand
over it). Each page gets a valid 12- or 24-word test seed (never a real one),
one or two columns, with or without row numbers, capitals, lowercase or mixed,
in pen, pencil or faint ink, drawn with the training strips' glyphs on the
sheet's lines and through its perspective, turned upright with up to 8 degrees
of tilt as the board is held. The photos stay in `data/`. From `firmware/handwriting`:

```bash
mkdir -p data/haller-blank && cd data/haller-blank
gh release download haller-1 --repo haller-project/haller -p haller-blank-supports.tar -p DATASETS.sha256
grep haller-blank-supports.tar DATASETS.sha256 | sha256sum -c
cd .. && tar xf haller-blank/haller-blank-supports.tar && (cd haller-blank-supports && sha256sum --quiet -c SHA256SUMS)
cd .. && uv run --with numpy --with pillow python support_pages.py --supports data/haller-blank-supports \
    --emnist data/emnist_byclass_train.npz --fonts data/fonts --out data/supports-pages
```

Then from `firmware/` (after `handwriting/build.sh`), the whole set and its groups:

```bash
D=handwriting/data/supports-pages
python3 handwriting/eval_pages.py $D $D/ink-* $D/phone $D/seedsigner $D/words-* $D/support-*
```

With `--seed 1` and 2 pages per photo: 269 pages (19 photos leave too little
room for a seed), 3,790 boxed words, a median 12 pixels high on the board's
still for 12 words and 9 for 24 (`val`: 9 and 8). On the board's path, against
`val` and the 9 real photos measured again on the same commit:

| | words | right | wrong | found, not read | never found |
|---|---|---|---|---|---|
| supports, all | 3,790 | 1,829 (48%) | 25 | 1,210 (32%) | 726 (19%) |
| pen | 1,968 | 59% | 12 | 32% | 9% |
| pencil | 875 | 37% | 6 | 31% | 31% |
| faint | 947 | 37% | 7 | 33% | 30% |
| phone | 3,454 | 47% | 25 | 32% | 20% |
| SeedSigner camera | 336 | 59% | 0 | 31% | 10% |
| 12 words | 2,662 | 55% | 19 | 29% | 15% |
| 24 words | 1,128 | 31% | 6 | 39% | 29% |
| `val` | 1,894 | 1,335 (70%) | 5 | 419 (22%) | 135 (7%) |
| `val`, 102-row bands and guessed rows scored | 1,894 | 1,337 (71%) | 8 | 419 (22%) | 130 (7%) |
| real photos | 175 | 88 (50%) | 1 | 79 (45%) | 7 (4%) |

The other rows were measured before the eval cut 102-row bands and scored
guessed rows (it cut 204-row bands, which the board's heap can't give, and
left guessed rows out). On `val` that showed 3 more wrong words the board
offers: one read on a guessed row, two from the smaller bands.
On the 16 photos of the older real set it reads 117 of 348 (was 119), 1 wrong
either way. The supports pages and the 9 real photos haven't been measured
again.

By support, right: sticky notes 69%, plain 67%, coloured 63%, notebooks 55%,
folded or crumpled 50%, small squares 41%, lined 38%, large squares (Seyès) 33%,
graph paper 1% (3 of 300). None of the 14 SeedSigner photos is graph paper.

Where words are lost (share of boxed words, supports / `val`):

- never found 19% / 7%: no box at all 12% / 6% (three quarters of them pencil
  and faint ink), a box over less than
  half the word 5% / 1%, no rows on the page 2% / 0%.
- found, not read 32% / 22%: a box more than 1.6 times the word's width 13% /
  6%, one box over two words 7% / 5%, a box about right 10% / 4%, the strip
  store full (24 words) 2% / 6%.

The wide boxes come mostly from `page_band_refine`: it widens a word to the ink
along its row in the 2x band and drops only window rows that are mostly ink,
so a ruled or grid line a few degrees off the word's tilt (any page seen at an
angle) runs it on to the next word or the edge of the picture. On graph paper
the grid also survives `page_find`'s line eraser, which erases only straight
runs of 24 to 40 pixels: the grid's lines come out dashed and bent. Two
changes measured on these pages (requiring a column of ink to hold a stroke of
a quarter of the row height in refine; tracing thin, dashed, slightly bent lines
in `page_find`) read 1,932 supports, 1,426 `val` and 100 real words (from 1,829,
1,335 and 88) with 26, 5 and 0 wrong (from 25, 5 and 1), but the wrong words
aren't the same ones: some boxes that `page_find` had joined across two words
become readable, as the wrong one. Graph paper stays near 4%: its strips are
covered in grid. The first of them (a stroke a quarter of the row high) is in
the firmware since the board's dim shots below; these pages haven't been
measured with it, `val` and the real photos have (below).

Like the generated `val` pages these are simulated: the ink is drawn, not
photographed. Tune on them, but check against the board shots.

## Dim shots from the board

Board shots (`capture.py`, `data/board/`): 97 pages, 1,164 listed words, among
them Roland's 6 issue shots at night in dim room light, held by hand (12-word
test seeds as 4 letters: two columns, numbered, three columns). There the
blur joined a letter to the one under it, so two or three rows came out as one
box: `page_find` now cuts a blob at least twice a letter tall, and 1.7 times
the letters beside it, at a thin neck between two rows. With that and the
refine stroke above, Roland's shots read 40 of 72 words (was 19), all in
their slots (was 12), 0 wrong; all board shots 738 words offered (was 713),
4 not in the list (was 5), 625 in their slots (was 592); `val` 1,433 right
(was 1,337), 4 wrong (was 7); the 9 real photos 139 (was 121), 1 wrong either
way. Most of what's left
on the dim shots is found but read under the margin: the right word comes
first on about 20 strips but less sure than `WR_MIN_MARGIN`, as blurred as
they are (more than the training strips' blur, up to 1.5 pixels). Sharpening
the strip before reading lost words on every set.

Fine-tuning `model/words.pt` for 20k steps with more blur
(`train_words.py --data data/strips:0.6 data/strips_gpt:0.4 --blur 0.25:3.0`:
a quarter of each batch blurred by 1 to 3 pixels on the GPU; the runs here,
before a rounding fix, took each blur up to the next of six levels, so the least
was a fifth of the way to the most: 1.4 to 3 here, 1.5 to 3.5 and 1.3 to 2.5
for the runs below) reads, on the
board's path with the reader above: all board shots 806 offered (from 738),
5 not in the list (from 4), Roland's 45 (from 40); the 9 real photos 150 (from
139), 1 wrong either way; `val` 1,423 (from 1,433), 5 wrong (from 4). A
quarter blurred up to 3.5 pixels read fewer on `val` (1,396). A fifth blurred
up to 2.5 pixels (`--blur 0.2:2.5`, kept in `data/wm_blur3`) reads board
shots 801 (3 not in the list), Roland's 45, the real photos 148 (2 wrong) and
`val` 1,441 (4 wrong), but fails the same tests ("seat", and "pig" in
`test_band_refine`). Both models mostly rank words as the shipped one does
(run 3: the same best word on 193 of the test page's 220 strips), but are surer
of everything: on those 193 the best word's margin rises by 1.6 (median), so doubtful strips the shipped model left under
`WR_MIN_MARGIN` ("14. LEAF" with the number's ink, "PAG" cut short, a
smudged "CAPABLE": 1.3 to 4.4) pass it (5.0 to 5.7). A blur-trained model
needs its margin set again, but raising it takes the gain back: run 3 at a
margin of 6 (above the test page's worst wrong word, 5.7) reads board shots
765 (2 not in the list), Roland's 42, the real photos 143 (2 wrong) and `val`
1,404 (4 wrong). Neither is in the firmware. On the synthetic test page, run 2
reads a word that isn't there ("seat", `test_board_sized_bands`) and so much
more before `page_band_refine` that refine no longer adds the 5 words
`test_band_refine` asks for; run 3 reads "seat" and "pig".

