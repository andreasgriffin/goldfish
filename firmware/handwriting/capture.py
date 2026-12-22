"""Shoot the test cards (make_sheets.py) with the board's own camera, card by
card, under one light setup at a time, and score them.

The board runs the camdump test firmware (pio run -e camdump, flash its
firmware.uf2 by the BOOT drive). Each shot saves what the signer would see:
  <out>/still/<light>/<card>_<n>.png   240x180, what page_find works on
  <out>/zoom/<light>/<card>_<n>.png    480x360, the sharper picture strips are cut from
with a labels.json in each folder (the card's seed, the sensor's exposure and
gain), the format eval_pages.py reads.

Run from firmware/ (page_cli: handwriting/build.sh):
  uv run --with pyserial --with pillow python handwriting/capture.py --light desk-lamp
      Enter: shoot, or tap the board's screen;  s: skip card;  r: redo last;  q: quit
      --cards P01,P05,F02   only these;  --shots 2   shots per card
      --angles straight,rotated,tilted,far   one shot per angle and card, named in
                      the prompt and saved as "angle" (instead of --shots)
      --note pen=pencil   saved with every shot of this run (e.g. the pen used)
      --max-exp 868   let auto exposure go to 868 lines (40ms) instead of 217 (10ms),
                      in whole 10ms bands of 217 lines; saved as <light>-exp868, scored
                      apart. Going up only seems to work from a fresh boot (the sensor
                      starts near 868); lowering works any time.
      --frames 4   average 4 frames per shot (still and each zoom band), for dim
                      light; saved as <light>-a4, scored apart
      --sweep-focus 0,100,200,...   one card (the first of --cards), shot by itself at
                      each lens position after one Enter; prop board and card so
                      neither moves. Prints a sharpness per position; folders <light>-f<code>
      --issues --sweep-focus 0,200,400,600,800,1000
                      shoot any page at each focus code without moving it; save still,
                      zoom and separate full-frame/zoom detection overlays
  uv run --with pyserial --with pillow python handwriting/capture.py --score
      scores every light setup shot so far, still and zoom
  uv run --with pyserial --with pillow python handwriting/capture.py --issues
      collects shots that go wrong: type a card id (optional) and a note, Enter
      shoots (or tap the board). The Haller-backed native reader analyzes the
      original 240x180 full-frame still and the 480x360 zoom separately; both
      overlays and separate counts are saved to <out>/issues/<day>/.
  uv run --with pyserial --with pillow python handwriting/capture.py --redraw <issues folder>
      reads those shots again with the current reader (after a change): new
      boxes and counts, and a labels.json so eval_pages.py can score the folder
  uv run --with pyserial python handwriting/capture.py --boot
      reboots the board to its BOOT drive, to flash the signer back
"""
import argparse
import glob
import json
import os
import select
import subprocess
import sys
import time
from datetime import datetime

import serial
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageStat

HERE = os.path.dirname(os.path.abspath(__file__))


def find_port():
    ports = sorted(glob.glob("/dev/ttyACM*"))
    if not ports:
        raise SystemExit("no /dev/ttyACM*: is camdump flashed and the board plugged in?")
    return ports[0]


def drain(ser):
    """Read away what a shot nobody listened to left behind. Reading, not
    reset_input_buffer: only a read lets the stalled USB link move again."""
    t = ser.timeout
    ser.timeout = 0.3
    while ser.read(1 << 16):
        pass
    ser.timeout = t


def read_shot(ser):
    """One shot from the board: {'still': Image, 'zoom': Image, 'exp', 'gain', 'error'}."""
    shot = {}
    while True:
        line = ser.readline().decode(errors="replace").strip()
        if not line:
            raise SystemExit("the board stopped answering")
        if not line.startswith("GFD "):
            continue
        f = line.split()
        if f[1] in ("still", "zoom"):
            w, h = int(f[2]), int(f[3])
            data = ser.read(w * h)
            if len(data) != w * h:
                raise SystemExit(f"short {f[1]} picture: {len(data)} of {w * h} bytes")
            shot[f[1]] = Image.frombytes("L", (w, h), data)
            for kv in f[4:]:
                k, v = kv.split("=")
                shot[k] = int(v)
        elif f[1] == "done":
            shot["error"] = line.split("error=", 1)[1] if "error=" in line else None
            return shot


