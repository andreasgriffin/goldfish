"""Printable test cards for the board camera: test seeds (valid 12-word
mnemonics, never use them) to hold under the board, with the answer key.

  printed  the words drawn in a handwriting font, the style varied per card:
           font, capitals or lowercase, row numbers ("1." "1)" "1" or none),
           2 or 3 columns, ruled or plain, black or blue ink, sometimes the
           4-letter short form
  fill     blank cards to write on yourself: numbered lines, lines only, or
           plain. The words to copy are on the last page, away from the cards.

Each card has an id (P01.., F01..) printed outside its frame. The id fixes the
seed (sha256 of "goldfish test card <id>"), so the key can always be remade.
Cards are 95 x 62 mm, 8 to an A4 page; print at 100% ("actual size").

Run from firmware/handwriting (fonts from ./fetch_fonts.sh):
  uv run --with pillow --with numpy python make_sheets.py --fonts data/fonts --out data/sheets
Writes sheets.pdf and key.json ({id: {"seed": [...], "kind", "style"}})
for comparing test results with the known answer.
"""
import argparse
import glob
import hashlib
import json
import os

import numpy as np
from PIL import Image, ImageDraw, ImageFont

from strips import bip39_words

DPI = 300
MM = DPI / 25.4
PAGE = (round(210 * MM), round(297 * MM))
CARD = (round(95 * MM), round(62 * MM))
COLS, ROWS = 2, 4
INK = {"black": (20, 20, 25), "blue": (25, 45, 140)}


def card_seed(cid):
    entropy = hashlib.sha256(f"goldfish test card {cid}".encode()).digest()[:16]
    bits = "".join(f"{b:08b}" for b in entropy) + f"{hashlib.sha256(entropy).digest()[0] >> 4:04b}"
    words = bip39_words()
    return [words[int(bits[i:i + 11], 2)] for i in range(0, 132, 11)]


def card_origin(slot):
    gx = (PAGE[0] - COLS * CARD[0]) // (COLS + 1)
    gy = (PAGE[1] - ROWS * CARD[1]) // (ROWS + 1)
    c, r = slot % COLS, slot // COLS
    return gx + c * (CARD[0] + gx), gy + r * (CARD[1] + gy)


def frame(d, x, y, cid):
    d.rectangle([x, y, x + CARD[0], y + CARD[1]], outline=(170, 170, 170), width=2)
    d.text((x, y - round(4.5 * MM)), cid, fill=(120, 120, 120), font=ImageFont.load_default(size=round(3 * MM)))


