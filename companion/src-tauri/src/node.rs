//! The wallet's history from compact block filters (BIP157/158), whatever
//! they come from: your own Bitcoin Core over its JSON-RPC (`bitcoind://`,
//! pruned or not, nothing imported into Core's wallet), or Bitcoin's
//! peer-to-peer network ([`crate::p2p`]: Private, or `p2p://` with your node
//! as a peer).
//!
//! - Block hashes: the node's RPC, or the peer-to-peer header sync (stock
//!   kyoto, which checks their proof of work).
//! - Filters: the node's index (`blockfilterindex=1`), your node as a peer
//!   when it shares them (`peerblockfilters=1`), else other peers: several at
//!   once, each over its own Tor circuit, every filter checked against the
//!   hashes [`FILTER_PEERS`] of them gave ([`Node::peer_filters`]). Dove
//!   tests each filter against the wallet's scripts on this computer, so the
//!   scripts never leave it.
//! - A block that matches is read from the node (RPC, or as a peer). One it
//!   doesn't have (pruned, or no node at all) comes from other peers, one
//!   peer (and over Tor one circuit) per block, checked against the header
//!   chain and its merkle root: a peer can refuse a block but can't forge
//!   one. Several at once, mixed with decoy blocks; or, through Tor or a
//!   proxy, one at a time with random waits (both in Settings, Advanced).
//!   Fetched while the next step's filters come ([`Pending`]).
//! - Steps of [`STEP`] blocks, each prepared during the one before: its
//!   block hashes from the node, its filter hashes from the first filter
//!   peers done ([`Ahead`]). Filter peers far slower than most are
//!   replaced; connecting directly, the fastest are remembered for the
//!   next sync ([`write_book`]).
//! - Tip, fees, broadcast and the mempool come over the RPC, when there is one.
//!
//! What we know about the scan is kept as [`NodeScan`]: which scripts have
//! been tested against which blocks, so a restart picks up where it stopped
//! and an old wallet is never scanned twice.

use std::collections::{HashMap, HashSet};
use std::io::{Read, Write};
use std::net::TcpStream;
use std::sync::Mutex;
use std::time::Duration;

use base64::{engine::general_purpose::STANDARD as B64, Engine};
use bdk_wallet::bitcoin::bip158::{BlockFilter, FilterHash};
use bdk_wallet::bitcoin::consensus::encode::{deserialize, deserialize_hex, deserialize_partial, serialize, serialize_hex};
use bdk_wallet::bitcoin::hashes::Hash;
use bdk_wallet::bitcoin::hex::FromHex;
use bdk_wallet::bitcoin::p2p::message::{NetworkMessage, RawNetworkMessage};
use bdk_wallet::bitcoin::p2p::message_blockdata::Inventory;
use bdk_wallet::bitcoin::p2p::message_filter::{CFHeaders, CFilter, GetCFHeaders, GetCFilters};
use bdk_wallet::bitcoin::p2p::message_network::VersionMessage;
use bdk_wallet::bitcoin::p2p::{Address as PeerAddress, Magic, ServiceFlags};
use bdk_wallet::bitcoin::{Block, BlockHash, Network, ScriptBuf, Transaction, Txid};
use bdk_wallet::chain::BlockId;
use bdk_wallet::descriptor::ExtendedDescriptor;
use bdk_wallet::{KeychainKind, Update, Wallet};
use rand::seq::SliceRandom;
use rand::Rng;
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};

use crate::p2p::{Progress, Route};
use crate::{err, FeeRates, Res};

/// Scripts tested per keychain beyond the last one used: an old wallet with
/// gaps in its addresses is still found. Widened, and the new scripts
/// tested from the start, whenever a used one comes within [`GAP`] of the end.
pub const LOOKAHEAD: u32 = 100;
pub const GAP: u32 = 20;
/// Random blocks fetched with each pruned block the wallet needs, so a peer
/// that sees a request can't tell the real ones from the rest. Filter false
/// positives come on top, for free.
pub const DECOYS: usize = 2;
/// Heights per RPC batch, and per saved step of a long scan.
const BATCH: u32 = 500;
const STEP: u32 = 10_000;
const RPC_TIMEOUT_S: u64 = 60;
const PEER_TIMEOUT_S: u64 = 90;
/// Connecting to a peer: a Tor circuit, then the handshake.
const CONNECT_TIMEOUT_S: u64 = 30;
/// The same directly: a peer that's up answers in well under a second,
/// and most addresses in an address book that don't, never will.
const DIRECT_CONNECT_S: u64 = 4;
const DIRECT_HANDSHAKE_S: u64 = 8;
/// Peers tried at once for a block, at most per block, and how many of the
/// most recently seen addresses they're picked from.
const PARALLEL: usize = 8;
/// Directly, more at once: an attempt costs a socket, not a Tor circuit.
const DIRECT_PARALLEL: usize = 24;
const MAX_TRIES: usize = 128;
const FRESH: usize = 1000;
/// Filter peers remembered as fast, and of them tried first next time.
const BOOK_KEEP: usize = 64;
const BOOK_FIRST: usize = 24;
/// Days a remembered peer is tried for after it last served.
const BOOK_DAYS: u64 = 30;
/// Seconds a scan waits for enough filter peers: at first, or mid-way again.
const PEERLESS_S: u64 = 180;
/// Seconds before the filter peer scout goes over its addresses again.
const REROUND_S: u64 = 5;
/// New peers tried per pruned block: on mainnet many hang up on a request
/// for an old block (an upload limit reached, or no room for one more
/// connection), and one block that never comes fails the sync.
const BLOCK_TRIES: usize = 8;
/// Seconds before a block that hasn't come is asked of another peer too:
/// directly, and through Tor or a proxy.
const BLOCK_HEDGE_S: u64 = 10;
const BLOCK_HEDGE_TOR_S: u64 = 30;
/// Blocks fetched at once from peers, decoys included, each from its own:
/// a Tor circuit and a handshake each.
const BLOCK_WORKERS: usize = 6;
/// Filters per step of a scan whose filters come from peers: a whole saved
/// step, as each filter is tested as it arrives and none is kept. Their
/// hashes are asked 2,000 at a time, the most a peer answers.
const PEER_BATCH: u32 = STEP;
/// Peers whose hashes of every filter are compared. Filter hashes aren't
/// committed in blocks, so this is what stops a peer from leaving out the
/// filter of a block that pays the wallet: where they disagree, every
/// version is fetched and tested, so one honest peer of these is enough.
pub const FILTER_PEERS: usize = 3;
/// Connections filters download over at once: over Tor or a proxy, and
/// directly, where one costs only a socket.
const FILTER_CONNS: usize = 8;
const DIRECT_FILTER_CONNS: usize = 16;
/// Peers dropped for failing (not for being slow) before the sync gives up.
const PEER_TRIES: usize = 12;
/// Filters asked of one connection at a time: over Tor or a proxy, where
/// each ask costs a slow round trip, and directly. Smaller ranges end a
/// step sooner: its last ones, on the slower peers, are less to wait for.
const RANGE: usize = 250;
const DIRECT_RANGE: usize = 100;
/// Seconds a batch waits, once all its filters are in, for its fast peers
/// still reading and for the next one's filter hashes.
const GRACE_S: u64 = 2;
/// A filter peer this many times slower than most is replaced.
const SLOW_FACTOR: f64 = 4.0;
/// Seconds the first gathering of filter peers waits for more than
/// [`FILTER_PEERS`] (each one more downloads at once): over Tor, where each
/// takes a circuit, and directly, where those that are up answer at once.
const GATHER_S: u64 = 15;
const DIRECT_GATHER_S: u64 = 3;
/// Blocks a pruned peer still has (Bitcoin Core keeps 288), with a margin.
const LIMITED_BLOCKS: u32 = 280;

/// What has been tested so far: `scripts` (per keychain, external then
/// internal, from index 0) against every block from `from` up to `height`,
/// whose hash was `hash` then. Saved with the wallet.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct NodeScan {
    pub height: u32,
    pub hash: BlockHash,
    pub scripts: [u32; 2],
    /// the lowest block tested; none (saved before it was kept): where the
    /// sync would start now, so a new creation date says it
    /// ([`crate::node::earliest_for`])
    #[serde(default)]
    pub from: Option<u32>,
    /// "this wallet is new": the blocks before `from` were skipped, not
    /// missed, so a refresh doesn't check them (a creation date set since,
    /// or Sync from scratch, does)
    #[serde(default)]
    pub skipped: bool,
}

/// What a sync needs from the app around it.
pub trait SyncTarget {
    /// Run `f` on the wallet and its scan state, under the app's lock.
    fn with(&mut self, f: &mut dyn FnMut(&mut Wallet, &mut Option<NodeScan>) -> Res<()>) -> Res<()>;
    /// A step of a long scan is done: save what's there.
    fn save(&mut self) -> Res<()>;
    fn progress(&mut self, p: Progress);
    /// Set when the sync should stop (Settings changed, a new birthday,
    /// "this wallet is new"): checked between steps and while waiting on
    /// peers, so a stopped sync ends within seconds.
    fn stop(&self) -> std::sync::Arc<std::sync::atomic::AtomicBool>;
    fn stopped(&self) -> bool {
        self.stop().load(std::sync::atomic::Ordering::Relaxed)
    }
}

/// Where pruned blocks come from.
#[derive(Clone, Debug)]
pub enum Peers {
    /// random peers from the node's address book, each through this SOCKS5
    /// proxy (`host:port`): the built-in Tor, or yours
    Proxy(String),
    /// the same through the built-in Tor, started only when a peer is first
    /// dialed (a node with its filter index may need none): a Tor that
    /// won't start fails that request, never one made directly instead
    Tor,
    /// random peers from the node's address book, connected to directly:
    /// they see this computer's IP address
    Clear,
    /// these addresses, connected to directly: for tests on regtest only
    Direct(Vec<String>),
}

pub struct Node {
    /// your node's RPC (`bitcoind://`); none for a peer-to-peer sync
    /// ([`Node::from_peers`])
    rpc: Option<Rpc>,
    /// the chain: from the node's first block, or as given
    network: std::sync::OnceLock<Network>,
    peers: Peers,
    /// the proxy setting as given, for [`Node::route`]
    proxy: String,
    /// your own node as a peer (`p2p://host:port`)
    own: Option<OwnPeer>,
    /// without an RPC: the block hashes from height `.0` on, from the
    /// peer-to-peer header sync
    headers: Option<(u32, Vec<BlockHash>)>,
    /// without an RPC: peers to try for filters and blocks (`host:port`),
    /// from the DNS seeds when first needed ([`crate::p2p::seed_addrs`])
    seeds: std::sync::OnceLock<Vec<String>>,
    /// peers whose filter hashes are compared ([`FILTER_PEERS`])
    pub filter_peers: usize,
    /// why other peers stand in for your node, for the page ([`Progress::via`])
    pub via: &'static str,
    /// steps of the sync before this one's (the header sync), for progress
    pub steps_before: u8,
    pub decoys: usize,
    /// one block at a time, with random waits, when peers are reached
    /// through Tor or a proxy (directly, the IP address links the fetches
    /// anyway)
    pub pace: bool,
    /// where a wallet's first scan starts, from its birthday; else at
    /// segwit's activation
    pub start: Option<u32>,
    /// "this wallet is new": the first sync skips the past blocks
    pub new_wallet: bool,
    /// the sync's stop flag ([`SyncTarget::stop`]), for the waits on peers
    stop: std::sync::Arc<std::sync::atomic::AtomicBool>,
    /// set when a step failed: what runs next to it stops too
    abort: std::sync::atomic::AtomicBool,
    /// set when the sync stopped because the wallet needs more scripts
    /// tested against blocks below its header chain (a peer-to-peer sync
    /// that resumed near its tip): sync again with the headers from where
    /// the wallet was tested ([`crate::p2p::P2p::sync`])
    pub needs_headers: std::sync::atomic::AtomicBool,
    /// how long a block may take from one peer before another is asked too
    hedge: Duration,
    /// how long to wait for enough filter peers ([`PEERLESS_S`])
    peerless: Duration,
    /// filters asked of one connection at a time
    range: usize,
    /// peers that hung up when asked for a block (most likely past their
    /// upload limit, which old blocks count against): not asked for one
    /// again this sync
    no_blocks: Mutex<HashSet<String>>,
}

/// Your own node as a peer: where, what it offers, and the connection to it,
/// opened on first use.
pub struct OwnPeer {
    addr: String,
    services: ServiceFlags,
    conn: Mutex<Option<TcpStream>>,
}

/// Where a scan's filters come from.
enum Filters {
    /// the node's `-blockfilterindex`
    Index,
    /// your own node, as a peer
    Own,
    Peers(FilterPeers),
}

// ------------------------------------------------------------ JSON-RPC

struct Rpc {
    url: String,
    auth: String,
}

/// `bitcoind://[user:password@]host[:port][?cookie=/path/to/.cookie]`. With
/// no user, the cookie file: given, or in the default data folder for
/// `network`.
pub fn parse_url(url: &str, network: Network) -> Res<(String, String)> {
    let rest = url.strip_prefix("bitcoind://").ok_or("a node's address starts with bitcoind://")?;
    let (rest, query) = rest.split_once('?').map(|(r, q)| (r, Some(q))).unwrap_or((rest, None));
    let (creds, hostport) = rest.rsplit_once('@').map(|(c, h)| (Some(c), h)).unwrap_or((None, rest));
    let hostport = hostport.trim_end_matches('/');
    if hostport.is_empty() {
        return Err("bitcoind:// needs the node's host, like bitcoind://127.0.0.1:8332".into());
    }
    let has_port = hostport.rsplit_once(':').is_some_and(|(_, p)| p.chars().all(|c| c.is_ascii_digit())) && !hostport.ends_with(']');
    let hostport = if has_port { hostport.to_string() } else { format!("{hostport}:{}", default_port(network)) };
    let cookie = query.and_then(|q| q.split('&').find_map(|kv| kv.strip_prefix("cookie=")));
    let userpass = match (creds, cookie) {
        (Some(c), _) => c.to_string(),
        (None, Some(path)) => read_cookie(std::path::Path::new(path))?,
        (None, None) => read_cookie(&default_cookie(network)?)?,
    };
    Ok((format!("http://{hostport}/"), userpass))
}

/// The chain's usual peer-to-peer port.
pub fn peer_port(network: Network) -> u16 {
    match network {
        Network::Bitcoin => 8333,
        Network::Testnet => 18333,
        Network::Testnet4 => 48333,
        Network::Regtest => 18444,
        _ => 38333,
    }
}

fn default_port(network: Network) -> u16 {
    match network {
        Network::Bitcoin => 8332,
        Network::Testnet => 18332,
        Network::Testnet4 => 48332,
        Network::Regtest => 18443,
        _ => 38332,
    }
}

/// Bitcoin Core's default data folder: `%APPDATA%\Bitcoin` on Windows,
/// `~/Library/Application Support/Bitcoin` on macOS, `~/.bitcoin` elsewhere.
fn default_data_dir() -> Res<std::path::PathBuf> {
    let var = |name: &str| std::env::var_os(name).map(std::path::PathBuf::from).ok_or(format!("no {name} folder to find the node's cookie in"));
    Ok(if cfg!(windows) {
        var("APPDATA")?.join("Bitcoin")
    } else if cfg!(target_os = "macos") {
        var("HOME")?.join("Library/Application Support/Bitcoin")
    } else {
        var("HOME")?.join(".bitcoin")
    })
}

fn default_cookie(network: Network) -> Res<std::path::PathBuf> {
    let dir = default_data_dir()?;
    Ok(match network {
        Network::Bitcoin => dir,
        Network::Testnet => dir.join("testnet3"),
        Network::Testnet4 => dir.join("testnet4"),
        Network::Regtest => dir.join("regtest"),
        _ => dir.join("signet"),
    }
    .join(".cookie"))
}

fn read_cookie(path: &std::path::Path) -> Res<String> {
    std::fs::read_to_string(path).map(|s| s.trim().to_string()).map_err(|e| {
        format!(
            "Can't read the node's cookie at {} ({e}). Is bitcoind running? Or add the login: bitcoind://user:password@host:port",
            path.display()
        )
    })
}

#[derive(Debug)]
struct RpcError {
    code: i64,
    message: String,
}

impl Rpc {
    fn post(&self, body: &Value) -> Res<Value> {
        let resp = minreq::post(&self.url)
            .with_header("Authorization", format!("Basic {}", B64.encode(&self.auth)))
            .with_header("Content-Type", "application/json")
            .with_timeout(RPC_TIMEOUT_S)
            .with_body(body.to_string())
            .send()
            .map_err(|e| format!("Can't reach your node at {} ({e}). Is bitcoind running with server=1?", self.url))?;
        match resp.status_code {
            401 | 403 => return Err("Your node refused the login: check the cookie file, or the user and password".into()),
            _ => {}
        }
        serde_json::from_slice(resp.as_bytes()).map_err(|e| format!("the node's answer isn't JSON-RPC (HTTP {}): {e}", resp.status_code))
    }

    fn one(reply: &Value) -> Result<Value, RpcError> {
        match reply.get("error") {
            Some(e) if !e.is_null() => Err(RpcError {
                code: e["code"].as_i64().unwrap_or(0),
                message: e["message"].as_str().unwrap_or("").to_string(),
            }),
            _ => Ok(reply["result"].clone()),
        }
    }

    fn call_raw(&self, method: &str, params: Value) -> Res<Result<Value, RpcError>> {
        let reply = self.post(&json!({"jsonrpc": "1.0", "id": 0, "method": method, "params": params}))?;
        Ok(Self::one(&reply))
    }

    fn call(&self, method: &str, params: Value) -> Res<Value> {
        self.call_raw(method, params)?.map_err(|e| format!("{method}: {} (code {})", e.message, e.code))
    }

    /// Several calls in one request; answers in the same order.
    fn batch(&self, calls: &[(&str, Value)]) -> Res<Vec<Result<Value, RpcError>>> {
        if calls.is_empty() {
            return Ok(vec![]);
        }
        let body: Vec<Value> = calls
            .iter()
            .enumerate()
            .map(|(i, (m, p))| json!({"jsonrpc": "1.0", "id": i, "method": m, "params": p}))
            .collect();
        let reply = self.post(&Value::Array(body))?;
        let replies = reply.as_array().ok_or("the node didn't answer the batch")?;
        let mut out: Vec<Option<Result<Value, RpcError>>> = (0..calls.len()).map(|_| None).collect();
        for r in replies {
            if let Some(i) = r["id"].as_u64().map(|i| i as usize).filter(|i| *i < out.len()) {
                out[i] = Some(Self::one(r));
            }
        }
        out.into_iter()
            .map(|r| r.ok_or_else(|| "the node's batch answer is missing a reply".to_string()))
            .collect()
    }
}

fn hash_of(v: &Value) -> Res<BlockHash> {
    v.as_str().ok_or("expected a block hash")?.parse().map_err(err)
}

// ------------------------------------------------------------ the node

pub struct ChainInfo {
    pub chain: String,
    pub height: u32,
    /// the lowest height whose block the node still has
    pub prune_height: u32,
    pub syncing: bool,
}

/// The first block a native segwit output can be in: nothing earlier is
/// ever tested.
/// The lowest block a scan of `network` looks at: where segwit began, as
/// [`earliest`] says from a node's chain name.
pub fn earliest_for(network: Network) -> u32 {
    match network {
        Network::Bitcoin => earliest("main"),
        Network::Testnet => earliest("test"),
        _ => 0,
    }
}

fn earliest(chain: &str) -> u32 {
    match chain {
        "main" => 481_824,
        "test" => 834_624,
        _ => 0,
    }
}

/// How peers are reached, from a resolved proxy setting: a SOCKS5 address
/// (`socks5://host:port`, the built-in Tor's or yours), or empty for directly.
fn peers_of(proxy: &str) -> Res<Peers> {
    let proxy = proxy.trim();
    if proxy.is_empty() {
        return Ok(Peers::Clear);
    }
    if proxy == "tor" {
        return Ok(Peers::Tor);
    }
    proxy
        .strip_prefix("socks5h://")
        .or_else(|| proxy.strip_prefix("socks5://"))
        .map(|p| Peers::Proxy(p.to_string()))
        .ok_or_else(|| "other peers are reached through a SOCKS5 proxy, like socks5://127.0.0.1:9050, or tor".to_string())
}

impl Node {
    fn blank(peers: Peers, proxy: &str) -> Node {
        Node {
            rpc: None,
            network: std::sync::OnceLock::new(),
            peers,
            proxy: proxy.trim().into(),
            own: None,
            headers: None,
            seeds: std::sync::OnceLock::new(),
            filter_peers: FILTER_PEERS,
            via: "",
            steps_before: 0,
            decoys: DECOYS,
            pace: false,
            start: None,
            new_wallet: false,
            stop: Default::default(),
            abort: Default::default(),
            needs_headers: Default::default(),
            peerless: Duration::from_secs(PEERLESS_S),
            hedge: Duration::from_secs(if Route::of(proxy) == Route::Direct { BLOCK_HEDGE_S } else { BLOCK_HEDGE_TOR_S }),
            range: if Route::of(proxy) == Route::Direct { DIRECT_RANGE } else { RANGE },
            no_blocks: Default::default(),
        }
    }

