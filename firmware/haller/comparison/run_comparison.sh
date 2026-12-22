#!/usr/bin/env bash
# Goldfish's handwriting reader and Haller-2 lite on the same pictures, from public sources only.
#
# Needs: git, a C/C++ compiler, make, curl, Python 3 with uv, PlatformIO (pio, for Goldfish's library downloads),
# several GB of disk for all sets (gptimage2 alone is 3.4 GB; the supports set installs torchvision for EMNIST). No GPU. Every step runs on a computer; nothing touches a board.
#
#   ./run_comparison.sh WORKDIR [JOBS]
#   SETS="library regression" ./run_comparison.sh WORKDIR [JOBS]     (only some of the sets)
#
# Sets: gptimage2-val, supports, library, regression (default: all four). The script prints the score tables at the
# end; to print them again: python3 compare.py score WORKDIR/sets/<set> goldfish=... lite=... --pair goldfish lite
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
W=$(mkdir -p "$1" && cd "$1" && pwd)
JOBS=${2:-8}
SETS=${SETS:-gptimage2-val supports library regression}
has() { [[ " $SETS " == *" $1 "* ]]; }
GOLDFISH_COMMIT=cf808b7          # getAlby/goldfish master; its handwriting reader is unchanged since e0c9744
LITE_COMMIT=eb0df12              # haller-project/goldfish haller-2-lite: the engine copied under firmware/lib/haller
FULL_COMMIT=fe8ad574             # haller-project/seedsigner-haller handwritten-seed: the full Haller-2 engine
LITE_FLAGS="-DHW8_BENCH -DHW_DETECTOR_WIDTH=288 -DHW_DETECTOR_HEIGHT=224 -DHW_DETECTOR_ORIENT -DHW_LINK_Q \
-DHW_LEAN_WORD -DHW_BOX_CAPACITY=2048 -DHW_LINE_MEMOS=128 -DHW_MAPS_VALUES=5120 -DHW_CROP_CAPACITY=64 -DHW_LEAN_INK \
-DHW_RECUT_CROPS -DHW_LEAN_RESAMPLE -DHW_LEAN_SEARCH -DHW_STREAM_INPUT -DHW_LEAN_GRID -DMEMO_BYTES=65536 \
-DSCRATCH_BYTES=86016 -DSEARCH_PER_PIXEL=0 -DPHOTO_COPY=0 -DREVIEW_BYTES=98304 -DSEARCH_BYTES=215040"
PY="uv run -q --with embit --with pillow --with numpy python"
cd "$W"

# 1. Goldfish, built as its handwriting/README.md says
[ -d goldfish ] || git clone -q https://github.com/getAlby/goldfish.git goldfish
git -C goldfish checkout -q $GOLDFISH_COMMIT
(cd goldfish/firmware && pio pkg install -e test >/dev/null && pio pkg install -e sim >/dev/null && handwriting/build.sh)
FW=$W/goldfish/firmware; HW=$FW/handwriting

# 2. Haller-2 lite: the engine as copied into the Goldfish fork, built for a computer with the board's options
[ -d haller-lite ] || git clone -q -b haller-2-lite https://github.com/haller-project/goldfish.git haller-lite
git -C haller-lite checkout -q $LITE_COMMIT
(cd haller-lite/firmware && $PY haller/weights.py)        # haller-2.bin from the haller-2 release, checked, to int8
LITE=$W/haller-lite/firmware/lib/haller/native
(cd "$LITE" && make -s tools CFLAGS_ARCH="$LITE_FLAGS" EXTRA_SOURCES="int8/hw8.c int8/hw8_bench.c int8/hw8_motion.c")
export HW8_MODEL=$W/haller-lite/firmware/.pio/haller/haller-2-int8.bin
# The 16-bit weights for haller_cli, checked against the release's SHA256SUMS
REL=https://github.com/haller-project/haller/releases/download/haller-2
mkdir -p weights
(cd weights && curl -sfLO $REL/SHA256SUMS && { [ -f haller-2.bin ] || curl -sfLO $REL/haller-2.bin; } && \
 grep ' haller-2.bin$' SHA256SUMS | sha256sum -c --quiet)
WEIGHTS=$W/weights/haller-2.bin

# 3. Haller-2, the full engine (reference line)
[ -d haller-full ] || git clone -q -b handwritten-seed https://github.com/haller-project/seedsigner-haller.git haller-full
git -C haller-full checkout -q $FULL_COMMIT
FULL=$W/haller-full/src/seedsigner/helpers/haller/native
(cd "$FULL" && make -s tools)

# 4. haller_cli: the engine on Goldfish's own camera model (src/sim/fit.h) and image loader
cp "$HERE/haller_cli.cpp" "$HW/"
for v in lite full; do
  N=$([ $v = lite ] && echo "$LITE" || echo "$FULL")
  g++ -std=gnu++17 -O2 -w -DWALLY_ABI_NO_ELEMENTS -I"$N" -I"$FW/include" -I"$FW/.pio/libdeps/test/libwally-core/include" \
    -I"$FW/src/app" -I"$FW/.pio/libdeps/sim/lvgl" -o "$HW/out/haller_cli_$v" "$HW/haller_cli.cpp" "$HW/out/obj/wally.o" \
    -L"$N" -lhaller_tools -Wl,-rpath,"$N"
