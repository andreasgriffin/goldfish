# Dove changelog

What changed in each Dove release. A release's section here becomes the top
of its GitHub release. `.github/workflows/companion-release.yml` refuses a
`dove-v*` tag without a `## <version>` section (`## 0.3.0` for `dove-v0.3.0`).

Each section is one sentence on what the release brings, then a list. The
release adds a link to every commit since the previous one, so the list stays
short.

Written once per release, not per PR: draft the section from
`git log <last tag>..HEAD -- companion/` and the site changelog
(`changelog/index.html`), keep only what a user would notice, and merge it in a
small release PR before pushing the tag.

## 0.3.1 · 15 December 2026

A fix for Dove not starting on macOS, and the right name for its command on
Linux.

- **Opening Dove on a Mac** works again: 0.3.0 looked for a library at launch
  that most Macs don't have, and quit.
- **Starting Dove from a terminal** on Linux: the command is now `dove`, and
  its icon is sharp at every size in launchers and docks.

## 0.3.0 · 11 December 2026

Private sync over Bitcoin's own network or your own node, coin picking, and
easier scanning, with first builds for macOS and Windows.

- **Finding your payments** is private by default: Dove asks Bitcoin's own
  network over its built-in Tor, so no server learns your addresses. You can
  also sync from your own Bitcoin Core node (a pruned one works), or from an
  Electrum or Esplora server.
- **Sending** lets you pick which coins to spend, or send all of them. It
  refuses a kind of address bitcoin doesn't use yet, since coins sent there
  could be lost.
- **Broadcast** shows each step, and offers other ways to send if it's still
  waiting after 30 seconds.
- **Scanning Goldfish's screen** works from further away and a little out of
  focus. Big signed transactions come back in fewer frames. The camera no
  longer goes black on some Linux laptops, and quitting a scan gives the webcam
  its own settings back.
- **Settings** are a list, each with its own page. Updating Goldfish goes over
  Tor in Private mode.
- **macOS and Windows** builds come with each release (the macOS one signed and
  notarized), but nobody has tried them on a real Mac or PC yet. On Linux the
  release is a `.deb`; there's no AppImage any more.

## 0.2.0 · 1 December 2026

The first release.

- A watch-only wallet for Goldfish, single-sig or multisig, with a first-use
  wizard. Linux only, not for real funds yet.
- **Multisig setup** has a backup step: print a sheet with every signer's key,
  the descriptor as QR codes Goldfish can read, and how to get your coins back,
  or save the descriptor as a file.
- **Sending**: transactions go out as QR codes and come back through your
  webcam, or by file or text for a cosigner with no camera, then out to Bitcoin
  peers over built-in Tor.
- **Your payments stay apart**: a fresh address for every payer, and a warning
  when you pay an address used before.
- **Update Goldfish** straight from Dove, checked against the release.
- Optional password to lock Dove's saved settings.
