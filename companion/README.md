# Companion app

The wallet app for Goldfish setups, the part Sparrow or Nunchuk plays today:
it holds the watch-only wallet (descriptor, addresses, history), builds
transactions as PSBTs, shows them to Goldfish as QR codes, reads the signed
PSBT back from Goldfish's screen and broadcasts it. Draft brand name **Dove**
(`marketing/companion/`).

Status: 0.3, in Tauri 2, tried on Linux: single-sig native segwit
(`84h`) or `wsh(sortedmulti)` multisig, signet or mainnet. Releases also have
macOS and Windows builds; CI builds them, but nobody has scanned a QR with
them on a real Mac or PC yet. The macOS one is signed with Alby's Developer
ID and notarized by Apple; the Windows one isn't signed yet, so SmartScreen
warns before the first start. The first-use guide (`start/`) gives Dove's
steps by default, with Sparrow's behind a toggle; its button and screen names
must match `ui/`.

## Rules

- Watch-only. The companion never sees a seed, a passphrase or a private key;
  it gets the xpub or the multisig descriptor from Goldfish's screen.
- Native segwit only, like the signer: single-sig P2WPKH and `wsh(sortedmulti)`.
- The network comes from the descriptor's keys, never from a setting.
- Code says `companion`, never `dove`: package names, identifiers, paths, CI
  jobs. "Dove" appears only in user-facing copy and icons, so a rename touches
  only those.

## What it does