    /// Your Bitcoin Core over its RPC (`bitcoind://`). `proxy` is how other
    /// peers are reached (see [`peers_of`]); the node itself always directly.
    pub fn connect(url: &str, proxy: &str, network: Network) -> Res<Node> {
        let (url, auth) = parse_url(url, network)?;
        Ok(Node { rpc: Some(Rpc { url, auth }), ..Node::blank(peers_of(proxy)?, proxy) })
    }

    /// A node whose filters and pruned blocks come from `peers`, directly, at
    /// once (one of them enough for filters). Not private: for tests.
    pub fn with_direct_peers(url: &str, network: Network, peers: Vec<String>) -> Res<Node> {
        let (url, auth) = parse_url(url, network)?;
        Ok(Node { rpc: Some(Rpc { url, auth }), decoys: 1, filter_peers: 1, ..Node::blank(Peers::Direct(peers), "") })
    }

    /// A sync from peers alone, no RPC ([`crate::p2p`]): the block hashes
    /// `headers` (from height `.0` on) from the header sync, and your own
    /// node as a peer (`host:port` and what it offers), if any. What it
    /// doesn't send comes from peers the DNS seeds give, looked up only
    /// then; blocks from them several at once, with the decoys and waits
    /// the caller sets (none here).
    pub fn from_peers(network: Network, headers: (u32, Vec<BlockHash>), proxy: &str, own: Option<(String, ServiceFlags)>) -> Res<Node> {
        let n = Node {
            own: own.map(|(addr, services)| OwnPeer { addr, services, conn: Mutex::new(None) }),
            headers: Some(headers),
            decoys: 0,
            ..Node::blank(peers_of(proxy)?, proxy)
        };
        let _ = n.network.set(network);
        Ok(n)
    }

    /// Other peers reached directly from these (tests on regtest), one of
    /// them enough for filters.
    pub fn direct_peers(mut self, peers: Vec<String>) -> Node {
        self.seeds = peers.clone().into();
        self.peers = Peers::Direct(peers);
        self.filter_peers = 1;
        self
    }

    /// How other peers are reached.
    pub fn route(&self) -> Route {
        Route::of(&self.proxy)
    }

    fn rpc(&self) -> Res<&Rpc> {
        self.rpc.as_ref().ok_or_else(|| "no node to ask".to_string())
    }

    /// What the node offers and where a sync will get what, for Settings.
    pub fn describe(&self) -> Res<String> {
        let info = self.info()?;
        let v = self.rpc()?.call("getindexinfo", json!(["basic block filter index"]))?;
        let index = v.get("basic block filter index");
        let synced = index.is_some_and(|i| i["synced"].as_bool().unwrap_or(false));
        let pruned = info.prune_height > 0;
        let peers = match self.route() {
            Route::Tor => "other peers over Tor",
            Route::Proxy => "other peers through your proxy",
            Route::Direct => "other peers directly (they see your IP address)",
        };
        let what = match (pruned, index.is_some(), synced) {
            (true, _, true) => "Your node is pruned and has a block filter index.",
            (false, _, true) => "Your node has a block filter index.",
            (_, true, false) => "Your node is still building its block filter index.",
            (true, false, _) => "Your node is pruned and has no block filter index.",
            (false, false, _) => "Your node has no block filter index.",
        };
        let from = match (synced, pruned) {
            (true, true) => format!("Payments are found with its filters; blocks it has pruned come from {peers}."),
            (true, false) => "Payments are found with its filters and blocks.".to_string(),
            (false, true) => format!(
                "Filters come from {peers}, which is slower; blocks from your node, or from those peers where it has pruned them. Add blockfilterindex=1 to its bitcoin.conf to use its own filters."
            ),
            (false, false) => format!(
                "Filters come from {peers}, which is slower; blocks from your node. Add blockfilterindex=1 to its bitcoin.conf to use its own filters."
            ),
        };
        Ok(format!("{what} {from} Fees, sending and unconfirmed payments come from your node."))
    }

    pub fn genesis(&self) -> Res<BlockHash> {
        hash_of(&self.rpc()?.call("getblockhash", json!([0]))?)
    }

    pub fn info(&self) -> Res<ChainInfo> {
        let Some(rpc) = &self.rpc else {
            let (from, hashes) = self.headers.as_ref().ok_or("no headers")?;
            let chain = match self.chain()? {
                Network::Bitcoin => "main",
                Network::Testnet => "test",
                Network::Testnet4 => "testnet4",
                Network::Signet => "signet",
                _ => "regtest",
            };
            return Ok(ChainInfo { chain: chain.into(), height: from + hashes.len() as u32 - 1, prune_height: 0, syncing: false });
        };
        let v = rpc.call("getblockchaininfo", json!([]))?;
        let height = v["blocks"].as_u64().ok_or("getblockchaininfo: no height")? as u32;
        let pruned = v["pruned"].as_bool().unwrap_or(false);
        Ok(ChainInfo {
            chain: v["chain"].as_str().unwrap_or("").to_string(),
            height,
            prune_height: if pruned { v["pruneheight"].as_u64().unwrap_or(0) as u32 } else { 0 },
            syncing: v["initialblockdownload"].as_bool().unwrap_or(false),
        })
    }

    /// How far the node's block filter index goes; None when it has none,
    /// or is still building it: then the sync runs on peers ([`Node::p2p`]).
    pub fn filter_index_height(&self) -> Res<Option<u32>> {
        let Some(rpc) = &self.rpc else { return Ok(None) };
        let v = rpc.call("getindexinfo", json!(["basic block filter index"]))?;
        Ok(v.get("basic block filter index")
            .filter(|idx| idx["synced"].as_bool().unwrap_or(false))
            .map(|idx| idx["best_block_height"].as_u64().unwrap_or(0) as u32))
    }

    pub fn broadcast(&self, tx: &Transaction) -> Res<Txid> {
        let v = self.rpc()?.call("sendrawtransaction", json!([serialize_hex(tx)]))?;
        let txid: Txid = v.as_str().ok_or("sendrawtransaction: no txid")?.parse().map_err(err)?;
        // the receipt has to be for this transaction, not one the node made up
        if txid != tx.compute_txid() {
            return Err(format!("Your node answered with another transaction ({txid}). It may not have sent this one."));
        }
        Ok(txid)
    }

    /// `estimatesmartfee` for 1, 6 and 144 blocks, in sat/vB. A node with
    /// too little history to estimate (a new signet or regtest node) gives
    /// its mempool's minimum instead.
    pub fn fee_rates(&self) -> Res<FeeRates> {
        let calls: Vec<(&str, Value)> = [1, 6, 144].iter().map(|t| ("estimatesmartfee", json!([t]))).collect();
        let rpc = self.rpc()?;
        let answers = rpc.batch(&calls)?;
        let floor = || -> Res<f64> {
            let v = rpc.call("getmempoolinfo", json!([]))?;
            Ok((v["mempoolminfee"].as_f64().unwrap_or(0.00001) * 1e5).max(0.1))
        };
        let mut rates = vec![];
        for a in answers {
            let btc_kvb = a.ok().and_then(|v| v["feerate"].as_f64());
            rates.push(match btc_kvb {
                Some(r) if r > 0.0 => r * 1e5,
                _ => floor()?,
            });
        }
        let round = |r: f64| (r * 10.0).ceil() / 10.0;
        Ok(FeeRates { fast: round(rates[0]), normal: round(rates[1].min(rates[0])), slow: round(rates[2].min(rates[1].min(rates[0]))) })
    }

    fn hashes(&self, heights: std::ops::RangeInclusive<u32>) -> Res<Vec<BlockHash>> {
        let Some(rpc) = &self.rpc else {
            let (from, hashes) = self.headers.as_ref().ok_or("no headers")?;
            let (a, b) = (heights.start().checked_sub(*from), heights.end().checked_sub(*from));
            return match (a, b) {
                (Some(a), Some(b)) if (b as usize) < hashes.len() => Ok(hashes[a as usize..=b as usize].to_vec()),
                _ => Err(format!("no header for blocks {heights:?}")),
            };
        };
        let calls: Vec<(&str, Value)> = heights.map(|h| ("getblockhash", json!([h]))).collect();
        rpc.batch(&calls)?
            .into_iter()
            .map(|r| hash_of(&r.map_err(|e| format!("getblockhash: {}", e.message))?))
            .collect()
    }

    fn index_filters(&self, hashes: &[BlockHash]) -> Res<Vec<BlockFilter>> {
        let calls: Vec<(&str, Value)> = hashes.iter().map(|h| ("getblockfilter", json!([h.to_string(), "basic"]))).collect();
        self.rpc()?
            .batch(&calls)?
            .into_iter()
            .map(|r| {
                let v = r.map_err(|e| format!("getblockfilter: {}", e.message))?;
                let bytes = Vec::<u8>::from_hex(v["filter"].as_str().ok_or("getblockfilter: no filter")?).map_err(err)?;
                Ok(BlockFilter::new(&bytes))
            })
            .collect()
    }

    /// The block from your node (over the RPC, or as a peer), or None when
    /// it doesn't have it (pruned) or there's none.
    fn local_block(&self, hash: &BlockHash) -> Res<Option<Block>> {
        if let Some(rpc) = &self.rpc {
            return match rpc.call_raw("getblock", json!([hash.to_string(), 0]))? {
                Ok(v) => Ok(Some(deserialize_hex(v.as_str().ok_or("getblock: no block")?).map_err(err)?)),
                // "Block not available (pruned data)"
                Err(e) if e.message.contains("prune") || e.message.contains("not available") => Ok(None),
                Err(e) => Err(format!("getblock: {}", e.message)),
            };
        }
        if self.own.is_none() {
            return Ok(None);
        }
        let magic = self.magic()?;
        let block = self.with_own(|s| request_block(s, magic, *hash))?;
        check_block(&block, *hash)?;
        Ok(Some(block))
    }

    /// `f` on the connection to your own node (opened, or opened again once
    /// if it broke): directly when it's at a local address or there's no
    /// proxy, else through it.
    fn with_own<T>(&self, mut f: impl FnMut(&mut TcpStream) -> Res<T>) -> Res<T> {
        let own = self.own.as_ref().ok_or("no node of your own")?;
        let mut conn = own.conn.lock().unwrap();
        for attempt in 0..2 {
            if conn.is_none() {
                let host = own.addr.rsplit_once(':').map_or(own.addr.as_str(), |(h, _)| h);
                let peers = match &self.peers {
                    Peers::Proxy(p) if !crate::local_host(host) => Peers::Proxy(p.clone()),
                    Peers::Tor if !crate::local_host(host) => Peers::Tor,
                    _ => Peers::Clear,
                };
                *conn = Some(connect(&peers, &own.addr, self.magic()?, ServiceFlags::NONE).map_err(|e| format!("Can't reach your node at {}: {e}", own.addr))?);
            }
            match f(conn.as_mut().unwrap()) {
                Ok(v) => return Ok(v),
                Err(e) if attempt == 0 => {
                    eprintln!("companion: your node: {e}; connecting again");
                    *conn = None;
                }
                Err(e) => return Err(e),
            }
        }
        unreachable!()
    }
}

// ------------------------------------------------------------ scripts

/// The wallet's scripts, both keychains, indices `from..to`.
fn derive(descs: &[ExtendedDescriptor; 2], from: [u32; 2], to: [u32; 2]) -> Res<Vec<(ScriptBuf, KeychainKind, u32)>> {
    let mut out = vec![];
    for (k, kind) in [KeychainKind::External, KeychainKind::Internal].into_iter().enumerate() {
        for i in from[k]..to[k] {
            out.push((descs[k].at_derivation_index(i).map_err(err)?.script_pubkey(), kind, i));
        }
    }
    Ok(out)
}

fn keychain_index(k: KeychainKind) -> usize {
    match k {
        KeychainKind::External => 0,
        KeychainKind::Internal => 1,
    }
}

/// How many scripts per keychain should be covered, given the highest index
/// used or handed out (`used`) and what is covered now.
pub fn wanted(used: [Option<u32>; 2], covered: [u32; 2]) -> [u32; 2] {
    let mut want = covered;
    for k in 0..2 {
        let next = used[k].map_or(0, |u| u + 1);
        if next + GAP > covered[k] {
            want[k] = next + LOOKAHEAD;
        }
    }
    want
}

/// Reveal, in the wallet, every index a transaction in `txs` pays to, so the
/// wallet counts it as its own (it only looks a little past what's revealed).
/// Returns them, as (keychain, index).
fn mark_used<'a>(
    txs: impl Iterator<Item = &'a Transaction>,
    known: &HashMap<ScriptBuf, (KeychainKind, u32)>,
    used: &mut [Option<u32>; 2],
) -> Vec<(usize, u32)> {
    let mut paid = vec![];
    for tx in txs {
        for out in &tx.output {
            if let Some((k, i)) = known.get(&out.script_pubkey) {
                let slot = &mut used[keychain_index(*k)];
                *slot = Some(slot.map_or(*i, |u| u.max(*i)));
                paid.push((keychain_index(*k), *i));
            }
        }
    }
    paid
}

/// Per keychain, each index this sync found paid, and the lowest block it was
/// paid in.
type Seen = [std::collections::BTreeMap<u32, u32>; 2];

/// Where scripts `covered..want` (more addresses, as the wallet turned out to
/// use those near the end of `covered`) must be tested from: the lowest
/// block this sync found one of those near the end paid in. A guess:
/// addresses are handed out in order, but not always paid in order (an
/// address given out early, paid late), and a payment to a later one in an
/// earlier block would be missed. So it's only taken when the filters come
/// from other peers, where testing from the start means downloading them
/// all again; filters from your node are tested from the start. None (test
/// from the start) when it was the wallet itself that said they're used
/// (addresses handed out since the last sync, or found by an earlier one):
/// when isn't known.
fn rescan_from(seen: &Seen, from_wallet: [Option<u32>; 2], covered: [u32; 2], want: [u32; 2]) -> Option<u32> {
    let mut from: Option<u32> = None;
    for k in 0..2 {
        if want[k] == covered[k] {
            continue;
        }
        // what made `wanted` grow this keychain: an index this near the end
        let near = covered[k].saturating_sub(GAP);
        if from_wallet[k].is_some_and(|u| u >= near) {
            return None;
        }
        let h = seen[k].range(near..).map(|(_, h)| *h).min()?;
        from = Some(from.map_or(h, |f| f.min(h)));
    }
    from
}

fn reveal(wallet: &mut Wallet, used: [Option<u32>; 2]) {
    for (k, kind) in [KeychainKind::External, KeychainKind::Internal].into_iter().enumerate() {
        if let Some(i) = used[k] {
            if wallet.derivation_index(kind).is_none_or(|d| d < i) {
                wallet.reveal_addresses_to(kind, i).for_each(drop);
            }
        }
    }
}

/// Make `block` (at `height`) the wallet's tip-or-below: inserting it purges
/// any checkpoint of another chain at or above it.
fn set_checkpoint(wallet: &mut Wallet, block: BlockId) -> Res<()> {
    if block.height == 0 {
        return Ok(());
    }
    let chain = wallet.latest_checkpoint().insert(block);
    wallet.apply_update(Update { chain: Some(chain), ..Default::default() }).map_err(err)
}

// ------------------------------------------------------------ sync

/// Mempool transactions already looked at, per wallet and script count, so
/// each sync only fetches the new ones.
static MEMPOOL_SEEN: Mutex<Option<(String, HashSet<Txid>)>> = Mutex::new(None);

/// Look at every mempool transaction again on the next sync: for a wallet
/// that starts over.
pub fn forget_mempool() {
    *MEMPOOL_SEEN.lock().unwrap() = None;
}

/// What a block that matched tells: the wallet's scripts it pays (and
/// from what height on, in `seen`), and the block itself, into the wallet.
fn apply_block(
    block: &Block,
    id: BlockId,
    known: &HashMap<ScriptBuf, (KeychainKind, u32)>,
    used: &mut [Option<u32>; 2],
    seen: &mut Seen,
    t: &mut dyn SyncTarget,
) -> Res<()> {
    for (k, i) in mark_used(block.txdata.iter(), known, used) {
        let h = seen[k].entry(i).or_insert(id.height);
        *h = (*h).min(id.height);
    }
    let u = *used;
    t.with(&mut |w, _| {
        reveal(w, u);
        // Into the chain first: a block below the wallet's tip (an older one
        // found by new scripts) only connects that way.
        let prev = BlockId { height: id.height - 1, hash: block.header.prev_blockhash };
        set_checkpoint(w, prev)?;
        set_checkpoint(w, id)?;
        w.apply_block_connected_to(block, id.height, prev).map_err(err)
    })
}

/// Drop the wallet's blocks above `height`: ones your node's chain no longer
/// has, with nothing at their height yet to replace them ([`set_checkpoint`]
/// drops a block only for another at its height). The wallet is rebuilt
/// from what it holds without them; payments in them are unconfirmed again.
fn drop_above(w: &mut Wallet, height: u32) -> Res<()> {
    let mut local_chain = w.local_chain().initial_changeset();
    local_chain.blocks.retain(|h, _| *h <= height);
    let all = bdk_wallet::ChangeSet {
        descriptor: Some(w.public_descriptor(KeychainKind::External).clone()),
        change_descriptor: Some(w.public_descriptor(KeychainKind::Internal).clone()),
        network: Some(w.network()),
        local_chain,
        tx_graph: w.tx_graph().initial_changeset(),
        indexer: bdk_wallet::chain::Indexer::initial_changeset(w.spk_index()),
        ..Default::default()
    };
    *w = Wallet::load().load_wallet_no_persist(all).map_err(err)?.ok_or("the wallet couldn't be rebuilt")?;
    Ok(())
}

/// Everything up to `last` tested against `covered` scripts: saved, so the
/// next sync goes on from there.
fn save_scan(t: &mut dyn SyncTarget, last: BlockId, covered: [u32; 2], from: u32) -> Res<()> {
    t.with(&mut |w, s| {
        set_checkpoint(w, last)?;
        let skipped = s.as_ref().is_some_and(|o| o.skipped);
        *s = Some(NodeScan { height: last.height, hash: last.hash, scripts: covered, from: Some(from), skipped });
        Ok(())
    })?;
    t.save()
}

/// Where a step's time went, for the log.
#[derive(Default, Clone, Copy, Debug)]
struct Times {
    /// waiting for the block hashes from your node
    hashes: Duration,
    /// getting the filter hashes from peers
    said: Duration,
    /// getting the filters from peers, `bytes` of them
    download: Duration,
    bytes: u64,
    /// of that, after the last range was started: the slowest ones
    tail: Duration,
    /// the step's filters in all
    filters: Duration,
    /// filter connections at most; replaced as slow; failed
    conns: usize,
    /// the peers' speeds this step, bytes a second: slowest, middle, fastest
    peer_rates: [f64; 3],
    slow: usize,
    failed: usize,
}

/// What a step's filters matched: its blocks, to fetch and apply.
struct Matched {
    from: u32,
    scripts: usize,
    blocks: Vec<BlockId>,
    last: BlockId,
    times: Times,
}

/// A step's blocks being fetched, on a thread of their own, while the next
/// step's filters come in.
struct Pending<'scope> {
    m: Matched,
    /// how many from other peers
    pruned: usize,
    /// when the last block came
    job: std::thread::ScopedJoinHandle<'scope, Res<std::time::Instant>>,
    rx: std::sync::mpsc::Receiver<(Block, BlockId)>,
    began: std::time::Instant,
}

/// Sets the flag when dropped armed: a block fetch running next to a step
/// that failed stops too, rather than the failure waiting for it.
struct Abort<'a>(&'a std::sync::atomic::AtomicBool, bool);

impl Drop for Abort<'_> {
    fn drop(&mut self) {
        if self.1 {
            self.0.store(true, std::sync::atomic::Ordering::Relaxed);
        }
    }
}

/// The next step's blocks, prepared while this one downloads: their hashes
/// from your node, then their filter hashes from the first [`Ahead::want`]
/// filter connections done with this step's ranges.
struct Ahead {
    from: u32,
    hashes: std::sync::OnceLock<Vec<BlockHash>>,
    said: Mutex<Vec<(String, Vec<FilterHash>)>>,
    want: usize,
}

impl Ahead {
    fn new(from: u32, want: usize) -> Ahead {
        Ahead { from, hashes: Default::default(), said: Mutex::new(vec![]), want }
    }
}

