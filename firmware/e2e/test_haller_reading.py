"""End-to-end checks for Haller's whole-page reader on the native simulator.

The regular simulator remains the small/legacy fallback used by the browser.
This target exercises the same Haller page path as the RP2350 boards, including
the 2x camera-band capture and restartable grayscale JPEG.
"""
import re
import shutil
import subprocess
import statistics

import pytest
from PIL import Image, ImageDraw

import device
from device import Device, FIRMWARE

HALLER_BUILD_BINARY = FIRMWARE / ".pio/build/sim_haller/program"
HALLER_BINARY = FIRMWARE / ".pio/haller-sim/program"
SAMPLES = FIRMWARE / "sim" / "samples"


@pytest.fixture(scope="module", autouse=True)
def haller_simulator():
    subprocess.run(["pio", "run", "-e", "sim_haller", "-s"], cwd=FIRMWARE, check=True)
    assert HALLER_BUILD_BINARY.exists()
    # PlatformIO may clean the other env's build output; keep the Haller
    # executable outside .pio/build, then restore the regular simulator.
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


def test_haller_reads_the_demo_page(hdev):
    # sim_haller uses the scalar model opener too: this would fail on
    # native as on RP2350 if unused legacy model packing were enabled.
    hdev.tap("Scan")
    hdev.show_page(SAMPLES / "handwritten_page_demo.png")
    hdev.wait_for(lambda: hdev.screen == "PAGE_REVIEW", ms=30000, what="Haller to read the demo page")
    text = hdev.text()
    assert "All 12 read" in text, text
    assert "Not verified: check each word" in text, text


def test_haller_reads_with_ui_scratch(tmp_path, monkeypatch, capfd):
    """The larger memo and row cache preserve recognition and JPEG, with repeatable timing reports."""
    monkeypatch.setattr(device, "BINARY", HALLER_BINARY)
    # Two samples per mode, interleaved to reduce order/warm-up bias.
    modes = (
        ("minimum", True, False),
        ("adaptive", False, False),
        ("baseline", False, True),
        ("baseline", False, True),
        ("adaptive", False, False),
        ("minimum", True, False),
    )
    reports = {name: [] for name in ("minimum", "adaptive", "baseline")}
    for mode, min_band, preview_memo in modes:
        env = {"SIM_HALLER_UI_SCRATCH": "1"}
        if min_band:
            env["SIM_HALLER_MIN_BAND"] = "1"
        if preview_memo:
            env["SIM_HALLER_PREVIEW_MEMO"] = "1"
        d = Device(tmp_path, env=env)
        try:
            d.tap("Scan")
            d.show_page(SAMPLES / "handwritten_page_demo.png")
            d.wait_for(lambda: d.screen == "PAGE_REVIEW", ms=30000,
                       what="Haller to read the demo page using UI scratch")
            text = d.text()
            assert "All 12 read" in text, text
            assert "Not verified: check each word" in text, text
        finally:
            d.close()
        log = capfd.readouterr().err
        result = re.search(r"result ([0-9a-f]+) read (\d+) memo (\d+)/(\d+).*parallel jobs (\d+) reader runs (\d+) columns (\d+)", log)
        cache = re.search(r"band (\d+) rows decoded (\d+); scratch UI", log)
        stages = re.search(r"reader stages load/find/closer/lines/numbers/order/words/reread/fingerprint/code "
                           r"(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)", log)
        profile = re.search(r"profile milliseconds find/layout (\d+) words (\d+) verify (\d+) JPEG (\d+)", log)
        assert result and cache and stages and profile, log
        assert "JPEG preserved 1" in log, log
        assert int(result.group(5)) > 0 and int(result.group(6)) > 0, log
        reports[mode].append({
            "hash": result.group(1),
            "read_ms": int(result.group(2)),
            "memo_used": int(result.group(3)),
            "memo_capacity": int(result.group(4)),
            "band_bytes": int(cache.group(1)),
            "rows_decoded": int(cache.group(2)),
            "reader_runs": int(result.group(6)),
            "reader_columns": int(result.group(7)),
            "stages": tuple(int(stages.group(i)) for i in range(1, 11)),
            "phases": tuple(int(profile.group(i)) for i in range(1, 5)),
        })

    all_reports = [r for mode in reports.values() for r in mode]
    assert len(all_reports) == 6
    assert len({r["hash"] for r in all_reports}) == 1, all_reports  # byte-identical recognition result

    minimum, adaptive, baseline = (reports[name] for name in ("minimum", "adaptive", "baseline"))
    assert all(r["band_bytes"] == 16 * 480 for r in minimum), minimum
    assert all(r["band_bytes"] > 16 * 480 for r in adaptive), adaptive
    assert all(r["band_bytes"] == b["band_bytes"] for r, b in zip(adaptive, baseline)), (adaptive, baseline)
    assert statistics.median(r["rows_decoded"] for r in adaptive) < statistics.median(
        r["rows_decoded"] for r in minimum
    )
    assert statistics.median(r["memo_capacity"] for r in adaptive) > statistics.median(
        r["memo_capacity"] for r in baseline
    )
    # This sample has no checksum-driven rereads; require no inference-work regression, not an impossible
    # strict reduction. Other pages must exercise the reread scheduler before a speedup can be claimed.
    assert max(r["reader_runs"] for r in adaptive) <= max(r["reader_runs"] for r in baseline), (adaptive, baseline)
    assert max(r["reader_columns"] for r in adaptive) <= max(r["reader_columns"] for r in baseline), (adaptive, baseline)

    with capfd.disabled():
        for name in ("minimum", "adaptive", "baseline"):
            values = reports[name]
            total = [r["read_ms"] for r in values]
            phases = [r["phases"] for r in values]
            print(f"{name}: read ms median/range {statistics.median(total):.0f}/"
                  f"{min(total)}-{max(total)}; memo capacity median "
                  f"{statistics.median(r['memo_capacity'] for r in values):.0f} bytes")
            print(f"{name}: phase ms medians find/words/verify/JPEG "
                  f"{tuple(int(statistics.median(p[i] for p in phases)) for i in range(4))}; "
                  f"reader runs/columns {tuple((r['reader_runs'], r['reader_columns']) for r in values)}")
            print(f"{name}: stage reader counts {tuple(r['stages'] for r in values)}")


