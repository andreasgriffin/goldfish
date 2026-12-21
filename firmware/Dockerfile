# The reproducible board build: release.yml builds every release in this image,
# and anyone can rebuild a release with it and compare the hash (REPRODUCIBLE.md).
# Build it from the repository's root, at the commit to build:
#   docker build --platform linux/amd64 -t goldfish-build -f firmware/Dockerfile .
# Every input of the build is pinned: the base image by digest, PlatformIO and
# its Python packages by hash
# (.github/requirements/platformio.txt), the toolchain and LVGL by
# toolchain.sha256, the platform and libwally by commit (platformio.ini).
# linux/amd64 only: toolchain.sha256 pins the x86_64 Linux toolchain, and other
# toolchain builds give another file. On ARM, Docker runs it emulated.

# python:3.15.3-slim-trixie
FROM python:3.15.3-slim-trixie@sha256:b70a7fb3e60ceaf202ec9643be7d05cfddd334840ec58c54cda64242d743e41d

# git, for version.py and the clone of the checkout. Not pinned: it only reads
# the tag, and nothing of it ends up in the firmware.
RUN apt-get update \
 && apt-get install -y --no-install-recommends git \
 && rm -rf /var/lib/apt/lists/* \
 # The checkout mounted at /src belongs to another user: let git read it.
 && git config --system --add safe.directory '*' \
 && git config --system init.defaultBranch master

COPY .github/requirements/platformio.txt /opt/goldfish/platformio.txt
RUN python3 -m venv /opt/pio \
 && /opt/pio/bin/pip install --no-cache-dir --require-hashes -r /opt/goldfish/platformio.txt
ENV PATH=/opt/pio/bin:$PATH \
    PLATFORMIO_SETTING_ENABLE_TELEMETRY=no \
    PLATFORMIO_SETTING_CHECK_PLATFORMIO_INTERVAL=0

COPY firmware/reproducible.py firmware/toolchain.sha256 /opt/goldfish/
RUN python3 /opt/goldfish/reproducible.py fetch /opt/goldfish/toolchain.sha256

ENTRYPOINT ["python3", "/opt/goldfish/reproducible.py", "build"]
