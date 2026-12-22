"""Single-sig, end to end: a seed is made or loaded on the signer, the wallet
app links it from the Connect wallet QR, and everything after that goes
through QR codes in both directions, like with Sparrow.

All seeds here are public test seeds. Never real funds.
"""
import pytest
from embit import bip39, bip85
from embit.psbt import PSBT
from embit.script import Script

from flows import (address_on_screen, connect_wallet, fingerprint_on_screen, load_by_qr, load_by_words,
                   review_and_sign, type_words, verify_address, words_menu)
from hostwallet import NET, Seed, Wallet, psbt_parts, read_psbt, seedqr

MNEMONIC = "crew marble private differ race truly blush basket crater affair prepare unique"
STRANGER = Seed("abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon about")


def stranger_address(index=0):
    return Wallet.singlesig(STRANGER.key("84h/1h/0h")).address(index)


def linked_wallet(dev, mnemonic=MNEMONIC):
    """Load the seed by typing it, then link a wallet app to the signer."""
    load_by_words(dev, mnemonic)
    fingerprint, path, key = connect_wallet(dev)
    assert (fingerprint, path) == (Seed(mnemonic).fingerprint, "84h/1h/0h")
    return Wallet.singlesig(key)


def new_seed(dev):
    """Create new seed from 50 dice rolls, write the words down: on Seed ready.
    Returns the words."""
    dev.tap("Create new seed")
    dev.tap("Dice rolls")
    for roll in "63124551326645213355162443316625514432216653411526":
        dev.tap_icon("DICE_" + roll)
    assert "Keep it offline" in dev.text()
    dev.tap("I understand")
    texts = dev.texts()   # all the words on one list, scrolled or not
    words = [texts[i + 1] for i, t in enumerate(texts) if t.isdigit()]
    dev.tap("Written down")
    assert dev.screen == "BACKUP_WORDS"   # not before the list was scrolled to its end
    for _ in range(3):
        dev.scroll_down()
        dev.wait(500)
    dev.tap("Written down")
    mnemonic = " ".join(words)
    assert len(words) == 12 and bip39.mnemonic_is_valid(mnemonic)
    assert "Seed ready" in dev.text()
    assert fingerprint_on_screen(dev) == Seed(mnemonic).fingerprint   # there with "Seed ready", not after it
    return mnemonic


def test_new_seed_use_it(dev):
    """Use it on Seed ready loads the new seed: no typing it in again."""
    mnemonic = new_seed(dev)
    dev.tap("Use it")
    assert dev.screen == "WALLET", dev.text()
    assert fingerprint_on_screen(dev) == Seed(mnemonic).fingerprint
    assert "CHILD" not in dev.text()


def test_new_seed_to_signed_transaction(dev):
    """The whole life of a wallet: roll dice for a new seed, write down the
    words, enter them again to test the backup, link the wallet app, check a
    receive address, sign."""
    mnemonic = new_seed(dev)
    # Enter words on Seed ready: the new seed is dropped and typed in from the backup.
    wallet = linked_wallet(dev, mnemonic)
    assert fingerprint_on_screen(dev) == Seed(mnemonic).fingerprint

    # Receive: the address the app shows is checked on the signer.
    result = verify_address(dev, "bitcoin:%s?amount=0.0015" % wallet.address(7))
    assert "Address verified" in result and "RECEIVE #7" in result and "TESTNET" in result
    assert "₿150,000" in result

    # Spend: two coins in, a payment and change out.
    coins = [wallet.fund(7, 150_000), wallet.fund(2, 40_000, change=True)]
    psbt = wallet.create_psbt(coins, [(stranger_address(), 120_000)], fee=830, change_index=3)
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    assert dev.screen == "PSBT_OVERVIEW", dev.text()
    signed, seen = review_and_sign(dev)
    overview, pay, change, confirm = seen
    assert "YOU'RE SENDING" in overview and "TESTNET" in overview
    assert all(amount in overview for amount in ("₿120,000", "₿830", "₿69,170"))
    assert "₿120,000" in pay and "YOUR CHANGE" not in pay and "= " + stranger_address() in pay
    assert "YOUR CHANGE" in change and "₿69,170" in change and "= " + wallet.address(3, change=True) in change
    assert "CHANGE ADDRESS #3" in change and "ADDRESS #" not in pay   # which list and where, for ours only
    assert "₿120,830" in confirm   # total with the fee

    # The wallet app takes the signed transaction back and can broadcast it.
    wallet.combine(psbt, signed)
    assert wallet.signers(psbt) == {Seed(mnemonic).fingerprint}
    wallet.finalize(psbt)
    assert dev.screen == "WALLET"


def test_signatures_are_deterministic(dev):
    """The signer has no random number generator: a nonce comes from the key and
    the transaction alone (RFC 6979, ground to a low R). The same transaction
    signed twice gives the same bytes, and the very bytes embit gives."""
    wallet = linked_wallet(dev)
    coins = [wallet.fund(i, 50_000 + i) for i in range(4)]
    psbt = wallet.create_psbt(coins, [(stranger_address(), 150_000)], fee=700, change_index=1)

    def sigs():
        dev.tap("Scan QR")
        dev.scan_animated(psbt_parts(psbt))
        signed, _ = review_and_sign(dev)
        return [dict(scope.partial_sigs) for scope in signed.inputs]

    first = sigs()
    assert first == sigs()
    embit = PSBT.parse(psbt.serialize())
    Seed(MNEMONIC).sign(embit)
    assert first == [dict(scope.partial_sigs) for scope in embit.inputs]
    for scope in first:
        (sig,) = scope.values()
        assert sig[3] <= 32 and sig[4] < 0x80, "high R"   # DER: 30 len 02 rlen r ...


@pytest.mark.parametrize("compact", [False, True], ids=["standard", "compact"])
def test_seedqr_loads_the_same_wallet(dev, compact):
    """A SeedQR, Standard or Compact, gives the wallet the typed words give."""
    load_by_qr(dev, MNEMONIC, compact)
    assert fingerprint_on_screen(dev) == Seed(MNEMONIC).fingerprint
    _, _, key = connect_wallet(dev)
    assert key == Seed(MNEMONIC).key("84h/1h/0h")


