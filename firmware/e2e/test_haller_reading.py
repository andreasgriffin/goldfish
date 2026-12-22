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
        ("minimum", True, False),
        ("adaptive", False, False),
        ("baseline", False, True),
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
    assert all(r["read_ms"] > 0 for r in all_reports), all_reports
    assert len({r["hash"] for r in all_reports}) == 1, all_reports  # byte-identical recognition result

    minimum, adaptive, baseline = (reports[name] for name in ("minimum", "adaptive", "baseline"))
    assert all(r["band_bytes"] == 16 * 480 for r in minimum), minimum
    assert all(r["band_bytes"] == 32 * 480 for r in adaptive), adaptive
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
                  f"{min(total)}-{max(total)}; memo capacity/used medians "
                  f"{statistics.median(r['memo_capacity'] for r in values):.0f}/"
                  f"{statistics.median(r['memo_used'] for r in values):.0f} bytes")
            print(f"{name}: phase ms medians find/words/verify/JPEG "
                  f"{tuple(int(statistics.median(p[i] for p in phases)) for i in range(4))}; "
                  f"reader runs/columns {tuple((r['reader_runs'], r['reader_columns']) for r in values)}")
            print(f"{name}: row band/decoded medians "
                  f"{statistics.median(r['band_bytes'] for r in values):.0f}/"
                  f"{statistics.median(r['rows_decoded'] for r in values):.0f} bytes/rows")
            print(f"{name}: stage reader counts {tuple(r['stages'] for r in values)}")


def test_haller_row_band_sweep_on_demo_page(tmp_path, monkeypatch, capfd):
    """Sweep fixed JPEG row-cache sizes with interleaved repeats and identical recognition."""
    monkeypatch.setattr(device, "BINARY", HALLER_BINARY)
    order = (16, 32, 48, 64, 80, 96, 96, 80, 64, 48, 32, 16)
    reports = {rows: [] for rows in (16, 32, 48, 64, 80, 96)}
    for rows in order:
        env = {
            "SIM_HALLER_UI_SCRATCH": "1",
            "SIM_HALLER_BAND_ROWS": str(rows),
        }
        d = Device(tmp_path, env=env)
        try:
            d.tap("Scan")
            d.show_page(SAMPLES / "handwritten_page_demo.png")
            d.wait_for(lambda: d.screen == "PAGE_REVIEW", ms=30000,
                       what=f"Haller to read demo page with {rows}-row JPEG cache")
            page_text = d.text()
            assert "All 12 read" in page_text, page_text
            assert "Not verified: check each word" in page_text, page_text
        finally:
            d.close()
        log = capfd.readouterr().err
        result = re.search(r"result ([0-9a-f]+) read (\d+) memo (\d+)/(\d+).*parallel jobs (\d+) reader runs (\d+) columns (\d+)", log)
        cache = re.search(r"band (\d+) rows decoded (\d+); scratch UI", log)
        picture = re.search(r"picture jpeg (\d+)x(\d+) jpeg", log)
        profile = re.search(r"profile milliseconds find/layout (\d+) words (\d+) verify (\d+) JPEG (\d+)", log)
        assert result and cache and picture and profile, log
        assert "JPEG preserved 1" in log, log
        width = int(picture.group(1))
        report = {
            "hash": result.group(1),
            "read_ms": int(result.group(2)),
            "memo_used": int(result.group(3)),
            "memo_capacity": int(result.group(4)),
            "band_bytes": int(cache.group(1)),
            "rows_decoded": int(cache.group(2)),
            "reader_runs": int(result.group(6)),
            "reader_columns": int(result.group(7)),
            "phases": tuple(int(profile.group(i)) for i in range(1, 5)),
        }
        assert report["band_bytes"] == rows * width, (rows, report, log)
        assert report["reader_runs"] > 0 and report["reader_columns"] > 0, (rows, report, log)
        reports[rows].append(report)

    all_reports = [r for samples in reports.values() for r in samples]
    assert len(all_reports) == 12
    assert len({r["hash"] for r in all_reports}) == 1, all_reports
    assert len({(r["reader_runs"], r["reader_columns"]) for r in all_reports}) == 1, all_reports
    assert statistics.median(r["rows_decoded"] for r in reports[96]) < statistics.median(
        r["rows_decoded"] for r in reports[16]
    ), reports
    with capfd.disabled():
        for rows, samples in reports.items():
            times = [r["read_ms"] for r in samples]
            print(f"row cache {rows}: read ms median/range {statistics.median(times):.0f}/"
                  f"{min(times)}-{max(times)}; decoded rows median "
                  f"{statistics.median(r['rows_decoded'] for r in samples):.0f}; "
                  f"band {samples[0]['band_bytes']} bytes; "
                  f"memo used/capacity {statistics.median(r['memo_used'] for r in samples):.0f}/"
                  f"{statistics.median(r['memo_capacity'] for r in samples):.0f} bytes")