def save(out, light, cid, n, shot, seed, extra=None):
    for kind in ("still", "zoom"):
        d = os.path.join(out, kind, light)
        os.makedirs(d, exist_ok=True)
        name = f"{cid}_{n}.png"
        shot[kind].save(os.path.join(d, name))
        lp = os.path.join(d, "labels.json")
        labels = json.load(open(lp)) if os.path.exists(lp) else []
        labels = [e for e in labels if e["file"] != name]
        labels.append({"file": name, "seed": seed, "exp": shot.get("exp"), "gain": shot.get("gain"),
                       "max_exp": shot.get("max_exp"), "frames": shot.get("frames", 1), **(extra or {}),
                       "mean": round(ImageStat.Stat(shot["still"]).mean[0])})
        json.dump(sorted(labels, key=lambda e: e["file"]), open(lp, "w"), indent=1)


def score(out):
    cli = os.path.join(HERE, "out", "page_cli")
    if not os.path.exists(cli):
        subprocess.run([os.path.join(HERE, "build.sh")], check=True)
    for kind, side in (("still", 240), ("zoom", 480)):
        dirs = sorted(glob.glob(os.path.join(out, kind, "*")))
        if not dirs:
            continue
        print(f"\n== {kind} ({side} px): one line per light setup", flush=True)
        subprocess.run([sys.executable, os.path.join(HERE, "eval_pages.py"), *dirs, "--side", str(side)])


def moved(shot):
    """Mean difference between the still and the sharper picture shrunk to its size:
    ~5 when nothing moved, far more when the card moved between them (the
    sharper picture's strips come from later frames)."""
    z = shot["zoom"].resize(shot["still"].size, Image.BOX)
    return ImageStat.Stat(ImageChops.difference(shot["still"], z)).mean[0]


def sharpness(im):
    """Variance of the Laplacian: higher is sharper (same card, same light)."""
    lap = im.filter(ImageFilter.Kernel((3, 3), [0, 1, 0, 1, -4, 1, 0, 1, 0], 1, 128))
    return ImageStat.Stat(lap).var[0]


def sweep(ser, args, key, cid, light):
    codes = [int(c) for c in args.sweep_focus.split(",")]
    ser.write(f"id {cid} focus sweep\n".encode())
    input(f"{cid}: prop the board and card so neither moves, then Enter to start the sweep ")
    rows = []
    for code in codes:
        ser.write(f"f {code}\n".encode())
        time.sleep(0.8)   # the lens settles, auto exposure catches up
        drain(ser)
        ser.write(b"c\n")
        shot = read_shot(ser)
        if "still" not in shot:
            print(f"  focus {code}: no picture ({shot['error']})")
            continue
        save(args.out, f"{light}-f{code:04d}", cid, 1, shot, key[cid]["seed"])
        rows.append((code, sharpness(shot["zoom"]), shot.get("gain", 0) / 16))
        print(f"  focus {code:4d}: sharpness {rows[-1][1]:7.1f}  gain {rows[-1][2]:.1f}x", flush=True)
    best = max(rows, key=lambda r: r[1])
    print(f"sharpest: focus {best[0]} (the signer uses 400)")
    ser.write(b"id done\n")
    score(args.out)


def right_word(text, word):
    return word == text or (len(text) == 4 and word.startswith(text))


def ensure_native_tools():
    """Build both Haller diagnostics from current firmware sources when stale."""
    board_cli = os.path.join(HERE, "out", "board_cli")
    page_cli = os.path.join(HERE, "out", "page_cli")
    fw = os.path.abspath(os.path.join(HERE, ".."))
    sources = [
        os.path.join(HERE, name) for name in ("board_cli.cpp", "page_cli.cpp", "build.sh", "native_parallel.cpp")
    ]
    sources += [os.path.join(fw, "src", "app", name) for name in (
        "page_reader.cpp", "page_reader.h", "haller_detector.c", "haller_page.cpp",
        "word_reader.cpp", "word_reader.h", "seed_create.cpp", "bip39_english.cpp", "seedqr.cpp"
    )]
    sources += glob.glob(os.path.join(fw, "lib", "haller", "native", "*.c"))
    sources += glob.glob(os.path.join(fw, "lib", "haller", "native", "int8", "*.c"))
    sources += [
        os.path.join(fw, "src", "haller", "weights.S"),
        os.path.join(fw, "lib", "haller", "library.json"),
        os.path.join(fw, ".pio", "haller", "haller-2-board.bin")
    ]
    newest = max((os.path.getmtime(p) for p in sources if os.path.exists(p)), default=0)
    if any(not os.path.exists(cli) or os.path.getmtime(cli) < newest for cli in (board_cli, page_cli)):
        subprocess.run([os.path.join(HERE, "build.sh")], check=True)
    return board_cli, page_cli


