<p align="center"><img src="marketing/mascot/goldfish-mark.svg" width="120" alt="Goldfish"></p>

# Goldfish

**Less to trust.** A Bitcoin signer you build from an off-the-shelf board and a printed case.
Load your seed from a QR code, review and sign transactions, unplug and it forgets.
Nothing is ever saved on the device, the board has no Wi-Fi or Bluetooth
hardware, and the firmware has no USB stack, so the USB cable only powers it:
transactions go in and out through the camera and the screen.

🌐 [Website](https://goldfish.getalby.com/)

![Goldfish start screen: Scan QR or enter words](marketing/renders/out/07_hero_home.png)

<p>
  <img src="marketing/renders/out/08_slide_to_sign.png" width="32%" alt="Confirm a transaction's amount and fee, then slide to sign">
  <img src="marketing/renders/out/09_new_seed_dice.png" width="32%" alt="Make a new seed from dice rolls">
  <img src="marketing/renders/out/13_backup_copy.png" width="32%" alt="Writing a new seed's words onto a paper word card">
</p>

Status: the firmware runs on the Waveshare board
(screen, touch and camera), in a desktop simulator, and in the browser
(WebAssembly: plug in the device at the top of the website). It loads seeds from a
photo of a handwritten backup, typed words (or word numbers) or a SeedQR, makes new
seeds from dice, coins or drawn words, and reviews and signs
single-sig and multisig transactions. On a real board,
one 2-of-3 multisig wallet has been set up with Sparrow 2.5.2 on signet and a
transaction signed and broadcast, and single-sig transactions have been
signed with Sparrow, on mainnet too.

There has been no paid audit, and there won't be one. The code has been through
several rounds of review by different AI models. Don't trust, verify:
the website has [a prompt to hand your own coding agent](https://goldfish.getalby.com/#verify).

## Repository

| Folder | What's in it |
|---|---|
| [`firmware/`](firmware) | PlatformIO firmware (RP2350, LVGL, libwally-core), desktop and browser simulators, tests |
| [`companion/`](companion) | Dove (draft name), the wallet app for Goldfish (tried on Linux; untested macOS and Windows builds): a watch-only single-sig or multisig wallet that has Goldfish sign over QR codes |
| [`case/`](case) | Printed case in gcad: glass on top, press-fit, no screws, STL and STEP exports |
| [`hardware/`](hardware) | Parts list and board notes |
| [`cards/`](cards) | Blank word and SeedQR cards for 12- or 24-word seeds, to print (open `index.html`, works offline) |
| [`metal/`](metal) | Guide to stamping a 12-word seed into stainless steel washers on a bolt |
| [`marketing/`](marketing) | Product renders made from the real case and firmware screens |

## How it works

1. Scan your written words (12 or 24): hold the paper
   still in front of the camera, then check each word the device read
   against it (block capitals read best). Or type the words; a SeedQR scans too. The device shows
   the seed's fingerprint so you can match it with your wallet. New seed
   makes a 12- or 24-word seed from dice rolls, coin flips or words you draw (the last
   word from coin flips), warns when the rolls or flips look made up
   (advice only) and shows the words to write down. Blank word cards for
   12- or 24-word seeds to print are in [`cards/`](cards). Any loaded seed can
   also be shown as its words again, copied onto a paper QR card, square by square, or shown as word
   numbers (1 to 2048) for a metal backup, or drawn washer by washer as
   center punch dots for steel washers (Back up, in Wallet options and
   after a new seed).
2. Connect wallet (in Wallet options): show the public key as a QR, so
   Sparrow (or another wallet app) can set up a watch-only wallet that tracks
   your balance and builds transactions.
3. Sign transaction: Scan QR on the transaction from your wallet, check the
   amount, fee, change and every address, slide to sign, and scan the signed
   QR back into your wallet to broadcast it. A payment that spends several
   coins needs each coin's previous transaction, to check the fee. Sparrow
   sends them when Goldfish's key was added as an airgapped hardware wallet,
   Krux (it doesn't list Goldfish); Dove (`companion/`) sends them.
4. Verify address: Scan QR on a receive address to confirm it belongs to your
   seed. Signing and verifying share the one scanner.
5. Child seed: derive a BIP-85 child seed from your seed and a number, then
   sign with it (no words to write down), or export it to another wallet: its
   words, a Standard SeedQR for a phone wallet, or a Compact one for a
   signing device.
6. Multisig: in Wallet options, Show my key gives this seed's key for a new
   wallet; Load multisig takes the wallet's descriptor QR (or a Coldcard-style
   multisig setup file) to check on the
   device. Then sign that wallet's transactions as one of its cosigners
   (native segwit `wsh(sortedmulti)`).

On any screen, drag down from the top edge to set the screen's brightness.

## Quick start

```bash
cd firmware
pio test -e test                              # unit tests
uv run --with-requirements e2e/requirements.txt pytest e2e   # end-to-end, against the simulator
pio run -e sim && .pio/build/sim/program      # simulator window
pio run                                       # board firmware (UF2)
```

See [`firmware/README.md`](firmware/README.md) for flashing and the
simulator's test images, and [`case/README.md`](case/README.md) for printing.

## Roadmap

Tracked as [issues](https://github.com/getAlby/goldfish/issues):
address explorer and more.

## Thanks

The handwriting reader was trained and tested with data from
[Haller-1](https://github.com/haller-project/haller) (MIT): its gptimage2
photos, its list of handwriting fonts and its photos of blank writing supports.