@pytest.mark.parametrize("text", ["CORRECT HORSE BA", "1234567890123456", "THIRTY TWO CHARACTERS OF TEXT 32"])
def test_short_text_qr_is_no_seed(dev, text):
    """16 or 32 characters in a text or numeric QR are as long as a Compact
    SeedQR's bytes, but only a byte-mode QR is taken as one."""
    dev.tap("Scan")
    dev.scan(text)
    assert dev.screen == "SCAN_SEED" and "No seed found" in dev.text(), dev.text()


def test_addresses_of_other_wallets_are_refused(dev):
    wallet = linked_wallet(dev)
    result = verify_address(dev, wallet.address(42, change=True))
    assert "Address verified" in result and "CHANGE #42" in result
    result = verify_address(dev, stranger_address(3))
    assert "Not from this seed" in result


def test_scan_qr_zooms_on_a_tap(dev):
    """Scan QR starts at 1x; a tap on its chip or the picture zooms in 2x (for
    a fine code on paper, on the board) and back. Each scanner starts at 1x.
    The simulator's camera ignores the zoom."""
    wallet = linked_wallet(dev)
    dev.tap("Scan QR")
    assert "1x" in dev.texts()
    dev.tap("1x")
    assert "2x" in dev.texts() and "1x" not in dev.texts()
    dev.cmd("tap 120 160")   # the picture
    assert "1x" in dev.texts()
    dev.tap("1x")
    dev.scan(wallet.address(7))   # a code still reads at 2x
    assert dev.screen == "VERIFY_RESULT", dev.text()
    dev.wait_for(lambda: "Done" in dev.texts(), what="the address search")
    dev.tap("Done")
    dev.tap("Scan QR")
    assert "1x" in dev.texts()


def test_transaction_of_another_seed_is_refused(dev):
    load_by_words(dev, MNEMONIC)
    theirs = Wallet.singlesig(STRANGER.key("84h/1h/0h"))
    psbt = theirs.create_psbt([theirs.fund(0, 50_000)], [(theirs.address(1), 20_000)], fee=300)
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    assert dev.screen == "PSBT_ERROR"
    assert "Can't sign this" in dev.text() and "different wallet" in dev.text()
    dev.tap("Back to wallet")
    assert dev.screen == "WALLET"


def test_key_without_fingerprint_is_explained(dev):
    """A wallet app that has the key as a bare xpub writes fingerprint
    00000000 (or no key path): refused, but the screen says why and what to do,
    instead of "different wallet"."""
    load_by_words(dev, MNEMONIC)
    bare = Wallet.singlesig(Seed(MNEMONIC).key("84h/1h/0h").replace(Seed(MNEMONIC).fingerprint, "00000000"))
    psbt = bare.create_psbt([bare.fund(0, 50_000)], [(stranger_address(), 20_000)], fee=300)
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    assert dev.screen == "PSBT_ERROR", dev.text()
    assert "without its fingerprint" in dev.text() and "Connect wallet" in dev.text()
    dev.tap("Back to wallet")

    for scope in psbt.inputs:
        scope.bip32_derivations.clear()
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    assert dev.screen == "PSBT_ERROR" and "without its fingerprint" in dev.text(), dev.text()


def test_too_many_outputs_says_so(dev):
    wallet = linked_wallet(dev)
    psbt = wallet.create_psbt([wallet.fund(0, 500_000)], [(stranger_address(i), 10_000) for i in range(17)], fee=500)
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    assert dev.screen == "PSBT_ERROR", dev.text()
    assert "over 16 outputs" in dev.text()


def test_other_sighash_says_so(dev):
    """SIGHASH_NONE would leave the outputs unsigned: refused, and the screen
    names the sighash instead of "native SegWit only"."""
    wallet = linked_wallet(dev)
    psbt = wallet.create_psbt([wallet.fund(0, 90_000)], [(stranger_address(), 10_000)], fee=500)
    psbt.inputs[0].sighash_type = 2   # SIGHASH_NONE
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    assert dev.screen == "PSBT_ERROR", dev.text()
    assert "sighash other than ALL" in dev.text()


def test_payment_without_address_is_refused(dev):
    """Coins to a bare multisig script: the screen has no address to show for
    it, so the signer can't say where they go. Refused, not signed."""
    wallet = linked_wallet(dev)
    psbt = wallet.create_psbt([wallet.fund(0, 90_000)], [(stranger_address(), 10_000)], fee=500)
    key = STRANGER.root.derive("m/84h/1h/0h/0/0").key.sec()
    psbt.outputs[0].script_pubkey = Script(b"\x51\x21" + key + b"\x51\xae")   # 1 <key> 1 OP_CHECKMULTISIG
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    assert dev.screen == "PSBT_ERROR", dev.text()
    assert "Can't sign this" in dev.text() and "no address" in dev.text()


def test_payment_to_undefined_segwit_version_is_refused(dev):
    """Segwit version 2 has an address but no spending rules yet: coins sent
    there are any miner's to take. Refused, not signed."""
    wallet = linked_wallet(dev)
    psbt = wallet.create_psbt([wallet.fund(0, 90_000)], [(stranger_address(), 10_000)], fee=500)
    psbt.outputs[0].script_pubkey = Script(b"\x52\x20" + bytes(32))   # OP_2 <32 bytes>
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    assert dev.screen == "PSBT_ERROR", dev.text()
    assert "Can't sign this" in dev.text() and "doesn't use yet" in dev.text()


def test_fake_change_blocks_signing(dev):
    """Change that claims to be ours but pays another script: the classic
    attack by a compromised wallet app. The signer must refuse."""
    wallet = linked_wallet(dev)
    psbt = wallet.create_psbt([wallet.fund(0, 90_000)], [(stranger_address(), 10_000)], fee=500, change_index=5)
    theirs = Wallet.singlesig(STRANGER.key("84h/1h/0h"))
    psbt.outputs[-1].script_pubkey = theirs.desc.derive(5, branch_index=1).script_pubkey()
    assert psbt.tx.vout[-1].script_pubkey.address(NET) == theirs.address(5, change=True)
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    assert dev.screen == "PSBT_ERROR", dev.text()
    assert "Don't sign this" in dev.text()


