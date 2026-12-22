# RP2350 signer firmware

Firmware for a stateless, camera-based Bitcoin signer on the Waveshare
RP2350-Touch-LCD-2 (RP2350A, 16MB flash, 2" 240×320 touch screen, OV5640
camera connector). The board has no Wi-Fi or Bluetooth hardware.

Status: seed loading (written words, typed words or a SeedQR), BIP-39 passphrases, new seeds, xpub export and
PSBT review/signing (single-sig and multisig) work in the simulator. On the board, the camera reads seed, descriptor and animated PSBT QRs, and a
2-of-3 multisig with Sparrow 2.5.2 on signet was set up, signed and broadcast, and single-sig
transactions have been signed with Sparrow, on mainnet too. No paid audit; see
[the prompt on the website](https://goldfish.getalby.com/#verify) to check it yourself.

![Seed flow in the simulator](docs/screens/flow.png)
![Transaction flow in the simulator](docs/screens/flow_psbt.png)
![Verify address in the simulator](docs/screens/flow_verify.png)
![New seed in the simulator](docs/screens/flow_new_seed.png)
![Enter words and back up as QR in the simulator](docs/screens/flow_restore_backup.png)
![Multisig in the simulator](docs/screens/flow_multisig.png)

## How it works

Seeds come in as a photo of the written words (below), as
typed BIP39 words (or their numbers, 0001 to 2048), as a SeedQR (Standard or Compact, 12 or 24 words, the
format SeedSigner uses; like SeedSigner, Compact is taken only from a byte-mode
QR, so a numeric or alphanumeric QR of 16 or 32 characters is no seed), or are made on the device. A BIP-39 passphrase can be added after loading.
The seed lives in RAM only: Forget seed or unplugging removes it.

1. Home: Scan (written words, or a SeedQR), Enter words, or New seed. The top left corner shows Wi-Fi,
   Bluetooth and USB crossed out: the board has no radio, and the firmware has
   no USB stack, so USB-C is power only (until Restart into the bootloader, see Flash).
2. Wallet: the home screen once a seed is loaded, shaped like Home: the logo,
   "Ready to sign", and the fingerprint to check against your wallet app (with
   a chip for a passphrase or a multisig wallet). A fingerprint icon marks the
   fingerprint on every screen that shows one. Scan QR for everyday use, and
   Wallet options for the rest:
   Connect wallet, Passphrase and Multisig, then Back up and Child seed,
   then Network and Forget seed; the list scrolls
3. Scan QR: one scanner for a transaction to sign, an address to verify, or a
   multisig descriptor; the device tells them apart by their format. A tap on
   the picture (or the `1x` chip in its corner) zooms in 2x, for a code too
   fine for the whole view, such as a descriptor printed on paper; every
   scanner starts at 1x. The shutter starts short, which keeps animated QRs
   on a screen sharp; after a second without a read it may stay open as long
   as Scan seed's (up to 40 ms), which paper in room light needs, until the
   next read
4. Connect wallet (titled Your public key): shows the native segwit xpub as
   `[fingerprint/84h/0h/0h]xpub…`, readable by Sparrow (always spelled `xpub`,
   not `zpub`: the path says it is native segwit, and Nunchuk reads no `zpub`), with the start and end of the key under the QR and the
   line "Tap for extra details". A tap anywhere under the top bar shows
   everything in the QR: fingerprint, path and the whole key in groups of four. Network in Wallet options switches it to testnet
   (`[fingerprint/84h/1h/0h]tpub…`), which also serves signet.
   The choice is kept in RAM, so every boot starts on mainnet. Signing and
   Verify address don't use it: they read the network from the PSBT or the address.
   Switching the network asks first: to a wallet app it is another wallet.
   Connect wallet is for a single-key wallet only; a multisig key is on the
   Multisig screen
5. Verify address: tap Scan QR and show it a receive
   address (plain or `bitcoin:` URI) from your wallet app; the device checks the first 500 receive and 100 change
   addresses of this seed and says which one it is, or that it isn't yours;
   the amount a URI asks for (`amount=`) is shown too, or flagged if it isn't valid.
   With a multisig wallet loaded (or held for this seed without the passphrase
   now set), this seed's own single-key address isn't shown
   as verified but as "Single-key address": money sent there has no cosigners
6. Sign transaction: tap Scan QR and show it a PSBT
   (animated UR `crypto-psbt`, or a single base64 frame), review the amount, fee and change, check each output's
   address, slide to sign, then show the signed PSBT as an animated UR: 30-byte
   fragments (SeedSigner's size) in alphanumeric mode at ECC low, so each frame
   is a 33-module QR at 5 px a module, a new one every 250 or 350 ms in turn (a
   wallet sampling at a fixed period, like Sparrow every 200 ms, can't lock in
   step and keep catching the change). Tap the QR, or the full-screen
   button at the top right, to fill the screen:
   6 px modules (about 0.76 mm) on black, which a laptop webcam can focus on in
   a dim room; tap again to go back. After the
   plain fragments come fountain-coded mixes of them, as Sparrow and SeedSigner
   send, so a wallet that missed a frame doesn't wait a whole loop for it.
   A signed PSBT past 64 of those parts (about 1.9 KB, say several inputs with
   their previous transactions) goes in 256-byte parts instead: a 69-module
   QR, each module 2 px on the Signed screen and 3 px full screen, with one
   fixed mask and a new frame every 150 or 200 ms. A webcam held still close
   to the screen reads them (Sparrow at 480p too): at 2 px, 5.8 KB in about
   12 s in Sparrow and 8 s in the companion, which sets the webcam's focus
   and exposure for the screen (`docs/dense-qr-test.md`).
   Full screen, zoom-out and zoom-in buttons above the QR change how fine
   the frames are, for a webcam that can't read what the signer picked. It
   opens at 6 px a module (3 px for those 256-byte parts); zoom out goes
   down the scale and zoom in back up, 6, 5, 4, 3, 2 px (24, 62, 132, 256
   and 690 bytes a part: a 33-, 41-, 53-, 69- or 105-module QR, each as wide
   as the screen takes), each button greyed at its end. Coarser frames are
   easier to read and take more of them; at a size that would take more
   than 128 parts the screen says it's too long to show that large, in the
   QR's place. The 2 px size is new
   and untried with wallet apps and webcams: a part of 690 bytes is more
   than Goldfish itself reads (256). An x in the other corner goes back, as
   a tap anywhere does, to the Signed screen's own frames.
   In Sparrow, set the QR density to Low (in versions up to 2.2, the
   "Decrease Density" button; Sparrow remembers it): Medium and High codes are too dense
   for the camera's 240x180 picture, and their fragments (over 256 bytes)
   aren't accepted. A long press on the camera picture shows the scan speed:
   frames per second, QR codes decoded per second, and quirc's time per frame
   (average and slowest).
   A PSBT can be up to 16 KB in at most 128 fragments, and have up to 16
   outputs. At Sparrow's Low density (80-byte fragments) that makes about 10 KB:
   some 45 single-sig inputs, or 20 of a 2-of-3 multisig, with small previous
   transactions attached, which several inputs need (see PSBT review below;
   Sparrow sends them when Goldfish's key was added as Krux). On a board,
   scanning takes about 0.75 s per 80-byte fragment: some 25 s
   for 10 coins, 100 s for 40. With
   larger fragments the heap signs up to about 65 single-sig inputs, or 30
   multisig ones. A bigger one is refused, as soon as its first part is read
   or when the signer runs out of memory, with what to do: select fewer coins
   in the wallet app to split it into smaller transactions.

Brightness: on any screen, drag down from the top edge for a panel with a
brightness slider (1 to 100%, finer at the dim end); tap below it or drag it
back up to close it. While it's open the screen stays at 10% or more, so a
setting too dark to see can always be undone; below 10% it applies on closing. In a dim room a webcam overexposes a QR at full
brightness: turn it down. Like everything else it's kept in RAM only:
full brightness again after unplugging.

Screensaver: a minute untouched on Home or Wallet and the goldfish swims
about, blowing the odd bubble and now and then thinking out loud ("Where was
I?"), with the backlight at 10% (or the setting, if lower), which also hides the fingerprint.
A tap brings the screen back at the set brightness and presses nothing.

Enter words restores from a words backup: type each word. It starts at 12;
the three dots at the right of the bar open a menu, where Seed words 12 | 24 changes the length on any word and keeps
the words entered (back to 12 past word 12 goes to word 12 and keeps the
words after it, so switching back to 24 brings them back). The keyboard
only offers letters that lead to a word and, on the last word, only words
with a valid checksum. The seed loads right away. Back shows
the word entered on the screen before, to accept again or change, and going
forward again shows the words already entered after it; Back from the first
word asks before they are forgotten.

For a metal backup of word numbers (stamped, or punched as dots in washers),
Type by 123 in Enter words' menu turns the keyboard to digits: a word's number is its place in the BIP-39
word list, counted from 1 (`abandon` is 0001, `zoo` is 2048). Four digits offer
the one word with that number, to check and tap; only digits that lead to a
word are on, and on the last word only numbers that fit the checksum. Back
shows the number entered there, Type by abc turns back to letters, and the keyboard
stays as it was left for the next word.

![Enter words, a word by its number](docs/screens/26c_restore_numbers.png)

The two screens with a keyboard, Enter words and Passphrase, can be turned
(Turn screen in the menu under the three dots at the right of the bar): the screen goes on its side (320×240, the upright
screen's right edge on top), where the keys are about a third wider, and back,
keeping what was typed. Turned, the field sits in the bar beside the back arrow
(Enter words shows "3 of 12" right of it; a long passphrase shows its end), and the
confirmations come up the same way. The choice is kept in RAM until the cable
comes out, so the next word and the next typing screen open as the last one
was left; every other screen is upright.

![Enter words' menu](docs/screens/26c_restore_menu.png)
![Enter words turned on its side](docs/screens/26b_restore_turned.png)

Scan seed reads a handwritten backup, on any paper (plain, ruled, a printed card; one or more
columns; numbered or not). A SeedQR is also read, as soon as it is in view. For written
words, fit the page in view and hold still: after about 4 seconds with no QR
finder pattern in view and at least 8 words found on the preview (checked at
most twice a second), the device
takes one picture; "Hold still" shows only from then until the camera is done.
Under the preview sits a camera's shutter: while the view holds still, the
shutter's ring fills; moving starts it over, and a ring that fills on no words says "No words found
yet" until the view changes. For hands that can't hold still that long, a tap
on the shutter, or anywhere on the preview, takes the picture at once. A status
(a QR that isn't a seed, a picture that failed) takes the shutter's place until
the view moves. It
then takes one picture and finds the words (`src/app/page_reader.cpp`: the paper's
brightness, how dark the page's darkest strokes are (so a hard pencil or a thin pen
still counts as ink, in a washed-out picture too), the photo's tilt, ruled and margin lines erased, the letter height (the median
blob's, each blob counted by its ink, so a blurry still's camera grain doesn't
shrink it until real letters count as too tall), two rows that blur runs together
cut apart (a blob twice a letter tall, and 1.7 times the letters beside it, cut at
a thin neck between the rows), blobs of ink grouped into words, a row number joined to its word, the corners and edges of
a card or page on a dark table (and the table itself, darker bands on it
included) and a heading over the list (a printed card's
"FINGERPRINT" label, a title) left out, reading order by columns then rows, a column starting where several words start: columns are left-aligned, so a long word under the next column, a word broken into pieces, printed row numbers that stick to some words and not others or stand apart from all of theirs, two words run together across a column, a title centred over the list and a fingerprint written above it move no word out of its slot), takes a second picture twice as sharp while you hold still (about
a second) and cuts each word's strip from it, where the word really is in that
later frame: around each word it is slid against the first picture, up to 6
preview pixels each way, and the best match wins (a hand moves between
frames, and the camera's two sizes needn't line up exactly). The first
picture is small and misses faint letters, most often at a word's ends, so
each word's box then grows along its row to the ink the sharper picture shows
within a row height of it, where that ink is a stroke at least a quarter of the
row high (not camera grain, or a ruled line or a dark band of the sensor's
running a little off the row, which would carry it on to the picture's edge;
never into the next piece of the row: two pieces
of one word, or a row number found apart from its word, are left as they are).
In dim light the camera on Scan seed may expose up to 40 ms (other scans keep
10 ms for animated QRs); once its gain is at the top as well, the first picture
is the mean of 2 to 8 frames, more the darker it is (each ~45 ms, while you
hold still), and the strips are cut from it, because the sharper picture would
be as noisy as one frame. On the board, five handwritten cards at gain 15.5x
read 20% of their words from one frame and 48 to 65% from 4 to 8, none wrong.
Words found then
shows the first picture with each word boxed (amber: a gap where a word should
be) and how many there are, so a blurry, dark or badly framed picture is
retaken before the slow part; the camera is done by then. More than 40 found
is no seed (in dim light noise reads as ink and the rows break into dozens of
narrow boxes): no picture is taken, and Scan seed stays live with "More light,
fill the view" over the preview (if only the sharp still has that many, it
goes back there with the same line). Read reads each strip
as a whole word (`src/app/word_reader.cpp`: a small int8 network, 138k weights, trained on synthetic strips and words
from AI-generated photos of written seeds by `handwriting/train_words.py` and exported by `handwriting/export_words.py`;
see `handwriting/README.md`,
gives letter probabilities across the word; every BIP-39 word and its first 4
letters is scored by its best path through them, and the best is offered only
if it clearly beats the next).

The experimental Haller-2 Lite engine and its network self-tests are described
in [haller/README.md](haller/README.md). They are not used by the signer;
Scan seed continues to use Goldfish's existing handwriting reader.

Then Check words lists the words found, in order, with "?" where one couldn't
be read (a piece as narrow as a stray, kept for a short word that reaches up
and down like "day", is listed only if read, unless it sits where a word is
missing); such a word's screen still offers its best reading as a one-tap
"Best guess, if it matches" (in poor light the reader is often right but not
sure enough to fill it in itself). When more pieces are found than the seed has
words, those that can't be words of it go first, so the words keep their
places: unread pieces (those set apart from the columns first, then the
narrowest), then a word read apart from the columns (a title, a note). A word
read in a column, or a row where a word is missing, always stays; if dropping
the others isn't enough, nothing goes, nor on a page taken for 12 words with
more than 16 pieces (it may hold 24). A word too faint to be found at all still gets its place: a column
whose rows skip one (or a shorter column next to longer ones) gets a "?" row
there, with that part of the photo as its picture, when the page has fewer
words than the backup. Tap a word to see its own picture from the photo and
change it, remove it (a heading, a passphrase line), or add a missing word
before it. The button at the bottom always names the next step (Fix word 7, Add
word 24) and becomes "Matches my backup" only once there are exactly 12 or 24
words with a valid checksum; nothing goes in without it. The last word is read
like the others, not forced to fit the checksum, since a checksum that doesn't
match is how a misread word further up shows; if it couldn't be read while all
other words are known, its screen offers the word that fits, read again from
its picture among only those, when one leads clearly. A last word that was read
(or typed) gets no such offer: the misread could be any word, and a word that
merely fits would make one wrong word a valid seed with two. Scan seed has a "Written
words instead?" link for anyone who points the QR scanner at paper. The
reader's own test (`handwriting/`: 60 shots of cards with 12 test words
written by hand, taken with the board's own camera and put through its steps)
puts 62% of the words in their place. In bright light or daylight that is 95%
for block capitals and 22% for joined-up lowercase; in dim light 34%. It offered 2 words
that weren't on the card, read every word on 19 of the 60 shots, and left the
rest to fix. On 24-word pages the last strips often don't fit in
memory; real text that isn't a seed word is sometimes read as one. The simulator, which does as the board does (the image file fitted into
240x180 and 480x360), reads 15 of the 24 words on its demo page. The board finds them on what its
preview shows (the middle 240x180 of each frame; the rows above and below were
never on screen), then switches the camera to 480x640 and takes that view in
bands of rows (it can't hold a whole one), as few as fit in the heap (up to
96 KB), keeping only each word's strip; the strips go where the first picture
was. On the board this is untested: the band capture, its timing and the
reading speed are unmeasured.

Passphrase (in Wallet options) opens a keyboard for a BIP-39 passphrase (the "25th word"):
letters, digits and all ASCII symbols, up to 64 characters, with an eye in the
bar that hides the text (crossed out while it is hidden) and shows it again. Every key, the layer keys and OK included, acts when the finger
lifts and doesn't repeat while held, so Del takes one character a tap; Clear
in the field empties it. OK shows the passphrase once more, in full, to confirm: every passphrase
gives a wallet, so a typo can't be told from the right one afterwards. Then the
key is derived again ("Loading…" while it does), back to Wallet with the
fingerprint of seed plus passphrase, to check against the wallet app.
An empty passphrase removes it, also once confirmed. The
device keeps only the derived key, not the passphrase; both go with Forget seed
or unplugging. Signing, Verify address, Connect wallet and Child seed
then all use the passphrase wallet. Back up still writes the seed alone:
the passphrase is never part of a backup. Characters outside ASCII and a
passphrase QR aren't supported.

New seed makes a 12-word seed (Seed words 12 | 24 in the menu under the three dots for 24;
12 again when opened from Home) and its backup. Seed ready offers Use it, which
loads it, or Enter words, which drops it and types it in again from what you
wrote, which tests the backup. The device has no RNG of any kind, not even in tests: every bit
comes from the user and can be re-checked offline.

- A dice, coin or number key keeps its pressed colour for half a second after
  the finger lifts: the finger covers the key until then, and this shows which
  one registered.
- Dice: 50 rolls for 12 words, 99 for 24; coins: 128 or 256 flips (heads = 1). The input
  string is hashed with SHA256, same as SeedSigner and bitcoiner.guide/seed,
  so the result can be checked there.
- Draw words: e.g. from a box. Type the first 11 words (23 for 24), then flip a
  coin for each of the 7 free bits of the last word (3 for 24). The
  flips are the bits themselves, so the last word can be checked by hand.

Once the last roll or flip is in (not before: stats shown while typing nudge
people to "fix" their numbers), a few statistical tests look for rolls a
person made up (`src/app/entropy_check.cpp`). If one fires, "These rolls look
made up" offers Start over or "I really rolled these", which carries on as
usual. It's advice only: the seed is always the hash of exactly what was
typed. Each test gives a p-value, multiplied by the number of tests
(Bonferroni) and flagged below 0.01:

- Dice: the step from one roll to the next (mod 6) uneven, which catches
  counting and cycling; the same face again 2 to 12 rolls later too often for
  some gap (a repeating sequence); the same face twice in a row too often or
  too rarely (people avoid repeats); the longest run of one face too long
  (exact); face counts too uneven or too even (chi-square, both tails).
- Coins: heads and tails switching too often or too rarely, the same flip 2 to
  12 flips later too often, the longest run too long, heads too far from half.
- The last word's 7 flips under Draw words are too few to judge.

On fair input (200,000 simulated sequences per length, measured outside the
repo since it keeps no RNG) the warning shows for 0.7% of 50 rolls, 0.8% of
99, 0.7% of 128 flips and 0.7% of 256. It caught every simulated sequence
without repeated neighbours, every one with face counts 9, 9, 8, 8, 8, 8, and
98% of coin flips never run longer than two.

Then an offline warning, the words to write down on one scrolling list ("Written down" works once
it has been scrolled to its end), and the fingerprint to write on the backup ("Seed ready" only shows with it). Use it loads the seed (-> Wallet); Enter words
wipes it and opens Enter words at the seed's length (12 or 24), so the seed is loaded from what you wrote, which checks the backup.

Back up lists the ways to copy a seed off the device: Words, SeedQR,
Word numbers and Hole punch. It is in Wallet options, for whatever seed is loaded, and on Seed ready
for a seed just made ("More ways to back up"; the seed still isn't loaded, and
leaving the menu comes back to Seed ready). Each way starts with the offline
warning.

Words is the same list of words a new seed shows, for paper or for letter
stamps on metal (the first four letters of a word are enough to type it back
in); "Written down" goes back to Wallet options, or to Seed ready for a seed
just made.

Word numbers shows every word as its place in the BIP-39 word list, counted from 1
(`abandon` is 0001, `zoo` is 2048) and always four digits, with the word beside
it to check against: for stamping numbers into metal. They are not the numbers
inside a SeedQR, which count from 0.

Hole punch draws the seed as center punch dots for steel washers, one washer
per word, so nobody has to work the dots out. Five pages come first: what it
takes (a washer per word, stainless, M8 or larger; an automatic center punch;
paper and a pen), where a word's number comes from (its place in the BIP-39
word list), how a word becomes dots (its number, 0001 to 2048, one digit
per quarter, clockwise), the 12 o'clock dot (punched first, by the edge, which
no other dot goes near: it marks the front) and the back (the word's place in
the seed, as that many dots). Their example is `zoo`, 2048, never the seed's
own word. Then each washer has two screens: its front, with the word, its
number digit by digit, the dots on the cross that is drawn on paper and each
quarter's digit in its corner; and its back. The drawing is a guide to how
many dots go where, not to scale; `washer.cpp` has the layout.

SeedQR copies the seed onto a paper
QR card: a Compact SeedQR (21×21 for 12 words, 25×25 for 24)
shown whole, then copied one part (5×5 squares) at a time, labelled with column letters
and row numbers like the card's grid (21×21 splits 5+5+5+6, so no thin
edge parts). Each part shows one ring of its neighbours greyed, to line up
with what is already on the card; squares a card template pre-prints (the finder
squares, the timing lines, the fixed dark module, and the alignment square on
25×25) are hatched. The blank cards in [`cards/`](../cards) (12 or 24 words) come with
them printed. Scanning the finished card checks it.

