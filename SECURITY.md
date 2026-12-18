# Security

There has been no paid audit, and there won't be one. The code has been
through several rounds of review by different AI models. Don't trust, verify:
the website has [a prompt](https://goldfish.getalby.com/#verify) that has your own coding agent check the
claims below against the code.

## Reporting a vulnerability

Report it privately through
[GitHub's private vulnerability reporting](https://github.com/getAlby/goldfish/security/advisories/new),
not in a public issue. That goes for anything that could leak a seed or key,
sign something the screen didn't show, accept a PSBT output that isn't what it
claims, or get a different file onto the web flasher than the release built.

This is a one-person project: replies are best effort, and there is no bounty.

Only the latest release is fixed.

## What it protects, and what it doesn't

- Nothing is written to flash. The seed, the passphrase-derived key and the
  multisig descriptor live in RAM and go when the board is unplugged or wiped.
  While it's powered they are in RAM.
- The board has no Wi-Fi or Bluetooth hardware, and the firmware has no USB
  stack. It is still USB-powered, and its ROM bootloader stays reachable over
  USB.
- There is no secure boot: the bootloader takes any UF2. Whoever can hold
  BOOT and plug the board in can flash other firmware. The firmware doesn't use
  the RP2350's secure boot or lock its debug port.
- PSBT review follows SeedSigner's rules: every input must belong to the
  loaded seed, an output counts as change only if the seed re-derives that
  exact script, and multisig scripts come from the confirmed descriptor, never
  the PSBT. A payment to a script with no address, or to an address that
  isn't P2PKH, P2SH, P2WPKH, P2WSH or P2TR (a segwit version or length with no
  spending rules yet), is refused. See [`firmware/README.md`](firmware/README.md).
- A multisig descriptor is only as trustworthy as the wallet app it came
  from when you set the wallet up. The device checks that its own key is in
  it, but the other keys' fingerprints are only labels. Check the first
  address on another cosigner device too.
- Signing shows what gets signed: you step through every output (full
  address, amount) and the fee before you can confirm.
- New seeds come only from what you enter (dice rolls, coin flips or drawn
  words). There is no random number generator in the firmware.
- Forget clears the seed, the passphrase-derived key and the descriptor, and
  zeroes the memory the screens and the camera used. The last transaction and
  your xpub can stay in RAM until you unplug.
- The toolchain, the libraries and the CI actions are pinned by commit or
  hash.
- The browser simulator (the website's hero, [`firmware/web/sim.js`](firmware/web/sim.js)) is a demo. Don't type a real seed into
  it.

## Checking a release before flashing

Each `v*` tag gets a GitHub release built by
[`release.yml`](.github/workflows/release.yml), with `firmware.uf2`,
`SHA256SUMS` and a build provenance attestation (from v0.2.0 on; v0.1.0 has
none, so check it against its `SHA256SUMS` or rebuild it):

```bash
gh attestation verify firmware.uf2 --repo getAlby/goldfish --cert-identity-regex "^https://github\.com/getAlby/goldfish/\.github/workflows/release\.yml@refs/tags/v"
```

It passes only for a file that `release.yml` built from a `v*` tag, so it
works unchanged for every release. It doesn't say which release: to be sure
you have the one you meant, compare the file's hash with that release's
`SHA256SUMS` too, or add `--source-ref refs/tags/` and its tag (e.g.
`--source-ref refs/tags/v0.5.2`), which fails for any other release.

The build is reproducible: building the tag in the pinned Docker image
[`firmware/Dockerfile`](firmware/Dockerfile), which the release is built in
too, gives the same hash ([`REPRODUCIBLE.md`](REPRODUCIBLE.md)
has the steps). A plain `pio run` matches only on Linux x86_64. The web flasher shows a hash
too, but the page and the file come from the same place, so check against the
release.
