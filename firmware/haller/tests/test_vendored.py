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

def test_bare_memo_entry_is_reused_by_crop_hash(tmp_path):
    native = FIRMWARE / "lib/haller/native"
    source = tmp_path / "memo_lookup.c"
    binary = tmp_path / "memo_lookup"
    source.write_text(
        r"""
#include <assert.h>
#include <stdint.h>
#include "hw_read.c"

static const uint8_t crop[] = {1, 2, 3, 4};
static const uint8_t other[] = {1, 2, 3, 5};
static hw_line_memo entry;
static hw_ctx ctx;

int main(void) {
    entry.hash = hw_crop_hash(crop, 2, 2);
    entry.w = 2;
    entry.h = 2;
    entry.pixels = NULL; /* a bare entry still has reusable neural outputs */
    ctx.memo = &entry;
    ctx.memos = 1;
    assert(hw_memo_find(&ctx, crop, 2, 2, entry.hash) == &entry);
    assert(hw_memo_find(&ctx, other, 2, 2, hw_crop_hash(other, 2, 2)) == NULL);
    assert(hw_memo_find(&ctx, crop, 1, 4, entry.hash) == NULL);

    entry.pixels = crop; /* when a pixel copy exists, verify it too */
    entry.hash = hw_crop_hash(other, 2, 2); /* simulate a first-hash collision */
    assert(hw_memo_find(&ctx, other, 2, 2, entry.hash) == NULL);
    entry.hash = hw_crop_hash(crop, 2, 2);
    assert(hw_memo_find(&ctx, crop, 2, 2, entry.hash) == &entry);
    return 0;
}
"""
    )
    subprocess.run(
        [
            "cc", "-std=c99", "-ffunction-sections", "-fdata-sections",
            "-I", str(native), str(source), "-Wl,--gc-sections", "-o", str(binary),
        ],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
