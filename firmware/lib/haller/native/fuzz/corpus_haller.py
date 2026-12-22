"""
    Seed corpus of the fuzzing target haller (fuzz.c): each photo turned gray, scaled down to at most MAX pixels on its
    longer side (640 by default), written as one input: width and height (2 bytes each, big-endian, less 16), no extra
    stride, 8 bytes of corrections, then the pixels row by row.

    python corpus_haller.py OUT_DIR PHOTO... [--max 640]
"""
import argparse
import os

from PIL import Image


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("photos", nargs="+")
    ap.add_argument("--max", type=int, default=640)
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    for k, path in enumerate(a.photos):
        im = Image.open(path).convert("L")
        im.thumbnail((a.max, a.max))
        w, h = im.size
        if not (16 <= w <= 1024 and 16 <= h <= 1024):
            continue
        head = bytes([(w - 16) >> 8, (w - 16) & 255, (h - 16) >> 8, (h - 16) & 255, 0]) + bytes([k & 255] * 8)
        with open(os.path.join(a.out, f"{k:04d}"), "wb") as f:
            f.write(head + im.tobytes())


if __name__ == "__main__":
    main()
