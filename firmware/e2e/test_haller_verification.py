"""Regression tests for Haller review fingerprint verification state.

Uses mocked Haller results and synthetic BIP39 test vectors only.
"""
import shutil
import subprocess

import pytest

import device
from device import Device, FIRMWARE
from flows import type_words

HALLER_BUILD_BINARY = FIRMWARE / ".pio/build/sim_haller/program"
HALLER_BINARY = FIRMWARE / ".pio/haller-sim/program"

# haller_status and haller_line values from lib/haller/native/haller.h
HALLER_NOT_FOUND = 0
HALLER_HIGH = 3
HALLER_VERIFIED = 4

HALLER_LINE_ABSENT = 0
HALLER_LINE_MATCH = 2
HALLER_LINE_MISMATCH = 3

# Public BIP39 test vector #1: "abandon" x11 + "about" (valid checksum, synthetic only)
SEED12_INDICES = [0] * 11 + [3]
# Public BIP39 test vector (all-zero 256-bit entropy): "abandon" x23 + "art" (index 102)
SEED24_INDICES = [0] * 23 + [102]
SYNTH_FP = "12345678"
SYNTH_MISMATCH_FP = "deadbeef"


@pytest.fixture(scope="module", autouse=True)
def haller_simulator():
    subprocess.run(["pio", "run", "-e", "sim_haller", "-s"], cwd=FIRMWARE, check=True)
    assert HALLER_BUILD_BINARY.exists()
    HALLER_BINARY.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(HALLER_BUILD_BINARY, HALLER_BINARY)
    subprocess.run(["pio", "run", "-e", "sim", "-s"], cwd=FIRMWARE, check=True)
    assert HALLER_BINARY.exists() and device.BINARY.exists()


@pytest.fixture
def hdev(tmp_path, monkeypatch):
    monkeypatch.setattr(device, "BINARY", HALLER_BINARY)
    d = Device(tmp_path)
    yield d
    d.close()


def _mock(d, status, fp, fp_text, checksum_valid, entries):
    parts = [f"{eng}:{raw}:{doubt}" for eng, raw, doubt in entries]
    cmd = f"haller_mock {status} {fp} {fp_text or '-'} {1 if checksum_valid else 0} {len(entries)}"
    if parts:
        cmd += " " + " ".join(parts)
    d.cmd(cmd)


def _state(d):
    line = d.cmd("haller_state")[0]
    out = {}
    for item in line.split():
        k, v = item.split("=", 1)
        out[k] = v if k in ("fp_text", "doubtful") else int(v)
    return out


def test_verified_identical_list_shows_badge(hdev):
    entries = [(idx, idx, 0) for idx in SEED12_INDICES]
    _mock(hdev, HALLER_VERIFIED, HALLER_LINE_MATCH, SYNTH_FP, True, entries)

    assert hdev.screen == "PAGE_REVIEW"
    text = hdev.text()
    assert f"Verified: fingerprint {SYNTH_FP}" in text, text
    assert "All 12 read" in text, text
    assert "checksum valid" in text.lower(), text
    assert "valid seed" not in text.lower(), text
    pill = next(w for w in hdev.widgets() if w.kind == "label" and "checksum valid" in w.text.lower())
    assert pill.x2 - pill.x1 + 1 <= 208, pill

    st = _state(hdev)
    assert st == {
        "active": 1,
        "verified": 1,
        "status": HALLER_VERIFIED,
        "fp": HALLER_LINE_MATCH,
        "count": 12,
        "vcount": 12,
        "doubtful": "00000000",
        "fp_text": SYNTH_FP,
    }


def test_verified_engine_differs_from_raw_suppresses_badge_and_keeps_raw(hdev):
    entries = [(idx, idx, 0) for idx in SEED12_INDICES]
    # Engine selected "abandon" (0), raw top-1 OCR candidate is "ability" (1),
    # and the engine did not flag doubtful. UI must keep "ability", mark it
    # doubtful, and suppress the verified badge.
    entries[0] = (0, 1, 0)
    _mock(hdev, HALLER_VERIFIED, HALLER_LINE_MATCH, SYNTH_FP, True, entries)

    assert hdev.screen == "PAGE_REVIEW"
    text = hdev.text()
    assert "ability" in text, text
    assert "Verified:" not in text, text
    assert SYNTH_FP not in text, text
    assert "Not verified: check each word" in text, text

    st = _state(hdev)
    assert st["verified"] == 0, st
    assert int(st["doubtful"], 16) & 1 == 1, st

    # Doubtful-word detail warning is preserved on manual inspection.
    hdev.tap("ability")
    hdev.wait_for(lambda: hdev.screen == "PAGE_WORD", what="word 1 to open")
    assert "Not sure of this one: compare it" in hdev.text(), hdev.text()


