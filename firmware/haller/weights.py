"""Weights of Haller-2 lite for the board: downloaded from the haller-2 release, checked, converted.

    python haller/weights.py [--out DIR] [--source FILE]      (run from firmware/; needs numpy)

1. Downloads SHA256SUMS and haller-2.bin from the haller-2 release of haller-project/haller (weights are published
   only as release assets, never committed). --source FILE takes a local copy of haller-2.bin instead.
2. Checks SHA256SUMS against the hash pinned below, then haller-2.bin against its line in SHA256SUMS.
3. Converts with the vendored lib/haller/native/int8/hw8_ref.py: `pack` (int16 weights of the engine to int8,
   w8 = clip(round_half_even(w16 / 16), +-127)), then `widen --group 2` (the int16 pairs read by the board kernels,
   which keep the int8 weights for the portable path). Both outputs are checked against pinned hashes.

Outputs in DIR (default .pio/haller): haller-2-int8.bin (828,560 bytes) and haller-2-board.bin (2,445,584 bytes, read
in place from flash by the board programs). Files already present with the right hash are kept.
"""
import argparse
import hashlib
import subprocess
import sys
import urllib.request
from pathlib import Path

RELEASE = "https://github.com/haller-project/haller/releases/download/haller-2/"
SUMS_SHA256 = "132f2d26cecae168ccf52801a19e69f84040ec3d908b7de7a11b912d024578ca"
SOURCE_NAME = "haller-2.bin"
INT8_SHA256 = "3068863506babe387cd8e2bb2f8cb54a236def1149425cc3576a33bd5e070e27"
BOARD_SHA256 = "126a401455f38065ebd19fba33bda193fb518bfddc6c17f9ae2ab7faa528ab26"
FIRMWARE = Path(__file__).resolve().parent.parent
HW8_REF = FIRMWARE / "lib" / "haller" / "native" / "int8" / "hw8_ref.py"


class WeightsError(Exception):
    pass


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def expected_from_sums(sums, name):
    """Hash of `name` in a SHA256SUMS file (bytes, already checked)."""
    for line in sums.decode("ascii").splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[1].lstrip("*") == name:
            return parts[0]
    raise WeightsError(f"{name} not listed in SHA256SUMS")


def check_source(sums, blob):
    """Raises WeightsError unless SHA256SUMS has the pinned hash and the blob its line in SHA256SUMS."""
    if sha256(sums) != SUMS_SHA256:
        raise WeightsError(f"SHA256SUMS has hash {sha256(sums)}, expected {SUMS_SHA256}")
    want = expected_from_sums(sums, SOURCE_NAME)
    if sha256(blob) != want:
        raise WeightsError(f"{SOURCE_NAME} has hash {sha256(blob)}, SHA256SUMS says {want}")


def fetch(name):
    with urllib.request.urlopen(RELEASE + name, timeout=120) as r:
        return r.read()


def convert(source_path, out):
    int8, board = out / "haller-2-int8.bin", out / "haller-2-board.bin"
    py = [sys.executable, "-I", str(HW8_REF)]
    subprocess.run(py + ["pack", str(source_path), str(int8)], check=True, stdout=subprocess.DEVNULL)
    subprocess.run(py + ["widen", str(int8), str(board), "--group", "2"], check=True, stdout=subprocess.DEVNULL)
    for path, want in ((int8, INT8_SHA256), (board, BOARD_SHA256)):
        got = sha256(path.read_bytes())
        if got != want:
            path.unlink()
            raise WeightsError(f"{path.name}: hash {got}, expected {want}")
    return board


def build(out, source=None):
    """Returns the path of the board weights, made if needed."""
    out.mkdir(parents=True, exist_ok=True)
    board = out / "haller-2-board.bin"
    if board.exists() and sha256(board.read_bytes()) == BOARD_SHA256 and \
            (out / "haller-2-int8.bin").exists() and sha256((out / "haller-2-int8.bin").read_bytes()) == INT8_SHA256:
        return board
    sums = fetch("SHA256SUMS")
    blob = Path(source).read_bytes() if source else fetch(SOURCE_NAME)
    check_source(sums, blob)
    src = out / SOURCE_NAME
    src.write_bytes(blob)
    return convert(src, out)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--out", default=str(FIRMWARE / ".pio" / "haller"))
    ap.add_argument("--source", help="local copy of haller-2.bin (still checked against SHA256SUMS)")
    a = ap.parse_args()
    try:
        print(build(Path(a.out), a.source))
    except WeightsError as e:
        sys.exit(f"weights: {e}")


if __name__ == "__main__":
    main()