Child seed derives a [BIP-85](https://github.com/bitcoin/bips/blob/master/bip-0085.mediawiki)
child of the loaded seed (BIP39, English, 12 words, child number 0 to
2147483647) and shows its fingerprint. The same seed and number always give the
same child, so signing with it needs no words written down: Use it loads the
child in place of the seed, and Wallet shows a CHILD #n chip. The seed, its
passphrase and its multisig wallet are gone from RAM until the seed is loaded
again. Export hands the child to another wallet instead, from a list: Words
goes on like a new seed (warning, words, then its fingerprint, with Use it
there too); Phone wallet shows it as a Standard SeedQR (numeric, 25×25: the
kind BlueWallet's import code reads, as it skips Compact; not yet tried with
the app) and Signing device as a Compact SeedQR (21×21), each after a warning.
Leaving the flow wipes the child.

Amounts follow [BIP177](https://github.com/bitcoin/bips/blob/master/bip-0177.mediawiki)
and [bitcoin.design](https://bitcoin.design/guide/designing-products/units-and-symbols/):
whole bitcoins with the ₿ symbol (`₿150,000,000`), with the legacy BTC value
(`1.5 BTC`) under each headline amount for checking against wallets that still
show BTC. A long amount shrinks, then moves under its label; it's never
truncated or drawn over other text.

Review follows SeedSigner's rules: every input must belong to the loaded seed,
change counts as change only if the seed re-derives that exact output script,
and an output that claims our fingerprint but doesn't verify blocks signing.
"Belongs" means the seed re-derives the input's script at every path the PSBT
gives for our fingerprint (BIP84 paths for single-sig); a multisig input's
witness script must also be the descriptor's.

An output of ours says which of the wallet's two lists it is on and where:
`CHANGE ADDRESS #3` or `RECEIVE ADDRESS #3` above the address, numbered as
Verify address numbers them. Any other output says just `ADDRESS`.

An address of ours also has to be where a wallet app will look for it. The
device keeps nothing, so it goes by the transaction: wallet apps scan 20
addresses past the last one used (BIP 44's gap limit), and an input at index n
shows the wallet got that far. Change or a receive address of ours at index 100
or more, and more than 20 past every input in its account (on either chain:
receive and change indexes grow at their own pace), is shown in amber with a
warning and its derivation path, with Cancel next to Continue; the overview's
Change turns amber too. Below 100 a wallet app finds it with a raised gap
limit. From index 1000 on it is warned about whatever is spent, so a coin sent
to a high index can't vouch for the ones after it. Single-sig change or a
receive address in an account none of the inputs is from is refused.

With more than one input, every input must come with its full previous
transaction, and its amount is checked against it. A segwit signature covers
only its own input's amount, so otherwise a wallet app could ask twice for one
payment, each time giving a different input's amount falsely, and combine the
valid signature of each round into a transaction with a fee neither review
showed. A lone input may come without: given falsely, its amount makes its
only signature invalid. Sparrow's QR leaves previous transactions out for segwit wallets,
except to Krux and Jade keystores when there is more than one input (2.5.7 does;
2.5.2 never sent them). It doesn't list Goldfish, so add Goldfish's key in Sparrow as an
airgapped hardware wallet, Krux, whose import reads Goldfish's key QR (Jade's doesn't).
With a watch-only key instead, a payment that spends one coin signs, and one that
spends several is refused, saying the wallet app must include previous transactions. Dove (`companion/`)
sends previous transactions whenever several coins are spent. A transaction without outputs,
an input that is already finalized, a full previous transaction that isn't the
one spent or disagrees with the witness UTXO, and a redeem script (or a witness
script on a single-sig input) are refused as invalid. More than 16 outputs are
refused too, since review couldn't show them all, and so is a sighash other
than ALL, which would leave outputs or inputs out of the signature. So is a
payment to a script with no address (bare multisig, P2PK, coins burnt to
`OP_RETURN`): the screen couldn't show where it goes. An `OP_RETURN` of zero
moves nothing and is still signed, shown as a non-standard output. A payment
to an address that isn't P2PKH, P2SH, P2WPKH, P2WSH or P2TR is refused as
well: other segwit versions and lengths (`bc1z…`, a `bc1p…` that isn't 32
bytes) have an address but no spending rules yet, so coins sent there are any
miner's to take. When no key path of an input
is ours, the screen tells two causes apart: another seed's ("for a different
wallet"), or our key with fingerprint `00000000` (its path derives our key) or
no fingerprint or key path at all, which is what wallet apps write when they
hold the key as a bare xpub without its origin; that one asks to add the key again from Connect wallet, which gives
`[fingerprint/path]`. Either way nothing is signed. After signing, every
signature of ours is checked against the reviewed amounts and our own scripts,
and nothing is shown if one doesn't match.
High fees are flagged, as
[bitcoin.design](https://bitcoin.design/guide/daily-spending-wallet/sending/)
asks, by share of the amount sent and by rate (the thresholds are ours).
10% of the amount or 50 ₿/vB shows the fee in amber with a note on Confirm;
50% or 500 ₿/vB turns the fee, total, card and slider red. Neither blocks
signing, since sweeping dust can legitimately cost that much.
Native segwit only, single-sig or multisig, mainnet or testnet (from the PSBT's
derivation paths, or the multisig descriptor's keys). A PSBT whose inputs mix
mainnet and testnet paths (coin type `0'` and `1'`) is refused, since one network
decides every address shown. BBQr input isn't supported yet.

Multisig is `wsh(sortedmulti(...))`, up to 15 keys, with the loaded seed as one
cosigner. The device needs the wallet's output descriptor, because a PSBT alone
can name any cosigner keys next to ours:

- Wallet options -> Multisig is its own screen, not a mode: the rest of the
  device works as before, and one seed can hold a single-key wallet and be a
  cosigner. With no multisig wallet loaded it has three rows:
  - Passphrase: the same setting as in Wallet options, first because the key
    shown and the wallet loaded both depend on it
  - Show public key: this seed's key to add to a new wallet in the wallet app,
    `[fingerprint/48h/0h/0h/2h]xpub…` (BIP-48, native segwit; `48h/1h/0h/2h`
    and `tpub…` on testnet, from the Network setting). Only the standard path
  - Load multisig: the scanner, for the finished wallet's descriptor. Scan QR on
    the Wallet screen takes it too
  With a wallet in use it shows that wallet: M of N, every key's fingerprint
  with "This seed" marked, and the first address; Show public key, now the key at
  the path the descriptor gives for this seed (not the standard one, and not
  from the Network setting); and Leave multisig
- Show the descriptor QR to the scanner: as
  plain text, as a `crypto-output` UR (BCR-2020-010, sortedmulti with HD keys),
  or as text in a `bytes` UR. The multisig setup file Coldcard made, which
  other wallet apps export too (`Policy: 2 of 3`, `Format: P2WSH`,
  `Derivation: m/48'/0'/0'/2'`, then `fingerprint: xpub` per key; `Zpub`/`Vpub`
  read too), is taken the same ways, as plain text or in a `bytes` UR, and
  checked as the descriptor it describes. Comment lines (`# ...`) before a
  descriptor are skipped, as in a "Coldcard" descriptor export. `/<0;1>/*`, `/{0,1}/*` and `/0/*` are all read as
  receive 0, change 1, and so is a `crypto-output` key with no children, the way
  Sparrow shows it (pick UR, not BBQr). A checksum, if there is one, must be right
- The seed must really be one of the keys: the key at the origin path the
  descriptor gives for our fingerprint has to be the xpub written there
- A screen then shows M of N, every key's fingerprint and the first receive
  address, and asks to check that address in the wallet app and on another
  cosigner (on N−M others when that's more than one: an app that swapped
  keys needs M of its own, and each device checks only its own key). A fingerprint is only a label the descriptor sets: a wallet app
  could put its own key under a cosigner's fingerprint and this screen would
  look the same, in Goldfish and in that app. The first address can't:
  another cosigner's device, or a backup sheet made before, shows a
  different one. Only "Use wallet" makes the device
  use it; leaving the screen drops it. Use wallet goes back to the Multisig
  screen when the scanner came from there, otherwise to the scanner
- One wallet at a time: while one is in use the scanner doesn't take another
  descriptor ("A wallet is in use", leave it first) and says "Already in use"
  for the same one, so nothing quietly changes what the device signs for.
  A wallet waiting for another passphrase counts too: Leave multisig takes
  Load multisig's place until it's left
- A passphrase has to be entered before the descriptor is scanned or the key
  is shown: the descriptor names the key the seed gives with it. When the
  seed isn't one of the keys and no passphrase is set, the scanner asks once whether there is
  one, with a way to Passphrase and back to the scanner
- From then on the Sign scanner takes that wallet's transactions (inputs and
  change must be scripts the descriptor derives, not the PSBT's own witness
  scripts) and the Verify scanner its addresses. A multisig transaction
  without a confirmed descriptor is refused
- The device adds its one signature; other cosigners' signatures stay in the
  PSBT. It doesn't combine or finalize: the wallet app does
- The descriptor is kept in RAM only and belongs to the key it was checked
  with: it isn't used with another seed or another passphrase (the Multisig
  screen then says "A wallet is loaded for another passphrase", and the
  wallet is back with that passphrase), and wiping the
  seed or unplugging drops it, so it is scanned again next time
- Leave multisig, on the Multisig screen while a wallet is in use, drops
  the descriptor and keeps the seed. It asks first. After it the wallet's
  transactions and addresses are refused again
- A descriptor whose keys lack `[fingerprint/path]`, or whose fingerprints
  are `00000000` where ours should be, says "Key fingerprint missing": the
  wallet app has to add the keys again with their origin

Not supported: `multi` (unsorted), `sh(wsh(...))` and `sh(...)` multisig,
taproot, miniscript, keys without an origin, Specter's wallet file format, and
a setup file whose `Format` isn't `P2WSH` (Coldcard reads none as P2SH) or
that has a line other than `Name`, `Policy`, `Format`, `Derivation` and the
keys. `Policy` or `Format` twice is refused as damaged.

## Stack

- PlatformIO with the Arduino core for RP2350 (earlephilhower/arduino-pico)
- LVGL 9.2 for the UI
- libwally-core for BIP39/BIP32/PSBT, pinned by commit in `platformio.ini` and
  built without Elements from its single-file amalgamation (`lib/wally`)
- quirc for QR decoding (vendored in `lib/quirc`)
- Inter, Rethink Sans and JetBrains Mono, converted for LVGL (`src/app/fonts`, SIL OFL)

## Build

PlatformIO, the version `.github/requirements/platformio.txt` pins by hash, in
its own Python environment. Not your distribution's package:
`apt install platformio` is too old to run.

```bash
python3 -m venv ~/pio && ~/pio/bin/pip install --require-hashes -r ../.github/requirements/platformio.txt
~/pio/bin/pio run
```

The firmware ends up at `.pio/build/rp2350_touch_lcd_2/firmware.uf2`.

The build is reproducible: the same commit gives a byte-identical
`firmware.uf2`, built in the image [`Dockerfile`](Dockerfile) makes, or with `pio run` on Linux x86_64 whatever the checkout path. On
Windows and macOS `pio run` gives another file (other builds of the compiler).
[`REPRODUCIBLE.md`](../REPRODUCIBLE.md) has the steps to check a release.
The platform, Arduino core, toolchain, LVGL and libwally are all pinned in
`platformio.ini`, and `-ffile-prefix-map` keeps the PlatformIO packages path out
of the binary. The toolchain archives (from URLs in the pinned platform) and
LVGL come by URL, and PlatformIO checks no hash for those; the image's build
checks them against [`toolchain.sha256`](toolchain.sha256).

Each release tag (`v0.1.0`) gets a GitHub release, built in that image by
`.github/workflows/release.yml` on a clean runner: what changed, from that tag's section in [`CHANGELOG.md`](CHANGELOG.md) (no section,
no release), then `firmware.uf2`, its `SHA256SUMS`, and a build provenance attestation that ties the file to that
workflow and tag. CI prints the hash of each commit's build in the run
summary. Check a downloaded file:

```bash
gh attestation verify firmware.uf2 --repo getAlby/goldfish --cert-identity-regex "^https://github\.com/getAlby/goldfish/\.github/workflows/release\.yml@refs/tags/v"
```

The pattern names the release workflow and a `v*` tag: without it, any
workflow run in the repo, on any branch, would pass. It fits every release, so
it doesn't say which one; the release's `SHA256SUMS` does. Or rebuild it ([`REPRODUCIBLE.md`](../REPRODUCIBLE.md))
and compare against the release's `SHA256SUMS`, not only the hash the web
flasher shows: that page and its file come from the same place.

## Tests

```bash
pio test -e test
```

- SeedQR decoding, and Standard SeedQR encoding back to the same digits: the vectors in SeedSigner's SeedQR spec;
  16 or 32 characters from a QR that isn't byte mode are no Compact SeedQR
- Hole punch washers: for every number from 1 to 2048, a dot per digit in its own quarter and the
  12 o'clock dot alone at the rim; for every place from 1 to 24, that many dots on the back; all clear of
  the cross, the hole, the rim and each other
- QR scanning: the pictures in `sim/samples`, in a frame the size of the board camera's (240x180), each
  with its QR mode; every sample SeedQR loads
- Key derivation: the BIP84 test vector (fingerprint `73c5da0a`, xpub, testnet tpub),
  the same seed's BIP-48 multisig keys (xpub, testnet tpub) worked out by embit,
  and the BIP39 vector with passphrase `TREZOR` (root key, fingerprint `b4e3f5ed`),
  removed again and wiped with the seed; with the passphrase, the xpub and tpub
  worked out by embit; a 24-word seed (`abandon` x23 `art`): fingerprint and
  xpub by embit
- BIP39: every 12- and 24-word vector in Trezor's `vectors.json` (16): the
  entropy shows the vector's words, typing the words gives the entropy back,
  and with passphrase `TREZOR` it loads the vector's root key
- UR: SeedSigner's 29-part `crypto-psbt` vector, plus an encode/decode round trip
  and a decode from the encoder's fountain parts alone or with every other fragment missing,
  parts whose header would overrun the decoder's buffer (sequence 0,
  more fragments than the message needs), a part of a message past 16 KB
  reported as too big, and a fountain part whose random draws all come out at
  the top (rounding to exactly 1.0) still picking fragments inside the message
- Multisig descriptor: SeedSigner's native segwit 2-of-3 test wallet, with
  addresses and a witness script worked out by embit; the three spellings of
  the chains, a `crypto-output` UR made with urtypes (also cut short at every
  byte) and one shown by Sparrow 2.5.2 (keys without children), a descriptor after comment lines, the Coldcard-style setup file (its spellings, Vpub keys, and P2SH, a wrong count or no Derivation refused), bad checksum, unsupported forms, nesting deeper than `wsh(sortedmulti(`, keys without origin or with fingerprint
  `00000000`, a seed that isn't a cosigner, our
  fingerprint on someone else's key, and a changed passphrase
- Multisig PSBT: that wallet's test input with change, a self-transfer and a
  payment; our signature checked against the transaction and against the hash
  embit signed; a cosigner's signature kept; no descriptor, a 3-of-3 of the
  same keys, and change that pays another script
- Where our own outputs are: change and receive addresses at index 99, 100 and
  2,000,000,000 with a coin from address 0; inputs at index 150 vouching for
  both chains up to 170; nothing vouched for
  from index 1000; an output in another account refused, at any index
- PSBT review: SeedSigner's single-sig testnet vector (₿25,000 in, ₿24,857 out,
  ₿143 fee), with the testnet transaction its coin comes from and without;
  two coins refused without one or both of their previous transactions and
  signed with both; signing, wrong seed and garbage input; inputs with fingerprint
  `00000000` or no key path told apart from another seed's (single-sig and
  multisig); more than 16 outputs; payments to P2PK, bare multisig, an
  `OP_RETURN` with coins and junk refused, to every address type signed, and
  a zero `OP_RETURN` signed; inputs refused for an input
  script that isn't our key's, a second unverified key path with our
  fingerprint, no outputs, a finalized input, a mismatched previous
  transaction, extra redeem or witness scripts, and a multisig witness script
  that isn't the descriptor's; a bogus signature of ours already in the
  PSBT, which signing refuses to hand out; and inputs at both `m/84'/0'` and
  `m/84'/1'`, refused in either order
