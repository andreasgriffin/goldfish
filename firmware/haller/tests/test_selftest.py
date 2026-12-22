"""Self test of the int8 networks on the host: the hashes of expected.txt (also checked on a Cortex-M33 under QEMU by
selftest/run_qemu.sh), for the board weights and the int8 weights (portable kernels), in one job and split in two
jobs, and the same hashes as the engine's own self test."""
import subprocess
from pathlib import Path

import pytest

SELFTEST = Path(__file__).resolve().parent.parent / "selftest"
SIZES = [("224", "288"), ("384", "480")]


@pytest.fixture(scope="module")
def build(tmp_path_factory, weights_dir):
    out = tmp_path_factory.mktemp("build")
    subprocess.run(["make", "-s", "-C", str(SELFTEST), "host", "engine", f"OUT={out}"], check=True)
    return out


def hashes(cmd):
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, check=True)
    return [l for l in r.stdout.splitlines() if "hash" in l]


def expected():
    return (SELFTEST / "expected.txt").read_text().splitlines()


def test_board_weights_one_job_and_split(build, weights_dir):
    board = weights_dir / "haller-2-board.bin"
    for split in ([], ["split"]):
        got = [l for hw in SIZES for l in hashes([build / "selftest_host", board, *hw, *split])]
        assert got == expected()[:4]
    assert expected()[:4] == expected()[4:]


def test_int8_weights_same_bits(build, weights_dir):
    got = [l for hw in SIZES for l in hashes([build / "selftest_host", weights_dir / "haller-2-int8.bin", *hw])]
    assert got == expected()[:4]


def test_engine_selftest_same_hashes(build, weights_dir):
    for i, hw in enumerate(SIZES):
        lines = hashes([build / "hw8_selftest", weights_dir / "haller-2-board.bin", *hw])
        assert [l.split()[-1] for l in lines] == [l.split()[-1] for l in expected()[2 * i:2 * i + 2]]