- First use is a short wizard: welcome, one signer or multisig, link (scan
  or paste), for multisig a backup step (the seeds alone don't bring a
  multisig wallet back), server (public or your own node, checked before it's saved),
  then a check on Goldfish: the first address for one signer, the
  descriptor for multisig.
- Multisig backup, in that wizard step and in Settings → Backup: copy the
  descriptor, save it as a `.txt` (one line, with its checksum, the way wallet
  apps import it), or save a backup sheet to print: an HTML page that opens
  in the browser, with the wallet type (M of N, `wsh(sortedmulti)`), the
  network and each cosigner's fingerprint and path on page 1 with short
  recovery steps, and on page 2 the descriptor's text, the first receive
  address and the descriptor again as numbered QR codes: the parts of a `bytes`
  UR (as Dove animates a long descriptor on screen), each a code of its own, since one code
  with a whole multisig descriptor is too dense for Goldfish's camera. Dove's
  Scan a key or descriptor and Goldfish's Scan QR read them in any order. The
  steps: check the address and each signer's fingerprint before funding, and
  a signer whose seed had a BIP-39 passphrase needs that exact passphrase too
  (it never goes on the sheet). It holds no seed or private key but shows the
  balance and history, and says so.
- The watch-only key, the server and what the last sync found (the wallet's
  transactions and the last block synced) are saved in `settings.json` in
  the app's data folder (`~/.local/share/dev.goldfish.companion/` on Linux),
  so the wallet reopens on start with its history. Settings → Forget this
  wallet removes the key and the history.
- The fingerprint pill in the top bar opens Wallet details: for single-sig
  the fingerprint, path (`m/84h/0h/0h`), first address and the public key
  as Goldfish's Connect wallet shows it (xpub/tpub), with a Copy button, to check
  against the signer; for multisig, "Connect your signers".
- Optional password (offered in the first-use wizard after the server, or
  Settings → Password): the settings then go to
  `settings.age` instead, encrypted in the [age](https://age-encryption.org)
  format with a scrypt passphrase, and `settings.json` is deleted. Dove asks for the password on start and keeps it in memory
  while it runs, to encrypt again on each save. Forgot it? "Start over" on
  the unlock screen deletes `settings.age`; link the wallet again from the
  signer (a multisig wallet also needs its backup sheet or descriptor file,
  which the prompt says). What the password protects is privacy (balance, addresses, history
  for anyone who gets the disk), not coins: the file only ever holds a
  watch-only key and what anyone with that key can look up. It does not hide anything from the server, which still sees
  every address Dove asks about, and a deleted `settings.json` may stay
  readable in the disk's free space.
- Server: your own Bitcoin Core (`bitcoind://`, below), Electrum server
  (`ssl://host:50002`, `tcp://host:50001`) or Esplora API (`https://…`),
  optionally through a proxy. Tor: Use Tor (the built-in one) or
  `socks5://127.0.0.1:9050` for Electrum; the Esplora client takes only an
  HTTP proxy (Tor's `HTTPTunnelPort`). A server at a local address (a
  private, loopback or link-local IP, 100.64.0.0/10 as Tailscale gives out,
  a `.local` name, `localhost`; `lib.rs` `local_host`) is reached directly
  even with Use Tor on, since a Tor exit can't reach it; other names
  (`.lan`, a bare name) go the way Use Tor says. Settings lists each kind of
  server with its usual address on the wallet's network (RPC 8332, peer
  8333, Electrum 50002/50001, Esplora `…/api`); picking one fills it in
  with the host selected, to type over. Under Other server, `p2p://` needs
  your node's `host:port`: with none it's Private's setting. TLS isn't checked against a domain on
  .onion, .local and private addresses, where self-signed certificates are
  normal. Public server (saved as `public`) is a public Electrum server
  (Blockstream on mainnet, mempool.space on signet): Esplora on
  mempool.space hangs on `/blocks` in the client's HTTP library.
- An Electrum server stays connected while the app runs (`electrum.rs`):
  the first sync subscribes to every address handed out plus 20 past the
  last one used on each side, and later ones ask only about the addresses
  the server says changed, and the new blocks. A ping every 15 s keeps the
  connection open and reads the server's change notices; on one, the page
  refreshes by itself, so a payment shows once it reaches the server's
  mempool. Transactions the wallet has already are never downloaded again.
  A dropped connection, or a first sync that didn't finish (stopped too),
  is opened again on the next sync; after a server was too slow for a
  first sync, that one subscribes one address per request. Esplora still
  scans every address on each sync.
- Receive shows the newest address handed out until coins reach it, then
  the next one; New address hands out a fresh one for each payer, so two
  payments can't be linked by their address. The newest one handed out is
  saved with the settings, so a restart doesn't show an older one again.
  New address stops at 20 unused in a row (`GAP_LIMIT`): wallets restoring
  from the seed (Sparrow by default) stop looking after 20 unused addresses
  in a row, so coins sent beyond that could be missed. Dove's own sync
  looks through every address it handed out, plus 20 more.
- Broadcast: on Private and Public server, not through a server but straight to Bitcoin's p2p
  network over Tor built into Dove, so peers and anyone watching the network
  can't tell which IP it came from. The server still sees it at the next
  sync, since it knows the wallet's addresses. Tor is arti (it keeps its
  state in the app's data folder, `tor/`); it starts when a payment is made,
  so it's up by the time the signed PSBT comes back, and never for a wallet
  that's only looked at. The broadcast runs a short-lived kyoto
  (`bip157`) node that follows headers from the wallet's last block. Each peer connection
  gets its own Tor circuit. The transaction goes to the peers that connect
  (two) and counts as sent once one of them asks for it, as most wallets
  count it. A peer asks for any transaction, so one that nodes drop (a fee
  below what some accept, a coin already spent) still counts as sent, and
  Activity shows it as pending until it confirms or Speed up replaces it.
  There's no fee check before sending: peers don't say why they drop one,
  and kyoto only gives the highest minimum fee among them, which one older
  node (1 sat/vB) sets above the 0.1 sat/vB most now relay. (Listening for it to come
  back from another peer doesn't work with kyoto: its listening connection
  hands the transaction over itself, and a node never sends a transaction
  back where it came from.) This is so whatever Use Tor says: the switch
  is for syncing, which is long and slower over Tor, while a broadcast takes
  a few seconds and is what ties a transaction to an IP address. With Use
  Tor off and a SOCKS5 proxy of your own, it goes through that proxy
  instead. Sending shows each step (connecting to Tor, finding peers, a
  peer took it); it gives up after two minutes. After 30 seconds, while it keeps trying,
  and again if Tor or the peers can't be reached, Dove offers to send it
  through the server (if there is one; Private has none) or directly to
  peers, which then see your IP address.
  Other server (your own node, or any server you enter) gets it itself:
  whoever runs it can run it over Tor, and it then works on any network the
  server is on. Its Skip this server when sending switch sends it to peers
  as above instead, since a node tells its peers from its own IP address
  unless it runs over Tor, which Umbrel's, say, doesn't by default. Even
  with the box ticked, regtest gets it straight from the
  server, since its peers are only local, and a custom signet like
  Mutinynet (signet's genesis block, another block 1, checked when the
  server is saved), whose peers aren't signet's.
- Sent shows the transaction ID with a Copy button and no block explorer
  link: opening one from this computer right after the broadcast would tie
  its IP to the transaction. Activity shows it confirm.
- Finding payments, in Settings: Private (the peer-to-peer network below,
  `p2p://`), Public server (its host named under it) or Other server (the
  fields above, for your own node or any server you enter), and a Use Tor
  switch, on by default ("Hides your IP address from peers and servers, but
  syncing is slower"), for how all three reach peers and servers: the
  built-in Tor (proxy `tor` in the settings file), or with it off directly
  or through a SOCKS5 proxy typed in the Proxy field, which shows only
  then. Private is the default: no setting, and settings saved
  before it was (when empty meant the public server), sync privately; a
  public server is used only when picked in Settings, and Dove never falls
  back to one when Tor or the peers can't be reached (it says so instead).
  The top bar shows which one is in use: green "Private · Tor" ("Private"
  with Use Tor off), blue "Your
  node", or amber "Public server" (just the icon in a narrow window), and
  opens Settings when clicked. Its first sync checks past blocks once; "Skip: this
  wallet is new" stops that and follows new blocks only. Settings' "Wallet
  created" date (also reached from the first sync's card) starts that check
  at the last of Dove's built-in mainnet blocks (one per 10,000 since
  490,000, taken from one Electrum server and checked against two others)
  a day or more before the date, instead of at segwit's activation; a
  payment before it isn't found. Moving the date of a synced wallet
  earlier has the next sync check only the blocks from it up to where its
  scan began (a second tap first, as that can take a while); moving it
  later checks nothing again, and what was found stays. "Sync from
  scratch", under the date, forgets what syncs found (and the kept block
  headers) and looks again from the date, after a second tap. Test
  networks still check from their first block. With a date set, the first sync's card
  shows it ("Wallet created 1 May 2023", with a pencil that opens the date)
  instead of "It's a new wallet" (skips the search) and "Set start date". While it
  syncs, Activity only says it's looking for payments and offers Receive;
  the progress is "Syncing 11%" next to it, which opens a card: what it's
  doing in plain words (connecting, catching up with the network, searching
  past blocks; later syncs check only new blocks and offer no Skip), one bar
  for the whole sync with its percent and, once it has run for 20 s, an
  estimate of the time left, from how fast it has gone so far (each step
  weighted by roughly how long it takes), and how other peers stand in for
  your node where they do.
  Before the headers arrive the chain's height is guessed at one block per
  ten minutes; where the chain turns out longer (testnet3), the bar sweeps
  and the card shows the block it has reached instead of a percent. A new sync (Settings saved, Refresh)
  stops one still running. Fee suggestions wait for the first sync, since
  before it a node would fetch years of headers first; Send keeps a typed
  rate. If a broadcast over Tor fails on Private, there's no server to fall
  back to, so Dove offers none. Use Tor works for Electrum, `p2p://` and
  the peers `bitcoind://` uses; Esplora with it is refused (except at a
  local address), since that client takes only an HTTP proxy. The card's
  notes wrap inside it; where other peers stand in for your node it says
  what they send and how they're reached (over Tor, through your proxy, or
  directly, where they see your IP address).