- Nonces: the same seed and PSBT give the same signature byte for byte
  (single-sig and multisig, also after wiping and loading the seed again, and
  each the signature embit gives); a transaction whose first RFC 6979 nonce
  has a high R is ground to embit's low-R signature; and a change of one unit
  of amount, the locktime, a sequence number or one bit of an address gives
  another nonce, always with a low R
- Verify address: BIP84's three addresses (receive 0 and 1, change 0), URIs and their
  amounts, testnet, foreign addresses, and a different seed loaded afterwards;
  multisig receive and change addresses, with and without the descriptor, and a
  single-key address of the seed flagged while the descriptor is loaded
- Amounts: BIP177 and legacy BTC formatting from ₿0 to the 21M cap
- Made-up rolls: fair dice and coin sequences (rolled once, pasted in) pass;
  counting 123456…, no face twice in a row, too-even face counts, one face
  over and over, alternating and repeating coin patterns are flagged
- BIP-85: the spec's 12 and 24-word BIP39 vectors, child number bounds, and
  the child's fingerprint matching the same seed loaded
- Word reader: the integer network bit for bit against `handwriting/export_words.py`,
  log-probabilities and words read for synthetic strips, a ruled-out word never
  picked, a blank strip read as no word
- Page reader: a synthetic photo (`sim/samples/handwritten_page.png`, made by
  `handwriting/make_page.py`) of 24 numbered words in two offset columns on ruled
  paper, tilted: every word offered is right and in reading order, at least 20
  offered; the same page at board size (found on a 200-pixel-wide picture, cut
  from 100-row bands of one twice as large) still gives at least 20, where the
  small picture's own strips give about half; with the sharp picture moved 8
  pixels right and 6 up, the shift is found for every word and the reading
  recovers (uncorrected, about a third is read); on pages 130 to 200 pixels
  wide, each box widened to the ink in the sharp picture (only along its row,
  never overlapping the next piece) reads at least 5 more words in all, none
  wrong; at 30% brightness (a dim
  room) every word is still found and as many read; with the writing a third
  as dark and a camera's grain (pale ink) every word is still found and at
  least 18 read; a real board still of 12 pale pencil words, blurry and
  grainy (`sim/samples/board_grainy_card.png`), gives at most 14 boxes and at
  least 10 words read in their slot; the page turned 3 degrees
  over a dark table in the board's 240x180 view, its top edge in view and the
  frame's top darker still, gives no box on the table and at least 19 read; the
  demo word card cut off just under its last row still has both of that row's
  words; the page 400 pixels wide with marker-thick black strokes loses no word
  to the table checks (20 found); two columns of rows 6 pixels apart, with a
  letter of one row joined to the one below by a thin neck, still give 12
  words and none over two rows, and a stroke-thick tail under the last row
  stays part of its word; with grain pulling the page's letter height down to
  half a letter, letters with a thin waist aren't cut (12 words, none half
  height); a typed list with rows 9 to 24 numbered ("10.") a letter's height
  before their words, as on a screen, gives 24 words in 3 columns, each number
  in its word's box, not columns of numbers; a blank page has no words

