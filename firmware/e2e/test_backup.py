"""Back up: the ways to copy a seed off the signer, from Wallet options for
the loaded seed and from Seed ready for one just made. Words is the list a
new seed shows; SeedQR is the card
flow with its optional check; Word numbers is each word's place in the BIP-39
list.

All seeds here are public test seeds. Never real funds.
"""
from embit import bip39

from flows import fingerprint_on_screen, load_by_words
from hostwallet import Seed, seedqr

MNEMONIC = "crew marble private differ race truly blush basket crater affair prepare unique"
STRANGER = Seed("abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon about")


def numbers(words):
    """What Word numbers shows: counted from 1, four digits."""
    return ["%04d" % (bip39.WORDLIST.index(w) + 1) for w in words]


def shown_numbers(dev):
    return [t for t in dev.texts() if len(t) == 4 and t.isdigit()]


def new_seed_ready(dev):
    """A new seed from dice, written down, on Seed ready. Returns its words."""
    dev.tap("Create new seed")
    dev.tap("Dice rolls")
    for roll in "63124551326645213355162443316625514432216653411526":
        dev.tap_icon("DICE_" + roll)
    dev.tap("I understand")
    texts = dev.texts()
    words = [texts[i + 1] for i, t in enumerate(texts) if t.isdigit()]
    for _ in range(3):
        dev.scroll_down()
        dev.wait(500)
    dev.tap("Written down")
    assert "Seed ready" in dev.text() and len(words) == 12
    return words


def test_seedqr_card_is_copied_and_checked(dev):
    """Back up, SeedQR: the SeedQR on the signer's screen, copied square by
    square onto a card, passes the card check. A wrong card doesn't."""
    load_by_words(dev, MNEMONIC)
    dev.tap("Wallet options")
    dev.scroll_down()
    dev.tap("Back up")
    assert dev.screen == "BACKUP_OPTIONS"
    dev.tap("SeedQR")
    dev.tap("I understand")
    card = dev.read_qr(raw=True)               # what ends up on the card
    assert card == seedqr(MNEMONIC, compact=True)
    dev.tap("Start copying")
    parts = 0
    while "Check card" not in dev.texts():
        dev.tap("Next")
        parts += 1
    assert "Part 16 of 16" in dev.text() and parts == 15   # 21x21 in 5x5 parts
    dev.tap("Check card")
    assert dev.screen == "BACKUP_SCAN", dev.text()
    dev.scan(seedqr(STRANGER.mnemonic, compact=True))
    assert dev.screen == "BACKUP_SCAN" and "Backup checked" not in dev.text()
    dev.scan(card)
    assert "Backup checked" in dev.text()
    assert fingerprint_on_screen(dev) == Seed(MNEMONIC).fingerprint


def test_backup_as_words(dev):
    """Back up, Words: the loaded seed's words in order, after the offline
    warning; Cancel there goes to the Back up menu, and "Written down" to
    Wallet options."""
    load_by_words(dev, MNEMONIC)
    dev.tap("Wallet options")
    dev.scroll_down()
    dev.tap("Back up")
    assert dev.texts().index("Words") < dev.texts().index("SeedQR")   # first in the menu
    dev.tap("Words")
    assert dev.screen == "BACKUP_WARNING" and "these words" in dev.text()
    dev.tap("Cancel")
    assert dev.screen == "BACKUP_OPTIONS"
    dev.tap("Words")
    dev.tap("I understand")
    assert dev.screen == "BACKUP_WORDS"
    texts = dev.texts()
    for _ in range(3):
        dev.scroll_down()
        dev.wait(500)
        texts += dev.texts()
    shown = [w for w in dict.fromkeys(texts) if w in MNEMONIC.split()]
    assert shown == MNEMONIC.split(), dev.text()
    dev.tap("Written down")
    assert dev.screen == "WALLET_OPTIONS"


def test_backup_as_word_numbers(dev):
    """Back up, Word numbers: each word's place in the BIP-39 word list counted
    from 1, four digits, in the seed's order, after the offline warning.
    Cancel on the warning and Back go to the Back up menu."""
    load_by_words(dev, MNEMONIC)
    dev.tap("Wallet options")
    dev.scroll_down()
    dev.tap("Back up")
    dev.tap("Word numbers")
    assert dev.screen == "BACKUP_WARNING" and "these numbers" in dev.text()
    dev.tap("Cancel")
    assert dev.screen == "BACKUP_OPTIONS"
    dev.tap("Word numbers")
    dev.tap("I understand")
    assert dev.screen == "BACKUP_NUMBERS"
    want = numbers(MNEMONIC.split())
    assert 1 <= min(map(int, want)) and max(map(int, want)) <= 2048
    assert shown_numbers(dev) == want, dev.text()
    words = [t for t in dev.texts() if t in MNEMONIC.split()]
    assert words == MNEMONIC.split()             # beside each number, to check against
    dev.back()
    assert dev.screen == "BACKUP_OPTIONS"
    dev.tap("Word numbers")
    dev.tap("I understand")
    dev.tap("Done")
    assert dev.screen == "WALLET_OPTIONS"


