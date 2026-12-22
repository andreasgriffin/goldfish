"""Goldfish's handwriting reader and Haller-2 lite on the same pictures: preparation of the test sets, readings, scores.

Both readers see the same pixels. Each page is framed by Goldfish's own rule (handwriting/eval_pages.py framing():
the labelled words plus 0.1 of their extent per side, grown to 4:3, or the whole photo when some listed words have no
box), then fitted to the board's 480x360 picture by Goldfish's camera model (src/sim/fit.h). Goldfish reads it with
handwriting/out/board_cli (its board path: 240x180 still, 102-row bands, strip store). Haller reads the same
480x360 picture with haller_cli (haller_cli.cpp, built against the engine and Goldfish's own fit.h and stb_image).

    python3 compare.py prepare-gptimage2 GPTIMAGE2_DIR OUT_DIR
    python3 compare.py prepare-library LIBRARY_DIR OUT_DIR          (index.json and img/ of hallerseed.org/library)
    python3 compare.py prepare-regression CASES_DIR OUT_DIR         (tests/handwriting_regression of the engine)
    python3 compare.py prepare-supports SUPPORTS_PAGES_DIR OUT_DIR  (output of handwriting/support_pages.py)
    python3 compare.py goldfish SET_DIR OUT.jsonl --firmware FIRMWARE_DIR [--frame-from READINGS.jsonl] [--side N]
        [--jobs N]
    python3 compare.py haller SET_DIR OUT.jsonl --cli HALLER_CLI --weights HALLER_BIN [--beam 64] [--full]
        [--frame-from READINGS.jsonl] [--jobs N]            (HW8_MODEL in the environment for an 8-bit build)
    python3 compare.py score SET_DIR NAME=READINGS.jsonl ... [--pair NAME_A NAME_B] [--markdown] [--where KEY=VALUE]
        [--ids FILE]
--jobs: parallel readers (default: half the CPU count). --side N: Goldfish's page_cli on the whole photo shrunk to N
pixels (not the board path).

A prepared set is a folder with labels.json in eval_pages.py's format ("file", "seed", "words" with "text" and
"box"), plus "truth" (the seed's 12 or 24 full BIP39 words), "style" (capitals, lowercase, cursive or mixed), "id" and,
for pages that carry a deliberate error, "error" (scored apart, for the safety count only).

--frame-from: another framing for pages without word boxes: the outlines of the words found by a reading of the
whole photo (READINGS.jsonl from `haller ... --full` or from `goldfish ... --side`), plus 0.1 per side, 4:3; the
whole photo when that reading found fewer words than the seed has.

Scores, per reader and per set (score):
  exact        the reader lists exactly the seed: every word filled in and right, in order, nothing extra
               (Goldfish: eval_seeds.py's whole-seed rule; Haller: the seed it proposes is the true seed)
  right        words offered in their right place
  wrong        words offered that are not the word of their place; "misplaced": of those, words of the seed shown
               in another place (order or slot count off); "not flagged": Haller marks some words as doubtful on the
               review screen, the others are shown without a flag (Goldfish leaves a word blank instead of flagging it)
  no result    pages where the reader offers no word at all (nothing found, or an error); "memory": the engine's
               memory block was too small for the page (it stops cleanly, the user types the words)
  Verified     Haller only: the BIP32 fingerprint written on the page matches the seed; wrong Verified must be 0
Paired comparison (--pair A B): pages exact by both, by A only, by B only, by neither; the difference B - A in
pages with its 95 % interval (normal approximation of the paired difference) and the exact McNemar p-value; the same
per style.
"""
import argparse
import json
import math
import os
import subprocess
import sys
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor

MARGIN = 0.1


# ---------------------------------------------------------------- BIP39

def wordlist(path=None):
    """The 2,048 English BIP39 words, from embit if installed, else from a file of one word per line."""
    if path:
        return [w.strip() for w in open(path) if w.strip()]
    from embit.wordlists.bip39 import WORDLIST
    return list(WORDLIST)