## Fuzzing

`fuzz/` fuzzes everything a scanned QR reaches (quirc, UR, SeedQR, addresses,
PSBT review and signing) with AddressSanitizer and UBSan, and `oracle/`
checks PSBT review and signatures against embit on random honest and attack
PSBTs. How to build and run them: [`fuzz/README.md`](fuzz/README.md).

## End-to-end tests

```bash
uv run --with-requirements e2e/requirements.txt pytest e2e
```

`e2e/` plays both the user and the wallet app against the simulator, with only
what they have: it reads the screen, touches it (buttons, keyboards, the sign
slider), holds QR pictures up to the camera and scans the QR codes the signer
shows. The wallet app is a small stand-in for Sparrow built on embit
(`e2e/hostwallet.py`), not Sparrow itself: it never sees the seed, makes
descriptors and PSBTs from the key it scans off Connect wallet, shows them as
single or animated UR QR codes, and checks every signature that comes back
before finalizing the transaction. Coins are made up; nothing is broadcast.

- Back up (`test_backup.py`): the SeedQR card copied and checked, with a
  wrong card refused; the words, in order; word numbers against embit's word list; the hole punch
  pages and every washer's word, digits and place; and the same
  menu from Seed ready for a seed just made, coming back to Seed ready
- Single-sig: a new seed from dice rolls, its words typed back in, the wallet
  linked from the xpub QR, a receive address verified, a transaction with
  change reviewed and signed; the same transaction signed twice giving the same bytes, embit's, all low R; a 24-word seed typed in; a seed typed by word numbers; SeedQR Standard and Compact;
  an animated PSBT joined mid-cycle (fountain parts only) both ways and a base64 frame; the signed QR read in full screen; its zoom buttons (from 6 px down to 2 px and back, greyed at each end, each size the whole transaction; a long PSBT opening at 3 px, its 2 px frames of 690 bytes, and the card's own frames after);
  Scan QR's zoom chip, 1x to 2x and back, an address read at 2x, and the next scanner at 1x again;
  another seed's transaction, another wallet's address, and fake change;
  a payment to our own receive address, with it and the change each named with its list and number;
  change at an index no wallet scans, warned about with its path, cancelled, then accepted and signed, and not
  warned about when a coin from the index before is spent; change in another account refused;
  two coins without their previous transactions refused, saying what the wallet app left out, and one coin signed;
  a transaction whose key has fingerprint `00000000` or no key path; 9 outputs;
  SIGHASH_NONE; a payment to bare multisig;
  a passphrase typed on the keyboard giving the key and signatures embit
  derives from the same words and passphrase, and removed again; Enter words
  and Passphrase turned on their side and back, the letters kept, loading the
  same wallet; a BIP-85
  child from the keypad signing with Use it, and its Export: the Standard and
  Compact SeedQRs read off the screen give embit's child, Cancel on the warning
  goes back to the list, and Words shows the same words; the largest
  transactions the heap signs (60 inputs; 16 outputs), and 70 inputs refused as too big while signing
- Multisig: the four keys of Connect wallet and Show public key (single-sig and
  multisig, mainnet and testnet) against embit; a 2-of-3 around the linked multisig key, refused until its descriptor is
  scanned and confirmed, then signed and finalized with a cosigner; every
  spelling of the descriptor at both scanners; a 3-of-5 after a cosigner has
  signed; wallets the seed isn't in, a forged fingerprint, `multi`, keys
  without origin or with fingerprint `00000000`, 190 nested `sh(` as a bytes UR, a wrong
  checksum; change to another multisig; change far down the list warned about; the descriptor gone after a wipe;
  the Multisig screen (Load multisig and back to it, the wallet in use, Leave
  multisig: Cancel, then the descriptor gone with the seed still loaded; under
  another passphrase the wallet unused, the screen saying so, and another
  descriptor refused); Load multisig shown a multisig transaction first, then
  back to the scanner for it;
  Show public key at the descriptor's path, not the standard one; a second
  descriptor refused while one is in use; the passphrase question, through
  Passphrase back to the scanner;
  a 15-input transaction through a camera that reads each frame twice and
  misses three in four; a 35-input one, past 16 KB, refused as too big with
  what to do
- Brightness: the panel opens from a drag at the top edge (also one that
  starts on the back button, which isn't pressed), not from one further down,
  and closes from a tap below it (which doesn't reach the screen under it) or
  a drag back up
- Made-up rolls: counted dice and patterned coins warned only after the last
  one; Start over clears them, "I really rolled these" gives SeedSigner's
  words for them; fair rolls go straight on
- Written words: a handwritten page held still on Scan seed is read without a
  tap, and Retake waits for the view to change; a QR held still isn't
- Forget: no SeedQR squares left in the QR reader and no written words left
  in LVGL's memory after Forget, after the seed loads, and after Back from the
  word list (the one suite that reads the simulator's memory, through `/proc`)

The simulator runs headless for this (`SIM_CONTROL=1`, commands on stdin, see
`src/sim/main.cpp`), on a clock that only moves when the test says so. A
failing test prints the signer's screen and saves it as `e2e/failure_*.png`.

A simulator that stops answering doesn't stall the tests or stay behind: it
gives up on itself after 30 real seconds on one command (`SIM_WATCHDOG`), saying
which command and LVGL's last warning; a command with no answer in 60 seconds
fails and kills it; and closing kills one that doesn't exit. LVGL's warnings go
to stderr in the simulator. These guard the tests, not the firmware.

For the board's camera, `e2e/qr_player.py --out <file>.html` writes a page that
plays what Sparrow would: the test SeedQR, then testnet PSBTs for that seed in
three sizes as animated UR at Sparrow's three densities, at its 200ms a frame.
Hold the board up to the screen and long-press the preview for the scan speed.

## Desktop simulator

`src/app` also builds for Linux, in a 240×320 X11 window where the mouse acts
as the touch screen (a white dot shows the pointer). Needs `libx11-dev`.

```bash
pio run -e sim && .pio/build/sim/program
```

Camera: the simulator "sees" the image at `sim/camera.png` (or
`$SIM_CAMERA`), reloaded when the file changes, fitted into the board's
240x180 view. With the scan screen open:

```bash
cp sim/samples/handwritten_page_demo.png sim/camera.png
```

`sim/samples` holds handwritten test backups (`handwritten_page_demo.png`, a
word card from [`cards/`](../cards) with the 12 words of the demo seed, "happy gold
fish swim round glass tank sign forget hello again satoshi";
`handwritten_page.png`, a page of 24 words),
SeedSigner's public test SeedQRs, a photo of a stamped plate, and `testseed_height_demise_*` / `testpsbt_height_demise_base64.png`, a
matching seed and testnet PSBT from SeedSigner's tests for trying the signing
flow. `demoseed_happy_gold_fish_12word.png` is the demo seed's SeedQR and
`mainpsbt_happy_gold_fish_base64.png` a made-up mainnet transaction of it
(`sim/make_mainnet_psbt.py`); the screenshots and the website use them.

Screenshots of the whole flow, no window:

```bash
SIM_SHOTS=docs/screens .pio/build/sim/program
```

Memory: the simulator gives the app the board's heap, `APP_HEAP_BYTES` in
`include/heap_budget.h` (`src/sim/heap.cpp`, linked over malloc), so a step
that doesn't fit says "Out of memory" there too, and the e2e tests catch it.
The board build fails when its static data leaves less heap than that
(`heap_check.py`). The browser simulator shares the camera sizes
(`src/sim/fit.h`) but not the heap limit.

The simulator doesn't model the rest of the hardware: SPI timing, the PIO
camera and secure boot only show up on the real board.

## Browser simulator

The same `src/app`, compiled to WebAssembly with Emscripten, with `src/web`
in place of `src/sim`: the screen is a `<canvas>`, the pointer is the touch
screen. Scan shows the camera a handwritten card with the 12 demo words, and
the wallet's Scan QR shows it a matching sample transaction (only while the
demo seed is loaded, without a passphrase: any other wallet would refuse it,
so the camera sees an empty desk). Load multisig shows a 2-of-2 descriptor of
the demo seed. When checking a QR backup, the camera sees a copy of the code
the device just generated.
The simulator runs on the website's hero device
after "Plug it in" ([`web/sim.js`](web/sim.js)); Unplug stops it and zeroes its
memory. Needs `emcc` (emsdk 4.0.10).

```bash
pio pkg install -e sim          # once: LVGL and libwally
make -C web -j                  # -> .pio/build/web
mkdir -p /tmp/site && cp -rL ../landing/. /tmp/site && cp -r .pio/build/web /tmp/site/sim
python3 -m http.server -d /tmp/site    # then "Plug it in" on the landing page
```

The `Website` workflow (`pages.yml`) builds it from `master` and publishes it at `/sim/`.
It's a demo: a browser tab isn't stateless, and the page says not to use a real
seed there.

## Layout

- `src/app`: UI, SeedQR, wallet and QR scanning, shared by both targets
- `src/board`: display (SPI), touch (I2C), camera (OV5640, PIO) and `setup()`/`loop()`
- `src/sim`: X11 window, mouse input and the image-file camera
- `src/web`: canvas, pointer and page-fed camera for the browser simulator (`web/Makefile`)
- `test`: unit tests (native)

## Flash

1. Start the bootloader. A board already running this firmware: on Home, tap
   the version in the top right corner, then Restart (`UI_UPDATE`; Home only
   shows with no seed loaded). The first time, or when the firmware doesn't
   start: take the board out of the case, hold BOOT (bottom edge, right of
   USB-C seen from the back) and plug in USB-C. Either way a drive called
   `RP2350` appears.
2. Copy `firmware.uf2` onto it. The board reboots into the firmware.

[`flasher/index.html`](../flasher/index.html) does step 2 from Chrome or Edge
on a computer: it asks for the `RP2350` drive, refuses any other folder, and
writes the file there. The `Website` workflow publishes that page on GitHub
Pages together with the latest release's `firmware.uf2`, after checking it
against the release's `SHA256SUMS` and attestation, and the page shows the
file's version, commit and SHA-256. The page is untested on a
real board (copying the file onto the drive by hand works).

Dove, the companion app, does step 2 too (Settings → Update Goldfish): it
downloads the latest release's `firmware.uf2`, checks it against the
release's `SHA256SUMS` (not the attestation), waits for the `RP2350` drive
and copies the file there; tested on a board (`companion/README.md`).

Updating is the same steps with a newer file. Nothing is stored on the board,
so there is nothing to migrate and an older version can be flashed back. The
home screen shows the running version in the top right corner: the tag for a
build of a tagged commit, otherwise the short commit hash, with a `+` when the
build had uncommitted changes (`version.py`). The bootloader takes any UF2:
there is no signature check.

The firmware is built without a USB stack, so the running device doesn't show
up on a computer: there is no serial log and `pio run -t upload` can't reset
it. Flashing always goes through the chip's built-in bootloader, started by
BOOT or by Restart on the Update firmware screen. That bootloader is in ROM and stays reachable over USB whatever
the firmware does, so power the device from a charger or power bank, not a
computer, when a seed is loaded.

## What to check on first boot

- The home screen appears with the right colours (if colours look inverted
  or red/blue swapped, adjust `0x21`/`0x36` in `src/board/display.cpp`).
- Buttons react where you touch. If touches are mirrored or swapped, fix the
  mapping in `src/board/touch.cpp` (marked TODO).
- The scan screen shows the camera image. If it stays black, the line under
  it says why: `Not found: check its cable` (nothing answers on SCCB),
  `Not an OV5640 (id 0x…)` (another sensor, by its chip id) or
  `No picture: check its cable` (no pixel clock or sync within 1s). If the
  image is blurry on an autofocus module, tune `CAM_FOCUS` in `src/board/camera.cpp`.
- The picture is the right way up for the camera in Waveshare's -C kit
  (`DC-5M21-5640-803-V1` on its ribbon). Some other OV5640 modules sit the
  other way round in their holder (`FD5640 500W-V11`, from Amazon): the
  rotate button in the top right of every scan screen turns the picture around,
  until the device is unplugged (nothing is saved).

## Pin map

See `include/board_pins.h`. Taken from Waveshare's demo code
(RP2350-Touch-LCD-2.zip on the Waveshare wiki), which also contains the camera
example (`C/02-CAM`, OV5640 over PIO) the camera driver is ported from.

## Next steps

- Camera: test on hardware, tune focus
- Test against Sparrow end to end (testnet)
- BBQr input
- Secure boot with picotool


## Additional board target: Waveshare RP2350-Touch-LCD-3.5-C

An experimental second hardware target is available without changing the original
2-inch build:

```sh
pio run -e rp2350_touch_lcd_3_5
```

See [the 3.5-inch board notes](../hardware/rp2350-touch-lcd-3.5.md) for its
pin map, controller differences and current hardware-validation caveats.