def test_verified_engine_missing_raw_word_suppresses_badge(hdev):
    entries = [(idx, idx, 0) for idx in SEED12_INDICES]
    entries[2] = (0, -1, 0)
    _mock(hdev, HALLER_VERIFIED, HALLER_LINE_MATCH, SYNTH_FP, True, entries)

    assert hdev.screen == "PAGE_REVIEW"
    text = hdev.text()
    assert "?" in text.splitlines(), text
    assert "Verified:" not in text, text
    assert SYNTH_FP not in text, text
    assert "Not verified: check each word" in text, text

    st = _state(hdev)
    assert st["verified"] == 0, st
    assert int(st["doubtful"], 16) & (1 << 2), st


def test_verified_engine_invalid_word_index_suppresses_badge(hdev):
    entries = [(idx, idx, 0) for idx in SEED12_INDICES]
    entries[0] = (0xFFFF, 0, 0)
    _mock(hdev, HALLER_VERIFIED, HALLER_LINE_MATCH, SYNTH_FP, True, entries)

    assert hdev.screen == "PAGE_REVIEW"
    text = hdev.text()
    assert "Verified:" not in text, text
    assert SYNTH_FP not in text, text
    assert "Not verified: check each word" in text, text

    st = _state(hdev)
    assert st["verified"] == 0 and st["vcount"] == 0, st


def test_verified_24_words_requires_exact_ordered_match(hdev):
    entries = [(idx, idx, 0) for idx in SEED24_INDICES]
    _mock(hdev, HALLER_VERIFIED, HALLER_LINE_MATCH, SYNTH_FP, True, entries)
    assert f"Verified: fingerprint {SYNTH_FP}" in hdev.text()
    pill = next(w for w in hdev.widgets() if w.kind == "label" and "checksum valid" in w.text.lower())
    assert pill.x2 - pill.x1 + 1 <= 208, pill
    assert _state(hdev)["verified"] == 1

    # Reorder the last word into position 0 (same multiset, different order).
    reordered = [(SEED24_INDICES[k], SEED24_INDICES[(k - 1) % 24], 0) for k in range(24)]
    _mock(hdev, HALLER_VERIFIED, HALLER_LINE_MATCH, SYNTH_FP, True, reordered)
    text = hdev.text()
    assert "Verified:" not in text, text
    assert SYNTH_FP not in text, text
    assert _state(hdev)["verified"] == 0


def test_manual_edit_remove_and_insert_suppress_badge(hdev):
    entries = [(idx, idx, 0) for idx in SEED12_INDICES]
    _mock(hdev, HALLER_VERIFIED, HALLER_LINE_MATCH, SYNTH_FP, True, entries)
    assert f"Verified: fingerprint {SYNTH_FP}" in hdev.text()

    # Replace word 1.
    hdev.tap("abandon")
    hdev.wait_for(lambda: hdev.screen == "PAGE_WORD", what="word 1 to open")
    hdev.tap("Change")
    type_words(hdev, "ability")
    hdev.wait_for(lambda: hdev.screen == "PAGE_REVIEW", what="review to return after edit")
    text = hdev.text()
    assert "Verified:" not in text, text
    assert SYNTH_FP not in text, text
    assert "Not verified: check each word" in text, text
    assert _state(hdev)["verified"] == 0

    # Remove a word (length 11 != 12).
    _mock(hdev, HALLER_VERIFIED, HALLER_LINE_MATCH, SYNTH_FP, True, entries)
    assert _state(hdev)["verified"] == 1
    hdev.tap("abandon")
    hdev.wait_for(lambda: hdev.screen == "PAGE_WORD", what="word 1 to open")
    hdev.tap_icon("TRASH")
    hdev.wait_for(lambda: hdev.screen == "PAGE_REVIEW", what="review to return after delete")
    text = hdev.text()
    assert "Verified:" not in text, text
    assert SYNTH_FP not in text, text
    assert _state(hdev)["verified"] == 0

    # Insert an extra word (length 13 != 12).
    _mock(hdev, HALLER_VERIFIED, HALLER_LINE_MATCH, SYNTH_FP, True, entries)
    assert _state(hdev)["verified"] == 1
    hdev.tap("abandon")
    hdev.wait_for(lambda: hdev.screen == "PAGE_WORD", what="word 1 to open")
    hdev.tap("Add a word before this")
    type_words(hdev, "abandon")
    hdev.wait_for(lambda: hdev.screen == "PAGE_REVIEW", what="review to return after insert")
    text = hdev.text()
    assert "Verified:" not in text, text
    assert SYNTH_FP not in text, text
    assert _state(hdev)["verified"] == 0


