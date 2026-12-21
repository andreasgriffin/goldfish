"""What the user does on the signer, step by step, shared by the tests."""
import re

from hostwallet import parse_key_export, read_psbt, seedqr


def fingerprint_on_screen(dev):
    """The fingerprint as displayed, e.g. "73c5 da0a", without the space."""
    shown = [t for t in dev.texts() if re.fullmatch(r"[0-9a-f]{4} [0-9a-f]{4}", t)]
    assert len(shown) == 1, dev.text()
    return shown[0].replace(" ", "")


def type_words(dev, mnemonic):
    """Enter words: type each word's letters until it is offered, then tap it."""
    for word in mnemonic.split():
        for letter in word:
            if word in dev.texts():
                break
            dev.key(letter)
        dev.tap(word)


def words_menu(dev):
    """New seed or Enter words: open the menu under the three dots at the right of the bar."""
    dev.cmd("tap %d 26" % (dev.screenshot().size[0] - 22))


def load_by_words(dev, mnemonic):
    dev.tap("Enter words")
    if len(mnemonic.split()) == 24:
        words_menu(dev)
        dev.tap("24")              # Seed words 12 | 24
    type_words(dev, mnemonic)
    assert dev.screen == "WALLET", dev.text()


def load_by_qr(dev, mnemonic, compact=False):
    dev.tap("Scan")
    dev.scan(seedqr(mnemonic, compact))
    assert dev.screen == "WALLET", dev.text()


def set_network(dev, network):
    """On Wallet options: pick "Mainnet" or "Testnet" for the watch-only key."""
    dev.scroll_down()
    if network not in dev.texts():   # the Network row's subline names the current one
        dev.tap("Network")
        dev.tap(network)
        dev.tap("Switch")            # back on Wallet options, at the top
    else:
        dev.scroll_up()


def back_to(dev, screen, most=4):
    """Tap Back until `screen` shows, at most `most` times."""
    for _ in range(most):
        if dev.screen == screen:
            return
        dev.back()
    assert dev.screen == screen, dev.text()


def connect_wallet(dev, multisig=False):
    """Wallet -> Wallet options on testnet, then Connect wallet for a
    single-sig wallet, or Multisig -> Show public key for a multisig one. Returns
    the key the wallet app reads from the signer's screen, and leaves the
    signer on Wallet."""
    dev.tap("Wallet options")
    set_network(dev, "Testnet")
    if multisig:
        dev.tap("Multisig")
        dev.tap("Show public key")
    else:
        dev.tap("Connect wallet")
    export = dev.read_qr()
    back_to(dev, "WALLET")
    return parse_key_export(export)


def address_on_screen(dev):
    """An address as displayed, in groups of four, put back together."""
    texts = dev.texts()
    at = texts.index("ADDRESS") + 1 if "ADDRESS" in texts else next(i for i, t in enumerate(texts) if t in ("tb1q", "bc1q"))
    chunks = []
    for t in texts[at:]:
        if not re.fullmatch(r"[a-z0-9]{1,4}", t):
            break
        chunks.append(t)
    return "".join(chunks)


def verify_address(dev, shown):
    """Wallet -> Scan QR with the address QR `shown` by the wallet app.
    Returns the result screen's text."""
    dev.tap("Scan QR")
    dev.scan(shown)
    assert dev.screen == "VERIFY_RESULT", dev.text()
    dev.wait_for(lambda: "Done" in dev.texts(), what="the address search")
    result = dev.text()
    dev.tap("Done")
    return result


def review_and_sign(dev, skip_frames=0):
    """From Review: step through every output, slide to sign, and scan the
    signed transaction off the screen, joining its animation `skip_frames`
    frames in. Returns it, with the texts of each screen passed on the way
    for the test to check."""
    seen = [dev.text()]
    dev.tap("Check addresses")
    while dev.screen == "PSBT_OUTPUT":
        seen.append(dev.text() + "\n= " + address_on_screen(dev))   # the address in one piece, for the test
        dev.tap("Next address" if "Next address" in dev.texts() else "Continue")
    assert dev.screen == "PSBT_SIGN", dev.text()
    seen.append(dev.text())
    dev.slide()
    assert dev.screen == "PSBT_SIGNED", dev.text()

    def next_frame():
        frame = dev.read_qr()
        dev.wait(200)
        return frame

    dev.wait(300 * skip_frames)   # the signed QR's frames last 300 ms on average
    signed = read_psbt(next_frame)
    dev.tap("Done")
    return signed, seen