impl Node {
    /// Sync the wallet: its history from compact block filters (the node's
    /// index, your node as a peer, or other peers), then, with an RPC, the
    /// mempool.
    pub fn sync(&mut self, t: &mut dyn SyncTarget) -> Res<()> {
        self.stop = t.stop();
        self.abort.store(false, std::sync::atomic::Ordering::Relaxed);
        self.needs_headers.store(false, std::sync::atomic::Ordering::Relaxed);
        let info = self.info()?;
        if info.syncing {
            return Err(format!("Your node is still catching up with the chain (at block {}). Try again when it's done.", info.height));
        }
        let index = self.filter_index_height()?;
        if self.rpc.is_some() && index.is_none() {
            self.via = if info.prune_height > 0 { "no_index_pruned" } else { "no_index" };
        }
        let this = &*self;
        this.sync_with(t, info, index)
    }

    fn sync_with(&self, t: &mut dyn SyncTarget, info: ChainInfo, index: Option<u32>) -> Res<()> {
        let began = std::time::Instant::now();
        let top = index.map_or(info.height, |h| h.min(info.height));
        let mut filters = match (&index, &self.own) {
            (Some(_), _) => Filters::Index,
            (None, Some(own)) if own.services.has(ServiceFlags::COMPACT_FILTERS) => Filters::Own,
            _ => Filters::Peers(FilterPeers::default()),
        };
        // the lowest block whose hash is known: a peer-to-peer sync's header
        // chain starts near where the last sync ended
        let known = self.headers.as_ref().map_or(0, |(from, _)| *from);
        let start = earliest(&info.chain).max(self.start.unwrap_or(0)).max(known);
        // blocks from here up come from your node; below, from other peers
        let local_from = match (&self.rpc, &self.own) {
            (Some(_), _) => info.prune_height,
            (None, Some(own)) if own.services.has(ServiceFlags::NETWORK) => 0,
            (None, Some(own)) if own.services.has(ServiceFlags::NETWORK_LIMITED) => info.height.saturating_sub(LIMITED_BLOCKS),
            _ => u32::MAX,
        };

        // What the wallet is, what it has handed out, and what's been tested.
        let mut descs = None;
        let mut used = [None, None];
        let mut scan = None;
        let mut cps: Vec<BlockId> = vec![];
        // Your node's chain went back (a block invalidated, none mined on it
        // yet; not its filter index being behind): the wallet's blocks above
        // its tip are dropped, and so is what was tested against them.
        if self.rpc.is_some() {
            t.with(&mut |w, s| {
                if w.latest_checkpoint().height() <= info.height {
                    return Ok(());
                }
                eprintln!("companion: your node's chain is back at block {}, below the wallet's", info.height);
                drop_above(w, info.height)?;
                if let Some(old) = s.take() {
                    let below = w.latest_checkpoint().block_id();
                    *s = match old {
                        old if old.height <= info.height => Some(old),
                        old if below.height >= start => Some(NodeScan { height: below.height, hash: below.hash, ..old }),
                        _ => None,
                    };
                }
                Ok(())
            })?;
        }
        t.with(&mut |w, s| {
            descs = Some([w.public_descriptor(KeychainKind::External).clone(), w.public_descriptor(KeychainKind::Internal).clone()]);
            used = [w.derivation_index(KeychainKind::External), w.derivation_index(KeychainKind::Internal)];
            scan = s.clone();
            cps = w.latest_checkpoint().iter().map(|c| c.block_id()).filter(|b| b.height > known && b.height <= top).collect();
            Ok(())
        })?;
        let descs = descs.ok_or("no wallet")?;
        let from_wallet = used;
        let mut seen: Seen = Default::default();

        // A reorg: drop the wallet's blocks from the old chain, and test
        // again from where both chains agree.
        let mut stale: Option<BlockId> = None; // the lowest one off the chain
        for b in &cps {
            let now = self.hashes(b.height..=b.height)?[0];
            if now != b.hash {
                stale = Some(BlockId { height: b.height, hash: now });
            }
        }
        if let Some(fork) = stale {
            t.with(&mut |w, s| {
                set_checkpoint(w, fork)?;
                if let Some(old) = s.take() {
                    // tested up to the last block both chains share
                    let agree = w.latest_checkpoint().floor_at(fork.height - 1).map(|c| c.block_id());
                    *s = match agree {
                        _ if old.height < fork.height => Some(old),
                        Some(a) if a.height >= start => Some(NodeScan { height: a.height, hash: a.hash, ..old }),
                        _ => None,
                    };
                }
                scan = s.clone();
                Ok(())
            })?;
        }
        if let Some(s) = &scan {
            let off = s.height < known || (s.height <= top && self.hashes(s.height..=s.height)?[0] != s.hash);
            if off {
                scan = None; // off the chain and no checkpoint to say where: start over
            }
        }

        let (mut covered, mut next) = match &scan {
            // a creation date moved past where an unfinished scan got to: on from it
            Some(s) => (s.scripts, (s.height + 1).max(start)),
            None => ([0, 0], start),
        };
        // Where the wallet's creation date says to look from, and from where
        // all is tested already: further up when the date moved earlier.
        let scan_start = earliest(&info.chain).max(self.start.unwrap_or(0));
        // (no scan yet: from where this one starts)
        let mut tested_from = match &scan {
            Some(s) => s.from.unwrap_or(scan_start).max(scan_start),
            None => start,
        };
        if self.new_wallet && next <= top {
            // "this wallet is new": nothing to find in the past blocks
            covered = wanted(used, covered);
            let tip = BlockId { height: top, hash: self.hashes(top..=top)?[0] };
            tested_from = top + 1;
            t.with(&mut |w, s| {
                set_checkpoint(w, tip)?;
                *s = Some(NodeScan { height: tip.height, hash: tip.hash, scripts: covered, from: Some(top + 1), skipped: true });
                Ok(())
            })?;
            t.save()?;
            next = top + 1;
        }
        let mut known_scripts: HashMap<ScriptBuf, (KeychainKind, u32)> =
            derive(&descs, [0, 0], covered)?.into_iter().map(|(s, k, i)| (s, (k, i))).collect();

        // A creation date moved earlier: only the blocks from it up to what
        // was tested already, with every script so far.
        if let (Some(s), false) = (scan.as_ref().filter(|s| !s.skipped), self.new_wallet) {
            let to = tested_from.min(next).min(top + 1);
            if to > scan_start {
                let to = to - 1;
                eprintln!("companion: blocks {scan_start}..={to}: before what was tested, for an earlier creation date");
                let scripts: Vec<ScriptBuf> = known_scripts.keys().cloned().collect();
                self.scan(scan_start, to, scan_start..=to, &scripts, &known_scripts, local_from, &mut filters, &mut used, &mut seen, t)?;
                save_scan(t, BlockId { height: s.height, hash: s.hash }, covered, scan_start)?;
            }
            tested_from = scan_start;
        }

        // where this sync's forward scan starts, for progress over all of it
        let forward_from = next;
        let whole = forward_from..=top;
        let peer_filters = matches!(filters, Filters::Peers(_));
        if next <= top {
            eprintln!("companion: scan of blocks {next}..={top} starts after {:.1?} (the wallet, a reorg check)", began.elapsed());
        }
        let scanning = std::time::Instant::now();
        std::thread::scope(|sc| -> Res<()> {
            let mut armed = Abort(&self.abort, true);
            // the last step's blocks, fetched while this step's filters come
            let mut pending: Option<Pending> = None;
            // the next step's block hashes, asked for while this one downloads
            type Next<'s> = (std::sync::Arc<Ahead>, std::thread::ScopedJoinHandle<'s, Res<Vec<BlockHash>>>);
            let mut ahead: Option<Next> = None;
            loop {
                let want = wanted(used, covered);
                if want != covered || next > top {
                    // the last step's blocks first: they may show more of the wallet
                    if let Some(p) = pending.take() {
                        let last = p.m.last;
                        let at = self.checking(&whole, (last.height - forward_from + 1) as u64, last.height, peer_filters);
                        self.finish_blocks(p, at, local_from, &known_scripts, &mut used, &mut seen, t)?;
                        save_scan(t, last, covered, tested_from)?;
                        continue;
                    }
                }
                if want != covered && tested_from < known && rescan_from(&seen, from_wallet, covered, want).filter(|_| peer_filters).is_none_or(|h| h < known) {
                    // New scripts to test against blocks below this sync's
                    // headers (it resumed near the last one's end): stop
                    // here, everything so far saved with the scripts it was
                    // tested with, for a sync with the headers from where
                    // the wallet was tested
                    eprintln!("companion: more scripts, to test from block {tested_from}: the headers start at {known}");
                    self.needs_headers.store(true, std::sync::atomic::Ordering::Relaxed);
                    armed.1 = false;
                    return Ok(());
                }
                if want != covered {
                    // New scripts: test them against everything already tested.
                    let new = derive(&descs, covered, want)?;
                    known_scripts.extend(new.iter().map(|(s, k, i)| (s.clone(), (*k, *i))));
                    if next > start {
                        let scripts: Vec<ScriptBuf> = new.into_iter().map(|(s, ..)| s).collect();
                        let from = rescan_from(&seen, from_wallet, covered, want).filter(|_| peer_filters).map_or(start, |h| h.clamp(start, next - 1));
                        // saved against the block the scan tested last, not
                        // the one at that height now: if the chain changed
                        // meanwhile, the next sync sees it and tests again
                        let last = self.scan(from, next - 1, from..=next - 1, &scripts, &known_scripts, local_from, &mut filters, &mut used, &mut seen, t)?;
                        covered = want;
                        save_scan(t, last, covered, tested_from)?;
                    }
                    covered = want;
                    continue;
                }
                if next > top {
                    break;
                }
                // Every script, against the blocks not tested yet, a step at a time.
                let end = (next + STEP - 1).min(top);
                let scripts: Vec<ScriptBuf> = known_scripts.keys().cloned().collect();
                let waiting = std::time::Instant::now();
                let (ready, hashes) = match ahead.take() {
                    Some((a, job)) if a.from == next => {
                        let hashes = job.join().unwrap_or_else(|_| Err("stopped unexpectedly".into()))?;
                        (Some(a), hashes)
                    }
                    _ => (None, self.hashes(next..=end)?),
                };
                let hashes_in = waiting.elapsed();
                // the step after this one: its hashes meanwhile
                if end < top {
                    let a = std::sync::Arc::new(Ahead::new(end + 1, self.filter_peers));
                    let (mine, range) = (a.clone(), end + 1..=(end + STEP).min(top));
                    let job = sc.spawn(move || {
                        let hashes = self.hashes(range)?;
                        let _ = mine.hashes.set(hashes.clone());
                        Ok(hashes)
                    });
                    ahead = Some((a, job));
                }
                let after = ahead.as_ref().map(|(a, _)| &**a);
                let mut m = self.filter_step(next, hashes, &whole, &scripts, &mut filters, ready.as_deref(), after, t)?;
                m.times.hashes = hashes_in;
                // the last step's blocks, before this one's
                if let Some(p) = pending.take() {
                    let last = p.m.last;
                    let at = self.checking(&whole, (end - forward_from + 1) as u64, end, peer_filters);
                    self.finish_blocks(p, at, local_from, &known_scripts, &mut used, &mut seen, t)?;
                    save_scan(t, last, covered, tested_from)?;
                }
                pending = Some(self.start_blocks(sc, m, local_from));
                next = end + 1;
            }
            armed.1 = false;
            Ok(())
        })?;
        eprintln!("companion: scan done in {:.1?}", scanning.elapsed());
        if self.needs_headers.load(std::sync::atomic::Ordering::Relaxed) {
            return Ok(());
        }

        if self.rpc.is_some() {
            let began = std::time::Instant::now();
            let read = self.mempool(&descs, covered, &known_scripts, top, t)?;
            eprintln!("companion: mempool: {read} transactions read in {:.1?}", began.elapsed());
        }
        Ok(())
    }

    /// Progress of `step`, `done` of `total`, for the page: the last step
    /// of the sync, after [`Node::steps_before`] (the header sync's).
    fn progress(&self, step: &'static str, done: u64, total: u64, height: u32, first: bool) -> Progress {
        let percent = (done * 100 / total.max(1)).min(100) as u8;
        let n = self.steps_before;
        let share = 100 - crate::p2p::HEADER_SHARE;
        Progress {
            step,
            percent: Some(percent),
            height,
            first,
            number: n + 1,
            steps: n + 1,
            overall: if n == 0 { percent } else { (crate::p2p::HEADER_SHARE + percent as u32 * share / 100) as u8 },
            peers: 0,
            peers_needed: 0,
            via: self.via,
            route: self.route(),
            fetching: None,
            peer_filters: false,
        }
    }

    /// Progress of checking blocks, `done` of `whole` (the scan this step
    /// belongs to) up to `height`, with filters from peers or not.
    fn checking(&self, whole: &std::ops::RangeInclusive<u32>, done: u64, height: u32, peer_filters: bool) -> Progress {
        let first = whole.end() - whole.start() > 1000;
        let total = (whole.end() - whole.start() + 1) as u64;
        Progress { peer_filters, ..self.progress("checking", done, total, height, first) }
    }

    /// Test `scripts` against the filters of blocks `from..=to`, a step at a
    /// time, and fetch and apply each block that matches, oldest first,
    /// before the next step. Returns block `to`. Progress is told as part of
    /// `whole`, the scan this belongs to. Blocks from `local_from` up come
    /// from your node; older ones (and all, with no node) from other peers.
    #[allow(clippy::too_many_arguments)]
    fn scan(
        &self,
        from: u32,
        to: u32,
        whole: std::ops::RangeInclusive<u32>,
        scripts: &[ScriptBuf],
        known: &HashMap<ScriptBuf, (KeychainKind, u32)>,
        local_from: u32,
        filters: &mut Filters,
        used: &mut [Option<u32>; 2],
        seen: &mut Seen,
        t: &mut dyn SyncTarget,
    ) -> Res<BlockId> {
        let peer_filters = matches!(filters, Filters::Peers(_));
        let mut last = None;
        let mut h = from;
        while h <= to {
            let end = (h + STEP - 1).min(to);
            let began = std::time::Instant::now();
            let hashes = self.hashes(h..=end)?;
            let hashes_in = began.elapsed();
            let mut m = self.filter_step(h, hashes, &whole, scripts, filters, None, None, t)?;
            m.times.hashes = hashes_in;
            last = Some(m.last);
            let at = self.checking(&whole, (end - whole.start() + 1) as u64, end, peer_filters);
            std::thread::scope(|sc| {
                let mut armed = Abort(&self.abort, true);
                let p = self.start_blocks(sc, m, local_from);
                self.finish_blocks(p, at, local_from, known, used, seen, t)?;
                armed.1 = false;
                Ok::<(), String>(())
            })?;
            h = end + 1;
        }
        last.ok_or_else(|| "nothing scanned".to_string())
    }

    /// Which of blocks `hashes` (from height `from` on) may pay one of
    /// `scripts`, from their filters. With filters from peers, `ready` holds
    /// filter hashes peers already sent for these blocks, and `next` gathers
    /// them for the next step's, from the connections done first.
    #[allow(clippy::too_many_arguments)]
    fn filter_step(
        &self,
        from: u32,
        hashes: Vec<BlockHash>,
        whole: &std::ops::RangeInclusive<u32>,
        scripts: &[ScriptBuf],
        filters: &mut Filters,
        ready: Option<&Ahead>,
        next: Option<&Ahead>,
        t: &mut dyn SyncTarget,
    ) -> Res<Matched> {
        let began = std::time::Instant::now();
        let last = BlockId { height: from + hashes.len() as u32 - 1, hash: *hashes.last().ok_or("nothing to scan")? };
        let batch = if matches!(filters, Filters::Index) { BATCH } else { PEER_BATCH } as usize;
        let peer_filters = matches!(filters, Filters::Peers(_));
        let mut times = Times::default();
        let mut matched: Vec<BlockId> = vec![];
        for (n, chunk) in hashes.chunks(batch).enumerate() {
            if t.stopped() {
                return Err(crate::p2p::STOPPED.into());
            }
            let h = from + (n * batch) as u32;
            let end = h + chunk.len() as u32 - 1;
            let hits: Vec<bool> = match filters {
                Filters::Index => self.index_filters(chunk)?.iter().zip(chunk).map(|(f, hash)| test(f, hash, scripts)).collect::<Res<_>>()?,
                Filters::Own => self.own_filters(h, chunk)?.iter().zip(chunk).map(|(f, hash)| test(f, hash, scripts)).collect::<Res<_>>()?,
                Filters::Peers(fp) => {
                    let done = (h - whole.start()) as u64;
                    self.peer_filters(fp, h, chunk, scripts, ready, next, &mut times, &mut |p: Progress| match p.step {
                        // filters arriving: part of checking these blocks
                        "filters" => t.progress(self.checking(whole, done + p.height as u64, h, true)),
                        _ => t.progress(p),
                    })?
                }
            };
            for (i, (hash, hit)) in chunk.iter().zip(hits).enumerate() {
                if hit {
                    matched.push(BlockId { height: h + i as u32, hash: *hash });
                }
            }
            t.progress(self.checking(whole, (end - whole.start() + 1) as u64, end, peer_filters));
        }
        times.filters = began.elapsed();
        Ok(Matched { from, scripts: scripts.len(), blocks: matched, last, times })
    }

    /// Fetch the blocks `m` matched on a thread of their own, oldest first:
    /// from your node from `local_from` up, older ones from other peers.
    fn start_blocks<'scope, 'env: 'scope>(&'env self, sc: &'scope std::thread::Scope<'scope, 'env>, m: Matched, local_from: u32) -> Pending<'scope> {
        let (pruned, local): (Vec<BlockId>, Vec<BlockId>) = m.blocks.iter().partition(|b| b.height < local_from);
        let (tx, rx) = std::sync::mpsc::channel();
        let (from, to) = (m.from, m.last.height);
        let count = pruned.len();
        let job = sc.spawn(move || -> Res<std::time::Instant> {
            let send = |b: Block, id: BlockId| tx.send((b, id)).map_err(|_| crate::p2p::STOPPED.to_string());
            if !pruned.is_empty() {
                self.fetch_pruned(&pruned, from.min(local_from), local_from.min(to + 1), send)?;
            }
            for id in local {
                let block = match self.local_block(&id.hash)? {
                    Some(b) => b,
                    // pruned while we were scanning
                    None => {
                        let mut one = None;
                        self.fetch_pruned(&[id], from, id.height + 1, |b, _| {
                            one = Some(b);
                            Ok(())
                        })?;
                        one.ok_or("block not fetched")?
                    }
                };
                send(block, id)?;
            }
            Ok(std::time::Instant::now())
        });
        Pending { m, pruned: count, job, rx, began: std::time::Instant::now() }
    }

    /// Apply the blocks of `p` as they come, in order, telling progress as
    /// `at` with how many have come from other peers.
    #[allow(clippy::too_many_arguments)]
    fn finish_blocks(
        &self,
        p: Pending,
        at: Progress,
        local_from: u32,
        known: &HashMap<ScriptBuf, (KeychainKind, u32)>,
        used: &mut [Option<u32>; 2],
        seen: &mut Seen,
        t: &mut dyn SyncTarget,
    ) -> Res<()> {
        let Pending { m, pruned, job, rx, began } = p;
        // a `bitcoind://` node's pruned blocks: say so, unless the note already does
        let via = if self.rpc.is_some() && self.via.is_empty() { "pruned" } else { self.via };
        let of = pruned as u32;
        let tell = |got: u32| Progress { fetching: Some([got, of]), via, ..at };
        let waited = std::time::Instant::now();
        if of > 0 {
            t.progress(tell(0));
        }
        let mut got = 0;
        let mut applied = Ok(());
        for (block, id) in rx.iter() {
            if let Err(e) = apply_block(&block, id, known, used, seen, t) {
                applied = Err(e);
                // the fetch need not go on
                self.abort.store(true, std::sync::atomic::Ordering::Relaxed);
                break;
            }
            if id.height < local_from {
                got += 1;
                t.progress(tell(got));
            }
        }
        drop(rx);
        let fetched = job.join().unwrap_or_else(|_| Err("stopped unexpectedly".into()));
        applied?;
        let fetched = fetched?;
        // where the time goes, for the log
        let tm = m.times;
        let peers = if tm.bytes > 0 {
            let mb = tm.bytes as f64 / 1e6;
            format!(
                " (block hashes {:.1?}, filter hashes {:.1?}, {mb:.0} MB in {:.1?}: {:.1} MB/s, its last ranges {:.1?}; peers {:.1}/{:.1}/{:.1} MB/s slowest/middle/fastest; {} connections, {} replaced as slow, {} failed)",
                tm.hashes,
                tm.said,
                tm.download,
                mb / tm.download.as_secs_f64().max(0.001),
                tm.tail,
                tm.peer_rates[0] / 1e6,
                tm.peer_rates[1] / 1e6,
                tm.peer_rates[2] / 1e6,
                tm.conns,
                tm.slow,
                tm.failed,
            )
        } else {
            format!(" (block hashes {:.1?})", tm.hashes)
        };
        eprintln!(
            "companion: blocks {}..={} for {} scripts: filters in {:.1?}{peers}; {} matched, {} from other peers ({} decoys each), in {:.1?}, {:.1?} of it waited for",
            m.from,
            m.last.height,
            m.scripts,
            tm.filters,
            m.blocks.len(),
            pruned,
            self.decoys,
            fetched.duration_since(began),
            waited.elapsed(),
        );
        Ok(())
    }

    /// The filters of `hashes` (from height `from` on) from your own node,
    /// as a peer: it's yours, so one version each, taken as it comes.
    fn own_filters(&self, from: u32, hashes: &[BlockHash]) -> Res<Vec<BlockFilter>> {
        let magic = self.magic()?;
        let mut out = Vec::with_capacity(hashes.len());
        for (n, chunk) in hashes.chunks(1000).enumerate() {
            let at = from + (n * 1000) as u32;
            out.extend(self.with_own(|s| filters_from(s, magic, at, chunk, None))?);
        }
        Ok(out)
    }

    /// Unconfirmed transactions that pay or spend the wallet. Ones that left
    /// the mempool without confirming are marked so; ones mined in a block
    /// above `top` (the scan's last, so one that came while this sync ran)
    /// are left for the next sync to find, not marked gone.
    fn mempool(
        &self,
        descs: &[ExtendedDescriptor; 2],
        covered: [u32; 2],
        known: &HashMap<ScriptBuf, (KeychainKind, u32)>,
        top: u32,
        t: &mut dyn SyncTarget,
    ) -> Res<usize> {
        let rpc = self.rpc()?;
        // The wallet's unconfirmed ones, and when each was last seen, before
        // the mempool is asked: one not in it is gone, unless the wallet saw
        // it again since (a send made while this sync ran).
        let mut wallet_txids: HashSet<Txid> = HashSet::new();
        let mut pending: Vec<(Txid, Option<u64>)> = vec![];
        t.with(&mut |w, _| {
            for tx in w.transactions() {
                wallet_txids.insert(tx.tx_node.txid);
                if !tx.chain_position.is_confirmed() {
                    pending.push((tx.tx_node.txid, tx.tx_node.last_seen));
                }
            }
            Ok(())
        })?;
        // the tip before and after: a chain that changed in between (a
        // reorg can put a mined transaction back in the mempool after it was
        // read) marks nothing gone this time; the next sync sees it again
        let tip = || rpc.call("getbestblockhash", json!([])).and_then(|v| hash_of(&v));
        let tip_before = tip()?;
        let ids: Vec<Txid> = rpc
            .call("getrawmempool", json!([]))?
            .as_array()
            .ok_or("getrawmempool: not a list")?
            .iter()
            .filter_map(|v| v.as_str()?.parse().ok())
            .collect();
        let in_pool: HashSet<Txid> = ids.iter().copied().collect();
        // Blocks mined since the scan's last, asked after the mempool: a
        // transaction that left it for one of them is in it.
        let mut mined: HashSet<Txid> = HashSet::new();
        let height = rpc.call("getblockcount", json!([]))?.as_u64().ok_or("getblockcount: no height")? as u32;
        if height > top {
            let calls: Vec<(&str, Value)> = self.hashes(top + 1..=height)?.iter().map(|h| ("getblock", json!([h.to_string(), 1]))).collect();
            for r in rpc.batch(&calls)? {
                let v = r.map_err(|e| format!("getblock: {}", e.message))?;
                mined.extend(v["tx"].as_array().into_iter().flatten().filter_map(|id| id.as_str()?.parse::<Txid>().ok()));
            }
        }
        let steady = tip()? == tip_before;
        let key =format!("{}{}{covered:?}", descs[0], descs[1]);
        let mut seen = {
            let mut g = MEMPOOL_SEEN.lock().unwrap();
            match g.take() {
                Some((k, s)) if k == key => s,
                _ => HashSet::new(),
            }
        };
        seen.retain(|id| in_pool.contains(id));
        let fresh: Vec<Txid> = ids.into_iter().filter(|id| !seen.contains(id)).collect();

        let mut txs: Vec<Transaction> = vec![];
        let total = fresh.len() as u64;
        for (n, chunk) in fresh.chunks(BATCH as usize).enumerate() {
            let calls: Vec<(&str, Value)> = chunk.iter().map(|id| ("getrawtransaction", json!([id.to_string()]))).collect();
            for r in rpc.batch(&calls)? {
                // gone from the mempool since: confirmed or replaced, the next sync sees it
                if let Some(tx) = r.ok().and_then(|v| deserialize_hex::<Transaction>(v.as_str()?).ok()) {
                    txs.push(tx);
                }
            }
            t.progress(self.progress("mempool", ((n + 1) * BATCH as usize).min(fresh.len()) as u64, total, 0, false));
        }
        let read = fresh.len();
        seen.extend(fresh);

        // Ours: paying one of our scripts, or spending what one of ours made.
        let mut ours: HashSet<Txid> = wallet_txids.clone();
        let mut keep: Vec<Transaction> = vec![];
        let mut rest: Vec<Transaction> = vec![];
        for tx in txs {
            if tx.output.iter().any(|o| known.contains_key(&o.script_pubkey)) {
                ours.insert(tx.compute_txid());
                keep.push(tx);
            } else {
                rest.push(tx);
            }
        }
        loop {
            let (spends, others): (Vec<_>, Vec<_>) =
                rest.into_iter().partition(|tx| tx.input.iter().any(|i| ours.contains(&i.previous_output.txid)));
            rest = others;
            if spends.is_empty() {
                break;
            }
            ours.extend(spends.iter().map(|tx| tx.compute_txid()));
            keep.extend(spends);
        }
        // the ones found ours are looked at again next time, the rest not
        for tx in &keep {
            seen.remove(&tx.compute_txid());
        }
        *MEMPOOL_SEEN.lock().unwrap() = Some((key, seen));

        let mut used = [None, None];
        mark_used(keep.iter(), known, &mut used);
        let now = std::time::UNIX_EPOCH.elapsed().map(|d| d.as_secs()).unwrap_or(0);
        t.with(&mut |w, _| {
            let gone: Vec<(Txid, u64)> = pending
                .iter()
                .filter(|(id, seen)| steady && !in_pool.contains(id) && !mined.contains(id) && w.tx_graph().get_tx_node(*id).map(|n| n.last_seen) == Some(*seen))
                .map(|(id, _)| (*id, now))
                .collect();
            reveal(w, used);
            w.apply_unconfirmed_txs(keep.iter().map(|tx| (tx.clone(), now)));
            w.apply_evicted_txs(gone);
            Ok(())
        })?;
        Ok(read)
    }
}

