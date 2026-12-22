#!/usr/bin/env bash
# Bit-identity test on a Cortex-M33: builds build/selftest_m33.elf (make m33), runs it under QEMU (machine mps2-an505,
# semihosting) and compares its hash lines with expected.txt, the lines of the host build (tests/test_selftest.py).
#   haller/selftest/run_qemu.sh     QEMU=path/to/qemu-system-arm if not on the PATH; ELF=path to run a program built
#                                   elsewhere (make m33) instead of building it here
set -euo pipefail
cd "$(dirname "$0")"
[ -n "${ELF:-}" ] || make -s m33 >/dev/null
out=$("${QEMU:-qemu-system-arm}" -M mps2-an505 -nographic -monitor none -serial none \
      -semihosting-config enable=on,target=native -kernel "${ELF:-build/selftest_m33.elf}")
echo "$out"
if diff <(grep hash <<<"$out") expected.txt; then
    echo "QEMU Cortex-M33: same hashes as the host"
else
    echo "QEMU Cortex-M33: hashes differ from the host" >&2
    exit 1
fi