def board_read(path):
    """The firmware's Haller page + word pipeline on its 240x180 preview."""
    cli, _ = ensure_native_tools()
    out = subprocess.run([cli, path, "0", "0", "0", "0"], capture_output=True, text=True, check=True).stdout
    return json.loads(out.splitlines()[0]).get("words", [])


def page_read(path, max_side=480):
    """Haller detection on the supplied image at up to its full native resolution."""
    _, cli = ensure_native_tools()
    out = subprocess.run([cli, str(max_side), path], capture_output=True, text=True, check=True).stdout
    return json.loads(out.splitlines()[0]).get("words", [])


def draw_issue(zoom, words, seed, path):
    """The picture with the board's boxes, slot numbers and words, scaled 2x for reading."""
    im = zoom.convert("RGB").resize((zoom.width * 2, zoom.height * 2), Image.BICUBIC)
    d = ImageDraw.Draw(im)
    counts = {"read": 0, "in slot": 0, "wrong slot": 0, "wrong": 0}
    marks = []
    for i, w in enumerate(words):
        if not w["ok"]:
            kind = "guessed" if w.get("guessed") else "unread"
        elif seed is None:
            kind = "read"
        elif i < len(seed) and right_word(seed[i], w["word"]):
            kind = "in slot"
        elif any(right_word(t, w["word"]) for t in seed):
            kind = "wrong slot"
        else:
            kind = "wrong"
        col = {"guessed": (60, 110, 230), "unread": (150, 150, 150), "read": (40, 170, 80), "in slot": (40, 170, 80),
               "wrong slot": (240, 140, 20), "wrong": (220, 40, 40)}[kind]
        counts["read"] += w["ok"]
        if kind in ("in slot", "wrong slot", "wrong"):
            counts[kind] += 1
        marks.append((kind, i, w, col))
    # the ones that need fixing last, on top
    order = ["unread", "guessed", "read", "in slot", "wrong slot", "wrong"]
    for kind, i, w, col in sorted(marks, key=lambda m: order.index(m[0])):
        c = [v * 2 for v in w["corners"]]
        d.polygon([(c[0], c[1]), (c[2], c[3]), (c[4], c[5]), (c[6], c[7])], outline=col, width=3)
        label = f"{i + 1} {w['word'] if w['ok'] else '?'}"
        d.rectangle([c[0], c[1] - 18, c[0] + 9 * len(label), c[1] - 2], fill=col)
        d.text((c[0] + 3, c[1] - 17), label, fill=(255, 255, 255))
    im.save(path)
    return counts


def redraw(d):
    """Read every collected shot in d again with the current reader: new boxes,
    new counts in issues.jsonl, and labels.json for eval_pages.py."""
    log = os.path.join(d, "issues.jsonl")
    entries = [json.loads(l) for l in open(log) if l.strip()]
    for e in entries:
        z = Image.open(os.path.join(d, e["file"]))
        words = board_read(os.path.join(d, e["file"]))
        e.update(draw_issue(z, words, e.get("seed"), os.path.join(d, e["file"].replace("_zoom.png", "_boxes.png"))))
        e["slots"] = len(words)
        print(f"  {e['file']} {e.get('card') or '-'}: {len(words)} slots, {e['read']} read" +
              (f", {e['in slot']} in slot, {e['wrong slot']} wrong slot, {e['wrong']} wrong" if e.get("seed") else "") +
              (f"  ({e['note']})" if e.get("note") else ""))
    with open(log, "w") as f:
        f.writelines(json.dumps(e) + "\n" for e in entries)
    json.dump([{"file": e["file"], "seed": e["seed"]} for e in entries if e.get("seed")],
              open(os.path.join(d, "labels.json"), "w"), indent=1)