/// `want` distinct heights in `range` other than the `real` ones, at random;
/// fewer when the range hasn't that many others (never waiting on one that
/// isn't there).
fn pick_decoys(rng: &mut impl Rng, range: std::ops::Range<u32>, real: &HashSet<u32>, want: usize) -> Vec<u32> {
    let free = range.len().saturating_sub(real.iter().filter(|h| range.contains(*h)).count());
    let want = want.min(free);
    let mut decoys: Vec<u32> = vec![];
    while decoys.len() < want {
        let h = rng.gen_range(range.clone());
        if !real.contains(&h) && !decoys.contains(&h) {
            decoys.push(h);
        }
    }
    decoys
}

// ------------------------------------------------------------ peers

/// Addresses to try, in random order, `first` before the rest; with
/// `refill`, all again in the same way when they run out.
struct Pool {
    /// tried before all, in this order
    best: Vec<String>,
    first: Vec<String>,
    rest: Vec<String>,
    queue: Vec<String>,
    refill: bool,
}

impl Pool {
    fn new(all: Vec<String>) -> Pool {
        Pool::preferring(vec![], all)
    }
    /// `first` tried before the rest, over and over; each address once in
    /// all (Core's peers and the DNS seeds can name the same one).
    fn preferring(first: Vec<String>, rest: Vec<String>) -> Pool {
        let mut seen = HashSet::new();
        let first: Vec<String> = first.into_iter().filter(|a| seen.insert(endpoint(a))).collect();
        let rest = rest.into_iter().filter(|a| seen.insert(endpoint(a))).collect();
        Pool { best: vec![], first, rest, queue: vec![], refill: true }
    }
    /// `first` tried before the rest, each address once.
    fn once(first: Vec<String>, rest: Vec<String>) -> Pool {
        let mut p = Pool::preferring(first, rest);
        p.fill();
        p.refill = false;
        p
    }
    fn fill(&mut self) {
        let mut rng = rand::thread_rng();
        let (mut first, mut rest) = (self.first.clone(), self.rest.clone());
        rest.shuffle(&mut rng);
        first.shuffle(&mut rng);
        rest.extend(first); // popped from the end
        rest.extend(self.best.iter().rev().cloned());
        self.queue = rest;
    }
    /// `best` tried before all the others, in their order.
    fn with_best(mut self, best: Vec<String>) -> Pool {
        let mut seen = HashSet::new();
        let best: Vec<String> = best.into_iter().filter(|a| seen.insert(endpoint(a))).collect();
        self.first.retain(|a| !seen.contains(&endpoint(a)));
        self.rest.retain(|a| !seen.contains(&endpoint(a)));
        self.best = best;
        self.fill();
        self
    }
    fn next(&mut self) -> Option<String> {
        if self.queue.is_empty() && self.refill {
            self.fill();
        }
        self.queue.pop()
    }
}

/// A peer's address as one spelling, to tell when two name the same peer:
/// an IPv4 address mapped into IPv6 as IPv4, a name in lower case.
fn endpoint(addr: &str) -> String {
    match addr.parse::<std::net::SocketAddr>() {
        Ok(std::net::SocketAddr::V6(a)) if a.ip().to_ipv4_mapped().is_some() => {
            std::net::SocketAddr::new(a.ip().to_ipv4_mapped().unwrap().into(), a.port()).to_string()
        }
        Ok(a) => a.to_string(),
        Err(_) => addr.to_ascii_lowercase(),
    }
}

/// A filter connection the scout handed over, unless there's one to the same
/// peer already: in comparing filter hashes, the same peer twice would count
/// as two that agree. Then it's closed, and the scout looks for another.
fn add_filter_peer(conns: &mut Vec<(String, TcpStream)>, wanted: &std::sync::atomic::AtomicUsize, (peer, conn): (String, TcpStream)) {
    let key = endpoint(&peer);
    if conns.iter().any(|(p, _)| endpoint(p) == key) {
        drop(conn);
        wanted.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
        return;
    }
    conns.push((peer, conn));
}

/// Whether this computer can reach IPv6 addresses at all: if not, an
/// address book's IPv6 peers are only so many failed attempts. Asks the
/// system for a route; nothing is sent.
fn ipv6_route() -> bool {
    std::net::UdpSocket::bind("[::]:0").and_then(|s| s.connect("[2001:db8::1]:8333")).is_ok()
}

/// Connection attempts at once: more directly than over a proxy.
fn parallel(peers: &Peers) -> usize {
    match peers {
        Peers::Proxy(_) | Peers::Tor => PARALLEL,
        _ => DIRECT_PARALLEL,
    }
}

/// An address a Tor exit can reach: not a local or private one.
fn reachable(addr: &str) -> bool {
    let host = addr.rsplit_once(':').map_or(addr, |(h, _)| h);
    !crate::local_host(host)
}

const HUNG_UP: &str = "the peer hung up";

/// A peer's silence or hang-up, in words.
fn io(e: std::io::Error) -> String {
    use std::io::ErrorKind::*;
    match e.kind() {
        WouldBlock | TimedOut => "no answer in time".into(),
        UnexpectedEof | ConnectionReset | ConnectionAborted | BrokenPipe => HUNG_UP.into(),
        _ => e.to_string(),
    }
}

/// A connection to `peer`, through its own Tor circuit, or directly,
/// handshaken; the peer must offer `need`.
fn connect(peers: &Peers, peer: &str, magic: Magic, need: ServiceFlags) -> Res<TcpStream> {
    let mut s = dial(peers, peer)?;
    handshake(&mut s, magic, need)?;
    s.set_read_timeout(Some(Duration::from_secs(PEER_TIMEOUT_S))).map_err(io)?;
    Ok(s)
}

/// What `peer` (`host:port`) offers, from its version message: for a
/// `p2p://` node, to sync the way it allows. Dialed directly with no
/// `socks` proxy or at a local address ([`crate::local_host`]), else
/// through the proxy.
pub fn peer_services(peer: &str, socks: Option<&str>, network: Network) -> Res<ServiceFlags> {
    let host = peer.rsplit_once(':').map_or(peer, |(h, _)| h);
    let peers = match socks {
        Some(p) if !crate::local_host(host) => Peers::Proxy(p.to_string()),
        _ => Peers::Clear,
    };
    let mut s = dial(&peers, peer)?;
    handshake(&mut s, Magic::from(network), ServiceFlags::NONE)
}

/// A TCP connection to `peer`, through its own Tor circuit, or directly.
fn dial(peers: &Peers, peer: &str) -> Res<TcpStream> {
    let short = Some(Duration::from_secs(CONNECT_TIMEOUT_S));
    Ok(match peers {
        Peers::Direct(_) | Peers::Clear => {
            use std::net::ToSocketAddrs;
            let addr = peer.to_socket_addrs().map_err(io)?.next().ok_or("no address")?;
            let s = TcpStream::connect_timeout(&addr, Duration::from_secs(DIRECT_CONNECT_S)).map_err(io)?;
            s.set_read_timeout(Some(Duration::from_secs(DIRECT_HANDSHAKE_S))).map_err(io)?;
            s
        }
        Peers::Proxy(proxy) => socks5_connect(proxy, peer, short)?,
        Peers::Tor => socks5_connect(&crate::tor::proxy()?.to_string(), peer, short)?,
    })
}

impl Node {
    /// [`crate::p2p::STOPPED`] once the sync has been told to stop.
    fn halt(&self) -> Res<()> {
        if self.stop.load(std::sync::atomic::Ordering::Relaxed) || self.abort.load(std::sync::atomic::Ordering::Relaxed) {
            return Err(crate::p2p::STOPPED.into());
        }
        Ok(())
    }

    /// One handshaken connection to a peer from `pool` offering `need`:
    /// [`PARALLEL`] tried at a time, each over its own circuit, as many
    /// addresses in an address book are stale; at most [`MAX_TRIES`]. The
    /// ones that answer late are closed unasked. Gives up once `cancel` is
    /// set, if given.
    fn connect_one(&self, pool: &Mutex<Pool>, magic: Magic, need: ServiceFlags, cancel: Option<&std::sync::atomic::AtomicBool>) -> Res<(String, TcpStream)> {
        let (tx, rx) = std::sync::mpsc::channel();
        let (mut in_flight, mut tries, mut last) = (0, 0, String::new());
        let mut asked: HashSet<String> = HashSet::new();
        loop {
            self.halt()?;
            if cancel.is_some_and(|c| c.load(std::sync::atomic::Ordering::SeqCst)) {
                return Err("not needed any more".into());
            }
            while in_flight < parallel(&self.peers) && tries < MAX_TRIES {
                // a small list goes round again: not twice at once
                let next = pool.lock().unwrap().next();
                let Some(peer) = next.filter(|p| in_flight == 0 || !asked.contains(p)) else { break };
                asked.insert(peer.clone());
                let (tx, peers) = (tx.clone(), self.peers.clone());
                std::thread::spawn(move || {
                    let r = connect(&peers, &peer, magic, need);
                    let _ = tx.send((peer, r));
                });
                in_flight += 1;
                tries += 1;
            }
            if in_flight == 0 {
                return Err(if last.is_empty() { "no peers to try".into() } else { format!("{tries} peers tried, the last: {last}") });
            }
            let Ok((peer, r)) = rx.recv_timeout(Duration::from_secs(1)) else { continue };
            in_flight -= 1;
            match r {
                Ok(s) => return Ok((peer, s)),
                // many addresses are stale: not worth a line each; the
                // last one's reason is in the error if none answers
                Err(e) => last = e,
            }
        }
    }

    /// Fetch `blocks` (all below `prune_height`) from peers, oldest first,
    /// each from its own peer, with `self.decoys` random blocks from
    /// `low..prune_height` for each, mixed in at random and fetched along
    /// with them, [`BLOCK_WORKERS`] at a time; or, with [`Node::pace`]
    /// through Tor or a proxy, one at a time after a random wait. `got` gets
    /// the real ones, checked, in order.
    fn fetch_pruned(
        &self,
        blocks: &[BlockId],
        low: u32,
        prune_height: u32,
        mut got: impl FnMut(Block, BlockId) -> Res<()>,
    ) -> Res<()> {
        let shunned = self.no_blocks.lock().unwrap().clone();
        let mut seeds = self.seeds_first();
        seeds.retain(|p| !shunned.contains(p));
        let pool = Mutex::new(match self.candidates(ServiceFlags::NETWORK) {
            Ok(rest) => Pool::preferring(seeds, rest.into_iter().filter(|p| !shunned.contains(p)).collect()),
            Err(_) if !seeds.is_empty() => Pool::new(seeds),
            Err(e) => return Err(e),
        });
        let magic = self.magic()?;
        let mut rng = rand::thread_rng();
        let real: HashSet<u32> = blocks.iter().map(|b| b.height).collect();
        let decoys = pick_decoys(&mut rng, low..prune_height, &real, blocks.len() * self.decoys);
        let mut decoy_ids = Vec::with_capacity(decoys.len());
        for h in decoys {
            decoy_ids.push(BlockId { height: h, hash: self.hashes(h..=h)?[0] });
        }
        // where the real ones go among the decoys; the real ones stay in order
        let mut order: Vec<bool> = std::iter::repeat_n(true, blocks.len()).chain(std::iter::repeat_n(false, decoy_ids.len())).collect();
        order.shuffle(&mut rng);
        let (mut r, mut d) = (blocks.iter(), decoy_ids.into_iter());
        let mixed: Vec<(BlockId, bool)> =
            order.into_iter().map(|real| if real { (*r.next().unwrap(), true) } else { (d.next().unwrap(), false) }).collect();
        if !self.pace || self.route() == Route::Direct {
            return self.fetch_parallel(&mixed, &pool, magic, got);
        }
        for (id, real) in mixed {
            self.halt()?;
            std::thread::sleep(Duration::from_millis(rng.gen_range(500..4000)));
            if real {
                got(self.fetch_from_peers(&pool, magic, id.hash, BLOCK_TRIES)?, id)?;
            } else {
                // a decoy that fails only costs privacy, not the sync
                let _ = self.fetch_from_peers(&pool, magic, id.hash, 1);
            }
        }
        Ok(())
    }

    /// [`BLOCK_WORKERS`] blocks at a time, each from its own peer (and
    /// circuit); `got` gets the real ones (`.1`) checked, in order. A decoy
    /// gets one try: one that fails only costs privacy, not the sync.
    fn fetch_parallel(&self, blocks: &[(BlockId, bool)], pool: &Mutex<Pool>, magic: Magic, mut got: impl FnMut(Block, BlockId) -> Res<()>) -> Res<()> {
        for chunk in blocks.chunks(BLOCK_WORKERS * 4) {
            let next = std::sync::atomic::AtomicUsize::new(0);
            let out: Vec<Mutex<Option<Res<Block>>>> = chunk.iter().map(|_| Mutex::new(None)).collect();
            std::thread::scope(|sc| {
                for _ in 0..BLOCK_WORKERS.min(chunk.len()) {
                    sc.spawn(|| loop {
                        if self.halt().is_err() {
                            break;
                        }
                        let i = next.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
                        let Some((id, real)) = chunk.get(i) else { break };
                        let tries = if *real { BLOCK_TRIES } else { 1 };
                        *out[i].lock().unwrap() = Some(self.fetch_from_peers(pool, magic, id.hash, tries));
                    });
                }
            });
            self.halt()?;
            for ((id, real), b) in chunk.iter().zip(out) {
                if *real {
                    got(b.into_inner().unwrap().ok_or("block not fetched")??, *id)?;
                }
            }
        }
        Ok(())
    }

