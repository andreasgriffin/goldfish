"""Scan seed: one screen for a SeedQR or a written backup. Written words are
read once the camera holds still on them, or at a tap on the shutter or the
picture; a QR never starts it.

The page is a public test seed (handwriting/make_page.py). Never real funds.
"""
from PIL import Image

from device import FIRMWARE, Device
from flows import review_and_sign, type_words

PAGE = FIRMWARE / "sim" / "samples" / "handwritten_page.png"
GREY = Image.new("L", (240, 180), 128)


def test_written_page_starts_by_itself(dev):
    dev.tap("Scan")
    assert dev.screen == "SCAN_SEED"
    dev.show_page(PAGE)
    dev.wait_for(lambda: dev.screen == "PAGE_FOUND", ms=8000, what="the words to be found")
    assert "found" in dev.text()

    # Retake: the same view isn't taken again until the camera moves.
    dev.wait(200)   # past the fade-in: a tap during it is dropped
    dev.tap("Retake")
    assert dev.screen == "SCAN_SEED"
    dev.wait(5000)
    assert dev.screen == "SCAN_SEED", dev.text()
    dev.show(GREY)
    dev.wait(300)
    dev.show_page(PAGE)
    dev.wait_for(lambda: dev.screen == "PAGE_FOUND", ms=8000, what="the words to be found again")


def test_moving_restarts_the_countdown(dev):
    """Holding still fills the shutter's ring (no "Hold still": nothing is taken yet); moving starts it over."""
    dev.tap("Scan")
    dev.show_page(PAGE)
    dev.wait(1200)
    assert dev.screen == "SCAN_SEED", dev.text()
    assert "Hold still" not in dev.texts(), dev.text()
    held = dev.ring()
    assert held > 0, held

    dev.show(GREY)   # moved: the ring empties at once
    dev.wait(100)
    assert dev.ring() == 0, dev.text()

    # Still again: the wait starts from zero, not where it was.
    dev.show_page(PAGE)
    dev.wait(1200)
    assert dev.screen == "SCAN_SEED", dev.text()
    assert "Hold still" not in dev.texts(), dev.text()
    assert 0 < dev.ring() <= held + 5, dev.ring()
    dev.wait_for(lambda: dev.screen == "PAGE_FOUND", ms=8000, what="the words to be found")