def test_change_far_down_its_list_asks_first(dev):
    """Change that really is ours, but at an index no wallet app scans to: a
    compromised app could park coins there and ask a ransom for the number.
    The signer shows the path and asks; a coin from near that index is the
    one thing that makes it ordinary."""
    wallet = linked_wallet(dev)
    far = 2_000_000_000
    psbt = wallet.create_psbt([wallet.fund(0, 90_000)], [(stranger_address(), 10_000)], fee=500, change_index=far)
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    assert dev.screen == "PSBT_OVERVIEW", dev.text()
    dev.tap("Check addresses")
    dev.tap("Next address")
    warning = dev.text()
    assert "YOUR CHANGE" in warning and "₿79,500" in warning
    assert "may not find it" in warning and "m/84h/1h/0h/1/%d" % far in warning
    assert address_on_screen(dev) == wallet.address(far, change=True)
    dev.tap("Cancel")
    assert dev.screen == "WALLET", dev.text()

    # Accepted, it is signed like any other.
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    signed, seen = review_and_sign(dev)
    wallet.combine(psbt, signed)
    wallet.finalize(psbt)

    # Spending change 150, change 151 is where a wallet app is by now: no question.
    psbt = wallet.create_psbt([wallet.fund(150, 90_000, change=True)], [(stranger_address(), 10_000)], fee=500, change_index=151)
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    signed, (overview, pay, change, confirm) = review_and_sign(dev)
    assert "YOUR CHANGE" in change and "Cancel" not in change and "PATH" not in change


def test_own_outputs_say_which_list_and_where(dev):
    """A payment to one of our own receive addresses, with change: each says
    whether it is a receive or a change address and its number there, as
    Verify address does, so it can be matched with the wallet app."""
    wallet = linked_wallet(dev)
    psbt = wallet.create_psbt([wallet.fund(4, 100_000)], [(wallet.address(5), 60_000)], fee=500, change_index=2)
    wallet._describe(psbt.outputs[0], 5, False)
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    signed, (overview, mine, change, confirm) = review_and_sign(dev)
    assert "YOUR ADDRESS" in mine and "RECEIVE ADDRESS #5" in mine and "= " + wallet.address(5) in mine
    assert "YOUR CHANGE" in change and "CHANGE ADDRESS #2" in change and "= " + wallet.address(2, change=True) in change


def test_change_in_another_account_is_refused(dev):
    """Our own key, but in an account the transaction doesn't spend from:
    with the account free as well, nobody finds it again."""
    wallet = linked_wallet(dev)
    other = Wallet.singlesig(Seed(MNEMONIC).key("84h/1h/1h"))
    psbt = wallet.create_psbt([wallet.fund(0, 90_000)], [(stranger_address(), 10_000)], fee=500)
    theirs = other.create_psbt([other.fund(0, 90_000)], [(stranger_address(), 10_000)], fee=500)
    psbt.outputs[-1] = theirs.outputs[-1]
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    assert dev.screen == "PSBT_ERROR", dev.text()
    assert "Can't sign this" in dev.text() and "no wallet app looks at" in dev.text()


def test_several_coins_without_previous_transactions_are_refused(dev):
    """Sparrow's QR leaves the previous transactions out. With one coin that is
    safe: its amount is in the signature. With two, a wallet app could give a
    different amount falsely each time it asks for a signature, and build a
    transaction with a huge fee out of the two. Refused, saying what to do."""
    wallet = linked_wallet(dev)

    def bare(psbt):
        for scope in psbt.inputs:
            scope.non_witness_utxo = None
        return psbt

    two = bare(wallet.create_psbt([wallet.fund(0, 90_000), wallet.fund(1, 50_000)], [(stranger_address(), 10_000)], fee=500))
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(two))
    assert dev.screen == "PSBT_ERROR", dev.text()
    assert "Can't sign this" in dev.text() and "must include previous transactions" in dev.text()
    dev.tap("Back to wallet")

    one = bare(wallet.create_psbt([wallet.fund(0, 90_000)], [(stranger_address(), 10_000)], fee=500))
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(one))
    signed, seen = review_and_sign(dev)
    wallet.combine(one, signed)
    wallet.finalize(one)


def test_psbt_joined_mid_animation(dev):
    """The camera rarely catches the first frame: the scanner has to finish
    from fountain-coded parts alone, and so does the wallet app reading the
    signed one back. Also a single base64 frame."""
    wallet = linked_wallet(dev)
    psbt = wallet.create_psbt([wallet.fund(1, 60_000)], [(stranger_address(), 25_000)], fee=400)
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt, fragment_len=60, skip=40))
    assert dev.screen == "PSBT_OVERVIEW", dev.text()
    signed, _ = review_and_sign(dev, skip_frames=20)   # past every pure fragment
    wallet.combine(psbt, signed)
    assert wallet.signers(psbt) == {Seed(MNEMONIC).fingerprint}

    dev.tap("Scan QR")
    dev.scan(psbt.to_base64())
    assert dev.screen == "PSBT_OVERVIEW", dev.text()


def test_signed_qr_full_screen(dev):
    """The signed QR fills the screen from the bar's button (or a tap on the
    QR), the wallet app reads the whole transaction there, and a tap goes back."""
    wallet = linked_wallet(dev)
    psbt = wallet.create_psbt([wallet.fund(4, 80_000)], [(stranger_address(), 50_000)], fee=500)
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt))
    dev.tap("Check addresses")
    while dev.screen == "PSBT_OUTPUT":
        dev.tap("Next address" if "Next address" in dev.texts() else "Continue")
    dev.slide()
    dev.tap_icon("MAXIMIZE")
    assert dev.screenshot().convert("L").getpixel((120, 4)) == 0   # black above the QR, over the bar

    def next_frame():
        frame = dev.read_qr()
        dev.wait(300)
        return frame

    wallet.combine(psbt, read_psbt(next_frame))
    assert wallet.signers(psbt) == {Seed(MNEMONIC).fingerprint}
    dev.cmd("tap 120 160")
    assert dev.screenshot().convert("L").getpixel((120, 4)) > 200
    dev.tap("Done")
    assert dev.screen == "WALLET"