    /// Peers that offer `need` (keep every block, or serve filters): given
    /// (tests), the DNS seeds' (no RPC), or from the node's address book,
    /// onion ones first through a proxy (only Tor reaches them), then
    /// clearnet ones; the [`FRESH`] most recently seen, as older entries
    /// are mostly gone.
    fn candidates(&self, need: ServiceFlags) -> Res<Vec<String>> {
        let nets: &[&str] = match (&self.peers, &self.rpc) {
            (Peers::Direct(p), _) => return Ok(p.clone()),
            (_, None) => {
                let seeds = self.seeds.get_or_init(|| self.routable(crate::p2p::seed_addrs(self.network.get().copied().unwrap_or(Network::Bitcoin), &self.proxy)));
                return if seeds.is_empty() { Err(self.no_peers()) } else { Ok(seeds.clone()) };
            }
            (Peers::Proxy(_) | Peers::Tor, _) => &["onion", "ipv4", "ipv6"],
            (Peers::Clear, _) if ipv6_route() => &["ipv4", "ipv6"],
            (Peers::Clear, _) => &["ipv4"],
        };
        let rpc = self.rpc()?;
        for net in nets {
            let v = rpc.call("getnodeaddresses", json!([0, net]))?;
            let mut list: Vec<(u64, String)> = v
                .as_array()
                .into_iter()
                .flatten()
                .filter(|a| ServiceFlags::from(a["services"].as_u64().unwrap_or(0)).has(need))
                .filter_map(|a| {
                    let host = a["address"].as_str()?;
                    let port = a["port"].as_u64()?;
                    let addr = if host.contains(':') { format!("[{host}]:{port}") } else { format!("{host}:{port}") };
                    Some((a["time"].as_u64().unwrap_or(0), addr))
                })
                .collect();
            list.sort_by_key(|a| std::cmp::Reverse(a.0));
            list.truncate(FRESH);
            if !list.is_empty() {
                return Ok(list.into_iter().map(|(_, a)| a).collect());
            }
        }
        Err("Your node knows no peers to fetch from yet. Let it run online for a while, then try again.".into())
    }

    /// No peers found to ask, in words.
    fn no_peers(&self) -> String {
        match self.route() {
            Route::Tor => "Couldn't find peers over Tor. Try again in a minute.".into(),
            Route::Proxy => "Couldn't find peers through your proxy. Is it running?".into(),
            Route::Direct => "Couldn't find peers. Check your internet connection.".into(),
        }
    }

    /// Filter peers to try before the rest: the node's own outbound peers
    /// that serve them, and the DNS seeds' (`x49.`: peers the seeds found
    /// serving filters lately, most of them up), as the peer-to-peer sync
    /// always started with. An address book's flags are hearsay, and many of
    /// its addresses are home nodes no one can reach.
    fn first_filter_peers(&self) -> Vec<String> {
        let mut first = self.routable(self.live_filter_peers());
        first.extend(self.seeds_first());
        first
    }

    /// With an RPC, the DNS seeds' peers (`x49.`: seen lately, most of them
    /// up, keeping every block and serving filters), to try before the
    /// address book's. None without an RPC: then they are all there is
    /// ([`Node::candidates`]).
    fn seeds_first(&self) -> Vec<String> {
        if self.rpc.is_none() || matches!(self.peers, Peers::Direct(_)) {
            return vec![];
        }
        let Ok(network) = self.chain() else { return vec![] };
        self.routable(crate::p2p::seed_addrs(network, &self.proxy))
    }

    /// `peers` without the IPv6 ones when they're connected to directly and
    /// this computer has no IPv6.
    fn routable(&self, peers: Vec<String>) -> Vec<String> {
        if !matches!(self.peers, Peers::Clear) || ipv6_route() {
            return peers;
        }
        peers.into_iter().filter(|a| !a.starts_with('[')).collect()
    }

    /// The node's own outbound peers that serve filters: online now, unlike
    /// most of an address book. Only for filters, which tell nothing about
    /// the wallet. Empty with no RPC, or when the node won't say.
    fn live_filter_peers(&self) -> Vec<String> {
        let (Some(rpc), false) = (&self.rpc, matches!(self.peers, Peers::Direct(_))) else { return vec![] };
        let Ok(v) = rpc.call("getpeerinfo", json!([])) else { return vec![] };
        v.as_array()
            .into_iter()
            .flatten()
            .filter(|p| !p["inbound"].as_bool().unwrap_or(true))
            .filter(|p| p["servicesnames"].as_array().is_some_and(|n| n.iter().any(|n| n == "COMPACT_FILTERS")))
            .filter_map(|p| p["addr"].as_str().map(str::to_string))
            .filter(|a| reachable(a))
            .collect()
    }

    /// One block from one peer: a new one (and a new circuit) for each of
    /// at most `tries`. One that hasn't sent it within `hedge` gets
    /// company: another peer is asked too, and the first to send it wins
    /// (the other is closed). A peer sending slowly never times out, and a
    /// link busy with filters makes some crawl.
    fn fetch_from_peers(&self, pool: &Mutex<Pool>, magic: Magic, hash: BlockHash, tries: usize) -> Res<Block> {
        use std::sync::atomic::{AtomicBool, Ordering::SeqCst};
        let (tx, rx) = std::sync::mpsc::channel::<Res<Block>>();
        // each attempt's connection, to close the losers
        let conns: Mutex<Vec<TcpStream>> = Mutex::new(vec![]);
        let won = AtomicBool::new(false);
        let mut last = String::new();
        let got = std::thread::scope(|sc| {
            let attempt = || {
                let (tx, conns, won) = (tx.clone(), &conns, &won);
                sc.spawn(move || {
                    let r = self.connect_one(pool, magic, ServiceFlags::NETWORK, Some(won)).and_then(|(peer, mut stream)| {
                        if let Ok(c) = stream.try_clone() {
                            conns.lock().unwrap().push(c);
                        }
                        if won.load(SeqCst) {
                            return Err("not needed any more".into());
                        }
                        let block = request_block(&mut stream, magic, hash).map_err(|e| {
                            // not when another attempt won and closed this one
                            if e == HUNG_UP && !won.load(SeqCst) {
                                self.no_blocks.lock().unwrap().insert(peer.clone());
                            }
                            format!("{peer}: {e}")
                        })?;
                        check_block(&block, hash)?;
                        Ok(block)
                    });
                    let _ = tx.send(r);
                });
            };
            let (mut started, mut running) = (1, 1);
            attempt();
            let mut since = std::time::Instant::now();
            let got = loop {
                if let Err(e) = self.halt() {
                    break Err(e);
                }
                match rx.recv_timeout(Duration::from_secs(1)) {
                    Ok(Ok(b)) => break Ok(b),
                    Ok(Err(e)) => {
                        eprintln!("companion: block {hash}: {e}");
                        last = e;
                        running -= 1;
                        if started < tries {
                            (started, running, since) = (started + 1, running + 1, std::time::Instant::now());
                            attempt();
                        } else if running == 0 {
                            break Err(last.clone());
                        }
                    }
                    Err(_) if running == 1 && started < tries && since.elapsed() >= self.hedge => {
                        (started, running, since) = (started + 1, running + 1, std::time::Instant::now());
                        attempt();
                    }
                    Err(_) => {}
                }
            };
            // the others: no need to wait for them
            won.store(true, SeqCst);
            for c in conns.lock().unwrap().iter() {
                let _ = c.shutdown(std::net::Shutdown::Both);
            }
            got
        });
        match got {
            Ok(b) => return Ok(b),
            Err(e) if e == crate::p2p::STOPPED => return Err(e),
            Err(_) => {}
        }
        let what = if self.rpc.is_some() || self.own.is_some() { "a block your node doesn't have" } else { "a block" };
        Err(match self.route() {
            Route::Tor => format!("Couldn't fetch {what} from other peers over Tor ({last})."),
            Route::Proxy => format!("Couldn't fetch {what} through your proxy ({last}). Is it running?"),
            Route::Direct => format!("Couldn't fetch {what} from other peers ({last})."),
        })
    }

    /// The node's network, from its first block.
    pub fn chain(&self) -> Res<Network> {
        if let Some(n) = self.network.get() {
            return Ok(*n);
        }
        let genesis = self.genesis()?;
        let n = [Network::Bitcoin, Network::Testnet, Network::Testnet4, Network::Signet, Network::Regtest]
            .into_iter()
            .find(|n| bdk_wallet::bitcoin::constants::genesis_block(*n).block_hash() == genesis)
            .ok_or_else(|| "a custom signet: its peers' magic isn't known".to_string())?;
        Ok(*self.network.get_or_init(|| n))
    }

    fn magic(&self) -> Res<Magic> {
        self.chain().map(Magic::from)
    }
}

// ------------------------------------------------------------ filters from peers (BIP157)

type Report<'a> = &'a mut dyn FnMut(Progress);

/// The peers filters come from during one sync: kept open, each over its
/// own circuit. Every filter is downloaded, so they learn nothing about the
/// wallet; one that answers wrong or not at all is dropped for another.
#[derive(Default)]
struct FilterPeers {
    conns: Vec<(String, TcpStream)>,
    scout: Option<Scout>,
    /// how fast each peer has sent filters this sync
    speeds: HashMap<String, Speed>,
    /// peers that failed this sync: not remembered as fast
    failed: HashSet<String>,
}

/// Filters a peer has sent: how many bytes, in how long, in how many ranges.
#[derive(Default, Clone, Copy, Debug)]
struct Speed {
    bytes: u64,
    time: Duration,
    ranges: u32,
}

impl Speed {
    /// bytes a second
    fn rate(&self) -> f64 {
        self.bytes as f64 / self.time.as_secs_f64().max(0.001)
    }
}

/// Looks for filter peers in the background for as long as the sync runs,
/// so a slow address book doesn't hold it up, and dropped peers are
/// replaced while the others download.
struct Scout {
    got: std::sync::mpsc::Receiver<(String, TcpStream)>,
    state: std::sync::Arc<ScoutState>,
}

#[derive(Default)]
struct ScoutState {
    /// connections still wanted: the scout hands over at most this many
    wanted: std::sync::atomic::AtomicUsize,
    tried: std::sync::atomic::AtomicUsize,
    stop: std::sync::atomic::AtomicBool,
    last: Mutex<String>,
}

impl Drop for Scout {
    fn drop(&mut self) {
        self.state.stop.store(true, std::sync::atomic::Ordering::SeqCst);
    }
}

fn scout(peers: Peers, magic: Magic, mut pool: Pool, give: std::sync::mpsc::Sender<(String, TcpStream)>, st: std::sync::Arc<ScoutState>) {
    use std::sync::atomic::Ordering::SeqCst;
    let (tx, rx) = std::sync::mpsc::channel();
    let mut in_flight = 0;
    let mut empty = false;
    // Once a peer was reached, the addresses are gone over again and again:
    // a long sync drops more peers than the address book has, one that hung
    // up a while ago mostly serves again, and a round can reach none only
    // because the link is busy with filters (handshakes time out), not
    // because no one is there. Only a first round that reached no one ends
    // it: then there's nothing to reach.
    let (mut ever, mut reached) = (false, false);
    while !st.stop.load(SeqCst) {
        if empty && in_flight == 0 && st.wanted.load(SeqCst) > 0 {
            if !ever {
                break;
            }
            // a round that reached no one waits longer before the next
            let wait = if reached { REROUND_S } else { REROUND_S * 6 };
            for _ in 0..wait {
                if st.stop.load(SeqCst) {
                    return;
                }
                std::thread::sleep(Duration::from_secs(1));
            }
            pool.fill();
            (empty, reached) = (false, false);
        }
        while !empty && in_flight < parallel(&peers) && st.wanted.load(SeqCst) > 0 {
            let Some(peer) = pool.next() else {
                empty = true;
                break;
            };
            let (tx, peers) = (tx.clone(), peers.clone());
            std::thread::spawn(move || {
                let r = connect(&peers, &peer, magic, ServiceFlags::COMPACT_FILTERS);
                let _ = tx.send((peer, r));
            });
            in_flight += 1;
            st.tried.fetch_add(1, SeqCst);
        }
        let Ok((peer, r)) = rx.recv_timeout(Duration::from_secs(1)) else { continue };
        in_flight -= 1;
        reached |= r.is_ok();
        ever |= r.is_ok();
        match r {
            Ok(c) if st.wanted.load(SeqCst) > 0 => {
                st.wanted.fetch_sub(1, SeqCst);
                if give.send((peer, c)).is_err() {
                    break;
                }
            }
            Ok(_) => {} // enough meanwhile: closed unasked
            Err(e) => *st.last.lock().unwrap() = e,
        }
    }
}

/// The app's folder, for the book of fast filter peers. Unset in tests.
static DIR: std::sync::OnceLock<std::path::PathBuf> = std::sync::OnceLock::new();

pub fn set_dir(dir: std::path::PathBuf) {
    let _ = DIR.set(dir);
}

/// Dove's data folder, once set at startup (none in tests).
pub fn data_dir() -> Option<&'static std::path::Path> {
    DIR.get().map(|d| d.as_path())
}

/// The book's peers: address, bytes a second, when it last served (Unix
/// seconds), one per line.
fn read_book(path: &std::path::Path) -> Vec<(String, f64, u64)> {
    std::fs::read_to_string(path)
        .unwrap_or_default()
        .lines()
        .filter_map(|l| {
            let mut f = l.split_whitespace();
            Some((f.next()?.to_string(), f.next()?.parse().ok()?, f.next()?.parse().ok()?))
        })
        .collect()
}

/// The `n` fastest peers of the book that served lately, fastest first.
fn best_peers(path: &std::path::Path, n: usize) -> Vec<String> {
    let now = std::time::UNIX_EPOCH.elapsed().map(|d| d.as_secs()).unwrap_or(0);
    let mut peers = read_book(path);
    peers.retain(|(_, _, at)| now.saturating_sub(*at) < BOOK_DAYS * 86_400);
    peers.sort_by(|a, b| b.1.total_cmp(&a.1));
    peers.into_iter().take(n).map(|(p, ..)| p).collect()
}

/// The book with this sync's `speeds` in (over two ranges or more, as
/// [`too_slow`] counts them) and the `failed` ones out: the [`BOOK_KEEP`]
/// fastest that served in the last [`BOOK_DAYS`].
fn write_book(path: &std::path::Path, speeds: &HashMap<String, Speed>, failed: &HashSet<String>) -> std::io::Result<()> {
    let now = std::time::UNIX_EPOCH.elapsed().map(|d| d.as_secs()).unwrap_or(0);
    let mut book: HashMap<String, (f64, u64)> = read_book(path).into_iter().map(|(p, r, at)| (p, (r, at))).collect();
    for (p, s) in speeds.iter().filter(|(_, s)| s.ranges >= 2) {
        book.insert(p.clone(), (s.rate(), now));
    }
    book.retain(|p, (_, at)| !failed.contains(p) && now.saturating_sub(*at) < BOOK_DAYS * 86_400);
    let mut peers: Vec<_> = book.into_iter().collect();
    peers.sort_by(|a, b| b.1 .0.total_cmp(&a.1 .0));
    peers.truncate(BOOK_KEEP);
    let text: String = peers.iter().map(|(p, (r, at))| format!("{p} {r:.0} {at}\n")).collect();
    let tmp = path.with_extension("tmp");
    std::fs::write(&tmp, text)?;
    std::fs::rename(tmp, path)
}

impl Node {
    /// The book of fast filter peers, for a sync that reaches peers
    /// directly: through Tor or a proxy, the same peers each time would tie
    /// one sync to the next, so none is kept.
    fn book(&self) -> Option<std::path::PathBuf> {
        if !matches!(self.peers, Peers::Clear) {
            return None;
        }
        Some(DIR.get()?.join(format!("filter-peers-{}.txt", self.chain().ok()?)))
    }

    /// Connections filters download over at once.
    fn filter_conns(&self) -> usize {
        if matches!(self.peers, Peers::Clear) { DIRECT_FILTER_CONNS } else { FILTER_CONNS }
    }

    /// How long the first gathering of filter peers waits for more.
    fn gather(&self) -> Duration {
        Duration::from_secs(if matches!(self.peers, Peers::Clear) { DIRECT_GATHER_S } else { GATHER_S })
    }

    /// At least [`Node::filter_peers`] connections, and whatever more the
    /// scout has found since. The first time, it waits a little for more.
    fn fill_filter_peers(&self, fp: &mut FilterPeers, report: Report) -> Res<()> {
        use std::sync::atomic::Ordering::SeqCst;
        let need = self.filter_peers;
        let first = fp.scout.is_none();
        if first {
            let (first, rest) = (self.first_filter_peers(), self.candidates(ServiceFlags::COMPACT_FILTERS));
            let best = self.book().map(|b| best_peers(&b, BOOK_FIRST)).unwrap_or_default();
            let pool = match rest {
                Ok(rest) => Pool::once(first, rest),
                Err(_) if !first.is_empty() || !best.is_empty() => Pool::once(first, vec![]),
                Err(e) => return Err(e),
            }
            .with_best(best);
            let state = std::sync::Arc::new(ScoutState::default());
            state.wanted.store(self.filter_conns().max(need) - fp.conns.len(), SeqCst);
            let (give, got) = std::sync::mpsc::channel();
            let (peers, magic, st) = (self.peers.clone(), self.magic()?, state.clone());
            std::thread::spawn(move || scout(peers, magic, pool, give, st));
            fp.scout = Some(Scout { got, state });
        }
        let sc = fp.scout.as_ref().unwrap();
        let tell = |n: usize| Progress {
            step: "connecting",
            percent: None,
            height: 0,
            first: false,
            number: self.steps_before + 1,
            steps: self.steps_before + 1,
            overall: if self.steps_before == 0 { 0 } else { crate::p2p::HEADER_SHARE as u8 },
            peers: n.min(need) as u8,
            peers_needed: need as u8,
            via: self.via,
            route: self.route(),
            fetching: None,
            peer_filters: false,
        };
        for c in sc.got.try_iter() {
            add_filter_peer(&mut fp.conns, &sc.state.wanted, c);
        }
        let started = std::time::Instant::now();
        let mut since_enough: Option<std::time::Instant> = None;
        loop {
            self.halt()?;
            let enough = fp.conns.len() >= need;
            if enough && !first {
                return Ok(());
            }
            if enough {
                let t = *since_enough.get_or_insert_with(std::time::Instant::now);
                if fp.conns.len() >= self.filter_conns() || t.elapsed() > self.gather() {
                    return Ok(());
                }
            }
            // only while first gathering them: a peer replaced mid-scan
            // (the scout mostly has one waiting) stays part of checking
            if first {
                report(tell(fp.conns.len()));
            }
            // the scout goes on once it has reached a peer: a while without
            // enough is as far as waiting goes, at first or mid-scan, even
            // with it handing over peers already connected (too few others
            // to reach)
            let gone = match sc.got.recv_timeout(Duration::from_secs(1)) {
                Ok(c) => {
                    add_filter_peer(&mut fp.conns, &sc.state.wanted, c);
                    false
                }
                Err(std::sync::mpsc::RecvTimeoutError::Timeout) => false,
                Err(std::sync::mpsc::RecvTimeoutError::Disconnected) => true,
            } || (fp.conns.len() < need && started.elapsed() > self.peerless);
            if gone {
                if enough {
                    return Ok(());
                }
                let last = sc.state.last.lock().unwrap().clone();
                let tried = sc.state.tried.load(SeqCst);
                let e = format!("{tried} peers tried in {}s, the last: {last}", started.elapsed().as_secs());
                return Err(match self.route() {
                    Route::Tor => format!("Couldn't reach {need} peers that share block filters over Tor ({e}). Try again in a minute."),
                    Route::Proxy => format!("Couldn't reach {need} peers that share block filters through your proxy ({e}). Is it running?"),
                    Route::Direct => format!("Couldn't reach {need} peers that share block filters ({e})."),
                });
            }
        }
    }