def test_shaky_hands_take_it_with_the_shutter(dev, tmp_path):
    """A view that never holds still never starts by itself; the shutter, or
    a tap on the picture, takes it anyway."""
    shifted = tmp_path / "shifted.png"
    img = Image.open(PAGE)
    img.transform(img.size, Image.AFFINE, (1, 0, -12, 0, 1, -8), fillcolor=img.getpixel((0, 0))).save(shifted)

    def shake():
        for i in range(20):   # 4 s of shaking
            dev.show_page(shifted if i % 2 else PAGE)
            dev.wait(200)
        assert dev.screen == "SCAN_SEED", dev.text()

    dev.tap("Scan")
    shake()
    w = dev._find("label", "{CAMERA}")   # the shutter
    dev.cmd("press %d %d" % ((w.x1 + w.x2) // 2, (w.y1 + w.y2) // 2))
    dev.cmd("release 50")
    assert "Hold still" in dev.texts(), dev.text()   # the camera is taking the picture now
    dev.wait_for(lambda: dev.screen == "PAGE_FOUND", ms=8000, what="the words to be found")
    assert "found" in dev.text()

    dev.wait(200)   # past the fade-in
    dev.tap("Retake")
    shake()
    dev.cmd("tap 120 138")   # the middle of the picture
    dev.wait_for(lambda: dev.screen == "PAGE_FOUND", ms=8000, what="the words to be found")


def test_no_words_says_so_until_it_moves(dev):
    dev.tap("Scan")
    dev.show(GREY)
    dev.wait(5000)
    assert dev.screen == "SCAN_SEED", dev.text()
    assert "No words found yet" in dev.texts(), dev.text()
    dev.show_page(PAGE)
    dev.wait(100)
    assert "No words found yet" not in dev.texts(), dev.text()
    dev.wait_for(lambda: dev.screen == "PAGE_FOUND", ms=8000, what="the words to be found")


def test_status_gives_way_to_the_shutter_once_it_moves(dev):
    """A QR that isn't a seed says so; moving off it brings the shutter back,
    without holding still."""
    dev.tap("Scan")
    dev.show(Image.open(FIRMWARE / "sim" / "samples" / "testpsbt_height_demise_base64.png").convert("L"))
    dev.wait(1500)
    assert "That's a transaction" in dev.texts(), dev.text()
    dev.show(GREY)
    dev.wait(100)
    assert "That's a transaction" not in dev.texts(), dev.text()
    assert "{CAMERA}" in dev.texts(), dev.text()   # the shutter


def test_failed_picture_says_so_until_it_moves(dev):
    """A status after the countdown (here: the camera gives no still) stays up; the shutter doesn't cover it."""
    dev.tap("Scan")
    dev.show(Image.open(PAGE).convert("L"))   # words in the preview, but no still to take
    dev.wait(5000)
    assert "No picture yet" in dev.texts(), dev.text()
    dev.wait(1000)
    assert "No picture yet" in dev.texts(), dev.text()
    assert "Hold still" not in dev.texts(), dev.text()


def test_written_page_is_read(dev):
    """Read takes the words to the list, in the board's memory (the simulator
    has the board's heap: a step that doesn't fit shows "Out of memory")."""
    dev.tap("Scan")
    dev.show_page(PAGE)
    dev.wait_for(lambda: dev.screen == "PAGE_FOUND", ms=8000, what="the words to be found")
    dev.wait(200)   # past the fade-in
    dev.tap("Read")
    assert dev.screen == "PAGE_READING", dev.text()
    dev.wait_for(lambda: dev.screen == "PAGE_REVIEW", ms=20000, what="the words to be read")


def test_qr_held_still_does_not_read_words(dev):
    """A QR that isn't a seed stays a QR: its modules are never taken for words."""
    dev.tap("Scan")
    dev.show(Image.open(FIRMWARE / "sim" / "samples" / "testpsbt_height_demise_base64.png").convert("L"))
    dev.wait(5000)
    assert dev.screen == "SCAN_SEED", dev.text()
    assert "That's a transaction" in dev.text()


DEMO_PSBT = FIRMWARE / "sim" / "samples" / "mainpsbt_happy_gold_fish_base64.png"


def sign_demo_transaction(dev):
    dev.look_away()
    dev.wait(200)   # past the fade-in
    dev.tap("Scan QR")
    dev.show(Image.open(DEMO_PSBT).convert("L"))
    dev.wait_for(lambda: dev.screen != "SCAN", ms=5000, what="the transaction to be read")
    assert dev.screen == "PSBT_OVERVIEW", dev.text()
    dev.wait(200)   # past the fade-in
    signed, _ = review_and_sign(dev)
    assert len(signed.inputs[0].partial_sigs) == 1
    assert dev.screen == "WALLET"


def test_demo_page_signs_the_demo_transaction(dev):
    """The landing page's hero offers a backup card and a transaction: the
    card (cards/, filled in by handwriting/make_card.py) holds the seed the
    transaction spends from. Its printed label, fingerprint and corners
    aren't words."""
    dev.tap("Scan")
    dev.show_page(FIRMWARE / "sim" / "samples" / "handwritten_page_demo.png")
    dev.wait_for(lambda: dev.screen == "PAGE_FOUND", ms=8000, what="the words to be found")
    dev.wait(200)   # past the fade-in
    dev.tap("Read")
    dev.wait_for(lambda: dev.screen == "PAGE_REVIEW", ms=20000, what="the words to be read")
    assert "All 12 read" in dev.text(), dev.text()
    dev.wait(200)   # past the fade-in
    dev.tap("Matches my backup")
    dev.wait_for(lambda: dev.screen == "WALLET", what="the seed to load")
    sign_demo_transaction(dev)


def test_dim_light_reads_from_the_still(tmp_path):
    """In dim light the legacy fallback averages frames into the still and cuts
    strips from it, not from the noisier sharper bands (SIM_DIM: the sim does
    the same). A few words may stay unread, but none is read wrong or moved:
    every word it does read is the demo seed's own, in its place."""
    seed = "happy gold fish swim round glass tank sign forget hello again satoshi".split()
    dev = Device(tmp_path, env={"SIM_DIM": "1"})
    try:
        dev.tap("Scan")
        dev.show_page(FIRMWARE / "sim" / "samples" / "handwritten_page_demo.png")
        dev.wait_for(lambda: dev.screen == "PAGE_FOUND", ms=8000, what="the words to be found")
        dev.wait(200)   # past the fade-in
        dev.tap("Read")
        dev.wait_for(lambda: dev.screen == "PAGE_REVIEW", ms=20000, what="the words to be read")
        texts = dev.texts()
        end = next(i for i, t in enumerate(texts) if t.startswith("Fix word"))
        listed = texts[end - 12:end]   # the 12 slots, just before "Fix word n"
        assert all(w == "?" or w in seed for w in listed) and len(listed) == 12, dev.text()
        assert sum(w == "?" for w in listed) <= 5, dev.text()
        assert all(w in ("?", s) for w, s in zip(listed, seed)), dev.text()
    finally:
        dev.close()


def test_wrong_word_elsewhere_gets_no_checksum_offer_on_the_last(dev):
    """The last word read for sure means a misread sits somewhere else: no
    word that fits the checksum is offered for it, or taking the offer would
    turn one wrong word into a valid seed with two."""
    dev.tap("Scan")
    dev.show_page(FIRMWARE / "sim" / "samples" / "handwritten_page_demo.png")
    dev.wait_for(lambda: dev.screen == "PAGE_FOUND", ms=8000, what="the words to be found")
    dev.wait(200)   # past the fade-in
    dev.tap("Read")
    dev.wait_for(lambda: dev.screen == "PAGE_REVIEW", ms=20000, what="the words to be read")
    assert "All 12 read" in dev.text(), dev.text()
    assert "checksum valid" in dev.text(), dev.text()
    dev.wait(200)   # past the fade-in
    dev.tap("round")
    dev.wait_for(lambda: dev.screen == "PAGE_WORD", what="word 5 to open")
    dev.tap("Change")
    type_words(dev, "rough")
    dev.wait_for(lambda: dev.screen == "PAGE_REVIEW", what="the list to come back")
    assert "checksum valid" not in dev.text(), dev.text()
    for _ in range(3):
        dev.scroll_down()
        dev.wait(500)
    dev.tap("satoshi")
    dev.wait_for(lambda: dev.screen == "PAGE_WORD", what="word 12 to open")
    dev.wait(500)   # the suggestion runs on a timer
    assert dev.screen == "PAGE_WORD"
    assert "This one fits the checksum:" not in dev.text(), dev.text()


def test_demo_seedqr_signs_the_demo_transaction(dev):
    dev.tap("Scan")
    dev.show(Image.open(FIRMWARE / "sim" / "samples" / "demoseed_happy_gold_fish_12word.png").convert("L"))
    dev.wait_for(lambda: dev.screen == "WALLET", what="the seed to load")
    sign_demo_transaction(dev)