done

# 5. Test sets
# 5a. gptimage2-v2 val (Goldfish's own test set): fetch_gptimage2.py
if has gptimage2-val; then
  (cd "$HW" && [ -f data/gptimage2/val/labels.json ] || uv run python fetch_gptimage2.py)
  $PY "$HERE/compare.py" prepare-gptimage2 "$HW/data/gptimage2" sets/gptimage2-val
fi
# 5b. Goldfish's board-like pages on Haller's blank supports (support_pages.py, defaults: --seed 1, 2 per support)
if has supports && [ ! -f "$HW/data/supports-pages/labels.json" ]; then
  (cd "$HW" && ./fetch_fonts.sh >/dev/null)
  (cd "$HW" && [ -f data/emnist_byclass_train.npz ] || uv run --with torchvision --with numpy python -c "import torchvision, numpy as np; ds = torchvision.datasets.EMNIST('data/emnist', split='byclass', train=True, download=True); np.savez_compressed('data/emnist_byclass_train.npz', x=ds.data.numpy().transpose(0, 2, 1), y=ds.targets.numpy())")
  (cd "$HW/data" && mkdir -p haller-blank && cd haller-blank && \
   curl -sfLO https://github.com/haller-project/haller/releases/download/haller-1/DATASETS.sha256 && \
   curl -sfLO https://github.com/haller-project/haller/releases/download/haller-1/haller-blank-supports.tar && \
   grep haller-blank-supports.tar DATASETS.sha256 | sha256sum -c && cd .. && tar xf haller-blank/haller-blank-supports.tar && \
   (cd haller-blank-supports && sha256sum --quiet -c SHA256SUMS))
  (cd "$HW" && uv run --with numpy --with pillow python support_pages.py --supports data/haller-blank-supports \
     --emnist data/emnist_byclass_train.npz --fonts data/fonts --out data/supports-pages)
fi
has supports && $PY "$HERE/compare.py" prepare-supports "$HW/data/supports-pages" sets/supports
# 5c. hallerseed.org's public test library (generated pages, and real photos shared by their authors for it)
if has library; then
  mkdir -p data/library/img
  curl -sfL -o data/library/index.json https://hallerseed.org/library/index.json
  python3 -c "import json; [print(p['img']) for p in json.load(open('data/library/index.json'))['pages']]" | while read -r f; do
    [ -f "data/library/$f" ] || curl -sfL -o "data/library/$f" "https://hallerseed.org/library/$f"
  done
  $PY "$HERE/compare.py" prepare-library data/library sets/library
fi
# 5d. The public regression cases of the Haller engine
has regression && $PY "$HERE/compare.py" prepare-regression haller-full/tests/handwriting_regression sets/regression

# 6. Readings: Goldfish's board path, Haller-2 lite on the same 480x360 picture (beam 64, as the board build),
#    the full Haller-2 on the same picture and on the window at the photo's own resolution
mkdir -p res
for s in $SETS; do
  $PY "$HERE/compare.py" goldfish sets/$s res/$s.goldfish.jsonl --firmware "$FW" --jobs $JOBS
  $PY "$HERE/compare.py" haller sets/$s res/$s.lite.jsonl --cli "$HW/out/haller_cli_lite" --weights "$WEIGHTS" --beam 64 --jobs $JOBS
  $PY "$HERE/compare.py" haller sets/$s res/$s.full480.jsonl --cli "$HW/out/haller_cli_full" --weights "$WEIGHTS" --jobs $JOBS
  $PY "$HERE/compare.py" haller sets/$s res/$s.fullres.jsonl --cli "$HW/out/haller_cli_full" --weights "$WEIGHTS" --full --jobs $JOBS
done
# The library and regression pages have no word boxes, so Goldfish's rule frames the whole photo. Two closer framings,
# around the words found on the whole photo by the full Haller-2 (at the photo's resolution) or by Goldfish's
# page_cli (photo shrunk to 1000 px):
for s in library regression; do
  has $s || continue
  $PY "$HERE/compare.py" goldfish sets/$s res/$s.gf1000.jsonl --firmware "$FW" --side 1000 --jobs $JOBS
  for src in fullres gf1000; do
    $PY "$HERE/compare.py" goldfish sets/$s res/$s.goldfish.w$src.jsonl --firmware "$FW" --frame-from res/$s.$src.jsonl --jobs $JOBS
    $PY "$HERE/compare.py" haller sets/$s res/$s.lite.w$src.jsonl --cli "$HW/out/haller_cli_lite" --weights "$WEIGHTS" --beam 64 --frame-from res/$s.$src.jsonl --jobs $JOBS
  done
done

# 7. Scores
for s in $SETS; do
  $PY "$HERE/compare.py" score sets/$s goldfish=res/$s.goldfish.jsonl lite=res/$s.lite.jsonl \
    full480=res/$s.full480.jsonl fullres=res/$s.fullres.jsonl --pair goldfish lite
done
for s in library regression; do
  has $s || continue
  for src in fullres gf1000; do
    $PY "$HERE/compare.py" score sets/$s goldfish=res/$s.goldfish.w$src.jsonl lite=res/$s.lite.w$src.jsonl --pair goldfish lite
  done
done