- Peer-to-peer (a spike, `src/p2p.rs`): `p2p://` syncs from Bitcoin's
  peer-to-peer network with compact block filters (BIP157/158), so no
  server learns the wallet's addresses: peers send a filter per block,
  Dove checks it itself and downloads only the whole blocks that match. A
  sync has two parts. First the block headers, from a headers-only node of
  kyoto's `bip157` 0.9 as released (no patched copies), which checks their
  proof of work. Then the same scan a `bitcoind://` node runs
  (`src/node.rs`, below), with the hashes from those headers: filters from
  several peers at once (10,000 blocks at a time over eight connections,
  sixteen directly, each over its own Tor circuit, in ranges of 250, 100
  directly, each connection asking for its next range before the last
  one is in, so no round trip comes between; each
  filter tested as it arrives and not kept; when none is left to start, an
  idle connection fetches the range that has run longest too, and a
  connection still reading once all are in is closed and replaced (at
  once if slower than most, else after two seconds), as is one four times
  slower than most; peers that drop are replaced from the
  node's address book, gone over again when it runs out, and the sync
  gives up only when filters stop coming), each filter checked against
  the filter hashes three peers sent at once (`getcfheaders`; for the next
  10,000 blocks, the first connections done ask for them while the rest
  finish; where they disagree, every version is fetched and tested, so one
  honest peer of the three is enough not to miss a payment); the blocks
  that match fetched while the next 10,000 blocks' filters come, each from
  a peer of its own, six at a time (one not in after 10 seconds, 30
  through Tor, is asked of a second peer too, and the first to send it
  wins; a peer that hangs up when asked for one isn't asked again that
  sync), checked against its header and merkle root, with decoys if turned on, as below (Settings, Advanced). Connecting directly
  (Tor off, no proxy), Dove remembers the fastest filter peers, by
  address, in `filter-peers-<chain>.txt` in its data folder, and tries
  them first next time; through Tor or a proxy it keeps none, as the same
  peers every time would tie one sync to the next. Headers need proof of
  work and blocks must match their headers, so no peer can make up a
  payment. Progress is saved every 10,000 blocks, so a long first scan
  picks up where it stopped, and later syncs fetch headers and test
  filters only from a few blocks before where the last one ended. In
  Private, the block hashes from the headers are kept in
  `headers-<chain>.bin` in Dove's data folder (about 16 MB since 2017;
  headers are the same for everyone, so they tell nothing about the
  wallet), and a rescan fetches only those after them, from six before
  their end; with a node of yours its headers are quick to get, so none
  are kept.
  `p2p://host:8333` is your own node as a peer. Before each sync (and on
  saving it in Settings, which then says what it found) Dove asks the node
  what it offers, from its version message. It always gives the headers.
  With filters (`blockfilterindex=1` and `peerblockfilters=1`) it gives
  those too, as they come (it's yours); with every block, the blocks, so
  the sync runs on it alone. Otherwise other peers send what it lacks: the
  filters, checked as above, and the blocks it has pruned (it keeps the
  last 288). Those peers are found the way Use Tor and the Proxy field
  say: through the DNS seeds over the built-in Tor, through your SOCKS5
  proxy (with Tor's RESOLVE, which Tor's own SOCKS port has), or directly
  (peers then see your IP address and which blocks you fetch), and only
  when the sync needs them. Your node itself is dialed directly when it's
  at a local address (a `.local` name is looked up on this computer, as
  Tor can't). The sync card says what other peers send; fee rates come
  from your node's recent blocks, and sending goes to other peers, like
  Private's. Tor: Use Tor (proxy `tor`) is Tor built
  into Dove (arti, `src/tor.rs`; nothing to install, a few seconds to start,
  its directory cached in the app's data folder under `tor/`), or
  `socks5://127.0.0.1:9050` for a Tor you run; DNS seeds are looked up
  through Tor too (with the built-in Tor, Dove asks every seed for peers
  with filters at once, each name three times over different circuits,
  kept in memory for half an hour; through a proxy, the header node gives
  peers 15 seconds to connect rather than kyoto's 2, which a new Tor
  circuit often needs), and each connection gets its own circuit and
  exit, so no one exit relays more than one of the sync's peers (exits
  run by one operator can still sit on different circuits). Peers are
  spoken to in plaintext (v1), not BIP324's encrypted v2 transport (kyoto
  uses v2 with peers that offer it, but only without a proxy), so an exit,
  or directly anyone on the path, sees which blocks are fetched and a
  broadcast transaction; filters are all fetched, so they tell nothing.
  Proxy `tor` works for Electrum servers as well. A wallet's first sync
  scans from genesis on test networks and from segwit's activation on
  mainnet (or the wallet's created date's checkpoint), which takes long;
  after that Dove keeps what it found (see Settings), so later syncs,
  after a restart too, check only blocks since the last one. No mempool:
  an incoming payment shows once it is in a block. Fee suggestions are
  what the last three blocks paid on average, at least 0.1 sat/vB. Each sync, broadcast and fee
  lookup runs only for as long as it needs.
- Your own Bitcoin Core over its RPC (`src/node.rs`), pruned or not, with
  no Electrum, Esplora or Core wallet in between (nothing is imported, the
  node never rescans): `bitcoind://127.0.0.1:8332`, logging in with the
  node's cookie file (the default data folder for the key's network, or
  `?cookie=/path/.cookie`) or `bitcoind://user:password@host:port`. The
  node needs `server=1`. The node itself is always reached directly, at any
  address, never over Tor (so not at an .onion); Use Tor covers the other
  peers it needs. Where `p2p://` treats your node as a peer (no
  login; its filters only with `peerblockfilters=1`, else other peers'),
  `bitcoind://` uses its filter index with `blockfilterindex=1` alone,
  pruned or not, and its mempool. Saving it in Settings says what the node
  has and where a sync gets what ("Your node is pruned and has a block
  filter index. Payments are found with its filters; blocks it has pruned
  come from other peers over Tor."). How it syncs:
  - Its chain (genesis block) has to be the wallet's network. Fees are
    `estimatesmartfee` for 1, 6 and 144 blocks (the mempool's minimum when
    the node has no estimate yet); pending transactions come from
    `getrawmempool`, only new ones fetched each time, so a payment shows
    before it's in a block.
  - With a built filter index: the wallet's scripts (both chains, 100 past
    the last one used or handed out, widened when a used one comes within
    20 of the end; the new ones are tested again from the first block this
    sync found one of those near the end paid in, as addresses are handed
    out in order (a payment to a later address made before an earlier one
    was paid would be missed), or from the start when the wallet handed
    them out since the last sync) are tested against
    every block's BIP158 filter (`getblockfilter`), on this computer, from
    segwit's activation (mainnet, testnet3), the genesis block, or the
    wallet's created date's block (as above, mainnet). "Skip: this wallet
    is new" works here too. Each block that matches is read with
    `getblock`. Progress is saved every 10,000 blocks, so a long first scan
    picks up where it stopped, and later syncs test only the new blocks. A
    reorg drops the wallet's blocks from the old chain and tests again from
    where the two agree.
  - A matching block the node has pruned comes from another peer: the DNS
    seeds' (`x49.`, looked up the way Use Tor says: peers seen lately,
    most of them up, keeping every block) first, then random ones from
    the node's address book (`getnodeaddresses`: onion ones first over
    Tor, then clearnet; IPv6 ones only if this computer has IPv6), one new
    connection (and over Tor one circuit: the built-in Tor gives each
    connection its own, another Tor gets a new random SOCKS login) per
    block, eight tried at once (24 directly), six at a time; filter false
    positives come on top. Settings' Advanced section (under Use Tor, for
    `bitcoind://` and `p2p://` alike) turns on decoys (off by default):
    two random pruned blocks fetched for each one the wallet needs, mixed
    in and fetched along with them, so the peer that sends it can't tell
    which is the wallet's (three times the download); or spreads the
    fetches out: one at a time, each after a random wait of
    0.5 to 4 seconds, so peers watching together can't link them by when
    they come (much slower; only over Tor or a proxy, as directly the IP
    address links them anyway). Each block
    is checked: its hash is the one in the node's header chain, and its
    merkle root and witness commitment match its transactions. With Use
    Tor off they're fetched directly, and those peers see your IP address.
  - Without a filter index (or while it's still being built), the
    filters come from other peers, as for `p2p://` above: the node's own
    outbound peers that serve them and the DNS seeds' first, then its
    address book (whose flags are hearsay and whose addresses are often
    unreachable), found the way Use Tor says, each filter checked against the hashes three of
    them sent. Block hashes, the blocks it still has, the mempool, fees
    and sending still go through the node. Settings and the sync card say which.
  - Not yet: other script types.
- Multisig: link from the wallet's descriptor (`<0;1>`, `{0,1}` or `0`
  children, checksum checked when present, kept in its order) or from the
  cosigners' keys plus the signatures needed (listed in the descriptor in
  Sparrow's order, by each one's first receive key, so both apps show the
  same text and checksum whatever order the keys were added in); Goldfish's key from Multisig -> Show public key (`tpub`; `Vpub` up to v0.5.2) is
  one of them, and Scan a key or descriptor also reads a key the ways
  SeedSigner shows it for Export Xpub: a `crypto-account` UR, in parts or
  as one QR, the key's text (`[fingerprint/48'/0'/0'/2']Zpub…`) in one QR, or that text in `p1of3 …` pieces (Specter legacy); each lands in the list spelled the same,
  `[fingerprint/48h/0h/0h/2h]xpub…`. The
  single-sig Scan QR reads the same forms. Tested with what SeedSigner's own
  encoder makes for each (`src-tauri/tests/fixtures/seedsigner_keys.json`),
  and a new multisig was set up with a Goldfish and a SeedSigner. "Connect your signers" shows the descriptor for Goldfish's Scan
  QR, and for SeedSigner's (always an animated `crypto-output` UR, written
  as Sparrow writes it, without children: one QR of even a 2-of-2's
  descriptor is too dense for Goldfish's camera, and SeedSigner doesn't take
  a descriptor as a `bytes` UR; like the PSBT, it plays in 25-byte parts, 33
  modules a side, and in bigger parts, up to the 256 bytes Goldfish reads,
  only when it would pass 40; scanned with a Goldfish and a SeedSigner);
  Goldfish keeps it in
  RAM only, so it is connected again whenever it is plugged in. Each
  cosigner's signed PSBT is merged in, and the QR then carries the
  signatures so far for the next one; Broadcast once enough have signed.