def full_word(w, words):
    """A 4-letter short form to its word, as eval_seeds.py does."""
    if w in words:
        return w
    m = [x for x in words if x.startswith(w)] if len(w) == 4 else []
    return m[0] if len(m) == 1 else w


def valid_seed(seed):
    try:
        from embit import bip39
        return len(seed) in (12, 24) and bip39.mnemonic_is_valid(" ".join(seed))
    except Exception:   # noqa: BLE001
        return False


# ---------------------------------------------------------------- preparation of the sets

def save(out, entries):
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, "labels.json"), "w") as f:
        json.dump(entries, f, indent=0)
    print(out, len(entries), "pages", dict(Counter(e["style"] for e in entries)))


def prepare_gptimage2(src, out):
    """val/ of fetch_gptimage2.py's output; style from its caps/, lower/ and cursive/ folders."""
    style = {}
    for folder, name in (("caps", "capitals"), ("lower", "lowercase"), ("cursive", "cursive")):
        for e in json.load(open(os.path.join(src, folder, "labels.json"))):
            style[e["file"]] = name
    words = wordlist()
    entries = []
    for e in json.load(open(os.path.join(src, "val", "labels.json"))):
        truth = [full_word(w, words) for w in e["seed"]]
        entries.append(dict(e, file=os.path.abspath(os.path.join(src, "val", e["file"])), truth=truth,
                            style=style[e["file"]], id=os.path.splitext(os.path.basename(e["file"]))[0]))
    save(out, entries)


def prepare_library(src, out):
    """The public test library of hallerseed.org: pages without a deliberate error and with a whole seed (not the
    11- or 23-word pages of the last-word tool); pages with an error kept apart (error) for the safety count."""
    entries = []
    for p in json.load(open(os.path.join(src, "index.json")))["pages"]:
        if p["words"] not in (12, 24) or not p.get("seed"):
            continue
        kind = "real photo" if p.get("source") == "contributed" else "generated"
        e = dict(file=os.path.abspath(os.path.join(src, p["img"])), seed=p["seed"], words=[], truth=p["seed"],
                 style=p["writing"], id=p["id"], kind=kind, support=p["support"], fingerprint=p["fingerprint"],
                 difficulty=p.get("difficulty"))
        if p["error"] != "none":
            e["error"] = p["error"]
        entries.append(e)
    save(out, entries)


def prepare_regression(src, out):
    """The active cases of the engine's regression set whose truth is a whole valid seed, each image turned by its
    rotation (written to OUT_DIR/img)."""
    from PIL import Image
    os.makedirs(os.path.join(out, "img"), exist_ok=True)
    entries = []
    for c in json.load(open(os.path.join(src, "cases.json")))["cases"]:
        seed = c.get("expected", {}).get("words") or c.get("truth")
        if c.get("state") != "active" or c.get("scope") == "line" or not seed or not valid_seed(seed):
            continue
        img = Image.open(os.path.join(src, c.get("image") or f"images/{c['id']}.jpg"))
        if c.get("rotation"):
            img = img.rotate(c["rotation"], expand=True)   # as tests/haller_internal/test_regression.py
        path = os.path.abspath(os.path.join(out, "img", c["id"] + ".png"))
        img.convert("L").save(path)
        entries.append(dict(file=path, seed=seed, words=[], truth=seed, style=c.get("style", "unknown"), id=c["id"],
                            level=c.get("level")))
    save(out, entries)


def prepare_supports(src, out):
    """support_pages.py's labels.json; style from the end of its layout ("caps", "lower" or "mixed")."""
    words = wordlist()
    entries = []
    for e in json.load(open(os.path.join(src, "labels.json"))):
        case = e["layout"].split(", ")[-1]
        style = {"caps": "capitals", "upper": "capitals", "lower": "lowercase"}.get(case, case)
        entries.append(dict(e, file=os.path.abspath(os.path.join(src, e["file"])),
                            truth=[full_word(w, words) for w in e["seed"]], style=style,
                            id=os.path.splitext(os.path.basename(e["file"]))[0]))
    save(out, entries)


