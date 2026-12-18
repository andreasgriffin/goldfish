"""Writes the pictures in hands-on/img that aren't copies of firmware/sim/samples:

  demo_address.png               the demo seed's first test address (m/84'/1'/0'/0/0)
  demo_transaction_animated.gif  the sample transaction (mainpsbt_happy_gold_fish_base64.png)
                                 as an animated UR, in the parts and at the pace Dove plays
                                 (UR_FRAGMENT_LEN in companion/src-tauri/src/lib.rs, 250 ms)

Run from the repo's root:
    uv run --with-requirements firmware/e2e/requirements.txt python hands-on/make_codes.py
"""
import itertools
import sys
from pathlib import Path

import qrcode
import zxingcpp
from embit import bip32, bip39, script
from embit.networks import NETWORKS
from embit.psbt import PSBT
from PIL import Image

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "firmware/e2e"))
from hostwallet import psbt_parts  # noqa: E402

IMG = ROOT / "hands-on/img"
SEED = "happy gold fish swim round glass tank sign forget hello again satoshi"
FRAGMENT_LEN, FRAME_MS = 25, 250


def qr(text, box):
    q = qrcode.QRCode(error_correction=qrcode.constants.ERROR_CORRECT_L, box_size=box, border=4)
    q.add_data(text)
    q.make(fit=True)
    return q.make_image().convert("L")


key = bip32.HDKey.from_seed(bip39.mnemonic_to_seed(SEED)).derive("m/84h/1h/0h/0/0")
address = script.p2wpkh(key).address(NETWORKS["test"])
qr(address, 12).save(IMG / "demo_address.png")

sample = zxingcpp.read_barcodes(Image.open(ROOT / "firmware/sim/samples/mainpsbt_happy_gold_fish_base64.png"))[0].text
first = next(psbt_parts(PSBT.from_string(sample), fragment_len=FRAGMENT_LEN))
count = int(first.split("/")[1].split("-")[1])   # UR:CRYPTO-PSBT/1-11/...
# every part once, then as many fountain-coded ones, so a missed frame is soon made up for
frames = [qr(p, 8) for p in itertools.islice(psbt_parts(PSBT.from_string(sample), fragment_len=FRAGMENT_LEN), 2 * count)]
assert len({f.size for f in frames}) == 1
frames[0].save(IMG / "demo_transaction_animated.gif", save_all=True, append_images=frames[1:], duration=FRAME_MS, loop=0)
print(address, "|", count, "parts,", len(frames), "frames of", frames[0].size)
