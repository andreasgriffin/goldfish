"""haller/weights.py: hash checks of the download, conversion to the board format."""
import hashlib

import pytest

import weights


def sums_for(blob):
    return f"{hashlib.sha256(blob).hexdigest()}  haller-2.bin\n".encode()


def test_unpinned_sums_rejected():
    blob = b"not the weights"
    with pytest.raises(weights.WeightsError, match="SHA256SUMS has hash"):
        weights.check_source(sums_for(blob), blob)


def test_blob_against_sums(monkeypatch):
    sums = b"00" * 32 + b"  haller-2.bin\n"
    monkeypatch.setattr(weights, "SUMS_SHA256", hashlib.sha256(sums).hexdigest())
    with pytest.raises(weights.WeightsError, match="SHA256SUMS says"):
        weights.check_source(sums, b"tampered")
    with pytest.raises(weights.WeightsError, match="not listed"):
        weights.expected_from_sums(sums, "other.bin")


def test_conversion(weights_dir):
    board = (weights_dir / "haller-2-board.bin").read_bytes()
    assert hashlib.sha256(board).hexdigest() == weights.BOARD_SHA256
    assert len(board) == 2445584 and board[:4] == b"HWB1"
    int8 = (weights_dir / "haller-2-int8.bin").read_bytes()
    assert hashlib.sha256(int8).hexdigest() == weights.INT8_SHA256