# ---------------------------------------------------------------- framing and readings

def framing(e, margin=MARGIN):
    """handwriting/eval_pages.py framing(), copied: the labelled words plus margin per side, 4:3; the whole photo
    ([0, 0, 0, 0]) when some listed words have no box."""
    bs = [w["box"] for w in e.get("words", [])]
    if not bs or len(bs) < len(e.get("seed", [])):
        return [0, 0, 0, 0]
    x0, y0 = min(b[0] for b in bs), min(b[1] for b in bs)
    x1, y1 = max(b[2] for b in bs), max(b[3] for b in bs)
    w, h = (x1 - x0) * (1 + 2 * margin), (y1 - y0) * (1 + 2 * margin)
    w, h = max(w, h * 4 / 3), max(h, w * 3 / 4)
    cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    return [round(cx - w / 2), round(cy - h / 2), round(cx + w / 2), round(cy + h / 2)]


def windows(labels, frame_from):
    """Window per page: Goldfish's framing, or for pages without boxes the words of another reading (frame_from)."""
    found = {}
    if frame_from:
        for line in open(frame_from):
            r = json.loads(line)
            found[r["id"]] = r
    out = []
    for e in labels:
        win = framing(e)
        if win == [0, 0, 0, 0] and e["id"] in found:
            r = found[e["id"]]
            ws = [w for w in r.get("words", []) if w.get("corners") and (w.get("ok", True))]
            if len(ws) >= len(e["truth"]):
                boxes = []
                for w in ws:
                    xs, ys = w["corners"][0::2], w["corners"][1::2]
                    boxes.append({"box": [min(xs), min(ys), max(xs), max(ys)]})
                win = framing({"words": boxes, "seed": []})
        out.append(win)
    return out


def run_chunks(cmd_of, jobs, items):
    chunks = [items[i::jobs] for i in range(jobs) if items[i::jobs]]

    def run(chunk):
        return subprocess.run(cmd_of(chunk), capture_output=True, text=True, check=True).stdout
    with ThreadPoolExecutor(len(chunks)) as pool:
        return "".join(pool.map(run, chunks))


def read(args, kind):
    labels = json.load(open(os.path.join(args.set, "labels.json")))
    wins = windows(labels, args.frame_from)
    items = [[e["file"]] + [str(v) for v in w] for e, w in zip(labels, wins)]
    if kind == "goldfish":
        hw = os.path.join(args.firmware, "handwriting", "out")
        if args.side:
            items = [[e["file"]] for e in labels]
            cmd_of = lambda c: ["nice", "-n", "10", os.path.join(hw, "page_cli"), str(args.side)] + sum(c, [])
        else:
            cmd_of = lambda c: ["nice", "-n", "10", os.path.join(hw, "board_cli")] + sum(c, [])
    else:
        opts = (["--beam", str(args.beam)] if args.beam else []) + (["--full"] if args.full else [])
        cmd_of = lambda c: ["nice", "-n", "10", args.cli, args.weights] + opts + sum(c, [])
    out = run_chunks(cmd_of, args.jobs, items)
    by_file = {}
    for line in out.splitlines():
        r = json.loads(line)
        by_file[r["file"]] = r
    with open(args.out, "w") as f:
        for e, w in zip(labels, wins):
            r = by_file.get(e["file"], {"error": "no output"})
            f.write(json.dumps(dict(r, id=e["id"], window=w)) + "\n")
    print(args.out, len(labels), "pages")


# ---------------------------------------------------------------- scores