    /// Which of blocks `hashes` (from height `from` on) may pay one of
    /// `scripts`, from their filters, from peers. [`Node::filter_peers`] of
    /// them give their hash of every filter (`cfheaders`), all at once; then
    /// every connection downloads ranges of [`Node::range`] filters at once, each
    /// over its own circuit, and each filter must match a hash one of the
    /// first gave. Each is tested as it arrives and not kept. Where those
    /// disagree, the other version is fetched too and tested, so one honest
    /// peer is enough not to miss a payment; when the peer with the other
    /// version is gone, the block counts as a match, so it's fetched and read
    /// itself. `report` hears of connecting, and of filters received (step
    /// "filters", `height` the count so far).
    #[allow(clippy::too_many_arguments)]
    fn peer_filters(
        &self,
        fp: &mut FilterPeers,
        from: u32,
        hashes: &[BlockHash],
        scripts: &[ScriptBuf],
        ready: Option<&Ahead>,
        next: Option<&Ahead>,
        times: &mut Times,
        report: Report,
    ) -> Res<Vec<bool>> {
        let magic = self.magic()?;
        let mut fails = 0;
        let mut last = String::new();
        // failed: counted towards giving up; slow ones are only replaced
        let drop_peers = |fp: &mut FilterPeers, mut bad: Vec<(usize, String, bool)>, fails: &mut usize, last: &mut String| {
            bad.sort_by_key(|b| std::cmp::Reverse(b.0));
            for (i, e, failed) in bad {
                let (peer, _) = fp.conns.remove(i);
                if let Some(sc) = &fp.scout {
                    sc.state.wanted.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
                }
                if failed {
                    eprintln!("companion: filter peer {peer}: {e}");
                    fp.failed.insert(peer);
                    *fails += 1;
                    *last = e;
                }
            }
        };

        // Each verifier's hash of every filter: sent during the last step
        // by peers still connected, or asked for now.
        let asking = std::time::Instant::now();
        let early = ready.filter(|a| a.from == from && a.hashes.get().is_some_and(|h| h == hashes)).and_then(|a| {
            let live: Vec<_> = a.said.lock().unwrap().iter().filter(|(p, _)| fp.conns.iter().any(|(c, _)| c == p)).cloned().collect();
            (live.len() >= self.filter_peers).then(|| live.into_iter().take(self.filter_peers).collect())
        });
        let said: Vec<(String, Vec<FilterHash>)> = if let Some(early) = early {
            early
        } else { 'said: loop {
            if fails >= PEER_TRIES {
                return Err(format!("Couldn't get block filters from peers: {last}"));
            }
            self.fill_filter_peers(fp, report)?;
            // from all of them at once: a round trip each, not one after another
            let n = self.filter_peers;
            let socks: Vec<TcpStream> = fp.conns[..n].iter().filter_map(|(_, s)| s.try_clone().ok()).collect();
            let conns = &mut fp.conns[..n];
            let answers: Vec<Res<Vec<FilterHash>>> = close_on_stop(&|| self.halt().is_err(), &socks, || {
                std::thread::scope(|sc| {
                    let asked: Vec<_> = conns.iter_mut().map(|(_, s)| sc.spawn(move || filter_hashes(s, magic, from, hashes))).collect();
                    asked.into_iter().map(|a| a.join().unwrap_or_else(|_| Err("stopped unexpectedly".into()))).collect()
                })
            });
            // stopped: the closed ones' errors aren't theirs
            self.halt()?;
            let bad: Vec<(usize, String, bool)> = answers.iter().enumerate().filter_map(|(i, a)| a.as_ref().err().map(|e| (i, e.clone(), true))).collect();
            if !bad.is_empty() {
                drop_peers(fp, bad, &mut fails, &mut last);
                continue 'said;
            }
            break answers.into_iter().enumerate().map(|(i, a)| (fp.conns[i].0.clone(), a.unwrap())).collect();
        } };
        times.said += asking.elapsed();
        let claims: Vec<Vec<FilterHash>> = (0..hashes.len())
            .map(|i| {
                let mut c: Vec<FilterHash> = said.iter().map(|(_, h)| h[i]).collect();
                c.sort();
                c.dedup();
                c
            })
            .collect();

        // Every filter, from every connection at once, tested as it comes.
        let mut got = Got::new(hashes.len(), self.range);
        loop {
            if got.ranges_left() == 0 {
                break;
            }
            if fails >= PEER_TRIES {
                return Err(format!("Couldn't get block filters from peers: {last}"));
            }
            self.fill_filter_peers(fp, report)?;
            let have = got.filters;
            let downloading = std::time::Instant::now();
            times.conns = times.conns.max(fp.conns.len());
            let bad = download(&mut fp.conns, magic, from, hashes, &claims, scripts, &mut got, next, &mut fp.speeds, &self.stop, &mut |n| {
                report(Progress { step: "filters", height: (have + n) as u32, ..self.progress("filters", 0, 1, 0, false) })
            });
            times.download += downloading.elapsed();
            times.slow += bad.iter().filter(|b| !b.2).count();
            times.failed += bad.iter().filter(|b| b.2).count();
            self.halt()?;
            drop_peers(fp, bad, &mut fails, &mut last);
            // peers dropping while filters still come in is churn, not a
            // dead end: only rounds that bring none count towards giving up
            if got.filters > have {
                fails = 0;
            }
        }
        (times.bytes, times.tail) = (times.bytes + got.bytes, times.tail + got.tail);
        let mut rates: Vec<f64> = got.step.values().map(|s| s.rate()).collect();
        rates.sort_by(f64::total_cmp);
        if let (Some(lo), Some(hi)) = (rates.first(), rates.last()) {
            times.peer_rates = [*lo, rates[rates.len() / 2], *hi];
        }
        if let Some(book) = self.book() {
            if let Err(e) = write_book(&book, &fp.speeds, &fp.failed) {
                eprintln!("companion: couldn't save the fast filter peers: {e}");
            }
        }
        let Got { mut hits, tested, .. } = got;

        // The other versions, where the verifiers disagree.
        for (i, claim) in claims.iter().enumerate() {
            if claim.len() < 2 || hits[i] {
                continue;
            }
            for want in claim {
                if tested.get(&i).is_some_and(|t| t.contains(want)) {
                    continue;
                }
                let by = said.iter().find(|(_, h)| h[i] == *want).map(|(p, _)| p);
                let conn = fp.conns.iter().position(|(p, _)| Some(p) == by);
                let fetched = conn.map(|c| (c, filters_from(&mut fp.conns[c].1, magic, from + i as u32, &hashes[i..=i], Some(&claims[i..=i]))));
                match fetched {
                    Some((_, Ok(f))) if f.iter().all(|f| FilterHash::hash(&f.content) == *want) => {
                        for f in &f {
                            hits[i] |= test(f, &hashes[i], scripts)?;
                        }
                    }
                    Some((c, r)) => {
                        let e = r.err().unwrap_or_else(|| "a peer sent another version than its own".into());
                        drop_peers(fp, vec![(c, e, true)], &mut fails, &mut last);
                        hits[i] = true; // can't tell: read the block itself
                        break;
                    }
                    None => {
                        hits[i] = true;
                        break;
                    }
                }
            }
        }
        Ok(hits)
    }
}

/// Whether `filter`, of block `hash`, matches one of `scripts`.
fn test(filter: &BlockFilter, hash: &BlockHash, scripts: &[ScriptBuf]) -> Res<bool> {
    filter.match_any(hash, scripts.iter().map(|s| s.as_bytes())).map_err(err)
}

/// A batch's filters from peers so far: which ranges of `range` filters are in,
/// which blocks may pay the wallet, and for blocks whose verifiers disagree,
/// which versions were tested.
struct Got {
    /// filters in a range
    range: usize,
    done: Vec<bool>,
    hits: Vec<bool>,
    tested: HashMap<usize, Vec<FilterHash>>,
    filters: usize,
    /// bytes of filters
    bytes: u64,
    /// time after the last range was started
    tail: Duration,
    /// each peer's filters this batch
    step: HashMap<String, Speed>,
}

impl Got {
    fn new(blocks: usize, range: usize) -> Got {
        Got { range, done: vec![false; blocks.div_ceil(range)], hits: vec![false; blocks], tested: HashMap::new(), filters: 0, bytes: 0, tail: Duration::ZERO, step: HashMap::new() }
    }
    fn ranges_left(&self) -> usize {
        self.done.iter().filter(|d| !**d).count()
    }
}

/// `work`, with the connections `socks` (second handles on them) closed as
/// soon as `stopped` says so: a read waiting on a quiet peer ends then, not
/// at its timeout.
fn close_on_stop<T>(stopped: &(dyn Fn() -> bool + Sync), socks: &[TcpStream], work: impl FnOnce() -> T) -> T {
    use std::sync::atomic::Ordering::SeqCst;
    let done = std::sync::atomic::AtomicBool::new(false);
    std::thread::scope(|sc| {
        sc.spawn(|| {
            while !done.load(SeqCst) {
                if stopped() {
                    for s in socks {
                        let _ = s.shutdown(std::net::Shutdown::Both);
                    }
                    return;
                }
                std::thread::sleep(Duration::from_millis(20));
            }
        });
        let r = work();
        done.store(true, SeqCst);
        r
    })
}

/// Fetch the ranges of `got` not in yet (of `hashes`, from height `from`
/// on), each connection on its own thread taking the next range until none
/// is left (while more are left than connections, asking for the one after
/// before reading this one, so no round trip comes between), testing each
/// filter against `scripts` as it comes. With none
/// left, the first connections done ask for the filter hashes of the step
/// `next` (if its block hashes are in), then an idle one fetches the range
/// that has been running longest too (at most twice at once), and whichever
/// copy comes first counts; once all are in, connections still reading are
/// closed: returned as slow, to be replaced. So is one whose filters come
/// [`SLOW_FACTOR`] times slower than most (`speeds`, over this sync), after
/// a range it finished. A connection that fails gives its range back and
/// stops: returned, with why, as failed. `done` hears how many filters came
/// so far. Once `stop` is set, no range more is asked for, and the
/// connections still reading are closed.
#[allow(clippy::too_many_arguments)]
fn download(
    conns: &mut [(String, TcpStream)],
    magic: Magic,
    from: u32,
    hashes: &[BlockHash],
    claims: &[Vec<FilterHash>],
    scripts: &[ScriptBuf],
    got: &mut Got,
    next: Option<&Ahead>,
    speeds: &mut HashMap<String, Speed>,
    stop: &std::sync::atomic::AtomicBool,
    done: &mut dyn FnMut(usize),
) -> Vec<(usize, String, bool)> {
    use std::sync::atomic::Ordering::SeqCst;
    struct Jobs<'a> {
        /// ranges not started, popped from the end: oldest first
        queue: Vec<usize>,
        /// ranges being fetched: since when, and by how many
        busy: HashMap<usize, (std::time::Instant, usize)>,
        got: &'a mut Got,
        speeds: &'a mut HashMap<String, Speed>,
        /// filters this call
        count: usize,
        bad: Vec<(usize, String, bool)>,
        /// what each connection is reading now
        reading: Vec<Option<usize>>,
        /// connections asking for the next step's filter hashes: how many, which
        asking: usize,
        asks: Vec<bool>,
        /// when the last range was started
        emptied: Option<std::time::Instant>,
    }
    enum Task<'h> {
        Range(usize),
        Ahead(&'h Ahead, &'h [BlockHash]),
    }
    let range = got.range;
    let bounds = |r: usize| (r * range, ((r + 1) * range).min(hashes.len()));
    let queue: Vec<usize> = (0..got.done.len()).rev().filter(|r| !got.done[*r]).collect();
    let n = conns.len();
    let names: Vec<String> = conns.iter().map(|(p, _)| p.clone()).collect();
    let jobs = Mutex::new(Jobs { queue, busy: HashMap::new(), got, speeds, count: 0, bad: vec![], reading: vec![None; n], asking: 0, asks: vec![false; n], emptied: None });
    // a second handle on each, to close the slow ones from here
    let handles: Vec<Option<TcpStream>> = conns.iter().map(|(_, s)| s.try_clone().ok()).collect();
    let running = std::sync::atomic::AtomicUsize::new(n);
    /// `f` given up by a connection: back in the queue, unless another copy is on it
    fn back(j: &mut Jobs, f: usize) {
        if let Some(e) = j.busy.get_mut(&f) {
            e.1 -= 1;
        }
        if !j.got.done[f] && j.busy.get(&f).is_none_or(|e| e.1 == 0) {
            j.busy.remove(&f);
            j.queue.push(f);
        }
    }
    // Range `r` on connection `c`, asked for already if `sent`: the range
    // asked for next (see below) when it's in, None when the connection is
    // done with (failed, or too slow).
    let fetch = |c: usize, name: &String, stream: &mut TcpStream, r: usize, sent: bool| -> Option<Option<usize>> {
        let began = std::time::Instant::now();
        // The next one asked for too, before this one is read, so it comes
        // right after it with no round trip between. Only while more are
        // left than connections: none ends a step holding two.
        let follow = {
            let mut j = jobs.lock().unwrap();
            if !sent {
                j.busy.entry(r).or_insert((began, 0)).1 += 1;
            }
            j.reading[c] = Some(r);
            let f = if j.queue.len() > n { j.queue.pop() } else { None };
            if let Some(f) = f {
                j.busy.entry(f).or_insert((began, 0)).1 += 1;
            }
            f
        };
        let (a, b) = bounds(r);
        let fetched = (|| {
            if !sent {
                ask_filters(stream, magic, from + a as u32, &hashes[a..b])?;
            }
            if let Some(f) = follow {
                let (fa, fb) = bounds(f);
                ask_filters(stream, magic, from + fa as u32, &hashes[fa..fb])?;
            }
            read_filters(stream, magic, &hashes[a..b], Some(&claims[a..b]))
        })();
        let took = began.elapsed();
        // tested here, on this thread, before taking the lock
        let tested = fetched.and_then(|fs| {
            let bytes: u64 = fs.iter().map(|f| f.content.len() as u64).sum();
            let results = fs.iter().enumerate().map(|(k, f)| Ok((test(f, &hashes[a + k], scripts)?, FilterHash::hash(&f.content)))).collect::<Res<Vec<(bool, FilterHash)>>>()?;
            Ok((results, bytes))
        });
        let mut j = jobs.lock().unwrap();
        let j = &mut *j;
        j.reading[c] = None;
        if let Some(e) = j.busy.get_mut(&r) {
            e.1 -= 1;
        }
        match tested {
            Ok((results, bytes)) => {
                for s in [j.speeds.entry(name.clone()).or_default(), j.got.step.entry(name.clone()).or_default()] {
                    (s.bytes, s.time, s.ranges) = (s.bytes + bytes, s.time + took, s.ranges + 1);
                }
                if !j.got.done[r] {
                    j.got.done[r] = true;
                    for (k, (hit, fh)) in results.into_iter().enumerate() {
                        let i = a + k;
                        j.got.hits[i] |= hit;
                        if claims[i].len() > 1 {
                            j.got.tested.entry(i).or_default().push(fh);
                        }
                    }
                    j.got.filters += b - a;
                    j.got.bytes += bytes;
                    j.count += b - a;
                }
                // far slower than most: its next range is better left to
                // another, and its place to a new peer
                if !j.queue.is_empty() && too_slow(name, &names, j.speeds) {
                    if let Some(f) = follow {
                        back(j, f);
                    }
                    j.bad.push((c, "much slower than the others".into(), false));
                    return None;
                }
                Some(follow)
            }
            Err(e) => {
                // back in the queue, unless another copy is on it
                if !j.got.done[r] && j.busy.get(&r).is_none_or(|e| e.1 == 0) {
                    j.busy.remove(&r);
                    j.queue.push(r);
                }
                if let Some(f) = follow {
                    back(j, f);
                }
                j.bad.push((c, e, true));
                None
            }
        }
    };
    std::thread::scope(|sc| {
        for (c, (name, stream)) in conns.iter_mut().enumerate() {
            let (jobs, running, name, fetch) = (&jobs, &running, &*name, &fetch);
            sc.spawn(move || {
                // a range asked for already, while the one before it was read
                let mut asked: Option<usize> = None;
                while !stop.load(SeqCst) {
                    if let Some(r) = asked.take() {
                        match fetch(c, name, stream, r, true) {
                            Some(f) => asked = f,
                            None => break,
                        }
                        continue;
                    }
                    // taken in its own statement: the lock is let go before the fetch
                    let task = {
                        let mut j = jobs.lock().unwrap();
                        let j = &mut *j;
                        if let Some(r) = j.queue.pop() {
                            Some(Task::Range(r))
                        } else {
                            j.emptied.get_or_insert_with(std::time::Instant::now);
                            let ahead = next.and_then(|a| {
                                let hashes = a.hashes.get()?;
                                let said = a.said.lock().unwrap();
                                (said.len() + j.asking < a.want && !said.iter().any(|(p, _)| p == name)).then_some(Task::Ahead(a, hashes.as_slice()))
                            });
                            if ahead.is_some() {
                                j.asking += 1;
                                j.asks[c] = true;
                                ahead
                            } else {
                                // none left: the longest running one not twice already
                                j.busy.iter().filter(|(r, (_, k))| *k < 2 && !j.got.done[**r]).min_by_key(|(_, (at, _))| *at).map(|(r, _)| Task::Range(*r))
                            }
                        }
                    };
                    let r = match task {
                        None => break,
                        Some(Task::Ahead(a, hashes)) => {
                            let said = filter_hashes(stream, magic, a.from, hashes);
                            let mut j = jobs.lock().unwrap();
                            j.asking -= 1;
                            j.asks[c] = false;
                            match said {
                                Ok(h) => a.said.lock().unwrap().push((name.clone(), h)),
                                Err(e) => {
                                    j.bad.push((c, e, true));
                                    break;
                                }
                            }
                            continue;
                        }
                        Some(Task::Range(r)) => r,
                    };
                    match fetch(c, name, stream, r, false) {
                        Some(f) => asked = f,
                        None => break,
                    }
                }
                running.fetch_sub(1, SeqCst);
            });
        }
        let mut shown = 0;
        let mut closed = vec![false; n];
        let mut all_in: Option<std::time::Instant> = None;
        // often: the batch ends when the last connection does, not at the next look
        while running.load(SeqCst) > 0 {
            std::thread::sleep(Duration::from_millis(20));
            // stopped: whoever is still reading is closed, not waited for (a
            // quiet peer would hold the sync until its read timed out)
            if stop.load(SeqCst) {
                for (c, h) in handles.iter().enumerate() {
                    if let (false, Some(h)) = (closed[c], h) {
                        let _ = h.shutdown(std::net::Shutdown::Both);
                    }
                    closed[c] = true;
                }
                continue;
            }
            let mut j = jobs.lock().unwrap();
            if j.count != shown {
                shown = j.count;
                done(shown);
            }
            if j.got.ranges_left() > 0 {
                continue;
            }
            // All in. Whoever is still reading a range is closed, to be
            // replaced: at once if slower than most, else (a fast peer on a
            // range another copy brought) once it has had a moment to
            // finish, as has one asking for the next step's filter hashes
            // (without them, the next step asks itself). Fast peers are
            // worth keeping: the ones left to replace them are mostly slower.
            let late = all_in.get_or_insert_with(std::time::Instant::now).elapsed() > Duration::from_secs(GRACE_S);
            let median = median_rate(&names, j.speeds);
            for c in 0..n {
                if closed[c] || (j.reading[c].is_none() && !j.asks[c]) {
                    continue;
                }
                // not measured yet: not known to be slow
                let fast = j.reading[c].is_none() || j.speeds.get(&names[c]).filter(|s| s.ranges >= 2).is_none_or(|s| s.rate() >= median);
                if late || !fast {
                    if let Some(h) = &handles[c] {
                        let _ = h.shutdown(std::net::Shutdown::Both);
                    }
                    closed[c] = true;
                    j.bad.push((c, "slower than the others".into(), false));
                }
            }
        }
    });
    let j = jobs.into_inner().unwrap();
    if let Some(at) = j.emptied {
        j.got.tail += at.elapsed();
    }
    let mut bad = j.bad;
    // one entry per connection: closed as slow, then failing on that, is slow
    bad.sort_by_key(|b| (b.0, b.2));
    bad.dedup_by_key(|b| b.0);
    bad
}

/// The middle speed of `peers` measured over two ranges or more; 0 with none.
fn median_rate(peers: &[String], speeds: &HashMap<String, Speed>) -> f64 {
    let mut rates: Vec<f64> = peers.iter().filter_map(|p| speeds.get(p)).filter(|s| s.ranges >= 2).map(|s| s.rate()).collect();
    rates.sort_by(f64::total_cmp);
    rates.get(rates.len() / 2).copied().unwrap_or(0.0)
}

/// Whether `peer` has sent filters [`SLOW_FACTOR`] times slower than the
/// middle one of `peers`, all measured over at least two ranges; with at
/// least four measured, so that "most" means something.
fn too_slow(peer: &str, peers: &[String], speeds: &HashMap<String, Speed>) -> bool {
    let measured = |p: &String| speeds.get(p).filter(|s| s.ranges >= 2).map(|s| s.rate());
    let Some(mine) = measured(&peer.to_string()) else { return false };
    let measured_peers = peers.iter().filter_map(measured).count();
    measured_peers >= 4 && mine * SLOW_FACTOR < median_rate(peers, speeds)
}

/// A peer's hash of each filter of `hashes` (from height `from` on), asked
/// for 2000 at a time, the most a peer answers.
fn filter_hashes(stream: &mut TcpStream, magic: Magic, from: u32, hashes: &[BlockHash]) -> Res<Vec<FilterHash>> {
    let mut all = Vec::with_capacity(hashes.len());
    for (n, chunk) in hashes.chunks(2000).enumerate() {
        let stop_hash = *chunk.last().ok_or("no blocks")?;
        let start_height = from + (n * 2000) as u32;
        send(stream, magic, NetworkMessage::GetCFHeaders(GetCFHeaders { filter_type: 0, start_height, stop_hash }))?;
        loop {
            match receive(stream)? {
                Msg::CFHeaders(h) if h.stop_hash == stop_hash => {
                    if h.filter_type != 0 || h.filter_hashes.len() != chunk.len() {
                        return Err("a peer sent the wrong number of filter hashes".into());
                    }
                    all.extend(h.filter_hashes);
                    break;
                }
                Msg::Ping(n) => send(stream, magic, NetworkMessage::Pong(n))?,
                _ => {}
            }
        }
    }
    Ok(all)
}