def signed_full_screen(dev, wallet, inputs):
    """Sign a payment of that many coins and open its QR full screen."""
    psbt = wallet.create_psbt([wallet.fund(i, 80_000) for i in range(inputs)],
                              [(stranger_address(), 70_000 * inputs)], fee=5_000)
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt, fragment_len=200))
    dev.tap("Check addresses")
    while dev.screen == "PSBT_OUTPUT":
        dev.tap("Next address" if "Next address" in dev.texts() else "Continue")
    dev.slide()
    dev.tap_icon("MAXIMIZE")
    return psbt


def signed_frame(dev):
    frame = dev.read_qr()
    dev.wait(200)
    return frame


def signed_qr_width(dev):
    """Of the code itself, in the white square across the screen."""
    shot = dev.screenshot().convert("L")
    w, h = shot.size
    top = (h - w) // 2
    row = shot.crop((0, top, w, top + w))
    dark = [x for x in range(w) if min(row.getpixel((x, y)) for y in range(w)) < 128]
    return dark[-1] - dark[0] + 1


def zoom_lit(dev, name):
    """The zoom button's icon is white (it does something), not grey (its end)."""
    w = dev._find("label", "{ZOOM_%s}" % name)
    return dev.screenshot().convert("L").crop((w.x1, w.y1, w.x2 + 1, w.y2 + 1)).getextrema()[1] > 200


def test_signed_qr_sizes(dev):
    """Full screen, the zoom buttons above the QR make the frames finer or
    coarser for a webcam that can't read what the signer picked: no pixel
    count on the screen, only zoom-out and zoom-in icons. It opens at 6 px
    (as without the buttons), where zoom in is greyed and does nothing; zoom
    out goes down the scale to 2 px, where it is greyed in turn, and zoom in
    comes back up, each size the whole transaction. A size stays as the part
    numbers grow. A PSBT this short is a single 2 px frame."""
    signed_full_screen(dev, linked_wallet(dev), 3)
    assert not any(" px" in t for t in dev.texts()), dev.text()
    assert signed_qr_width(dev) == 33 * 6
    assert not zoom_lit(dev, "IN") and zoom_lit(dev, "OUT")
    first = read_psbt(lambda: signed_frame(dev)).serialize()
    dev.tap_icon("ZOOM_IN")
    assert signed_qr_width(dev) == 33 * 6
    dev.wait(300 * 100)
    assert int(dev.read_qr().split("/")[1].split("-")[0]) > 99 and signed_qr_width(dev) == 33 * 6
    for px, modules in [(5, 41), (4, 53), (3, 69), (2, None)]:
        dev.tap_icon("ZOOM_OUT")
        if modules:
            assert signed_qr_width(dev) == modules * px, px
        assert read_psbt(lambda: signed_frame(dev)).serialize() == first, px
    assert zoom_lit(dev, "IN") and not zoom_lit(dev, "OUT")
    dev.tap_icon("ZOOM_OUT")
    assert read_psbt(lambda: signed_frame(dev)).serialize() == first
    dev.tap_icon("ZOOM_IN")
    assert signed_qr_width(dev) == 69 * 3
    dev.cmd("tap 120 160")
    dev.tap("Done")
    assert dev.screen == "WALLET"