def page_score(e, r):
    """Scores of one reading (a Goldfish board_cli line or a haller_cli line) against the page's truth."""
    truth = e["truth"]
    n = len(truth)
    if "status" in r or ("error" in r and "zoom" not in r):   # Haller: a whole seed, or nothing
        words = [w["word"] for w in r.get("words", [])]
        doubt = [w.get("doubtful", 0) for w in r.get("words", [])]
        good = [len(words) == n and w == truth[i] for i, w in enumerate(words)]
        verified = r.get("status") == 4
        out = dict(exact=words == truth, right=sum(good), wrong=len(words) - sum(good),
                   misplaced=sum(1 for w, g in zip(words, good) if not g and w in truth),
                   wrong_sure=sum(1 for d, g in zip(doubt, good) if not g and not d), none=not words,
                   memory=r.get("error", "").startswith("memory"), verified=verified,
                   wrong_verified=verified and words != truth)
    else:   # Goldfish: the slots the device lists, words read or left blank
        slots = r.get("words", [])
        offered = [(i, w["word"]) for i, w in enumerate(slots) if w["ok"]]
        good = [i < n and w == truth[i] for i, w in offered]
        out = dict(exact=len(slots) == n and all(w["ok"] and w["word"] == t for w, t in zip(slots, truth)),
                   right=sum(good), wrong=len(offered) - sum(good),
                   misplaced=sum(1 for (i, w), g in zip(offered, good) if not g and w in truth),
                   wrong_sure=len(offered) - sum(good), none=not offered, memory=False, verified=False,
                   wrong_verified=False)
    return out


def wilson(k, n):
    if not n:
        return (0.0, 0.0)
    z, p = 1.96, k / n
    d = 1 + z * z / n
    c = (p + z * z / (2 * n)) / d
    h = z * math.sqrt(p * (1 - p) / n + z * z / (4 * n * n)) / d
    return (100 * max(0, c - h), 100 * min(1, c + h))


def mcnemar(b, c):
    """Exact two-sided McNemar p-value (binomial on the discordant pairs)."""
    n = b + c
    if not n:
        return 1.0
    k = min(b, c)
    p = sum(math.comb(n, i) for i in range(k + 1)) / 2 ** n
    return min(1.0, 2 * p)


def paired(a, b):
    """a, b: lists of booleans (exact per page). Counts and the difference b - a with its 95 % interval."""
    n = len(a)
    both = sum(x and y for x, y in zip(a, b))
    only_a = sum(x and not y for x, y in zip(a, b))
    only_b = sum(y and not x for x, y in zip(a, b))
    d = only_b - only_a
    var = only_a + only_b - d * d / n if n else 0
    h = 1.96 * math.sqrt(max(var, 0))
    return dict(n=n, both=both, only_a=only_a, only_b=only_b, neither=n - both - only_a - only_b, diff=d,
                low=round(d - h), high=round(d + h), p=mcnemar(only_a, only_b))