def test_checksum_valid_unverified_uses_checksum_only_wording(hdev):
    entries = [(idx, idx, 0) for idx in SEED12_INDICES]
    _mock(hdev, HALLER_HIGH, HALLER_LINE_ABSENT, "-", True, entries)

    assert hdev.screen == "PAGE_REVIEW"
    text = hdev.text()
    assert "All 12 read" in text, text
    assert "checksum valid" in text.lower(), text
    assert "valid seed" not in text.lower(), text
    assert "Verified:" not in text, text
    assert "Not verified: check each word" in text, text
    st = _state(hdev)
    assert st["verified"] == 0 and st["vcount"] == 0, st

    # Fingerprint mismatch with valid checksum also shows no verified badge.
    _mock(hdev, HALLER_HIGH, HALLER_LINE_MISMATCH, SYNTH_MISMATCH_FP, True, entries)
    text = hdev.text()
    assert "checksum valid" in text.lower(), text
    assert "valid seed" not in text.lower(), text
    assert "Verified:" not in text, text
    assert "Fingerprint doesn't match: check each word" in text, text
    assert _state(hdev)["verified"] == 0


def test_new_scan_and_flow_reset_clear_verification_state(hdev):
    verified_entries = [(idx, idx, 0) for idx in SEED12_INDICES]
    unverified_entries = [(idx, idx, 0) for idx in SEED12_INDICES]

    # 1. Explicit flow reset clears prior verification state.
    _mock(hdev, HALLER_VERIFIED, HALLER_LINE_MATCH, SYNTH_FP, True, verified_entries)
    assert _state(hdev)["verified"] == 1
    hdev.cmd("haller_reset")
    assert _state(hdev) == {
        "active": 0,
        "verified": 0,
        "status": HALLER_NOT_FOUND,
        "fp": HALLER_LINE_ABSENT,
        "count": 0,
        "vcount": 0,
        "doubtful": "00000000",
        "fp_text": "-",
    }

    _mock(hdev, HALLER_HIGH, HALLER_LINE_ABSENT, "-", True, unverified_entries)
    text = hdev.text()
    assert "Verified:" not in text, text
    assert SYNTH_FP not in text, text
    assert _state(hdev)["verified"] == 0 and _state(hdev)["vcount"] == 0

    # 2. Back-to-back unverified scan without explicit reset clears prior state.
    _mock(hdev, HALLER_VERIFIED, HALLER_LINE_MATCH, SYNTH_FP, True, verified_entries)
    assert _state(hdev)["verified"] == 1
    _mock(hdev, HALLER_HIGH, HALLER_LINE_ABSENT, "-", True, unverified_entries)
    text = hdev.text()
    assert "Verified:" not in text, text
    assert SYNTH_FP not in text, text
    assert _state(hdev)["verified"] == 0 and _state(hdev)["vcount"] == 0
    assert _state(hdev)["fp_text"] == "-"

    # 3. Failed scan after verified scan clears prior verification state.
    _mock(hdev, HALLER_VERIFIED, HALLER_LINE_MATCH, SYNTH_FP, True, verified_entries)
    assert _state(hdev)["verified"] == 1
    _mock(hdev, HALLER_NOT_FOUND, HALLER_LINE_ABSENT, "-", False, [])
    assert hdev.screen == "PAGE_FOUND"
    assert _state(hdev) == {
        "active": 1,
        "verified": 0,
        "status": HALLER_NOT_FOUND,
        "fp": HALLER_LINE_ABSENT,
        "count": 0,
        "vcount": 0,
        "doubtful": "00000000",
        "fp_text": "-",
    }
