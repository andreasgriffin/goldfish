# Check a release by building it yourself

Each [Goldfish release](https://github.com/getAlby/goldfish/releases) has
`firmware.uf2` and its `SHA256SUMS`. Building the release's tag in the image
[`firmware/Dockerfile`](firmware/Dockerfile) makes gives a byte-identical
`firmware.uf2`. The release itself is built in that image by [`release.yml`](.github/workflows/release.yml).

So far this has been tried on Linux x86_64. On a Mac with Apple Silicon Docker
runs the same x86_64 image emulated, and on Windows in WSL2 or Docker Desktop,
so they should give the same file too: if yours doesn't, please
[open an issue](#if-the-hash-doesnt-match).

## What this checks

That the release's `firmware.uf2` was built from the public source at that tag,
with nothing added. It's the same file the [flasher](https://goldfish.getalby.com/flasher/)
and Dove's firmware update install, and Goldfish checks no signature, so the
file you build is one you can flash yourself.

`gh attestation verify` (in [`SECURITY.md`](SECURITY.md)) checks something else:
that the file came from the release workflow, run on a release tag. Rebuilding checks
what that workflow did with the source, without trusting GitHub's runner.

## What you need

- [Docker](https://docs.docker.com/get-docker/) (Docker Desktop, or Docker
  Engine on Linux) and git
- About 3 GB of disk space and an internet connection: the build downloads the
  toolchain, the board's Arduino core and its libraries
- About 15 minutes on a fast computer and connection, longer on a Mac with
  Apple Silicon, where the image runs emulated

## Steps

On Linux, macOS, or Windows in WSL2 (recommended on Windows):

```bash
git clone https://github.com/getAlby/goldfish && cd goldfish
git checkout vX.Y.Z
docker build --platform linux/amd64 -t goldfish-build -f firmware/Dockerfile .
docker run --rm --platform linux/amd64 -v "$PWD:/src:ro" goldfish-build vX.Y.Z
```

Put the release you're checking in place of `vX.Y.Z`. It ends with the commit,
the version the firmware shows (the tag) and the SHA-256 of `firmware.uf2`.
Releases before the `Dockerfile` was added (v0.5.2 and earlier) can't be
checked this way.

In PowerShell with Docker Desktop, the same commands work with `${PWD}` in
place of `$PWD`.

The container doesn't build your checkout's files: it clones the checkout into
itself and builds the commit you checked out. So the checkout's line endings
(`core.autocrlf` on Windows), its owner and any uncommitted change can't reach
the build. Mount a plain `git clone`, not a `git worktree` (its `.git` points
outside the mount). To keep the file, also mount a folder at `/out`:
`-v "$PWD/out:/out"` puts `firmware.uf2` and `SHA256SUMS` there.

## Compare

Compare the printed SHA-256 with the `SHA256SUMS` of the
[GitHub release](https://github.com/getAlby/goldfish/releases), not only with
the hash the flasher shows: the flasher's page and its file come from the same
place.

## If the hash doesn't match

Check that:

- `Commit:` is the tag's commit on GitHub (`git checkout` the tag before
  `docker build`)
- you ran both commands with `--platform linux/amd64`

Then [open an issue](https://github.com/getAlby/goldfish/issues/new) with both
hashes, the tag, your computer and system, and the build's output.

## What's pinned

| Input | Pinned by | Where |
|---|---|---|
| Base image (Debian, Python 3.12) | digest | [`firmware/Dockerfile`](firmware/Dockerfile) |
| PlatformIO and its Python packages | version and hash | [`.github/requirements/platformio.txt`](.github/requirements/platformio.txt) |
| Toolchain (GCC, pioasm, picotool), LVGL | SHA-256 of the archive | [`firmware/toolchain.sha256`](firmware/toolchain.sha256) |
| Raspberry Pi platform, which pins the Arduino core | commit | [`firmware/platformio.ini`](firmware/platformio.ini) |
| libwally-core | commit | [`firmware/platformio.ini`](firmware/platformio.ini) |

The build refuses a package PlatformIO fetched by URL that isn't in
`toolchain.sha256`. No copies of these inputs are kept: if one of their
download addresses goes away (GitHub releases, the platform's repository,
LVGL's archive, PyPI), an old tag can't be rebuilt until it's found elsewhere.

## Without Docker

`pio run` gives the same file on Linux x86_64 only, with the PlatformIO the
build pins, installed in its own Python environment (not your distribution's
package: `apt install platformio` is too old to run):

```bash
git checkout vX.Y.Z
python3 -m venv ~/pio && ~/pio/bin/pip install --require-hashes -r .github/requirements/platformio.txt
cd firmware && ~/pio/bin/pio run && sha256sum .pio/build/rp2350_touch_lcd_2/firmware.uf2
```

Build on a clean checkout: an uncommitted change adds `+` to the version and so
changes the file. This skips the hash check of the toolchain and LVGL.

On Windows and macOS, `pio run` gives another file: PlatformIO downloads those
systems' own builds of the compiler, which nothing pins or checks, and on
Windows the path of your home folder ends up in the firmware. Use Docker there.