def test_long_signed_qr_fills_the_screen(dev):
    """A signed PSBT too long for 6 px frames opens full screen at 3 px: its
    69-module QR as wide as the screen takes. Zoom out: 2 px, a 105-module
    QR of 690 bytes a frame, as wide again. Back on the Signed screen the
    card has its own frames whatever the zoom said."""
    wallet = linked_wallet(dev)
    psbt = signed_full_screen(dev, wallet, 20)
    assert signed_qr_width(dev) == 69 * 3
    first = read_psbt(lambda: signed_frame(dev)).serialize()
    dev.tap_icon("ZOOM_OUT")
    assert signed_qr_width(dev) == 105 * 2
    assert read_psbt(lambda: signed_frame(dev)).serialize() == first
    dev.cmd("tap 120 160")
    dev.wait(400)
    assert signed_frame(dev).startswith("UR:CRYPTO-PSBT/") and "-%d/" % -(-(len(first) + 3) // 256) in signed_frame(dev)
    wallet.combine(psbt, read_psbt(lambda: signed_frame(dev)))
    assert wallet.signers(psbt) == {Seed(MNEMONIC).fingerprint}


def test_signed_qr_size_too_coarse_says_so(dev):
    """A signed PSBT of 30 coins would take more than 128 frames at 6 px:
    zoomed in that far, full screen says so in the QR's place, and zooming
    out shows it again."""
    wallet = linked_wallet(dev)
    signed_full_screen(dev, wallet, 30)
    for _ in range(3):
        dev.tap_icon("ZOOM_IN")
    assert any("Zoom out to see it" in t for t in dev.texts()), dev.text()
    dev.tap_icon("ZOOM_OUT")
    assert not any("Zoom out" in t for t in dev.texts()), dev.text()
    assert signed_qr_width(dev) == 41 * 5
    read_psbt(lambda: signed_frame(dev))


def test_24_words_by_hand(dev):
    """Enter words starts at 12; Seed words 12 | 24 in its menu changes the
    length at any word and keeps the words entered. Back to 12 past word 12
    goes to word 12 and keeps the words after it, so 24 again brings them
    back. A 24-word seed loads like any other."""
    words = ("zoo " * 23 + "vote").split()
    field = lambda: next(t for t in dev.texts() if t.endswith("_"))
    dev.tap("Enter words")
    type_words(dev, " ".join(words[:5]))
    assert "Word 6 of 12" in dev.text()
    dev.key("z")
    words_menu(dev)
    dev.tap("24")
    assert "Word 6 of 24" in dev.text() and field() == "z_"   # letters typed stay too
    dev.key("Del")
    type_words(dev, " ".join(words[5:14]))
    assert "Word 15 of 24" in dev.text()
    words_menu(dev)
    dev.tap("12")
    assert "Word 12 of 12" in dev.text()
    words_menu(dev)
    dev.tap("24")
    assert "Word 12 of 24" in dev.text() and field() == "zoo_"
    dev.tap("zoo")
    assert "Word 13 of 24" in dev.text() and field() == "zoo_"   # words 13-14 survived the tap on 12
    type_words(dev, " ".join(words[12:]))
    assert dev.screen == "WALLET"
    assert fingerprint_on_screen(dev) == Seed(" ".join(words)).fingerprint


def test_new_24_word_seed(dev):
    """New seed's menu, Seed words 12 | 24: 24 words take 99 rolls, Back keeps the
    length, Home starts at 12 again, and Seed ready's Enter words starts at 24
    and loads the words written down."""
    dev.tap("Create new seed")
    assert "50 rolls of one die" in dev.texts()
    assert not any("24 words" in t for t in dev.texts())   # only in the menu
    words_menu(dev)
    assert "Turn screen" not in dev.texts()      # New seed has no keyboard to turn
    dev.tap("24")
    assert "99 rolls of one die" in dev.texts() and "256 coin flips" in dev.texts()
    dev.tap("Dice rolls")
    dev.back()
    assert dev.screen == "NEW_SEED" and "99 rolls of one die" in dev.texts()
    dev.back()
    dev.tap("Create new seed")
    assert "50 rolls of one die" in dev.texts()

    words_menu(dev)
    dev.tap("24")
    dev.tap("Dice rolls")
    for roll in "645222226616263614466115246463416352633156361233613126524335632154262342652453525216233656242341433":
        dev.tap_icon("DICE_" + roll)
    assert "Keep it offline" in dev.text()
    dev.tap("I understand")
    texts = dev.texts()
    words = [texts[i + 1] for i, t in enumerate(texts) if t.isdigit()]
    for _ in range(6):
        dev.scroll_down()
        dev.wait(500)
    dev.tap("Written down")
    mnemonic = " ".join(words)
    assert len(words) == 24 and bip39.mnemonic_is_valid(mnemonic)
    assert fingerprint_on_screen(dev) == Seed(mnemonic).fingerprint

    dev.tap("Enter words")         # Seed ready's: it starts at the new seed's 24
    assert "Word 1 of 24" in dev.text()
    type_words(dev, mnemonic)
    assert dev.screen == "WALLET", dev.text()
    assert fingerprint_on_screen(dev) == Seed(mnemonic).fingerprint


def test_words_by_number(dev):
    """Enter words: Type by 123 in its menu turns the keyboard to digits, for a backup of word
    numbers (stamped, or punched washers). Four digits, 0001 to 2048, offer the
    one word with that number in the BIP-39 word list; only digits that lead
    to a word are on, and on the last word only numbers that fit the checksum.
    Back shows the number entered there; Type by abc turns back to letters, and
    the seed loads like any other. The letter keyboard has no 123 key."""
    words = MNEMONIC.split()
    number = lambda w: "%04d" % (bip39.WORDLIST.index(w) + 1)
    field = lambda: next(t for t in dev.texts() if t.endswith("_"))
    dev.tap("Enter words")
    assert dev.has_key("q") and not dev.has_key("123")
    words_menu(dev)
    dev.tap("123")                               # Type by abc | 123
    assert not dev.has_key("q") and dev.has_key("0")
    dev.key("2")
    assert not dev.has_key("1")                  # 21xx is past 2048
    dev.key("0")
    assert field() == "20_" and dev.has_key("4") and not dev.has_key("5")
    dev.key("Del")
    dev.key("Del")
    for i, w in enumerate(words[:-1]):
        for d in number(w)[:3]:
            dev.key(d)
        assert w not in dev.texts()              # a word only at four digits
        dev.key(number(w)[3])
        dev.tap(w)
        if i == 2:
            dev.back()
            assert field() == number(words[2]) + "_"
            dev.tap(words[2])
    last = number(words[-1])
    for d in last[:3]:
        dev.key(d)
    wrong = next(d for d in "0123456789" if d != last[3] and int(last[:3] + d) <= 2048)
    assert not dev.has_key(wrong)                # 1 in 16 fits the checksum, not that one
    words_menu(dev)
    dev.tap("abc")                               # letters again: the word in letters
    assert dev.has_key("q")
    type_words(dev, words[-1])
    assert dev.screen == "WALLET", dev.text()
    assert fingerprint_on_screen(dev) == Seed(MNEMONIC).fingerprint


def test_keyboard_types_on_release(dev):
    """A letter key is typed when the finger lifts, not when it lands. While
    held, the letter is shown in a balloon above the key. Sliding to the next
    letter corrects a miss; sliding onto a key that is off keeps the letter;
    sliding well above the keyboard calls it off. A finger that slips onto the
    next key as it lifts still types the key it was holding. Del is a key like
    the letters: one character on release, however long it is held."""
    dev.tap("Enter words")
    key = lambda k: next(w for w in dev.widgets() if w.kind == "key" and w.text == k)
    mid = lambda k: ((key(k).x1 + key(k).x2) // 2, (key(k).y1 + key(k).y2) // 2)
    press = lambda k: dev.cmd("press %d %d" % mid(k))
    field = lambda: next(t for t in dev.texts() if t.endswith("_"))
    above = (0, key("q").y1 - 44, dev.screenshot().width, key("q").y1)   # the strip over the top row
    row = dev.screenshot().crop(above)

    press("q")
    assert field() == "_"
    assert dev.screenshot().crop(above) != row   # the balloon
    press("w")
    dev.wait(200)
    dev.cmd("release")
    assert field() == "w_"
    assert dev.screenshot().crop(above) == row

    press("a")                                   # slips onto s (off after "w") while lifting
    press("s")
    dev.cmd("release")
    assert field() == "wa_"
    dev.key("Del")

    press("e")                                   # slips onto r, a live key, while lifting
    dev.wait(200)
    press("r")
    dev.cmd("release")
    assert field() == "we_"
    dev.key("Del")

    press("a")                                   # called off
    dev.cmd("press 120 %d" % (above[1] - 16))
    dev.wait(200)
    dev.cmd("release")
    assert field() == "w_"

    dev.key("i")
    assert field() == "wi_"
    press("Del")                                 # held: nothing yet, and no repeat
    dev.wait(3000)
    assert field() == "wi_"
    dev.cmd("release")
    assert field() == "w_"

    dev.key("i")
    press("Del")                                 # called off like a letter
    dev.cmd("press 120 %d" % (above[1] - 16))
    dev.wait(200)
    dev.cmd("release")
    assert field() == "wi_"

    press("n")                                   # slid onto Del: Del it is
    dev.wait(200)
    press("Del")
    dev.wait(200)
    dev.cmd("release")
    assert field() == "w_"


def test_passphrase_del_takes_one_and_clear_takes_all(dev):
    """On the passphrase keyboard Del deletes one character on release and
    doesn't repeat while held; Clear in the field empties it."""
    load_by_words(dev, MNEMONIC)
    dev.tap("Wallet options")
    dev.tap("Passphrase")
    field = lambda: next(t for t in dev.texts() if t.endswith("_"))
    assert not any(t == "Clear" for t in dev.texts())
    for letter in "abcd":
        dev.key(letter)
    dev.key("space")
    assert field() == "abcd _"
    w = next(w for w in dev.widgets() if w.kind == "key" and w.text == "Del")
    dev.cmd("press %d %d" % ((w.x1 + w.x2) // 2, (w.y1 + w.y2) // 2))
    dev.wait(3000)
    assert field() == "abcd _"
    dev.cmd("release")
    assert field() == "abcd_"
    dev.tap("Clear")
    assert field() == "_"
    assert not any(t == "Clear" for t in dev.texts())


def test_typing_screens_turn_on_their_side(dev):
    """Turn screen in the menu at the right of the bar on Enter words and Passphrase turns
    the screen on its side (320 across, wider keys) and back, with what was
    typed; the next typing screen comes up the same way, every other screen
    upright; and what is typed turned loads the same wallet."""
    key_width = lambda: next(w.x2 - w.x1 for w in dev.widgets() if w.kind == "key" and w.text == "q")
    field = lambda: next(t for t in dev.texts() if t.endswith("_"))
    dev.tap("Enter words")
    upright = key_width()
    upright_size = dev.screenshot().size
    turned_size = (upright_size[1], upright_size[0])
    words_menu(dev)
    dev.tap("Turn screen")
    assert dev.screen == "ENTER_WORDS" and dev.screenshot().size == turned_size
    assert key_width() > upright * 1.3
    assert "1 of 12" in dev.texts()              # the count, right of the field
    dev.cmd("tap 60 26")                         # the field's start, in the back arrow's reach: back
    assert dev.screen == "HOME"
    dev.tap("Enter words")                       # turned, as it was left
    assert dev.screenshot().size == turned_size
    type_words(dev, "crew")
    assert "2 of 12" in dev.texts()              # the next word: still turned
    for letter in "mar":
        dev.key(letter)
    words_menu(dev)
    dev.tap("Turn screen")                     # back upright, the letters kept
    assert dev.screenshot().size == upright_size and key_width() == upright
    assert "Word 2 of 12" in dev.texts() and field() == "mar_"
    words_menu(dev)
    dev.tap("Turn screen")
    assert field() == "mar_" and "marble" in dev.texts()
    dev.tap("marble")
    type_words(dev, " ".join(MNEMONIC.split()[2:11]))
    assert "12 of 12" in dev.texts() and "fits the checksum" in dev.texts()
    dev.back()                                   # asks over the turned screen
    for _ in range(11):
        dev.back()
    assert "Discard these words?" in dev.text()
    dev.tap("Cancel")
    type_words(dev, MNEMONIC)
    assert dev.screen == "WALLET" and dev.screenshot().size == upright_size
    assert fingerprint_on_screen(dev) == Seed(MNEMONIC).fingerprint

    dev.tap("Wallet options")
    assert dev.screenshot().size == upright_size
    dev.tap("Passphrase")                        # a typing screen again: turned, as it was left
    assert dev.screenshot().size == turned_size
    assert "Letters, digits and symbols" not in dev.texts()   # the keys say it; it took two lines
    words_menu(dev)
    assert "Seed words" not in dev.texts()       # only Turn screen here
    dev.tap("Turn screen")
    assert dev.screen == "PASSPHRASE" and dev.screenshot().size == upright_size
    assert "Letters, digits and symbols" in dev.texts()   # upright it fits
    words_menu(dev)
    dev.tap("Turn screen")
    assert dev.screenshot().size == turned_size
    dev.cmd("tap 60 26")
    assert dev.screen == "WALLET_OPTIONS"
    dev.tap("Passphrase")
    dev.key("ABC")
    for letter in "TREZOR":
        dev.key(letter)
    assert field() == "TREZOR_"
    dev.tap_icon("EYE")                          # shown: the open eye hides it
    assert field() == "******_"
    dev.tap_icon("EYE_OFF")                      # hidden: the crossed-out eye shows it again
    dev.tap("Clear")
    assert field() == "_"
    for letter in "TREZOR":
        dev.key(letter)
    dev.key("OK")
    assert "Use this passphrase?" in dev.text() and "TREZOR" in dev.texts()
    dev.tap("Use")
    assert dev.screen == "WALLET" and dev.screenshot().size == upright_size
    assert fingerprint_on_screen(dev) == Seed(MNEMONIC, "TREZOR").fingerprint


def test_back_shows_the_word_entered_there(dev):
    """Enter words: Back shows the previous word in the field, not an empty
    one, and going forward again shows the words already entered after it.
    Leaving from the first word asks before the words are forgotten."""
    dev.tap("Enter words")
    field = lambda: next(t for t in dev.texts() if t.endswith("_"))
    type_words(dev, "crew marble private")
    assert "Word 4 of 12" in dev.text() and field() == "_"
    dev.back()
    assert "Word 3 of 12" in dev.text() and field() == "private_"
    dev.back()
    assert "Word 2 of 12" in dev.text() and field() == "marble_"
    dev.tap("marble")                            # as it was: the next one is still there
    assert "Word 3 of 12" in dev.text() and field() == "private_"
    dev.back()
    for _ in "ble":                              # changed: the ones after it stay
        dev.key("Del")
    for letter in "ke":
        dev.key(letter)
    assert field() == "marke_"
    dev.tap("market")
    assert "Word 3 of 12" in dev.text() and field() == "private_"
    dev.tap("private")
    assert "Word 4 of 12" in dev.text() and field() == "_"

    for _ in range(3):
        dev.back()
    assert "Word 1 of 12" in dev.text() and field() == "crew_"
    dev.back()
    assert "Discard these words?" in dev.text() and dev.screen == "ENTER_WORDS"
    dev.tap("Cancel")
    assert dev.screen == "ENTER_WORDS" and field() == "crew_"
    dev.back()
    dev.tap("Discard")
    assert dev.screen == "HOME"
    dev.tap("Enter words")                       # nothing is kept
    assert field() == "_"
    dev.back()
    assert dev.screen == "HOME"


def test_back_from_the_last_words_flips(dev):
    """Draw words: Back from the last word's coin flips shows the word drawn
    before it, and that word stays when going forward again."""
    words = "crew marble private market zoo vote wing year abandon able about".split()
    dev.tap("Create new seed")
    dev.tap("Draw words")
    field = lambda: next(t for t in dev.texts() if t.endswith("_"))
    type_words(dev, " ".join(words))
    assert "Last word" in dev.text()
    dev.back()
    assert "Word 11 of 11" in dev.text() and field() == "about_"
    dev.back()
    dev.tap("able")
    assert "Word 11 of 11" in dev.text() and field() == "about_"


def test_switching_network_asks_first(dev):
    """The watch-only key for another network is another wallet to a wallet
    app: it asks before it switches. Connect wallet has the single-key key
    only (a multisig key is on the Multisig screen)."""
    load_by_words(dev, MNEMONIC)
    dev.tap("Wallet options")
    dev.tap("Connect wallet")
    single = dev.read_qr()
    assert not any("multisig" in t.lower() for t in dev.texts()), dev.text()
    dev.back()

    dev.scroll_down()
    dev.tap("Network")
    dev.tap("Mainnet")                           # as it is: nothing to ask
    assert dev.screen == "WALLET_OPTIONS"
    dev.scroll_down()
    dev.tap("Network")
    dev.tap("Testnet")
    assert "Switch to Testnet?" in dev.text() and dev.screen == "NETWORK"
    dev.tap("Cancel")
    assert dev.screen == "NETWORK"
    dev.tap("Testnet")
    dev.tap("Switch")
    assert dev.screen == "WALLET_OPTIONS"
    dev.tap("Connect wallet")
    assert dev.read_qr() != single


def test_child_seed_from_the_keypad(dev):
    """Child seed: type a number on the keypad, confirm with its OK key, and
    Use it to sign with the child: no words shown, nothing to write down."""
    load_by_words(dev, MNEMONIC)
    dev.tap("Wallet options")
    dev.scroll_down()
    dev.tap("Child seed")
    assert dev.screen == "CHILD_INDEX", dev.text()
    dev.tap("3")
    dev.tap("OK")
    assert dev.screen == "CHILD_READY", dev.text()
    # The same child any BIP-85 tool derives from this seed and number.
    child = Seed(bip85.derive_mnemonic(Seed(MNEMONIC).root, 12, 3))
    dev.wait(500)
    assert fingerprint_on_screen(dev) == child.fingerprint

    dev.tap("Use it")
    assert dev.screen == "WALLET", dev.text()
    assert fingerprint_on_screen(dev) == child.fingerprint
    assert "CHILD #3" in dev.text()
    fingerprint, path, key = connect_wallet(dev)
    assert (fingerprint, key) == (child.fingerprint, child.key("84h/1h/0h"))
    wallet = Wallet.singlesig(key)
    psbt = wallet.create_psbt([wallet.fund(0, 50_000)], [(stranger_address(), 40_000)], fee=500, change_index=0)
    dev.tap("Scan QR")
    dev.scan(psbt.to_base64())
    assert dev.screen == "PSBT_OVERVIEW", dev.text()
    signed, _ = review_and_sign(dev)
    wallet.combine(psbt, signed)
    assert wallet.signers(psbt) == {child.fingerprint}


def test_child_seed_export(dev):
    """Export on Child #n: Phone wallet shows the child as a Standard SeedQR,
    the kind phone wallets such as BlueWallet read; Signing device as Compact;
    Words leads on to the New seed flow, whose Seed ready still offers Use it."""
    load_by_words(dev, MNEMONIC)
    dev.tap("Wallet options")
    dev.scroll_down()
    dev.tap("Child seed")
    dev.tap("3")
    dev.tap("OK")
    child = Seed(bip85.derive_mnemonic(Seed(MNEMONIC).root, 12, 3))
    dev.tap("Export")
    assert dev.screen == "CHILD_EXPORT", dev.text()

    dev.tap("Phone wallet")
    assert "Keep it private" in dev.text()
    dev.tap("Cancel")                            # back to the list, the child still there
    assert dev.screen == "CHILD_EXPORT", dev.text()
    dev.tap("Phone wallet")
    dev.tap("I understand")
    assert dev.screen == "CHILD_QR", dev.text()
    digits = dev.read_qr()
    assert " ".join(bip39.WORDLIST[int(digits[i:i + 4])] for i in range(0, 48, 4)) == child.mnemonic
    dev.back()

    dev.tap("Signing device")
    dev.tap("I understand")
    assert dev.read_qr(raw=True) == bip39.mnemonic_to_bytes(child.mnemonic)
    dev.back()

    dev.tap("Words")
    assert "Keep it offline" in dev.text()
    dev.tap("I understand")
    texts = dev.texts()
    words = [texts[i + 1] for i, t in enumerate(texts) if t.isdigit()]
    for _ in range(3):
        dev.scroll_down()
        dev.wait(500)
    dev.tap("Written down")
    assert " ".join(words) == child.mnemonic
    assert fingerprint_on_screen(dev) == child.fingerprint
    dev.tap("Use it")
    assert dev.screen == "WALLET", dev.text()
    assert fingerprint_on_screen(dev) == child.fingerprint


def test_passphrase_gives_its_own_wallet(dev):
    """A BIP-39 passphrase typed on the signer gives the wallet any other
    BIP-39 wallet derives from the same words and passphrase, signs for it,
    and leaving it empty goes back to the seed alone."""
    load_by_words(dev, MNEMONIC)
    dev.tap("Wallet options")
    dev.tap("Passphrase")
    dev.key("ABC")
    # TREZOR is the passphrase of every BIP-39 test vector (Trezor's
    # vectors.json, which BIP-39 links to), the same one the unit tests use.
    for letter in "TREZOR":
        dev.key(letter)
    dev.key("OK")                     # asks first, with the text to check
    assert dev.screen == "PASSPHRASE"
    assert "Use this passphrase?" in dev.text() and "TREZOR" in dev.texts()
    assert "6 characters." in dev.text()
    dev.tap("Cancel")                 # back on the keyboard, the text kept
    assert dev.screen == "PASSPHRASE" and "Use this passphrase?" not in dev.text()
    assert "TREZOR_" in dev.texts()
    dev.key("OK")
    dev.tap("Use")
    assert dev.screen == "WALLET", dev.text()
    assert "PASSPHRASE" in dev.text()
    with_pass = Seed(MNEMONIC, "TREZOR")
    assert with_pass.fingerprint != Seed(MNEMONIC).fingerprint
    assert fingerprint_on_screen(dev) == with_pass.fingerprint

    fingerprint, path, key = connect_wallet(dev)
    assert (fingerprint, path) == (with_pass.fingerprint, "84h/1h/0h")
    assert key == with_pass.key("84h/1h/0h")
    wallet = Wallet.singlesig(key)
    psbt = wallet.create_psbt([wallet.fund(0, 50_000)], [(stranger_address(), 40_000)], fee=500, change_index=0)
    dev.tap("Scan QR")
    dev.scan(psbt.to_base64())
    assert dev.screen == "PSBT_OVERVIEW", dev.text()
    signed, _ = review_and_sign(dev)
    wallet.combine(psbt, signed)
    assert wallet.signers(psbt) == {with_pass.fingerprint}

    dev.tap("Wallet options")
    dev.tap("Passphrase")
    dev.key("OK")                     # empty: back to the seed alone, once confirmed
    assert "Remove the passphrase?" in dev.text()
    dev.tap("Remove")
    assert dev.screen == "WALLET", dev.text()
    assert fingerprint_on_screen(dev) == Seed(MNEMONIC).fingerprint


def test_passphrase_layer_keys_and_ok_act_on_release(dev):
    """The layer keys and OK are keys like the rest: nothing happens while one
    is held, sliding off the keyboard calls it off, and lifting the finger
    acts once. Switching layers types nothing. A letter slid onto OK stays the
    letter."""
    load_by_words(dev, MNEMONIC)
    dev.tap("Wallet options")
    dev.tap("Passphrase")
    field = lambda: next(t for t in dev.texts() if t.endswith("_"))
    key = lambda k: next(w for w in dev.widgets() if w.kind == "key" and w.text == k)
    mid = lambda k: ((key(k).x1 + key(k).x2) // 2, (key(k).y1 + key(k).y2) // 2)
    for k in ["123", "#+=", "123", "#+=", "abc"]:
        dev.key(k)
    assert field() == "_"

    dev.cmd("press %d %d" % mid("123"))          # held: still the letters
    dev.wait(3000)
    assert dev.has_key("q") and not dev.has_key("1")
    dev.cmd("release")
    assert dev.has_key("1") and not dev.has_key("q")
    dev.key("abc")

    dev.key("x")
    dev.cmd("press %d %d" % mid("OK"))           # held, then slid off the keyboard: not applied
    dev.wait(3000)
    assert dev.screen == "PASSPHRASE"
    dev.cmd("press 120 %d" % (key("q").y1 - 60))
    dev.wait(200)
    dev.cmd("release")
    assert dev.screen == "PASSPHRASE" and field() == "x_"
    assert "Use this passphrase?" not in dev.text()

    dev.cmd("press %d %d" % mid("m"))            # slid onto OK: the letter, not OK
    dev.wait(200)
    dev.cmd("press %d %d" % mid("OK"))
    dev.wait(200)
    dev.cmd("release")
    assert dev.screen == "PASSPHRASE" and field() == "xm_"
    assert "Use this passphrase?" not in dev.text()
    dev.key("OK")
    assert "Use this passphrase?" in dev.text()
    dev.tap("Use")
    assert dev.screen == "WALLET", dev.text()


def test_largest_transactions(dev):
    """What the board's heap still signs: 60 inputs, and 16 outputs (15
    payments and change)."""
    wallet = linked_wallet(dev)
    for n_in, n_out in [(60, 1), (1, 15)]:
        psbt = wallet.create_psbt([wallet.fund(i, 500_000) for i in range(n_in)],
                                  [(stranger_address(j), 10_000) for j in range(n_out)], fee=300 * n_in)
        dev.tap("Scan QR")
        dev.scan_animated(psbt_parts(psbt, fragment_len=200))
        signed, _ = review_and_sign(dev)
        wallet.combine(psbt, signed)
        assert wallet.signers(psbt) == {Seed(MNEMONIC).fingerprint}


def test_out_of_memory_signing_says_too_big(dev):
    """70 inputs pass review but don't fit the board's heap while signing: the
    signer says it's too big (and what to do), not that it's invalid."""
    wallet = linked_wallet(dev)
    psbt = wallet.create_psbt([wallet.fund(i, 500_000) for i in range(70)], [(stranger_address(), 10_000)], fee=21_000)
    dev.tap("Scan QR")
    dev.scan_animated(psbt_parts(psbt, fragment_len=200))
    dev.tap("Check addresses")
    while dev.screen == "PSBT_OUTPUT":
        dev.tap("Next address" if "Next address" in dev.texts() else "Continue")
    dev.slide()
    assert dev.screen == "PSBT_ERROR" and "too big" in dev.text() and "fewer coins" in dev.text(), dev.text()