def cells(cols):
    """Top-left of each word's cell, card-relative, and the cell size: column-major, like a backup."""
    rows = 12 // cols
    mx, my = round(5 * MM), round(5 * MM)
    cw, rh = (CARD[0] - 2 * mx) / cols, (CARD[1] - 2 * my) / rows
    return [(mx + (i // rows) * cw, my + (i % rows) * rh) for i in range(12)], cw, rh


def draw_printed(page, x, y, cid, style, rng):
    d = ImageDraw.Draw(page)
    pos, cw, rh = cells(style["cols"])
    font = ImageFont.truetype(style["font_path"], round(rh * 0.62))
    for i, w in enumerate(style["words"]):
        cx, cy = x + pos[i][0], y + pos[i][1]
        if style["ruled"]:
            d.line([cx, cy + rh * 0.85, cx + cw - 3 * MM, cy + rh * 0.85], fill=(150, 170, 200), width=2)
        num = {"none": "", "dot": f"{i + 1}.", "paren": f"{i + 1})", "bare": f"{i + 1}"}[style["numbers"]]
        text = (num + " " if num else "") + (w.upper() if style["case"] == "upper" else w)
        # a little hand wobble: each word tilted and shifted a bit
        tw = round(d.textlength(text, font=font)) + 20
        im = Image.new("L", (tw, round(rh * 1.2)), 0)
        ImageDraw.Draw(im).text((10, round(rh * 0.1)), text, fill=255, font=font)
        im = im.rotate(float(rng.uniform(-3, 3)), resample=Image.BICUBIC, expand=True)
        if im.width > cw - 2 * MM:   # long word in a narrow column: squeeze, as a hand would
            im = im.resize((round(cw - 2 * MM), im.height), Image.LANCZOS)
        page.paste(Image.new("RGB", im.size, INK[style["ink"]]),
                   (round(cx + rng.uniform(0, 1.5 * MM)), round(cy + rng.uniform(-0.8, 0.8) * MM)), im)
    frame(d, x, y, cid)


def draw_fill(page, x, y, cid, style):
    d = ImageDraw.Draw(page)
    if style["lines"] != "plain":
        pos, cw, rh = cells(2)
        font = ImageFont.load_default(size=round(rh * 0.35))
        for i, (px, py) in enumerate(pos):
            cx, cy = x + px, y + py
            lx = cx
            if style["lines"] == "numbered":
                d.text((cx, cy + rh * 0.45), f"{i + 1}.", fill=(110, 110, 110), font=font)
                lx = cx + 6 * MM
            d.line([lx, cy + rh * 0.85, cx + cw - 3 * MM, cy + rh * 0.85], fill=(160, 160, 160), width=2)
    frame(d, x, y, cid)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--fonts", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--printed", type=int, default=24, help="font cards (8 per page)")
    ap.add_argument("--fill", type=int, default=8, help="cards to write on yourself")
    args = ap.parse_args()
    fonts = sorted(glob.glob(os.path.join(args.fonts, "*.ttf")))
    if not fonts:
        raise SystemExit(f"no .ttf in {args.fonts}: run ./fetch_fonts.sh")
    os.makedirs(args.out, exist_ok=True)
    key, pages = {}, []

    def slot_page(n):
        if n % (COLS * ROWS) == 0:
            pages.append(Image.new("RGB", PAGE, "white"))
        return pages[-1], card_origin(n % (COLS * ROWS))

    for k in range(args.printed):
        cid = f"P{k + 1:02d}"
        rng = np.random.default_rng(int.from_bytes(hashlib.sha256(cid.encode()).digest()[:4], "big"))
        seed = card_seed(cid)
        short = k % 6 == 5
        style = {
            "font": os.path.basename(fonts[k % len(fonts)]),
            "case": ("lower", "upper")[k % 2],
            "numbers": ("dot", "none", "paren", "bare")[k // 2 % 4],
            "cols": (2, 3)[k // 8 % 2],
            "ruled": k % 3 == 1,
            "ink": "blue" if k % 4 == 3 else "black",
            "short": short,
        }
        words = [w[:4] if short else w for w in seed]
        page, (x, y) = slot_page(k)
        draw_printed(page, x, y, cid, dict(style, words=words, font_path=fonts[k % len(fonts)]), rng)
        key[cid] = {"seed": words, "kind": "printed", "style": style}

    base = len(pages) * COLS * ROWS
    for k in range(args.fill):
        cid = f"F{k + 1:02d}"
        style = {"lines": ("numbered", "lined", "plain")[k % 3]}
        page, (x, y) = slot_page(base + k)
        draw_fill(page, x, y, cid, style)
        key[cid] = {"seed": card_seed(cid), "kind": "fill", "style": style}

    # the words to copy onto the fill cards, on a page of their own
    sheet = Image.new("RGB", PAGE, "white")
    d = ImageDraw.Draw(sheet)
    f = ImageFont.load_default(size=round(4 * MM))
    d.text((15 * MM, 15 * MM), "Write these on the fill cards (test seeds, never use them). Keep this page out of the camera.",
           fill="black", font=ImageFont.load_default(size=round(3.2 * MM)))
    for i, cid in enumerate(c for c in key if c.startswith("F")):
        words = key[cid]["seed"]
        y = 28 * MM + i * 30 * MM
        d.text((15 * MM, y), cid, fill="black", font=f)
        for j, w in enumerate(words):
            d.text((35 * MM + (j // 6) * 80 * MM, y + (j % 6) * 4.4 * MM), f"{j + 1:2d}. {w}", fill="black",
                   font=ImageFont.load_default(size=round(3.6 * MM)))
    pages.append(sheet)

    pdf = os.path.join(args.out, "sheets.pdf")
    pages[0].save(pdf, save_all=True, append_images=pages[1:], resolution=DPI)
    json.dump(key, open(os.path.join(args.out, "key.json"), "w"), indent=1)
    print(f"{pdf}: {len(pages)} pages, {args.printed} printed + {args.fill} fill cards; key.json next to it")


if __name__ == "__main__":
    main()