/// The filters of `hashes` (from height `from` on, at most 1000), each
/// checked against the hashes claimed for it, if any are given.
fn filters_from(stream: &mut TcpStream, magic: Magic, from: u32, hashes: &[BlockHash], claims: Option<&[Vec<FilterHash>]>) -> Res<Vec<BlockFilter>> {
    ask_filters(stream, magic, from, hashes)?;
    read_filters(stream, magic, hashes, claims)
}

/// Ask for the filters of `hashes` (from height `from` on, at most 1000).
fn ask_filters(stream: &mut TcpStream, magic: Magic, from: u32, hashes: &[BlockHash]) -> Res<()> {
    let stop_hash = *hashes.last().ok_or("no blocks")?;
    send(stream, magic, NetworkMessage::GetCFilters(GetCFilters { filter_type: 0, start_height: from, stop_hash }))
}

/// The filters of `hashes` asked for with [`ask_filters`], in order, each
/// checked against the hashes claimed for it, if any are given.
fn read_filters(stream: &mut TcpStream, magic: Magic, hashes: &[BlockHash], claims: Option<&[Vec<FilterHash>]>) -> Res<Vec<BlockFilter>> {
    let mut out = Vec::with_capacity(hashes.len());
    while out.len() < hashes.len() {
        match receive(stream)? {
            Msg::CFilter(f) => {
                let i = out.len();
                if f.filter_type != 0 || f.block_hash != hashes[i] {
                    return Err("a peer sent filters for other blocks".into());
                }
                if claims.is_some_and(|c| !c[i].contains(&FilterHash::hash(&f.filter))) {
                    return Err("a peer sent a filter that doesn't match its hash".into());
                }
                out.push(BlockFilter::new(&f.filter));
            }
            Msg::NotFound => return Err("the peer doesn't have those filters".into()),
            Msg::Ping(n) => send(stream, magic, NetworkMessage::Pong(n))?,
            _ => {}
        }
    }
    Ok(out)
}

/// A peer can refuse a block but not forge one: its hash is the one our
/// node's header chain has at that height, and its transactions are the
/// ones the header commits to (merkle root, witness commitment).
pub fn check_block(block: &Block, hash: BlockHash) -> Res<()> {
    if block.block_hash() != hash {
        return Err("a peer sent another block than the one asked for".into());
    }
    if !block.check_merkle_root() || !block.check_witness_commitment() {
        return Err("a peer sent a block whose transactions don't match its header".into());
    }
    Ok(())
}

/// A SOCKS5 connection to `target` (`host:port`, the name resolved by the
/// proxy), on a circuit of its own: the built-in Tor gives every connection
/// one and takes no login; a Tor of your own gets a fresh random login,
/// which its IsolateSOCKSAuth gives a circuit of its own.
fn socks5_connect(proxy: &str, target: &str, timeout: Option<Duration>) -> Res<TcpStream> {
    let (host, port) = target.rsplit_once(':').ok_or("peer without a port")?;
    let host = host.trim_start_matches('[').trim_end_matches(']');
    let port: u16 = port.parse().map_err(err)?;
    let mut s = TcpStream::connect(proxy).map_err(|e| format!("Tor at {proxy}: {e}"))?;
    s.set_read_timeout(timeout).map_err(io)?;
    s.set_write_timeout(timeout).map_err(io)?;
    let mut rng = rand::thread_rng();
    let user: String = (0..16).map(|_| format!("{:x}", rng.gen_range(0..16u8))).collect();
    let pass: String = (0..16).map(|_| format!("{:x}", rng.gen_range(0..16u8))).collect();
    // no login (the built-in Tor), or username/password (another Tor)
    s.write_all(&[5, 2, 0, 2]).map_err(io)?;
    let mut reply = [0u8; 2];
    s.read_exact(&mut reply).map_err(io)?;
    match reply {
        [5, 0] => {}
        [5, 2] => {
            let mut auth = vec![1, user.len() as u8];
            auth.extend(user.as_bytes());
            auth.push(pass.len() as u8);
            auth.extend(pass.as_bytes());
            s.write_all(&auth).map_err(io)?;
            s.read_exact(&mut reply).map_err(io)?;
            if reply[1] != 0 {
                return Err("the proxy refused the SOCKS5 login".into());
            }
        }
        _ => return Err("the proxy takes neither no login nor a SOCKS5 login".into()),
    }
    let mut req = vec![5, 1, 0];
    match host.parse::<std::net::IpAddr>() {
        Ok(std::net::IpAddr::V4(ip)) => {
            req.push(1);
            req.extend(ip.octets());
        }
        Ok(std::net::IpAddr::V6(ip)) => {
            req.push(4);
            req.extend(ip.octets());
        }
        // a name (an onion), resolved by the proxy
        Err(_) if host.len() <= 255 => {
            req.extend([3, host.len() as u8]);
            req.extend(host.as_bytes());
        }
        Err(_) => return Err("peer name too long".into()),
    }
    req.extend(port.to_be_bytes());
    s.write_all(&req).map_err(io)?;
    let mut head = [0u8; 4];
    s.read_exact(&mut head).map_err(io)?;
    if head[1] != 0 {
        return Err(format!("the proxy couldn't reach the peer (SOCKS5 error {})", head[1]));
    }
    let skip = match head[3] {
        1 => 4,
        4 => 16,
        3 => {
            let mut n = [0u8; 1];
            s.read_exact(&mut n).map_err(io)?;
            n[0] as usize
        }
        _ => return Err("bad SOCKS5 reply".into()),
    };
    let mut rest = vec![0u8; skip + 2];
    s.read_exact(&mut rest).map_err(io)?;
    Ok(s)
}

fn send(stream: &mut TcpStream, magic: Magic, msg: NetworkMessage) -> Res<()> {
    stream.write_all(&serialize(&RawNetworkMessage::new(magic, msg))).map_err(io)
}

/// The messages a block fetch listens for; everything else is skipped.
enum Msg {
    Version(VersionMessage),
    Verack,
    Ping(u64),
    Block(Box<Block>),
    NotFound,
    CFHeaders(CFHeaders),
    CFilter(CFilter),
    Other,
}

/// One message: the 24-byte header, then its payload (at most 32 MB).
/// Decoded by its command, leniently where newer peers add fields.
fn receive(stream: &mut TcpStream) -> Res<Msg> {
    let mut head = [0u8; 24];
    stream.read_exact(&mut head).map_err(io)?;
    let len = u32::from_le_bytes(head[16..20].try_into().unwrap()) as usize;
    if len > 32 * 1024 * 1024 {
        return Err("a peer sent an oversized message".into());
    }
    let mut payload = vec![0u8; len];
    stream.read_exact(&mut payload).map_err(io)?;
    let command = std::str::from_utf8(&head[4..16]).unwrap_or("").trim_end_matches('\0');
    Ok(match command {
        "version" => Msg::Version(deserialize_partial::<VersionMessage>(&payload).map_err(err)?.0),
        "verack" => Msg::Verack,
        "ping" => Msg::Ping(deserialize_partial::<u64>(&payload).map_err(err)?.0),
        "block" => Msg::Block(Box::new(deserialize(&payload).map_err(err)?)),
        "notfound" => Msg::NotFound,
        "cfheaders" => Msg::CFHeaders(deserialize(&payload).map_err(err)?),
        "cfilter" => Msg::CFilter(deserialize(&payload).map_err(err)?),
        _ => Msg::Other,
    })
}

/// Ask a handshaken peer for one block (with witnesses), wait for it.
/// Nothing else is asked or told: no address, no height, no other block.
fn request_block(stream: &mut TcpStream, magic: Magic, hash: BlockHash) -> Res<Block> {
    send(stream, magic, NetworkMessage::GetData(vec![Inventory::WitnessBlock(hash)]))?;
    loop {
        match receive(stream)? {
            Msg::Block(b) if b.block_hash() == hash => return Ok(*b),
            Msg::NotFound => return Err("the peer doesn't have that block".into()),
            Msg::Ping(n) => send(stream, magic, NetworkMessage::Pong(n))?,
            _ => {}
        }
    }
}