def test_haller_memo_and_rereads_on_handwritten_24word_page(tmp_path, monkeypatch, capfd):
    """Exercise memo behavior on the larger, handwritten 24-word sample."""
    monkeypatch.setattr(device, "BINARY", HALLER_BINARY)
    reports = {}
    for mode, preview_memo in (("adaptive", False), ("baseline", True)):
        env = {"SIM_HALLER_UI_SCRATCH": "1"}
        if preview_memo:
            env["SIM_HALLER_PREVIEW_MEMO"] = "1"
        d = Device(tmp_path, env=env)
        try:
            d.tap("Scan")
            d.show_page(SAMPLES / "handwritten_page.png")
            d.wait_for(lambda: d.screen == "PAGE_REVIEW", ms=60000,
                       what=f"Haller to read handwritten_page.png with {mode} memo")
            assert d.text(), "Haller reached review without rendering recognized words"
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
        reports[mode] = {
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
        }
    adaptive, baseline = reports["adaptive"], reports["baseline"]
    assert adaptive["hash"] == baseline["hash"], reports
    assert adaptive["reader_runs"] <= baseline["reader_runs"], reports
    assert adaptive["reader_columns"] <= baseline["reader_columns"], reports
    with capfd.disabled():
        for mode, report in reports.items():
            print(f"24-word {mode}: read {report['read_ms']} ms; memo "
                  f"{report['memo_used']}/{report['memo_capacity']} bytes; "
                  f"reader {report['reader_runs']} runs/{report['reader_columns']} columns; "
                  f"rereads {report['stages'][7]}; stages {report['stages']}")

def test_haller_row_band_comparison_on_handwritten_24word_page(tmp_path, monkeypatch, capfd):
    """Check whether 32 JPEG rows retain the 96-row speedup on the reread-heavy page."""
    monkeypatch.setattr(device, "BINARY", HALLER_BINARY)
    order = (16, 32, 96, 96, 32, 16)
    reports = {rows: [] for rows in (16, 32, 96)}
    for rows in order:
        env = {
            "SIM_HALLER_UI_SCRATCH": "1",
            "SIM_HALLER_BAND_ROWS": str(rows),
        }
        d = Device(tmp_path, env=env)
        try:
            d.tap("Scan")
            d.show_page(SAMPLES / "handwritten_page.png")
            d.wait_for(lambda: d.screen == "PAGE_REVIEW", ms=60000,
                       what=f"Haller to read 24-word page with {rows}-row JPEG cache")
            assert d.text(), "Haller reached review without rendering recognized words"
        finally:
            d.close()
        log = capfd.readouterr().err
        result = re.search(r"result ([0-9a-f]+) read (\d+) memo (\d+)/(\d+).*parallel jobs (\d+) reader runs (\d+) columns (\d+)", log)
        cache = re.search(r"band (\d+) rows decoded (\d+); scratch UI", log)
        picture = re.search(r"picture jpeg (\d+)x(\d+) jpeg", log)
        stages = re.search(r"reader stages load/find/closer/lines/numbers/order/words/reread/fingerprint/code "
                           r"(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)", log)
        assert result and cache and picture and stages, log
        assert "JPEG preserved 1" in log, log
        width = int(picture.group(1))
        report = {
            "hash": result.group(1),
            "read_ms": int(result.group(2)),
            "band_bytes": int(cache.group(1)),
            "rows_decoded": int(cache.group(2)),
            "reader_runs": int(result.group(6)),
            "reader_columns": int(result.group(7)),
            "rereads": int(stages.group(8)),
        }
        assert report["band_bytes"] == rows * width, (rows, report, log)
        assert report["rereads"] == 16, (rows, report, log)
        reports[rows].append(report)

    all_reports = [r for samples in reports.values() for r in samples]
    assert len({r["hash"] for r in all_reports}) == 1, all_reports
    assert len({(r["reader_runs"], r["reader_columns"], r["rereads"]) for r in all_reports}) == 1, all_reports
    assert statistics.median(r["rows_decoded"] for r in reports[32]) < statistics.median(
        r["rows_decoded"] for r in reports[16]
    ), reports
    with capfd.disabled():
        for rows, samples in reports.items():
            times = [r["read_ms"] for r in samples]
            print(f"24-word row cache {rows}: read ms median/range {statistics.median(times):.0f}/"
                  f"{min(times)}-{max(times)}; decoded rows median "
                  f"{statistics.median(r['rows_decoded'] for r in samples):.0f}; "
                  f"band {samples[0]['band_bytes']} bytes")