- A signer without a camera: the Review screen's ⋮ menu copies the PSBT
  (with the signatures so far) as base64 or saves it as a binary `.psbt`,
  and takes the signed one back from a file (a PSBT, binary, base64 or hex,
  or the finished transaction, such as a Coldcard's `.txn`) or pasted text,
  like a scan. Inputs the other wallet already finalized count once their
  signatures check out.
  For Sparrow with a USB device (Trezor, Ledger) or a Coldcard's SD card.
  Exports add each input's previous transaction, which Trezor and Ledger
  require. Goldfish's QR carries them only when several coins are spent
  (Goldfish then needs them to check the fee); what an export added is
  dropped again on the way back. Untested with a real device so far; hardware wallets may also need
  the multisig wallet registered on them first.
- Address reuse: the Review screen warns, without blocking, when the
  address you pay was paid before: one of this wallet's receive addresses
  that already received, or one it already sent to. Paying it again links
  those payments together. Your own unused addresses and a Speed up of the
  same payment don't warn. It goes by the wallet's own history, so a payment
  someone else made to that address isn't seen.
- Fees: Fast / Normal / Slow suggestions from the server (next block, ~1 hour,
  ~1 day), fractional sat/vB, and Speed up (RBF) on a pending send, which
  Goldfish signs like any other transaction.
- Coins: Send lists them (confirmed first, biggest
  first). Ticked ones are the only ones spent; none ticked lets the wallet
  choose. All sends everything in them (or the whole wallet) less the fee,
  with no change. To merge coins into one, tick them, pick All and send to
  your own receive address; Goldfish shows it as a send to yourself.
- Quantum check: a P2WPKH or P2WSH address shows only a hash of its key
  until a payment spends from it; that spend puts the key (in a multisig,
  every cosigner's) on the chain, where a large enough quantum computer
  could use it. A Quantum check section under Wallet details (the
  fingerprint pill; for multisig, the screen it opens) says "No keys on the
  chain", or how much is on a used address (one spent from before), with
  Move to a fresh address: Send with those coins ticked, for a send to a
  fresh address of your own. Send's coin list tags them "used address". It
  goes by the wallet's own history; every coin's key is also seen while its
  spend waits in the mempool, which no check can help.
- Transaction details: click an Activity row for its status, date, block
  and confirmations, fee, size, the coins it spent and where it paid (this
  wallet's addresses and change marked; another wallet's coins with their
  address and amount when the sync brought them, else only counted), and
  its ID to copy.
  A pending send offers Speed up there too.
- Freezing: Freeze (shown when the pointer or the keyboard is on a coin
  in Send) keeps
  that coin out of every send, Dove's picks, All and Speed up alike, until
  it's unfrozen; a frozen coin can't be ticked. Saved as BIP-329's `spendable` on the coin, as Sparrow writes it,
  so it goes out and comes in with the labels. Dust Dove froze by itself
  (below) goes out frozen too. "Not enough bitcoin" counts only the coins
  that aren't frozen, and says so.
- Dust: Sparrow's rule. A coin of ₿1000 or less on an address that has
  received before, in a transaction not all paid for by this wallet, is
  marked "Possible dust attack" (with a warning sign) and frozen until you
  unfreeze it: spent with your other coins, it would show they're one
  wallet's. An attacker only sees addresses already on chain, so a tiny
  first payment to a fresh one isn't flagged.
- Lookalike addresses: Send refuses an address that isn't in the wallet's
  history but shares 7 or more of its first and last characters (after
  `bc1q`, `1` or `3`) with one that is, yours or one you paid. That's
  address poisoning: a tiny payment from an address ground to look like one
  you use, hoping you'll copy it. Addresses only in strangers' transactions
  to you don't count as yours.
- Labels (BIP-329): click an Activity row's title to label it, give an
  address a label on Receive (a payment to it shows that label) or the
  payment one on Send; coins in Send show theirs. Saved with the wallet,
  locked with it under a password. Settings → Labels imports and exports
  the BIP-329 file Sparrow and other wallets use; records Dove doesn't show
  (xpub, input) go back out as they came in.
- Send pays P2PKH, P2SH, P2WPKH, P2WSH and P2TR addresses only. Other segwit
  versions and lengths (`bc1z…`, a `bc1p…` that isn't 32 bytes) parse as
  addresses but have no spending rules yet, so coins sent there are any
  miner's to take: Dove refuses them, and so does Goldfish.
- Update Goldfish (Settings → Update Goldfish), a screen of its own in three
  steps. Check for update downloads the latest release's firmware (the one
  `.uf2` its `SHA256SUMS` lists, `firmware.uf2` so far) by
  tag (nothing goes to GitHub before that), through the wallet's proxy
  (Private's is the built-in Tor, which answers HTTP CONNECT for this, so
  GitHub doesn't see your IP), and accepts it only if it matches
  the release's `SHA256SUMS` and is a UF2 image for the RP2350; the tag and
  SHA-256 are shown. That proves the file is the one the release lists, not
  who built it (the build attestation isn't checked here; the flasher page's
  workflow does). The board can't tell Dove its version (no USB stack), so
  you compare the tag with the corner of Goldfish's home screen. Then the
  update-mode steps: plug it into this computer, tap the version, Restart;
  Goldfish comes up as the `RP2350` drive, which Dove finds (`INFO_UF2.TXT`
  under `/run/media/$USER`, `/media/$USER` or `/media` on Linux, `/Volumes`
  on macOS, a drive letter on Windows) and copies the file
  onto. The board restarts as soon as the last block is in, so a final flush
  that fails because the drive is gone counts as done. An HTTP proxy in
  Settings is used; a SOCKS one, or Use Tor on, refuses rather than going
  around it (the flasher page is the other way).
- Look: the draft brand, Dove (mark, wordmark and app icon); its blue (the
  case blue) where Goldfish's screen uses orange, which is otherwise only in
  the mark's feet; and
  Goldfish's own tokens and fonts otherwise.

## Layout

| Part | Where |
|---|---|
| core: wallet logic, no UI (BDK, Electrum and Esplora, descriptors, PSBTs, UR codec, QR rendering) | `src-tauri/src/lib.rs` |
| Electrum server kept open across syncs: subscriptions, change notices | `src-tauri/src/electrum.rs` |
| firmware update: GitHub release download, SHA256SUMS and UF2 checks, the RP2350 drive (tests inside) | `src-tauri/src/firmware.rs` |
| app: Tauri commands, webcam QR reader (a picker under the preview when there is more than one camera, remembered; V4L2 on Linux, nokhwa on macOS and Windows; MJPEG at 1280x720 or YUYV at 640x480, read with rxing, a port of ZXing, the reader Sparrow uses; in Rust because WebKitGTK's `getUserMedia` is unreliable; scanning Goldfish's screen on Linux it turns autofocus off, sets a short exposure, steps the focus to where most frames read and starts there next time, and puts the camera's settings back after), the page (plain HTML/JS, no build step) | `src-tauri/src/main.rs`, `src-tauri/src/camera.rs`, `ui/` |
| tests for core | `#[cfg(test)]` in `lib.rs` |
| e2e: round trips with the firmware simulator, over QR codes both ways | `e2e/`, driving `src-tauri/src/bin/cli.rs` |

## Shared with the firmware

- `e2e/` drives the simulator through `firmware/e2e/device.py`, and uses
  `firmware/e2e/hostwallet.py` (embit) for the other cosigners.
- Test vectors: read `firmware/test/fixtures/` and `firmware/sim/samples/`
  rather than copying them.
- Marks come from `marketing/companion/`: `ui/dove.svg` is a copy of
  `dove-mark.svg`, and the PNGs in `src-tauri/icons/` are `dove-icon.svg` drawn
  at 32, 64, 128 and 512 px (`cargo tauri icon ../marketing/companion/dove-icon.svg`,
  keeping only those PNGs), so Linux launchers and docks get a sharp icon at
  every size.

## Run

Needs Rust; on Linux also the Tauri libraries (`libwebkit2gtk-4.1-dev` and
friends) and libclang (the V4L2 bindings are generated at build time).

```bash
cd src-tauri
cargo run                 # the app; with more than one camera, pick one under the preview (GOLDFISH_CAMERA=/dev/video2, or a number on macOS and Windows, sets the default)
cargo test                # logic tests; the regtest ones need bitcoind and bitcoin-cli on PATH
cd .. && uv run --with-requirements ../firmware/e2e/requirements.txt pytest e2e   # with the simulator
```

Installed from the `.deb`, the command is `dove` (`mainBinaryName` in
`tauri.conf.json`; the Rust package stays `goldfish-companion`). With `cargo
run` the dock shows a generic icon until a desktop entry names the app: run
`./desktop-entry.sh` once (it writes `goldfish-companion.desktop` and the icon
into `~/.local/share`, launching the debug build of this checkout, so run it
from the main checkout rather than a worktree).

## Release

A `dove-v*` tag (`dove-v0.2.0`) runs `.github/workflows/companion-release.yml`:
it checks the tag against the version in `Cargo.toml` and `tauri.conf.json`
(bump both, and `Cargo.lock`, first) and takes the release notes from that
version's section in [`CHANGELOG.md`](CHANGELOG.md), refusing a tag without one, runs the tests, builds the `.deb`,
the `.dmg` and the setup `.exe` with `cargo tauri build`, and
publishes them with `SHA256SUMS` and a build provenance attestation per file. The release is never marked
latest: Dove's Update Goldfish and the website take the latest release as
Goldfish's, whose tags are `v*`. These builds aren't reproducible, unlike the
firmware.

```bash
gh attestation verify dove-0.3.2-amd64.deb --repo getAlby/goldfish --cert-identity-regex "^https://github\.com/getAlby/goldfish/\.github/workflows/companion-release\.yml@refs/tags/dove-v"
```

It passes for a file that workflow built from any `dove-v*` tag; the release's
`SHA256SUMS` says which release a file belongs to.

To try a change before a release: `.github/workflows/companion-build.yml` builds a
`.deb` (amd64) on every `master` and pull request run that changes `companion/` and keeps it under
Artifacts on the run's page (`dove-amd64-deb`). It carries no attestation, so
it is for testing only.

## Not done yet

Android/iOS builds, CPFP, multisig descriptors as
`crypto-output` UR (only text is read), swaps and buying. With your own
Bitcoin Core: Dove running `bitcoind` itself.