/// Version and verack, as a plain node that relays nothing, from nowhere,
/// at no height; the peer must offer `need`. What it offers.
fn handshake(stream: &mut TcpStream, magic: Magic, need: ServiceFlags) -> Res<ServiceFlags> {
    let nowhere = PeerAddress::new(&"0.0.0.0:0".parse().unwrap(), ServiceFlags::NONE);
    let now = std::time::UNIX_EPOCH.elapsed().map(|d| d.as_secs() as i64).unwrap_or(0);
    let mut version = VersionMessage::new(
        ServiceFlags::NONE,
        now,
        nowhere.clone(),
        nowhere,
        rand::thread_rng().gen(),
        "/Satoshi:28.1.0/".into(),
        0,
    );
    version.relay = false;
    send(stream, magic, NetworkMessage::Version(version))?;
    let (mut their_version, mut verack) = (None, false);
    while !(their_version.is_some() && verack) {
        match receive(stream)? {
            Msg::Version(v) => {
                if !v.services.has(need) {
                    return Err(if need.has(ServiceFlags::COMPACT_FILTERS) && !v.services.has(ServiceFlags::COMPACT_FILTERS) {
                        "this peer doesn't share block filters".into()
                    } else {
                        "this peer doesn't keep old blocks".into()
                    });
                }
                their_version = Some(v.services);
                send(stream, magic, NetworkMessage::Verack)?;
            }
            Msg::Verack => verack = true,
            Msg::Ping(n) => send(stream, magic, NetworkMessage::Pong(n))?,
            _ => {}
        }
    }
    Ok(their_version.unwrap_or(ServiceFlags::NONE))
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Two spellings of the same peer are one: a pool tries it once, and a
    /// second connection to it isn't counted as another filter peer (the
    /// scout is told to find one more instead).
    #[test]
    fn the_same_peer_counts_once() {
        assert_eq!(endpoint("[::ffff:1.2.3.4]:8333"), "1.2.3.4:8333");
        assert_eq!(endpoint("[2001:DB8::1]:8333"), "[2001:db8::1]:8333");
        assert_eq!(endpoint("Peer.Example.onion:8333"), "peer.example.onion:8333");
        let a = "1.2.3.4:8333".to_string();
        let mut p = Pool::once(vec![a.clone(), a.clone()], vec!["[::ffff:1.2.3.4]:8333".into(), "5.6.7.8:8333".into(), "5.6.7.8:8333".into()])
            .with_best(vec!["5.6.7.8:8333".into()]);
        let mut tried = vec![];
        while let Some(x) = p.next() {
            tried.push(x);
        }
        assert_eq!(tried, vec!["5.6.7.8:8333".to_string(), a.clone()]);

        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let at = listener.local_addr().unwrap();
        let conn = || TcpStream::connect(at).unwrap();
        let wanted = std::sync::atomic::AtomicUsize::new(0);
        let mut conns = vec![];
        add_filter_peer(&mut conns, &wanted, (a.clone(), conn()));
        add_filter_peer(&mut conns, &wanted, ("[::ffff:1.2.3.4]:8333".into(), conn()));
        add_filter_peer(&mut conns, &wanted, ("5.6.7.8:8333".into(), conn()));
        assert_eq!(conns.iter().map(|(p, _)| p.as_str()).collect::<Vec<_>>(), vec![a.as_str(), "5.6.7.8:8333"]);
        assert_eq!(wanted.load(std::sync::atomic::Ordering::SeqCst), 1);
    }

    /// A peer through the built-in Tor when it won't start: that request
    /// fails, rather than going to the peer directly.
    #[test]
    fn a_tor_that_wont_start_fails_the_peer_request() {
        assert!(matches!(peers_of("tor"), Ok(Peers::Tor)));
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let e = dial(&Peers::Tor, &listener.local_addr().unwrap().to_string()).err().unwrap();
        assert!(e.starts_with("Tor"), "{e}");
        listener.set_nonblocking(true).unwrap();
        assert!(listener.accept().is_err(), "nothing reached the peer");
    }

    /// Decoys are other heights in the range, as many as asked when there's
    /// room; in a range with fewer others, all of them, and none in an
    /// empty one (rather than looking forever).
    #[test]
    fn decoys_never_outnumber_the_heights_there_are() {
        let mut rng = rand::thread_rng();
        let real: HashSet<u32> = [10].into();
        let d = pick_decoys(&mut rng, 0..100, &real, 2);
        assert!(d.len() == 2 && d[0] != d[1] && d.iter().all(|h| *h < 100 && *h != 10), "{d:?}");
        assert_eq!(pick_decoys(&mut rng, 10..12, &real, 2), vec![11]);
        let mut d = pick_decoys(&mut rng, 0..3, &real, 5);
        d.sort();
        assert_eq!(d, vec![0, 1, 2]);
        assert!(pick_decoys(&mut rng, 10..11, &real, 2).is_empty());
        assert!(pick_decoys(&mut rng, 5..5, &real, 2).is_empty());
    }

    /// How long finding filter peers takes on mainnet, from the DNS seeds,
    /// directly: `cargo test finds_filter_peers -- --ignored --nocapture`.
    #[test]
    #[ignore]
    fn finds_filter_peers_on_mainnet() {
        let genesis = bdk_wallet::bitcoin::constants::genesis_block(Network::Bitcoin).block_hash();
        let n = Node::from_peers(Network::Bitcoin, (0, vec![genesis]), "", None).unwrap();
        let t = std::time::Instant::now();
        let mut fp = FilterPeers::default();
        let mut last = None;
        n.fill_filter_peers(&mut fp, &mut |p: Progress| last = Some(p.peers)).unwrap();
        eprintln!("{} filter peers in {:?} (last shown: {last:?} of {})", fp.conns.len(), t.elapsed(), n.filter_peers);
        assert!(fp.conns.len() >= FILTER_PEERS);
    }

    /// A stopped sync stops waiting on peers at once: here ones that take
    /// the connection and never answer, which would take
    /// [`DIRECT_HANDSHAKE_S`] to give up on.
    #[test]
    fn a_stop_ends_the_wait_for_peers() {
        let silent = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = silent.local_addr().unwrap().to_string();
        std::thread::spawn(move || {
            let held: Vec<_> = silent.incoming().collect();
            drop(held);
        });
        let genesis = bdk_wallet::bitcoin::constants::genesis_block(Network::Regtest).block_hash();
        let mut n = Node::from_peers(Network::Regtest, (0, vec![genesis]), "", None).unwrap().direct_peers(vec![addr; 4]);
        n.stop = Default::default();
        let stop = n.stop.clone();
        std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(300));
            stop.store(true, std::sync::atomic::Ordering::Relaxed);
        });
        let t = std::time::Instant::now();
        let r = n.fill_filter_peers(&mut FilterPeers::default(), &mut |_| {});
        assert_eq!(r.err().as_deref(), Some(crate::p2p::STOPPED));
        assert!(t.elapsed() < Duration::from_secs(DIRECT_HANDSHAKE_S / 2), "{:?}", t.elapsed());
    }

    /// Too few peers to reach (two, with three needed): the first wait for
    /// them ends, though the scout keeps reaching the same two again.
    #[test]
    fn too_few_filter_peers_end_the_first_wait() {
        let magic = Magic::from(Network::Regtest);
        let peers = vec![fake_handshaking_peer(magic), fake_handshaking_peer(magic)];
        let genesis = bdk_wallet::bitcoin::constants::genesis_block(Network::Regtest).block_hash();
        let mut n = Node::from_peers(Network::Regtest, (0, vec![genesis]), "", None).unwrap().direct_peers(peers);
        (n.filter_peers, n.peerless) = (3, Duration::from_secs(2));
        let t = std::time::Instant::now();
        let mut fp = FilterPeers::default();
        let e = n.fill_filter_peers(&mut fp, &mut |_| {}).unwrap_err();
        assert!(e.starts_with("Couldn't reach 3 peers"), "{e}");
        assert_eq!(fp.conns.len(), 2);
        assert!(t.elapsed() < Duration::from_secs(20), "{:?}", t.elapsed());
    }

    /// A filter peer on this computer that sends an empty filter for every
    /// block asked of it, or, `silent`, takes requests and never answers.
    fn fake_filter_peer(magic: Magic, hashes: Vec<BlockHash>, silent: bool) -> String {
        fake_filter_peer_paced(magic, hashes, silent, Duration::ZERO)
    }

    /// A filter peer that waits `pause` before each range it sends, and
    /// answers filter hashes too.
    fn fake_filter_peer_paced(magic: Magic, hashes: Vec<BlockHash>, silent: bool, pause: Duration) -> String {
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap().to_string();
        std::thread::spawn(move || {
            let (mut s, _) = listener.accept().unwrap();
            loop {
                let mut head = [0u8; 24];
                if s.read_exact(&mut head).is_err() {
                    return;
                }
                let mut payload = vec![0u8; u32::from_le_bytes(head[16..20].try_into().unwrap()) as usize];
                s.read_exact(&mut payload).unwrap();
                if silent {
                    continue;
                }
                if head[4..16].starts_with(b"getcfheaders") {
                    let ask: GetCFHeaders = deserialize(&payload).unwrap();
                    let end = hashes.iter().position(|h| *h == ask.stop_hash).unwrap();
                    let n = end + 1 - ask.start_height as usize;
                    let previous_filter_header = bdk_wallet::bitcoin::bip158::FilterHeader::all_zeros();
                    let filter_hashes = vec![FilterHash::hash(&[0u8]); n];
                    send(&mut s, magic, NetworkMessage::CFHeaders(CFHeaders { filter_type: 0, stop_hash: ask.stop_hash, previous_filter_header, filter_hashes })).unwrap();
                    continue;
                }
                std::thread::sleep(pause);
                let ask: GetCFilters = deserialize(&payload).unwrap();
                let end = hashes.iter().position(|h| *h == ask.stop_hash).unwrap();
                for h in &hashes[ask.start_height as usize..=end] {
                    let f = CFilter { filter_type: 0, block_hash: *h, filter: vec![0] };
                    send(&mut s, magic, NetworkMessage::CFilter(f)).unwrap();
                }
            }
        });
        addr
    }

    /// A peer that answers every handshake as one that shares filters.
    fn fake_handshaking_peer(magic: Magic) -> String {
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap().to_string();
        std::thread::spawn(move || {
            for s in listener.incoming() {
                let Ok(mut s) = s else { return };
                std::thread::spawn(move || {
                    let nowhere = PeerAddress::new(&"0.0.0.0:0".parse().unwrap(), ServiceFlags::NONE);
                    let v = VersionMessage::new(ServiceFlags::NETWORK | ServiceFlags::COMPACT_FILTERS, 0, nowhere.clone(), nowhere, 1, "/fake/".into(), 0);
                    let _ = send(&mut s, magic, NetworkMessage::Version(v)).and_then(|_| send(&mut s, magic, NetworkMessage::Verack));
                    while receive(&mut s).is_ok() {}
                });
            }
        });
        addr
    }

    /// A long sync drops more filter peers than the address book has: the
    /// scout goes over the addresses again, as long as a round reached one.
    #[test]
    fn the_scout_goes_over_its_addresses_again() {
        use std::sync::atomic::Ordering::SeqCst;
        let magic = Magic::from(Network::Regtest);
        let state = std::sync::Arc::new(ScoutState::default());
        state.wanted.store(2, SeqCst);
        let (give, got) = std::sync::mpsc::channel();
        let (pool, st) = (Pool::once(vec![fake_handshaking_peer(magic)], vec![]), state.clone());
        std::thread::spawn(move || scout(Peers::Clear, magic, pool, give, st));
        let wait = Duration::from_secs(REROUND_S + 10);
        assert!(got.recv_timeout(wait).is_ok(), "the first round");
        assert!(got.recv_timeout(wait).is_ok(), "the second round, same address");

        // a round that reaches none ends it
        let closed = std::net::TcpListener::bind("127.0.0.1:0").unwrap().local_addr().unwrap().to_string();
        let state = std::sync::Arc::new(ScoutState::default());
        state.wanted.store(1, SeqCst);
        let (give, got) = std::sync::mpsc::channel();
        let pool = Pool::once(vec![closed], vec![]);
        std::thread::spawn(move || scout(Peers::Clear, magic, pool, give, state));
        assert!(matches!(got.recv_timeout(Duration::from_secs(30)), Err(std::sync::mpsc::RecvTimeoutError::Disconnected)));
    }

    /// With none left to start, an idle connection fetches what a slow one
    /// is stuck on; then the slow one is closed, to be replaced, and doesn't
    /// count as failing.
    #[test]
    fn a_slow_filter_peer_is_outrun_and_replaced() {
        use bdk_wallet::bitcoin::hashes::Hash;
        let magic = Magic::from(Network::Regtest);
        let hashes: Vec<BlockHash> = (0..2 * RANGE as u32).map(|i| BlockHash::hash(&i.to_le_bytes())).collect();
        let claims = vec![vec![FilterHash::hash(&[0u8])]; hashes.len()];
        // the fast one takes a moment per range: unpaced, it could bring both
        // before the silent one's thread (slow to start on a busy Windows
        // runner) takes one, and none would be slow
        let fast = fake_filter_peer_paced(magic, hashes.clone(), false, Duration::from_millis(200));
        let silent = fake_filter_peer(magic, hashes.clone(), true);
        let mut conns = vec![("fast".to_string(), TcpStream::connect(fast).unwrap()), ("silent".to_string(), TcpStream::connect(silent).unwrap())];
        let mut got = Got::new(hashes.len(), RANGE);
        let scripts = [ScriptBuf::from_bytes(vec![0x51])];
        let stop = std::sync::atomic::AtomicBool::new(false);
        let t = std::time::Instant::now();
        let bad = download(&mut conns, magic, 0, &hashes, &claims, &scripts, &mut got, None, &mut HashMap::new(), &stop, &mut |_| {});
        assert_eq!((got.ranges_left(), got.filters), (0, hashes.len()));
        assert!(got.hits.iter().all(|h| !h));
        assert_eq!(bad.len(), 1, "{bad:?}");
        assert_eq!((bad[0].0, bad[0].2), (1, false), "the silent one, as slow: {bad:?}");
        assert!(t.elapsed() < Duration::from_secs(5), "{:?}", t.elapsed());
    }

    /// A stopped sync closes the filter connections still reading, rather
    /// than waiting for quiet peers (here with no read timeout at all) to
    /// answer; the same for asking them for filter hashes.
    #[test]
    fn a_stop_closes_filter_reads() {
        use bdk_wallet::bitcoin::hashes::Hash;
        use std::sync::atomic::{AtomicBool, Ordering::SeqCst};
        let magic = Magic::from(Network::Regtest);
        let hashes: Vec<BlockHash> = (0..2 * RANGE as u32).map(|i| BlockHash::hash(&i.to_le_bytes())).collect();
        let claims = vec![vec![FilterHash::hash(&[0u8])]; hashes.len()];
        let silent = || TcpStream::connect(fake_filter_peer(magic, hashes.clone(), true)).unwrap();
        let mut conns = vec![("a".to_string(), silent()), ("b".to_string(), silent())];
        let mut got = Got::new(hashes.len(), RANGE);
        let stop = std::sync::Arc::new(AtomicBool::new(false));
        let later = |stop: std::sync::Arc<AtomicBool>| {
            std::thread::spawn(move || {
                std::thread::sleep(Duration::from_millis(300));
                stop.store(true, SeqCst);
            })
        };
        later(stop.clone());
        let t = std::time::Instant::now();
        download(&mut conns, magic, 0, &hashes, &claims, &[ScriptBuf::from_bytes(vec![0x51])], &mut got, None, &mut HashMap::new(), &stop, &mut |_| {});
        assert!(t.elapsed() < Duration::from_secs(3), "{:?}", t.elapsed());

        let mut conn = silent();
        let socks = [conn.try_clone().unwrap()];
        let stop = std::sync::Arc::new(AtomicBool::new(false));
        later(stop.clone());
        let t = std::time::Instant::now();
        let said = close_on_stop(&|| stop.load(SeqCst), &socks, || filter_hashes(&mut conn, magic, 0, &hashes));
        assert!(said.is_err() && t.elapsed() < Duration::from_secs(3), "{:?}", t.elapsed());
    }

    /// A peer far slower than most is let go after a range it finished,
    /// well before the batch ends, and not as failing.
    #[test]
    fn a_much_slower_filter_peer_is_let_go() {
        let magic = Magic::from(Network::Regtest);
        let hashes: Vec<BlockHash> = (0..160 * RANGE as u32).map(|i| BlockHash::hash(&i.to_le_bytes())).collect();
        let claims = vec![vec![FilterHash::hash(&[0u8])]; hashes.len()];
        // long enough that a stall on a busy CI runner (Windows sleeps in
        // ~16 ms steps) doesn't make a fast peer look 4x slower
        let fast = Duration::from_millis(50);
        let mut conns: Vec<(String, TcpStream)> = (0..5)
            .map(|i| {
                let pause = if i == 4 { fast * 10 } else { fast };
                (format!("peer{i}"), TcpStream::connect(fake_filter_peer_paced(magic, hashes.clone(), false, pause)).unwrap())
            })
            .collect();
        let mut got = Got::new(hashes.len(), RANGE);
        let mut speeds = HashMap::new();
        let stop = std::sync::atomic::AtomicBool::new(false);
        let bad = download(&mut conns, magic, 0, &hashes, &claims, &[ScriptBuf::from_bytes(vec![0x51])], &mut got, None, &mut speeds, &stop, &mut |_| {});
        assert_eq!((got.ranges_left(), got.filters, got.bytes), (0, hashes.len(), hashes.len() as u64));
        assert!(bad.contains(&(4, "much slower than the others".to_string(), false)), "{bad:?} {speeds:?}");
        // the rest, if any: still on a range another copy brought, as the batch ended
        assert!(bad.iter().all(|b| b.0 == 4 || (b.1.as_str(), b.2) == ("slower than the others", false)), "{bad:?}");
        assert!(speeds["peer4"].ranges < 5, "{:?}", speeds["peer4"]);
    }

    /// Each connection asks for its next range before reading this one, so
    /// the peer has it in hand when done with this one (no round trip
    /// between), while more are left than connections.
    #[test]
    fn the_next_range_is_asked_for_before_this_one_is_read() {
        use std::sync::atomic::{AtomicUsize, Ordering::SeqCst};
        let magic = Magic::from(Network::Regtest);
        let hashes: Vec<BlockHash> = (0..6 * RANGE as u32).map(|i| BlockHash::hash(&i.to_le_bytes())).collect();
        let claims = vec![vec![FilterHash::hash(&[0u8])]; hashes.len()];
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        // answers a request at once when the next one is in, else after a while
        let early = std::sync::Arc::new(AtomicUsize::new(0));
        let (counter, served) = (early.clone(), hashes.clone());
        std::thread::spawn(move || {
            let (mut s, _) = listener.accept().unwrap();
            let mut waiting: Option<GetCFilters> = None;
            let answer = |s: &mut TcpStream, ask: GetCFilters| {
                let end = served.iter().position(|h| *h == ask.stop_hash).unwrap();
                for h in &served[ask.start_height as usize..=end] {
                    send(s, magic, NetworkMessage::CFilter(CFilter { filter_type: 0, block_hash: *h, filter: vec![0] })).unwrap();
                }
            };
            loop {
                s.set_read_timeout(waiting.as_ref().map(|_| Duration::from_millis(500))).unwrap();
                let mut head = [0u8; 24];
                match s.read_exact(&mut head) {
                    Ok(()) => {
                        let mut payload = vec![0u8; u32::from_le_bytes(head[16..20].try_into().unwrap()) as usize];
                        s.set_read_timeout(None).unwrap();
                        s.read_exact(&mut payload).unwrap();
                        let ask: GetCFilters = deserialize(&payload).unwrap();
                        if let Some(w) = waiting.replace(ask) {
                            counter.fetch_add(1, SeqCst);
                            answer(&mut s, w);
                        }
                    }
                    Err(e) if matches!(e.kind(), std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut) => answer(&mut s, waiting.take().unwrap()),
                    Err(_) => return,
                }
            }
        });
        let mut conns = vec![("peer".to_string(), TcpStream::connect(addr).unwrap())];
        let mut got = Got::new(hashes.len(), RANGE);
        let stop = std::sync::atomic::AtomicBool::new(false);
        let bad = download(&mut conns, magic, 0, &hashes, &claims, &[ScriptBuf::from_bytes(vec![0x51])], &mut got, None, &mut HashMap::new(), &stop, &mut |_| {});
        assert!(bad.is_empty(), "{bad:?}");
        assert_eq!((got.ranges_left(), got.filters), (0, hashes.len()));
        // all but the last two, when no more were left than connections
        assert_eq!(early.load(SeqCst), 4);
    }

    /// The first connections done ask for the next step's filter hashes,
    /// each from a peer of its own.
    #[test]
    fn the_next_steps_filter_hashes_come_meanwhile() {
        let magic = Magic::from(Network::Regtest);
        let hashes: Vec<BlockHash> = (0..6 * RANGE as u32).map(|i| BlockHash::hash(&i.to_le_bytes())).collect();
        let claims = vec![vec![FilterHash::hash(&[0u8])]; hashes.len()];
        let mut conns: Vec<(String, TcpStream)> =
            (0..3).map(|i| (format!("peer{i}"), TcpStream::connect(fake_filter_peer(magic, hashes.clone(), false)).unwrap())).collect();
        let (now, later) = hashes.split_at(4 * RANGE);
        let next = Ahead::new(4 * RANGE as u32, 2);
        next.hashes.set(later.to_vec()).unwrap();
        let mut got = Got::new(now.len(), RANGE);
        let stop = std::sync::atomic::AtomicBool::new(false);
        let bad = download(&mut conns, magic, 0, now, &claims[..now.len()], &[], &mut got, Some(&next), &mut HashMap::new(), &stop, &mut |_| {});
        assert!(bad.is_empty(), "{bad:?}");
        let said = next.said.into_inner().unwrap();
        assert_eq!(said.len(), 2);
        assert_ne!(said[0].0, said[1].0);
        assert!(said.iter().all(|(_, h)| h.len() == later.len()));
    }

    /// The book keeps the fastest peers measured over two ranges or more,
    /// not the ones that failed, and offers them fastest first.
    #[test]
    fn fast_filter_peers_are_remembered() {
        let path = std::env::temp_dir().join(format!("companion-book-{}.txt", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let speed = |mb: u64, ranges| Speed { bytes: mb * 1_000_000, time: Duration::from_secs(1), ranges };
        let speeds: HashMap<String, Speed> =
            [("a:8333", speed(5, 3)), ("b:8333", speed(9, 2)), ("c:8333", speed(50, 1)), ("d:8333", speed(20, 4))].map(|(p, s)| (p.to_string(), s)).into();
        let failed: HashSet<String> = ["d:8333".to_string()].into();
        write_book(&path, &speeds, &failed).unwrap();
        assert_eq!(best_peers(&path, 10), ["b:8333", "a:8333"]);
        // a later sync: a slowed down, e new
        let later: HashMap<String, Speed> = [("a:8333", speed(1, 2)), ("e:8333", speed(7, 2))].map(|(p, s)| (p.to_string(), s)).into();
        write_book(&path, &later, &HashSet::new()).unwrap();
        assert_eq!(best_peers(&path, 2), ["b:8333", "e:8333"]);
        let _ = std::fs::remove_file(&path);
    }

    /// A block peer that never sends gets company after `hedge`, and the
    /// block comes from the other.
    #[test]
    fn a_block_that_does_not_come_is_asked_of_another_peer() {
        use std::sync::atomic::{AtomicUsize, Ordering::SeqCst};
        let magic = Magic::from(Network::Regtest);
        let genesis = bdk_wallet::bitcoin::constants::genesis_block(Network::Regtest);
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap().to_string();
        let asked = std::sync::Arc::new(AtomicUsize::new(0));
        let (counter, served) = (asked.clone(), genesis.clone());
        std::thread::spawn(move || {
            let genesis = served;
            for s in listener.incoming() {
                let Ok(mut s) = s else { return };
                let (genesis, counter) = (genesis.clone(), counter.clone());
                std::thread::spawn(move || {
                    let nowhere = PeerAddress::new(&"0.0.0.0:0".parse().unwrap(), ServiceFlags::NONE);
                    let v = VersionMessage::new(ServiceFlags::NETWORK, 0, nowhere.clone(), nowhere, 1, "/fake/".into(), 0);
                    let _ = send(&mut s, magic, NetworkMessage::Version(v)).and_then(|_| send(&mut s, magic, NetworkMessage::Verack));
                    let mut head = [0u8; 24];
                    while s.read_exact(&mut head).is_ok() {
                        let mut payload = vec![0u8; u32::from_le_bytes(head[16..20].try_into().unwrap()) as usize];
                        s.read_exact(&mut payload).unwrap();
                        // the first one asked sits on it
                        if head[4..16].starts_with(b"getdata") && counter.fetch_add(1, SeqCst) > 0 {
                            let _ = send(&mut s, magic, NetworkMessage::Block(genesis.clone()));
                        }
                    }
                });
            }
        });
        let mut node = Node::blank(Peers::Direct(vec![addr.clone()]), "");
        node.hedge = Duration::from_millis(300);
        let _ = node.network.set(Network::Regtest);
        let pool = Mutex::new(Pool::new(vec![addr]));
        let t = std::time::Instant::now();
        let block = node.fetch_from_peers(&pool, magic, genesis.block_hash(), 3).unwrap();
        assert_eq!(block.block_hash(), genesis.block_hash());
        assert_eq!(asked.load(SeqCst), 2);
        assert!(t.elapsed() < Duration::from_secs(5), "{:?}", t.elapsed());
        // the first attempt was closed by us, not hung up on: still asked
        assert!(node.no_blocks.lock().unwrap().is_empty());
    }

    /// A peer that hangs up when asked for a block isn't asked for one
    /// again this sync.
    #[test]
    fn a_peer_that_hangs_up_on_a_block_is_not_asked_again() {
        let magic = Magic::from(Network::Regtest);
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap().to_string();
        std::thread::spawn(move || {
            for s in listener.incoming() {
                let Ok(mut s) = s else { return };
                std::thread::spawn(move || {
                    let nowhere = PeerAddress::new(&"0.0.0.0:0".parse().unwrap(), ServiceFlags::NONE);
                    let v = VersionMessage::new(ServiceFlags::NETWORK, 0, nowhere.clone(), nowhere, 1, "/fake/".into(), 0);
                    let _ = send(&mut s, magic, NetworkMessage::Version(v)).and_then(|_| send(&mut s, magic, NetworkMessage::Verack));
                    let mut head = [0u8; 24];
                    while s.read_exact(&mut head).is_ok() {
                        let mut payload = vec![0u8; u32::from_le_bytes(head[16..20].try_into().unwrap()) as usize];
                        s.read_exact(&mut payload).unwrap();
                        if head[4..16].starts_with(b"getdata") {
                            return; // past its upload limit
                        }
                    }
                });
            }
        });
        let node = Node::blank(Peers::Direct(vec![addr.clone()]), "");
        let _ = node.network.set(Network::Regtest);
        let genesis = bdk_wallet::bitcoin::constants::genesis_block(Network::Regtest);
        let pool = Mutex::new(Pool::new(vec![addr.clone()]));
        assert!(node.fetch_from_peers(&pool, magic, genesis.block_hash(), 1).is_err());
        assert!(node.no_blocks.lock().unwrap().contains(&addr));
    }

    #[test]
    fn node_urls() {
        let (url, auth) = parse_url("bitcoind://alice:pw@127.0.0.1:18443", Network::Regtest).unwrap();
        assert_eq!((url.as_str(), auth.as_str()), ("http://127.0.0.1:18443/", "alice:pw"));
        let (url, _) = parse_url("bitcoind://u:p@node.local", Network::Bitcoin).unwrap();
        assert_eq!(url, "http://node.local:8332/");
        let (url, _) = parse_url("bitcoind://u:p@[::1]", Network::Signet).unwrap();
        assert_eq!(url, "http://[::1]:38332/");
        let dir = std::env::temp_dir().join(format!("companion-cookie-{}", std::process::id()));
        std::fs::write(&dir, "__cookie__:abc\n").unwrap();
        let (_, auth) = parse_url(&format!("bitcoind://127.0.0.1?cookie={}", dir.display()), Network::Signet).unwrap();
        assert_eq!(auth, "__cookie__:abc");
        std::fs::remove_file(&dir).unwrap();
        assert!(parse_url("bitcoind://127.0.0.1?cookie=/nonexistent/.cookie", Network::Signet).unwrap_err().contains("cookie"));
    }

    /// More addresses are tested from where those near the end were first
    /// paid; from the start when that isn't known.
    #[test]
    fn new_addresses_are_tested_from_where_the_last_were_paid() {
        let mut seen: Seen = Default::default();
        let covered = [LOOKAHEAD, LOOKAHEAD];
        let near = LOOKAHEAD - GAP;
        seen[0].insert(3, 1_000); // early, far from the end: not why
        seen[0].insert(near, 5_000);
        seen[0].insert(near + 4, 4_000);
        let want = wanted([Some(near + 4), None], covered);
        assert_eq!(rescan_from(&seen, [None, None], covered, want), Some(4_000));
        // the wallet's own word for it (handed out since): when isn't known
        assert_eq!(rescan_from(&seen, [Some(near), None], covered, want), None);
        // grown, but nothing found near the end this sync: from the start
        assert_eq!(rescan_from(&seen, [None, None], covered, [want[0], LOOKAHEAD * 2]), None);
    }

    #[test]
    fn lookahead_widens_near_its_end() {
        assert_eq!(wanted([None, None], [0, 0]), [LOOKAHEAD, LOOKAHEAD]);
        assert_eq!(wanted([Some(5), None], [LOOKAHEAD, LOOKAHEAD]), [LOOKAHEAD, LOOKAHEAD]);
        let near = LOOKAHEAD - GAP;
        assert_eq!(wanted([Some(near), None], [LOOKAHEAD, LOOKAHEAD]), [near + 1 + LOOKAHEAD, LOOKAHEAD]);
    }

    #[test]
    fn a_forged_block_is_refused() {
        let genesis = bdk_wallet::bitcoin::constants::genesis_block(Network::Bitcoin);
        assert!(check_block(&genesis, genesis.block_hash()).is_ok());
        let other = bdk_wallet::bitcoin::constants::genesis_block(Network::Signet);
        assert!(check_block(&other, genesis.block_hash()).is_err());
        let mut tampered = genesis.clone();
        tampered.txdata[0].output[0].value = bdk_wallet::bitcoin::Amount::from_sat(1);
        assert!(check_block(&tampered, genesis.block_hash()).is_err());
    }

    /// A stand-in for Tor's SOCKS port: what each connection asked for.
    fn fake_socks() -> (String, std::sync::mpsc::Receiver<(String, String, u16)>) {
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap().to_string();
        let (tx, rx) = std::sync::mpsc::channel();
        std::thread::spawn(move || {
            for conn in listener.incoming() {
                let mut c = conn.unwrap();
                let mut b = [0u8; 4];
                c.read_exact(&mut b).unwrap();
                assert_eq!(b, [5, 2, 0, 2], "no login, or a login");
                c.write_all(&[5, 2]).unwrap();
                let mut v = [0u8; 2];
                c.read_exact(&mut v).unwrap();
                let mut user = vec![0u8; v[1] as usize];
                c.read_exact(&mut user).unwrap();
                let mut n = [0u8; 1];
                c.read_exact(&mut n).unwrap();
                let mut pass = vec![0u8; n[0] as usize];
                c.read_exact(&mut pass).unwrap();
                c.write_all(&[1, 0]).unwrap();
                let mut req = [0u8; 4];
                c.read_exact(&mut req).unwrap();
                assert_eq!(req[..3], [5, 1, 0]);
                let host = match req[3] {
                    3 => {
                        c.read_exact(&mut n).unwrap();
                        let mut name = vec![0u8; n[0] as usize];
                        c.read_exact(&mut name).unwrap();
                        String::from_utf8(name).unwrap()
                    }
                    4 => {
                        let mut ip = [0u8; 16];
                        c.read_exact(&mut ip).unwrap();
                        std::net::Ipv6Addr::from(ip).to_string()
                    }
                    t => panic!("address type {t}"),
                };
                let mut p = [0u8; 2];
                c.read_exact(&mut p).unwrap();
                let port = u16::from_be_bytes(p);
                c.write_all(&[5, 0, 0, 1, 0, 0, 0, 0, 0, 0]).unwrap();
                tx.send((String::from_utf8(user).unwrap(), host, port)).unwrap();
            }
        });
        (addr, rx)
    }

    #[test]
    fn each_peer_gets_its_own_tor_circuit() {
        let (proxy, asked) = fake_socks();
        let onion = "2gzyxa5ihm7nsggfxnu52rck2vv4rvmdlkiu3zzui5du4xyclen53wid.onion:8333";
        socks5_connect(&proxy, onion, None).unwrap();
        socks5_connect(&proxy, "[2001:db8::1]:8333", None).unwrap();
        let (u1, h1, p1) = asked.recv().unwrap();
        let (u2, h2, _) = asked.recv().unwrap();
        assert_eq!((h1.as_str(), p1), (onion.split(':').next().unwrap(), 8333));
        assert_eq!(h2, "2001:db8::1");
        assert_ne!(u1, u2, "a new login, so Tor opens a new circuit");
    }
}