def test_haller_reread_budget_sweep_on_handwritten_24word_page(tmp_path, monkeypatch, capfd):
    """Compare reread budgets with the production default of eight per layout."""
    monkeypatch.setattr(device, "BINARY", HALLER_BINARY)
    reports = {}
    for budget in (0, 4, 8, 12, 16):
        env = {
            "SIM_HALLER_UI_SCRATCH": "1",
            "SIM_HALLER_MAX_REREADS": str(budget),
        }
        d = Device(tmp_path, env=env)
        try:
            d.tap("Scan")
            d.show_page(SAMPLES / "handwritten_page.png")
            d.wait_for(lambda: d.screen == "PAGE_REVIEW", ms=60000,
                       what=f"Haller to read handwritten page with reread budget {budget}")
            assert d.text(), "Haller reached review without rendering recognized words"
        finally:
            d.close()
        log = capfd.readouterr().err
        result = re.search(r"result ([0-9a-f]+) read (\d+) memo (\d+)/(\d+).*parallel jobs (\d+) reader runs (\d+) columns (\d+)", log)
        stages = re.search(r"reader stages load/find/closer/lines/numbers/order/words/reread/fingerprint/code "
                           r"(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)", log)
        assert result and stages, log
        reports[budget] = {
            "hash": result.group(1),
            "read_ms": int(result.group(2)),
            "reader_runs": int(result.group(6)),
            "reader_columns": int(result.group(7)),
            "rereads": int(stages.group(8)),
        }
        assert reports[budget]["reader_runs"] == 27 + reports[budget]["rereads"], (budget, reports[budget], log)
        if budget == 0:
            assert reports[budget]["rereads"] == 0, (budget, reports[budget], log)
    default_hash = reports[8]["hash"]
    with capfd.disabled():
        for budget, report in reports.items():
            print(f"reread budget {budget}: {report['rereads']} actual rereads, "
                  f"{report['reader_runs']} reader runs/{report['reader_columns']} columns, "
                  f"{report['read_ms']} ms; hash {report['hash']}; "
                  f"same result as production budget 8: {report['hash'] == default_hash}")

def test_haller_memo_and_rereads_on_grainy_card(tmp_path, monkeypatch, capfd):
    """Check memo and reread behavior on the lower-quality board-card sample."""
    monkeypatch.setattr(device, "BINARY", HALLER_BINARY)
    reports = {}
    for mode, preview_memo in (("adaptive", False), ("baseline", True)):
        env = {"SIM_HALLER_UI_SCRATCH": "1"}
        if preview_memo:
            env["SIM_HALLER_PREVIEW_MEMO"] = "1"
        d = Device(tmp_path, env=env)
        try:
            d.tap("Scan")
            d.show_page(SAMPLES / "board_grainy_card.png")
            d.wait_for(lambda: d.screen == "PAGE_REVIEW", ms=60000,
                       what=f"Haller to read board_grainy_card.png with {mode} memo")
            assert d.text(), "Haller reached review without rendering recognized words"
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
        reports[mode] = {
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
        }
    adaptive, baseline = reports["adaptive"], reports["baseline"]
    assert adaptive["hash"] == baseline["hash"], reports
    assert adaptive["reader_runs"] <= baseline["reader_runs"], reports
    assert adaptive["reader_columns"] <= baseline["reader_columns"], reports
    with capfd.disabled():
        for mode, report in reports.items():
            print(f"grainy-card {mode}: read {report['read_ms']} ms; memo "
                  f"{report['memo_used']}/{report['memo_capacity']} bytes; "
                  f"reader {report['reader_runs']} runs/{report['reader_columns']} columns; "
                  f"rereads {report['stages'][7]}; stages {report['stages']}")

def test_haller_reread_budget_sweep_on_grainy_card(tmp_path, monkeypatch, capfd):
    """Check whether the grainy card needs the full production reread budget."""
    monkeypatch.setattr(device, "BINARY", HALLER_BINARY)
    reports = {}
    for budget in (0, 4, 8):
        env = {
            "SIM_HALLER_UI_SCRATCH": "1",
            "SIM_HALLER_MAX_REREADS": str(budget),
        }
        d = Device(tmp_path, env=env)
        try:
            d.tap("Scan")
            d.show_page(SAMPLES / "board_grainy_card.png")
            d.wait_for(lambda: d.screen == "PAGE_REVIEW", ms=60000,
                       what=f"Haller to read grainy card with reread budget {budget}")
            page_text = d.text().lower()
            assert page_text, "Haller reached review without rendering recognized words"
            verification = ("not verified" if "not verified" in page_text else
                            "verified" if "verified" in page_text else "unknown")
        finally:
            d.close()
        log = capfd.readouterr().err
        result = re.search(r"result ([0-9a-f]+) read (\d+) memo (\d+)/(\d+).*parallel jobs (\d+) reader runs (\d+) columns (\d+)", log)
        stages = re.search(r"reader stages load/find/closer/lines/numbers/order/words/reread/fingerprint/code "
                           r"(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)", log)
        assert result and stages, log
        reports[budget] = {
            "hash": result.group(1),
            "read_ms": int(result.group(2)),
            "reader_runs": int(result.group(6)),
            "reader_columns": int(result.group(7)),
            "rereads": int(stages.group(8)),
            "verification": verification,
        }
        assert reports[budget]["reader_runs"] == 17 + reports[budget]["rereads"], (budget, reports[budget], log)
        if budget == 0:
            assert reports[budget]["rereads"] == 0, (budget, reports[budget], log)
    default = reports[8]
    with capfd.disabled():
        for budget, report in reports.items():
            print(f"grainy-card reread budget {budget}: {report['rereads']} rereads, "
                  f"{report['reader_runs']} runs/{report['reader_columns']} columns, "
                  f"{report['read_ms']} ms; verification {report['verification']}; "
                  f"same result as production budget 8: {report['hash'] == default['hash']}")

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