def test_new_seed_backs_up_from_seed_ready(dev):
    """Seed ready opens the same Back up menu, for the seed just made. It
    isn't loaded yet: Cancel, Back, Done and Written down all come back to Seed ready with
    the same fingerprint, and Use it still loads it."""
    words = new_seed_ready(dev)
    fingerprint = Seed(" ".join(words)).fingerprint
    assert fingerprint_on_screen(dev) == fingerprint
    dev.tap("More ways to back up")
    assert dev.screen == "BACKUP_OPTIONS"
    dev.tap("Word numbers")
    dev.tap("Cancel")
    assert dev.screen == "BACKUP_OPTIONS"
    dev.tap("Word numbers")
    dev.tap("I understand")
    assert shown_numbers(dev) == numbers(words), dev.text()
    dev.tap("Done")
    assert "Seed ready" in dev.text() and fingerprint_on_screen(dev) == fingerprint
    dev.tap("More ways to back up")
    dev.tap("Words")
    dev.tap("I understand")
    for _ in range(3):
        dev.scroll_down()
        dev.wait(500)
    dev.tap("Written down")
    assert "Seed ready" in dev.text() and fingerprint_on_screen(dev) == fingerprint
    dev.tap("More ways to back up")
    dev.back()
    assert "Seed ready" in dev.text()
    dev.tap("Use it")
    assert dev.screen == "WALLET" and fingerprint_on_screen(dev) == fingerprint


def test_new_seed_card_check_returns_to_seed_ready(dev):
    """The SeedQR card of a seed just made, checked: back to Seed ready, since
    it isn't loaded yet."""
    words = new_seed_ready(dev)
    dev.tap("More ways to back up")
    dev.tap("SeedQR")
    dev.tap("I understand")
    card = dev.read_qr(raw=True)
    assert card == seedqr(" ".join(words), compact=True)
    dev.tap("Start copying")
    while "Check card" not in dev.texts():
        dev.tap("Next")
    dev.tap("Check card")
    dev.scan(seedqr(STRANGER.mnemonic, compact=True))
    assert dev.screen == "BACKUP_SCAN"
    dev.scan(card)
    assert "Seed ready" in dev.text()
    assert fingerprint_on_screen(dev) == Seed(" ".join(words)).fingerprint


def test_backup_as_hole_punch(dev):
    """Back up, Hole punch: after the offline warning, what it takes and how it
    works, then every washer's front (the word, its number digit by digit, and
    each digit again in its quarter) and back (the word's place). The dots
    themselves are test_washer's."""
    load_by_words(dev, MNEMONIC)
    dev.tap("Wallet options")
    dev.scroll_down()
    dev.tap("Back up")
    dev.tap("Hole punch")
    assert dev.screen == "BACKUP_WARNING" and "these dots" in dev.text()
    dev.tap("Cancel")
    assert dev.screen == "BACKUP_OPTIONS"
    dev.tap("Hole punch")
    dev.tap("I understand")
    assert dev.screen == "BACKUP_PUNCH_INTRO"
    for title, button in [("You need", "Next"), ("Word numbers", "Next"), ("How it works", "Next"), ("Start at the top", "Next"), ("The back", "Start")]:
        assert title in dev.texts(), dev.text()
        if title == "You need":
            assert "12 steel washers" in dev.texts()
        if title == "Word numbers":
            assert "BIP-39 word list" in dev.text()
        if title == "Start at the top":
            assert "No other dot near the edge" in dev.text()
        for word in MNEMONIC.split():
            assert word not in dev.texts()            # the example is never the seed
        dev.tap(button)
    words = MNEMONIC.split()
    for i, (word, number) in enumerate(zip(words, numbers(words)), 1):
        assert dev.screen == "BACKUP_PUNCH" and f"Washer {i} of 12" in dev.texts(), dev.text()
        assert f"{i}. {word}" in dev.texts()
        digits = [t for t in dev.texts() if len(t) == 1 and t.isdigit()]
        assert sorted(digits) == sorted(number * 2), dev.text()   # beside the word, and one in each quarter
        assert "first" in dev.texts()
        dev.tap("Back side")
        assert f"Back: word {i}, {i} dot{'s' if i > 1 else ''}" in dev.texts(), dev.text()
        assert word not in dev.text()
        dev.tap("Done" if i == 12 else "Next washer")
    assert dev.screen == "WALLET_OPTIONS"


def test_hole_punch_back_leaves_to_the_menu(dev):
    """Back on a washer goes to the Back up menu; starting again starts at the first page."""
    load_by_words(dev, MNEMONIC)
    dev.tap("Wallet options")
    dev.scroll_down()
    dev.tap("Back up")
    dev.tap("Hole punch")
    dev.tap("I understand")
    for button in ["Next", "Next", "Next", "Next", "Start", "Back side", "Next washer"]:
        dev.tap(button)
    assert "Washer 2 of 12" in dev.texts()
    dev.back()
    assert dev.screen == "BACKUP_OPTIONS"
    dev.tap("Hole punch")
    dev.tap("I understand")
    assert "You need" in dev.texts()