def test_haller_rejects_repeated_strokes(hdev, tmp_path):
    page = Image.new("L", (1400, 1800), 225)
    draw = ImageDraw.Draw(page)
    for row in range(10):
        for col in range(5):
            x, y = 120 + col * 250, 160 + row * 150
            for k in range(3):
                draw.rectangle([x + k * 40, y, x + k * 40 + 18, y + 60], fill=40)
    path = tmp_path / "repeated-strokes.png"
    page.save(path)

    hdev.tap("Scan")
    hdev.show_page(path)
    hdev.wait_for(lambda: hdev.screen == "PAGE_FOUND", ms=30000,
                  what="Haller to reject the repeated strokes")
    text = hdev.text()
    assert "Not read" in text, text
    assert any(message in text for message in (
        "No seed found on the page", "Goldfish takes 12 or 24 words",
        "Some words are cut off", "The words are too small",
    )), text
    assert any(action in text for action in ("Retake", "Type words")), text


@pytest.mark.parametrize("ui_scratch", [False, True], ids=["heap", "ui-pool"])
def test_haller_memory_error_reports_stage_and_budget(tmp_path, monkeypatch, ui_scratch):
    monkeypatch.setattr(device, "BINARY", HALLER_BINARY)
    env = {"SIM_HALLER_SMALL_SEARCH": "1"}
    if ui_scratch:
        env["SIM_HALLER_UI_SCRATCH"] = "1"
    d = Device(tmp_path, env=env)
    try:
        d.tap("Scan")
        d.show_page(SAMPLES / "handwritten_page_demo.png")
        d.wait_for(lambda: d.screen == "PAGE_FOUND", ms=30000,
                   what="Haller to report its constrained search arena")
        text = d.text()
        assert "This page needs more memory" in text, text
        assert "Memory:" in text, text
        assert "Search " in text and "/1" in text, text
        assert "Type words" in text, text
    finally:
        d.close()