def issues(ser, args, key):
    day = datetime.now().strftime("%Y-%m-%d")
    d = os.path.join(args.out, "issues", day)
    os.makedirs(d, exist_ok=True)
    log = os.path.join(d, "issues.jsonl")
    codes = [int(c) for c in args.sweep_focus.split(",")] if args.sweep_focus else [None]
    ser.write(b"id issues: tap or Enter\n")
    print(f"saving to {d}")
    while True:
        suffix = f" (focus sweep: {', '.join(map(str, codes))})" if codes[0] is not None else ""
        print("card id (optional) and a note, Enter to shoot, q to quit" + suffix + ": ", end="", flush=True)
        r, _, _ = select.select([sys.stdin, ser], [], [])
        line = ""
        if sys.stdin in r:
            line = sys.stdin.readline().strip()
            if line.lower() == "q":
                break
        else:
            print()   # tapped on the board
        first = line.split(" ", 1)[0].upper() if line else ""
        card = first if first in key else None
        note = line.split(" ", 1)[1] if card and " " in line else ("" if card else line)
        seed = key[card]["seed"] if card else None
        scores = []
        for code in codes:
            if code is not None:
                ser.write(f"f {code}\n".encode())
                time.sleep(0.8)   # let the lens settle before measuring this focus
            drain(ser)
            ser.write(b"c\n")
            shot = read_shot(ser)
            if "still" not in shot:
                print(f"  focus {code if code is not None else 'default'}: no picture ({shot['error']})")
                continue
            name = datetime.now().strftime("%H%M%S") + (f"_{card}" if card else "")
            if code is not None:
                name += f"_f{code:04d}"
            while os.path.exists(os.path.join(d, f"{name}_zoom.png")):
                name += "b"
            for kind in ("still", "zoom"):
                shot[kind].save(os.path.join(d, f"{name}_{kind}.png"))

            # The production detector sees the original 240x180 still, not
            # the later 2x optical zoom used to cut individual word strips.
            # Analyze both independently so a good zoom result cannot hide a
            # failure at the actual full-frame detection resolution.
            preview_words = board_read(os.path.join(d, f"{name}_still.png"))
            preview_counts = draw_issue(shot["still"], preview_words, seed,
                                        os.path.join(d, f"{name}_still_boxes.png"))
            # Unlike board_read(), this deliberately runs Haller on the actual
            # 480x360 sensor image, without shrinking it back to the preview.
            zoom_words = page_read(os.path.join(d, f"{name}_zoom.png"), 480)
            zoom_counts = draw_issue(shot["zoom"], zoom_words, seed, os.path.join(d, f"{name}_boxes.png"))
            score = sharpness(shot["zoom"])
            entry = {"file": f"{name}_still.png", "zoom_file": f"{name}_zoom.png",
                     "card": card, "note": note,
                     "slots": len(preview_words), "read": preview_counts["read"],
                     "preview_slots": len(preview_words), "preview_read": preview_counts["read"],
                     "zoom_slots": len(zoom_words), "zoom_read": zoom_counts["read"],
                     "exp": shot.get("exp"), "gain": shot.get("gain"), "moved": round(moved(shot), 1),
                     "focus": code if code is not None else shot.get("focus"), "sharpness": round(score, 1)}
            if seed:
                entry["seed"] = seed
            with open(log, "a") as f:
                f.write(json.dumps(entry) + "\n")
            scores.append((code, score))
            print(f"  {name}: full-frame {len(preview_words)} boxes/{preview_counts['read']} read; "
                  f"2x zoom {len(zoom_words)} boxes/{zoom_counts['read']} read; sharpness {score:.1f}" +
                  (", MOVED" if moved(shot) > 15 else ""))
        if scores and codes[0] is not None:
            best = max(scores, key=lambda row: row[1])
            print(f"  sharpest focus: {best[0]} (production default: 400)", flush=True)
            ser.write(b"f 400\n")
    ser.write(b"id done\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--key", default=os.path.join(HERE, "data", "sheets", "key.json"))
    ap.add_argument("--out", default=os.path.join(HERE, "data", "board"))
    ap.add_argument("--light", help="name of this light setup, e.g. daylight, desk-lamp, dim, side-shadow, glare")
    ap.add_argument("--cards", help="comma-separated ids (default: all in the key)")
    ap.add_argument("--shots", type=int, default=1)
    ap.add_argument("--angles", help="comma-separated: one shot per angle and card, e.g. straight,rotated,tilted,far")
    ap.add_argument("--note", help="key=value saved with every shot, e.g. pen=pencil")
    ap.add_argument("--max-exp", type=int, help="longest exposure in lines, whole bands of 217 (10ms), at most 868")
    ap.add_argument("--frames", type=int, help="frames averaged per shot, 1..8 (camdump's own default: 1)")
    ap.add_argument("--sweep-focus", help="comma-separated lens positions, 0..1023")
    ap.add_argument("--port")
    ap.add_argument("--score", action="store_true")
    ap.add_argument("--boot", action="store_true")
    ap.add_argument("--issues", action="store_true", help="collect shots that go wrong, with the board's boxes drawn")
    ap.add_argument("--redraw", metavar="DIR", help="an issues folder: read its shots again with the current reader")
    args = ap.parse_args()

    if args.score:
        return score(args.out)
    if args.redraw:
        return redraw(args.redraw)
    # averaged shots take a frame per band and frame: give them time
    ser = serial.Serial(args.port or find_port(), 115200, timeout=5 * (args.frames or 1))
    if args.boot:
        ser.write(b"b\n")
        print("rebooting to the BOOT drive: copy the signer's firmware.uf2 onto it")
        return
    key = json.load(open(args.key)) if os.path.exists(args.key) else {}
    if args.issues:
        drain(ser)
        # Match Scan seed's four-band (40 ms) exposure unless overridden.
        ser.write(f"e {args.max_exp or 868}\n".encode())
        ser.write(f"a {args.frames or 1}\n".encode())
        return issues(ser, args, key)
    if not args.light:
        raise SystemExit("--light <name>: one folder per light setup, so each is scored apart")
    cards = args.cards.split(",") if args.cards else list(key)
    drain(ser)
    light = args.light
    # always set: camdump keeps the last run's limit until it restarts
    ser.write(f"e {args.max_exp or 217}\n".encode())
    ser.write(f"a {args.frames or 1}\n".encode())
    if args.max_exp:
        light = f"{light}-exp{args.max_exp}"
    if args.frames and args.frames > 1:
        light = f"{light}-a{args.frames}"

    if args.sweep_focus:
        return sweep(ser, args, key, cards[0], light)

    angles = args.angles.split(",") if args.angles else None
    shots = len(angles) if angles else args.shots
    extra = dict([args.note.split("=", 1)]) if args.note else {}
    i, n, last = 0, 1, None
    while i < len(cards):
        cid = cards[i]
        how = f" {angles[n - 1].upper()}" if angles else ""
        ser.write(f"id {cid} {n}/{shots}{how}  {light}\n".encode())
        print(f"{cid} shot {n}/{shots}{how} [{light}]: hold the card under the camera, Enter or tap to shoot ",
              end="", flush=True)
        r, _, _ = select.select([sys.stdin, ser], [], [])
        cmd = ""
        if sys.stdin in r:
            cmd = sys.stdin.readline().strip().lower()
            if cmd == "q":
                break
            if cmd == "s":
                i, n = i + 1, 1
                continue
            if cmd == "r" and last:
                i, n = last
                print(f"redo {cards[i]} shot {n}")
                continue
            drain(ser)   # leftovers of a shot nobody read
            ser.write(b"c\n")
        else:
            print()   # tapped on the board
        shot = read_shot(ser)
        if "still" not in shot:
            print(f"  no picture: {shot['error']}, try again")
            continue
        save(args.out, light, cid, n, shot, key[cid]["seed"], dict(extra, **({"angle": angles[n - 1]} if angles else {})))
        print(f"  saved (exp {shot.get('exp')}, gain {shot.get('gain', 0) / 16:.1f}x)" +
              (f", zoom failed: {shot['error']}" if shot["error"] else ""))
        if moved(shot) > 15:
            print(f"  MOVED during the shot (difference {moved(shot):.0f}): hold still until 'saved', r to redo")
        last = (i, n)
        n += 1
        if n > shots:
            i, n = i + 1, 1
    ser.write(b"id done\n")
    score(args.out)


if __name__ == "__main__":
    main()
