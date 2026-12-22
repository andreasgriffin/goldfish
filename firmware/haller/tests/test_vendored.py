"""The vendored engine is the recorded copy: its git tree id is the one of lib/haller/SOURCE (haller/vendor.sh)."""
import subprocess
from pathlib import Path

import pytest

FIRMWARE = Path(__file__).resolve().parent.parent.parent


def git(*a):
    return subprocess.run(["git", "-C", str(FIRMWARE), *a], capture_output=True, text=True)


def test_tree_id_matches_source():
    if git("rev-parse", "HEAD").returncode:
        pytest.skip("not a git checkout")
    source = dict(l.split(" ", 1) for l in (FIRMWARE / "lib/haller/SOURCE").read_text().splitlines())
    assert git("rev-parse", "HEAD:firmware/lib/haller/native").stdout.strip() == source["tree"]
    # no local change of the vendored files in the working tree either
    assert git("status", "--porcelain", "--", "lib/haller/native").stdout == ""