def score(args):
    labels = json.load(open(os.path.join(args.set, "labels.json")))
    runs = {}
    for spec in args.runs:
        name, path = spec.split("=", 1)
        rs = {}
        for line in open(path):
            r = json.loads(line)
            rs[r["id"]] = r
        runs[name] = rs
    for cond in args.where or []:
        k, v = cond.split("=", 1)
        labels = [e for e in labels if str(e.get(k)) == v]
    if args.ids:
        keep = {line.strip() for line in open(args.ids) if line.strip()}
        labels = [e for e in labels if e["id"] in keep]
    main = [e for e in labels if not e.get("error")]
    errors = [e for e in labels if e.get("error")]
    styles = sorted({e["style"] for e in main})
    rows = []
    md = args.markdown
    head = ["reader", "pages", "exact", "exact %", "95 % CI", "words right", "words wrong", "of which misplaced",
            "wrong, not flagged", "no result", "of which memory", "Verified", "wrong Verified"]
    print(f"set {os.path.basename(args.set.rstrip('/'))}: {len(main)} pages"
          + (f" (+ {len(errors)} with a deliberate error, safety count only)" if errors else ""))
    per = {}
    for name, rs in runs.items():
        sc = [page_score(e, rs.get(e["id"], {"error": "missing"})) for e in main]
        per[name] = sc
        words = sum(len(e["truth"]) for e in main)
        t = Counter()
        for s in sc:
            for k, v in s.items():
                t[k] += int(v)
        lo, hi = wilson(t["exact"], len(main))
        rows.append([name, len(main), t["exact"], f"{100 * t['exact'] / max(1, len(main)):.1f}", f"{lo:.1f}-{hi:.1f}",
                     f"{t['right']} / {words}", t["wrong"], t["misplaced"], t["wrong_sure"], t["none"], t["memory"],
                     t["verified"], t["wrong_verified"]])
        if errors:
            se = [page_score(e, rs.get(e["id"], {"error": "missing"})) for e in errors]
            rows[-1].append(f"{sum(s['wrong_verified'] for s in se)} wrong Verified on {len(errors)} error pages")
    table(head + (["safety"] if errors else []), rows, md)
    print()
    style_head = ["reader"] + [f"{s} ({sum(e['style'] == s for e in main)})" for s in styles]
    srows = []
    for name, sc in per.items():
        srows.append([name] + [str(sum(x["exact"] for x, e in zip(sc, main) if e["style"] == s)) for s in styles])
    print("exact pages by style")
    table(style_head, srows, md)
    if args.pair:
        a, b = args.pair
        print()
        print(f"paired, exact pages: A = {a}, B = {b}")
        prow = []
        for s in [None] + styles:
            idx = [i for i, e in enumerate(main) if s is None or e["style"] == s]
            p = paired([per[a][i]["exact"] for i in idx], [per[b][i]["exact"] for i in idx])
            prow.append([s or "all", p["n"], p["both"], p["only_a"], p["only_b"], p["neither"],
                         f"{p['diff']:+d} [{p['low']:+d}, {p['high']:+d}]", f"{p['p']:.2g}"])
        table(["pages", "n", "both", "A only", "B only", "neither", "B - A [95 % CI]", "McNemar p"], prow, md)


def table(head, rows, md):
    if md:
        print("| " + " | ".join(map(str, head)) + " |")
        print("|" + "|".join("---" if i == 0 else "---:" for i in range(len(head))) + "|")
        for r in rows:
            print("| " + " | ".join(map(str, r)) + " |")
    else:
        widths = [max(len(str(x)) for x in col) for col in zip(head, *rows)]
        for r in [head] + rows:
            print("  ".join(str(x).rjust(w) for x, w in zip(r, widths)))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("prepare-gptimage2", "prepare-library", "prepare-regression", "prepare-supports"):
        p = sub.add_parser(name)
        p.add_argument("src")
        p.add_argument("out")
    for name in ("goldfish", "haller"):
        p = sub.add_parser(name)
        p.add_argument("set")
        p.add_argument("out")
        p.add_argument("--frame-from")
        p.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
        if name == "goldfish":
            p.add_argument("--firmware", required=True)
            p.add_argument("--side", type=int, help="page_cli on the whole photo shrunk to N pixels (not the board)")
        else:
            p.add_argument("--cli", required=True)
            p.add_argument("--weights", required=True)
            p.add_argument("--beam", type=int)
            p.add_argument("--full", action="store_true")
    p = sub.add_parser("score")
    p.add_argument("set")
    p.add_argument("runs", nargs="+")
    p.add_argument("--pair", nargs=2)
    p.add_argument("--markdown", action="store_true")
    p.add_argument("--where", action="append", help="KEY=VALUE: only the pages whose label has this value")
    p.add_argument("--ids", help="file of page ids: only these pages")
    args = ap.parse_args()
    if args.cmd.startswith("prepare-"):
        {"prepare-gptimage2": prepare_gptimage2, "prepare-library": prepare_library,
         "prepare-regression": prepare_regression, "prepare-supports": prepare_supports}[args.cmd](args.src, args.out)
    elif args.cmd in ("goldfish", "haller"):
        read(args, args.cmd)
    else:
        score(args)


if __name__ == "__main__":
    sys.exit(main())
