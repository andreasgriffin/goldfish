//! The companion's wallet logic, without any UI: the watch-only wallet built
//! from Goldfish's Connect wallet QR, PSBTs as animated UR QR codes out, the
//! signed PSBT back in, finalize and broadcast. The seed never comes here.

pub mod camera;
pub mod electrum;
pub mod firmware;
pub mod node;
pub mod p2p;
pub mod tor;

use std::sync::Arc;

use base64::{engine::general_purpose::STANDARD as B64, Engine};
use bdk_electrum::electrum_client::{self, ElectrumApi};
use bdk_electrum::BdkElectrumClient;
use bdk_esplora::{esplora_client, EsploraExt};
use bdk_wallet::bitcoin::{
    absolute, base58, bip32::Xpub, transaction, Address, AddressType, Amount, BlockHash, FeeRate, Network,
    OutPoint, Psbt, ScriptBuf, Transaction, TxIn, TxOut, Txid,
};
use bdk_wallet::chain::spk_client::{FullScanRequest, FullScanResponse};
use bdk_wallet::chain::{BlockId, ConfirmationBlockTime, TxUpdate};
use bdk_wallet::{miniscript, KeychainKind, SignOptions, Update, Wallet};
use serde::{Deserialize, Serialize};

pub type Res<T> = Result<T, String>;

fn err<E: std::fmt::Display>(e: E) -> String {
    e.to_string()
}

// ------------------------------------------------------------ the account

/// The wallet the companion watches, as a two-path descriptor (`/<0;1>/*`,
/// with checksum): single-sig `wpkh` from Goldfish's Connect wallet key, or
/// a `wsh(sortedmulti)` multisig that Goldfish is one cosigner of.
#[derive(Clone, Debug)]
pub struct Account {
    pub descriptor: String,
    pub network: Network,
    /// one per key, in the descriptor's order
    pub fingerprints: Vec<String>,
    /// signatures a spend needs: 1 for single-sig
    pub threshold: usize,
    /// what to save to reopen it: the key export, or the descriptor
    pub saved: String,
}

const XPUB: [u8; 4] = [0x04, 0x88, 0xB2, 0x1E];
const ZPUB: [u8; 4] = [0x04, 0xB2, 0x47, 0x46];
const ZPUB_MS: [u8; 4] = [0x02, 0xAA, 0x7E, 0xD3]; // Zpub: P2WSH multisig, mainnet
const TPUB: [u8; 4] = [0x04, 0x35, 0x87, 0xCF];
const VPUB: [u8; 4] = [0x04, 0x5F, 0x1C, 0xF6];
const VPUB_MS: [u8; 4] = [0x02, 0x57, 0x54, 0x83]; // Vpub: P2WSH multisig, testnet

/// One `[fingerprint/path]key` with its key in xpub/tpub spelling.
struct Key {
    fingerprint: String,
    path: String,
    xpub: Xpub,
    mainnet: bool,
}

impl Key {
    fn parse(text: &str) -> Res<Key> {
        let text = text.trim();
        let bad = || format!("not a key with its origin, like [fingerprint/48h/1h/0h/2h]Vpub…: {:?}", short(text));
        let rest = text.strip_prefix('[').ok_or_else(|| {
            format!("every key needs its [fingerprint/path] in front, so the signers can find their own: {:?}", short(text))
        })?;
        let (origin, key) = rest.split_once(']').ok_or_else(bad)?;
        let (fingerprint, path) = origin.split_once('/').ok_or_else(bad)?;
        if fingerprint.len() != 8 || !fingerprint.chars().all(|c| c.is_ascii_hexdigit()) {
            return Err(bad());
        }
        // The key, then the children every wallet app spells its own way.
        let (key, children) = key.split_once('/').map(|(k, c)| (k, format!("/{c}"))).unwrap_or((key, String::new()));
        if !["", "/<0;1>/*", "/{0,1}/*", "/0/*"].contains(&children.as_str()) {
            return Err(format!("unexpected key children {children:?}: expected /<0;1>/*"));
        }
        // SLIP-132 zpub/vpub/Zpub/Vpub are the same key under another version.
        let mut raw = base58::decode_check(key).map_err(|_| bad())?;
        if raw.len() != 78 {
            return Err(bad());
        }
        let mainnet = match <[u8; 4]>::try_from(&raw[..4]).unwrap() {
            XPUB | ZPUB | ZPUB_MS => true,
            TPUB | VPUB | VPUB_MS => false,
            _ => return Err("unknown key version (expected xpub, zpub, Zpub, tpub, vpub or Vpub)".into()),
        };
        raw[..4].copy_from_slice(if mainnet { &XPUB } else { &TPUB });
        let xpub = Xpub::decode(&raw).map_err(err)?;
        let path = path.replace('\'', "h");
        // Coin type 0 is mainnet, 1 every test network: it has to agree with the key.
        match path.split('/').nth(1) {
            Some("0h") if !mainnet => return Err("a testnet key on a mainnet path".into()),
            Some("1h") if mainnet => return Err("a mainnet key on a testnet path".into()),
            _ => {}
        }
        Ok(Key { fingerprint: fingerprint.to_lowercase(), path, xpub, mainnet })
    }

    /// `[fingerprint/84h/0h/0h]xpub…`: h for hardened, xpub or tpub.
    fn plain(&self) -> String {
        format!("[{}/{}]{}", self.fingerprint, self.path, self.xpub)
    }

    fn spelled(&self) -> String {
        format!("[{}/{}]{}/<0;1>/*", self.fingerprint, self.path, self.xpub)
    }

    /// This spike talks to mainnet or signet.
    fn network(&self) -> Network {
        if self.mainnet { Network::Bitcoin } else { Network::Signet }
    }
}

fn short(s: &str) -> String {
    if s.chars().count() > 40 { format!("{}…", s.chars().take(40).collect::<String>()) } else { s.to_string() }
}

fn with_checksum(desc: &str) -> Res<String> {
    Ok(format!("{desc}#{}", miniscript::descriptor::checksum::desc_checksum(desc).map_err(err)?))
}

/// Goldfish's single-sig Connect wallet key: `[fingerprint/84h/1h/0h]vpub…`
/// (or zpub/xpub/tpub, `'` for `h`).
pub fn parse_key_export(text: &str) -> Res<Account> {
    let key = Key::parse(text)?;
    let parts: Vec<&str> = key.path.split('/').collect();
    if parts.len() == 4 && parts[0] == "48h" {
        return Err("that's a multisig key: link a multisig wallet and add the other cosigners' keys".into());
    }
    if parts.len() != 3 || parts[0] != "84h" || parts[2] != "0h" {
        return Err(format!("single-sig keys are native segwit, 84h/…/0h; got {}", key.path));
    }
    Ok(Account {
        descriptor: with_checksum(&format!("wpkh({})", key.spelled()))?,
        network: key.network(),
        fingerprints: vec![key.fingerprint.clone()],
        threshold: 1,
        saved: text.trim().to_string(),
    })
}

/// A `threshold`-of-n `wsh(sortedmulti)` wallet from its cosigners' keys,
/// each `[fingerprint/path]key` (Goldfish's key from Multisig -> Show public key is one).
/// The descriptor lists them in Sparrow's order whatever order they came in:
/// by the bytes of each one's first receive key (child 0/0), so both apps
/// show the same text and checksum for the same wallet.
pub fn multisig_from_keys(threshold: usize, keys: &[&str]) -> Res<Account> {
    let mut keys = keys.iter().filter(|k| !k.trim().is_empty()).map(|k| Key::parse(k)).collect::<Res<Vec<_>>>()?;
    let secp = bdk_wallet::bitcoin::secp256k1::Secp256k1::verification_only();
    let first = [bdk_wallet::bitcoin::bip32::ChildNumber::Normal { index: 0 }; 2];
    let mut firsts = Vec::new();
    for k in &keys {
        firsts.push(k.xpub.derive_pub(&secp, &first).map_err(err)?.public_key.serialize());
    }
    let mut order: Vec<usize> = (0..keys.len()).collect();
    order.sort_by_key(|&i| firsts[i]);
    let mut slots: Vec<Option<Key>> = keys.drain(..).map(Some).collect();
    let keys: Vec<Key> = order.into_iter().map(|i| slots[i].take().unwrap()).collect();
    multisig(threshold, keys)
}

/// The wallet of `keys`, in that order.
fn multisig(threshold: usize, keys: Vec<Key>) -> Res<Account> {
    let n = keys.len();
    if n < 2 {
        return Err("a multisig wallet needs at least two keys".into());
    }
    if n > 15 {
        return Err("at most 15 keys".into());
    }
    if threshold < 1 || threshold > n {
        return Err(format!("signatures needed must be between 1 and {n}"));
    }
    // wsh(sortedmulti) keys come from BIP48's script type 2: 48h/coin/account/2h
    if let Some(k) = keys.iter().find(|k| {
        let p: Vec<&str> = k.path.split('/').collect();
        p.len() != 4 || p[0] != "48h" || p[3] != "2h"
    }) {
        return Err(format!(
            "The key from {} isn't a multisig key (its path is {}, a multisig key's is 48h/…/2h).",
            k.fingerprint, k.path
        ));
    }
    if keys.iter().any(|k| k.mainnet != keys[0].mainnet) {
        return Err("the keys are on different networks".into());
    }
    for (i, a) in keys.iter().enumerate() {
        if keys[..i].iter().any(|b| b.xpub == a.xpub) {
            return Err(format!("the key of {} is in twice", a.fingerprint));
        }
    }
    let spelled: Vec<String> = keys.iter().map(Key::spelled).collect();
    let descriptor = with_checksum(&format!("wsh(sortedmulti({threshold},{}))", spelled.join(",")))?;
    Ok(Account {
        saved: descriptor.clone(),
        descriptor,
        network: keys[0].network(),
        fingerprints: keys.iter().map(|k| k.fingerprint.clone()).collect(),
        threshold,
    })
}

/// A multisig wallet's output descriptor, as wallet apps show it:
/// `wsh(sortedmulti(2,[…]xpub/<0;1>/*,…))#checksum`, children spelled
/// `<0;1>`, `{0,1}`, `0` or left out, checksum optional.
pub fn parse_descriptor(text: &str) -> Res<Account> {
    let (threshold, keys) = descriptor_keys(text)?;
    // in the descriptor's own order: the text and checksum it came with
    multisig(threshold, keys)
}

/// A `wsh(sortedmulti(…))` descriptor's threshold and keys, in its order.
fn descriptor_keys(text: &str) -> Res<(usize, Vec<Key>)> {
    let text: String = text.split_whitespace().collect();
    let (body, checksum) = text.split_once('#').map(|(b, c)| (b, Some(c))).unwrap_or((&text, None));
    if let Some(c) = checksum {
        if miniscript::descriptor::checksum::desc_checksum(body).map_err(err)? != c {
            return Err("damaged descriptor: its checksum doesn't match. Copy or scan it again".into());
        }
    }
    if body.starts_with("wsh(multi(") {
        return Err("only sortedmulti: Goldfish signs wsh(sortedmulti(…)) wallets".into());
    }
    let inner = body
        .strip_prefix("wsh(sortedmulti(")
        .and_then(|b| b.strip_suffix("))"))
        .ok_or("only native segwit multisig, wsh(sortedmulti(…)), for now")?;
    // `{0,1}` would split at its comma: spell it `<0;1>` first
    let inner = inner.replace("/{0,1}/*", "/<0;1>/*");
    let mut parts = inner.split(',');
    let threshold = parts.next().unwrap_or("").parse::<usize>().map_err(|_| "the descriptor's threshold isn't a number")?;
    Ok((threshold, parts.map(Key::parse).collect::<Res<Vec<_>>>()?))
}

/// Whatever the user links: a Goldfish key export, or a multisig descriptor.
pub fn parse_wallet(text: &str) -> Res<Account> {
    let t = text.trim();
    if t.starts_with("wsh(") || t.starts_with("wpkh(") || t.contains("multi(") {
        if t.starts_with("wpkh(") {
            return Err("for single-sig, scan or paste Goldfish's Connect wallet key".into());
        }
        return parse_descriptor(t);
    }
    if t.lines().filter(|l| !l.trim().is_empty()).count() > 1 {
        return Err("several keys: that's a multisig wallet, say how many signatures it needs".into());
    }
    parse_key_export(t)
}

impl Account {
    pub fn wallet(&self) -> Res<Wallet> {
        Wallet::create_from_two_path_descriptor(self.descriptor.clone())
            .network(self.network)
            .create_wallet_no_persist()
            .map_err(err)
    }

    /// The wallet with what `saved` knew (transactions, addresses handed
    /// out, the last block synced), so a sync only looks at what's new. A
    /// changeset for other descriptors or another network is ignored.
    pub fn wallet_from(&self, saved: Option<bdk_wallet::ChangeSet>) -> Res<Wallet> {
        let fresh = self.wallet()?;
        let same = |w: &Wallet| {
            [KeychainKind::External, KeychainKind::Internal]
                .iter()
                .all(|k| w.public_descriptor(*k) == fresh.public_descriptor(*k))
                && w.network() == fresh.network()
        };
        match saved.map(|cs| Wallet::load().load_wallet_no_persist(cs)) {
            Some(Ok(Some(w))) if same(&w) => Ok(w),
            _ => Ok(fresh),
        }
    }

    pub fn is_multisig(&self) -> bool {
        self.descriptor.starts_with("wsh(")
    }

    /// Single-sig: its key's derivation path ("m/84h/0h/0h") and the key
    /// the way Goldfish's Connect wallet shows it (`[fingerprint/84h/0h/0h]zpub…`,
    /// vpub on testnet), whatever spelling it was linked with.
    pub fn single_key(&self) -> Option<(String, String)> {
        let key = Key::parse(self.descriptor.strip_prefix("wpkh(")?.split(')').next()?).ok()?;
        let mut raw = key.xpub.encode();
        raw[..4].copy_from_slice(if key.mainnet { &ZPUB } else { &VPUB });
        Some((format!("m/{}", key.path), format!("[{}/{}]{}", key.fingerprint, key.path, base58::encode_check(&raw))))
    }

    /// "2 of 3 multisig", the way Goldfish says it.
    pub fn kind(&self) -> String {
        if self.is_multisig() {
            format!("{} of {} multisig", self.threshold, self.fingerprints.len())
        } else {
            "single-sig".into()
        }
    }
}

// ------------------------------------------------------------ backup

/// One cosigner's key, as a backup lists it.
#[derive(Serialize, Clone, Debug, PartialEq)]
pub struct Cosigner {
    pub fingerprint: String,
    /// `m/48h/1h/0h/2h`
    pub path: String,
    /// xpub (mainnet) or tpub (test networks) spelling
    pub xpub: String,
}

/// What a multisig wallet's backup holds, beside the seeds: everything a
/// wallet app needs to find the coins again, and nothing that spends them.
#[derive(Serialize, Clone, Debug)]
pub struct BackupSheet {
    pub threshold: usize,
    pub cosigners: Vec<Cosigner>,
    /// "Mainnet" or "Signet"
    pub network: String,
    pub descriptor: String,
    pub first_address: String,
    /// the day the sheet was made, `YYYY-MM-DD`
    pub date: String,
}

/// The backup of a multisig `account`, made on `date`.
pub fn backup_sheet(account: &Account, date: &str) -> Res<BackupSheet> {
    if !account.is_multisig() {
        return Err("one signer's seed is its own backup: there's nothing else to save".into());
    }
    let body = account.descriptor.split('#').next().unwrap_or_default();
    let inner = body.strip_prefix("wsh(sortedmulti(").and_then(|b| b.strip_suffix("))")).ok_or("not a sortedmulti descriptor")?;
    let cosigners = inner
        .split(',')
        .skip(1)
        .map(|k| {
            let k = Key::parse(k)?;
            Ok(Cosigner { fingerprint: k.fingerprint, path: format!("m/{}", k.path), xpub: k.xpub.to_string() })
        })
        .collect::<Res<Vec<_>>>()?;
    let first_address = account.wallet()?.peek_address(KeychainKind::External, 0).address.to_string();
    Ok(BackupSheet {
        threshold: account.threshold,
        cosigners,
        network: if account.network == Network::Bitcoin { "Mainnet" } else { "Signet" }.into(),
        descriptor: account.descriptor.clone(),
        first_address,
        date: date.to_string(),
    })
}

fn escape(s: &str) -> String {
    s.replace('&', "&amp;").replace('<', "&lt;").replace('>', "&gt;").replace('"', "&quot;")
}

impl BackupSheet {
    /// The descriptor file: one line, with its checksum, the way wallet apps
    /// import it.
    pub fn text(&self) -> String {
        format!("{}\n", self.descriptor)
    }

    /// A page to print: self-contained, no requests. It looks like Goldfish's
    /// printable cards (`cards/index.html`): the same ink, greys, alert,
    /// boxed strips, numbered steps and storing tips, in mm for print.
    pub fn html(&self) -> String {
        let (m, n) = (self.threshold, self.cosigners.len());
        // keys in groups of four, easier to copy by hand; spans add no spaces when copied
        let grouped = |s: &str| -> String {
            s.as_bytes().chunks(4).map(|c| format!("<i>{}</i>", escape(std::str::from_utf8(c).unwrap_or_default()))).collect()
        };
        let signers: String = self
            .cosigners
            .iter()
            .enumerate()
            .map(|(i, c)| {
                format!(
                    r#"<div class="signer"><span class="no">{no}</span>
  <div><span class="cap">Fingerprint</span><span class="mono fp">{fp}</span></div>
  <div><span class="cap">Path</span><span class="mono">{path}</span></div>
  <div><span class="cap">Note</span><span class="line"></span></div>
</div>
"#,
                    no = i + 1,
                    fp = grouped(&c.fingerprint),
                    path = escape(&c.path),
                )
            })
            .collect();
        // the descriptor to scan back in: each part of the `bytes` UR Dove
        // animates, as a code of its own. One code with the whole descriptor
        // is too dense for Goldfish's 240x180 camera view.
        let mut encoder = text_encoder(&self.descriptor).ok();
        let parts = encoder.as_ref().map_or(0, |e| e.fragment_count());
        let codes: String = (1..=parts)
            .filter_map(|i| {
                let part = encoder.as_mut()?.next_part().ok()?;
                qr_svg(&part).ok().map(|s| format!("<figure>{s}<figcaption>{i} of {parts}</figcaption></figure>"))
            })
            .collect();
        let codes = if codes.is_empty() {
            String::new()
        } else {
            format!("\n  <div><span class=\"cap\">Scan each code, in any order, with Dove or Goldfish</span><div class=\"codes\">{codes}</div></div>")
        };
        let fewer = if m < n { format!(" With only {m} of the {n} seeds, you need this sheet too.") } else { String::new() };
        format!(
            r##"<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>Multisig wallet backup ({m} of {n})</title>
<style>
  /* The look of Goldfish's printable cards (cards/index.html): ink for what
     matters, --grey for text and labels, --line for rules and boxes. */
  :root {{
    --ink: #14222B; --grey: #7a766e; --line: #d2cdc4;
    --bg: #FFFFFF; --raised: #EDF2F4; --rule: #D9E2E6; --muted: #5A6B75;
    --sans: Inter, "Helvetica Neue", Arial, ui-sans-serif, system-ui, sans-serif;
    --mono: ui-monospace, "SF Mono", Menlo, Consolas, "DejaVu Sans Mono", monospace;
    --pw: 210mm; --ph: 279.4mm; /* A4's width and Letter's height: fits either paper */
  }}
  * {{ box-sizing: border-box; }}
  body {{ margin: 0; background: var(--raised); color: var(--ink); font: 15px/1.5 var(--sans); -webkit-font-smoothing: antialiased; }}
  .bar {{ max-width: var(--pw); margin: 0 auto; padding: 32px 0 24px; display: flex; flex-wrap: wrap; gap: 12px 24px; align-items: center; justify-content: space-between; }}
  .bar p {{ margin: 0; color: var(--muted); }}
  .print {{ display: inline-flex; align-items: center; gap: 10px; height: 50px; padding: 0 24px; border: 0; border-radius: 12px;
           background: var(--ink); color: #fff; font: inherit; font-size: 16px; font-weight: 600; cursor: pointer; }}
  .print svg {{ width: 18px; height: 18px; }}
  .sheet {{ background: #fff; width: var(--pw); min-height: var(--ph); margin: 0 auto 72px; padding: 12mm 14mm;
           box-shadow: 0 2px 16px rgb(20 34 43 / .14); display: flex; flex-direction: column; gap: 3.5mm; }}
  @media (max-width: 860px) {{ .sheet {{ zoom: .5; }} .bar {{ padding: 24px 16px; }} }}
  @media print {{
    /* margins on the paper, so a long sheet that runs onto page 2 has them too */
    @page {{ margin: 12mm 0; size: 210mm 279.4mm; }}
    body {{ background: #fff; }}
    .bar {{ display: none; }}
    .sheet {{ box-shadow: none; margin: 0; zoom: 1; padding: 0 14mm; min-height: calc(var(--ph) - 24mm); }}
    * {{ -webkit-print-color-adjust: exact; print-color-adjust: exact; }}
  }}

  .cap {{ font-size: 2.6mm; letter-spacing: .14em; text-transform: uppercase; color: var(--grey); }}
  .mono {{ font-family: var(--mono); font-size: 3mm; color: var(--ink); word-break: break-all; }}
  .mono i {{ font-style: normal; margin-right: .9mm; }}
  .alert {{ display: flex; align-items: center; gap: 3mm; padding-bottom: 3.5mm; border-bottom: .3mm solid var(--ink);
           font-size: 3.6mm; font-weight: 600; }}
  .alert::before {{ content: "!"; flex: none; width: 5.6mm; height: 5.6mm; border-radius: 50%; background: var(--ink); color: #fff;
                   display: flex; align-items: center; justify-content: center; font-size: 3.4mm; font-weight: 700; }}
  .alert span {{ font-weight: 400; color: var(--grey); }}
  h1 {{ margin: 0; font-size: 7mm; font-weight: 700; letter-spacing: -0.01em; line-height: 1.1; }}
  .sec {{ color: var(--ink); font-weight: 600; margin: 0 0 -2mm; }}

  /* boxed strips with hairline dividers, as on the cards */
  .strip {{ display: grid; grid-template-columns: repeat(4, auto); border: .3mm solid var(--line); border-radius: 2mm; }}
  .strip > div {{ padding: 2.6mm 4mm 3mm; display: flex; flex-direction: column; gap: 1.2mm; font-size: 3.2mm; min-width: 0; }}
  .strip > div + div {{ border-left: .2mm solid var(--line); }}
  .strip .wide {{ grid-column: 1 / -1; border-left: 0; border-top: .2mm solid var(--line); }}
  .line {{ display: block; height: 5mm; border-bottom: .2mm solid var(--line); }}

  /* one row per signer: their public keys are in the descriptor, in full */
  .signers {{ display: flex; flex-direction: column; gap: 2mm; }}
  .signer {{ display: grid; grid-template-columns: 9mm 32mm 38mm 1fr; border: .3mm solid var(--line); border-radius: 2mm; break-inside: avoid; }}
  .signer > div {{ padding: 2mm 3.5mm 2.2mm; display: flex; flex-direction: column; gap: 1mm; border-left: .2mm solid var(--line); min-width: 0; }}
  .signer .no {{ display: flex; align-items: center; justify-content: center; font-size: 3.2mm; font-weight: 600; }}
  .signer .fp {{ font-size: 3.6mm; font-weight: 600; }}

  .desc {{ border: .3mm solid var(--line); border-radius: 2mm; }}
  .desc > div {{ padding: 3mm 4mm; display: flex; flex-direction: column; gap: 1.2mm; min-width: 0; }}
  .desc > div + div {{ border-top: .2mm solid var(--line); }}
  .desc > div {{ break-inside: avoid; }}   /* the text, and all the codes, each on one page */
  .codes {{ display: flex; flex-wrap: wrap; gap: 3mm 6mm; }}
  .codes figure {{ margin: 0; text-align: center; font-size: 2.8mm; color: var(--grey); break-inside: avoid; }}
  .codes svg {{ width: 52mm; height: auto; display: block; }}
  /* the descriptor on a page of its own: text, first address and every code */
  .keep {{ display: flex; flex-direction: column; gap: 1.5mm; break-before: page; }}
  .keep .sec {{ margin: 0; break-after: avoid; }}
  .desc .mono {{ font-size: 2.7mm; line-height: 1.45; }}

  .steps {{ display: grid; grid-template-columns: repeat(3, 1fr); gap: 6mm; margin: 0; padding: 0; list-style: none;
           counter-reset: step; font-size: 2.9mm; line-height: 1.45; color: var(--grey); break-inside: avoid; }}
  .steps li {{ counter-increment: step; display: grid; grid-template-columns: 6mm 1fr; grid-template-rows: min-content 1fr; column-gap: 2mm; }}
  .steps li::before {{ content: counter(step); grid-row: 1 / 3; width: 5.4mm; height: 5.4mm; border-radius: 50%;
                      border: .25mm solid var(--ink); color: var(--ink); font-size: 2.8mm; font-weight: 600;
                      display: flex; align-items: center; justify-content: center; }}
  .steps strong, .store strong {{ color: var(--ink); font-weight: 600; font-size: 3.1mm; }}
  .store {{ padding-top: 3mm; border-top: .2mm solid var(--line); display: grid; grid-template-columns: repeat(3, 1fr);
           gap: 2.5mm 6mm; font-size: 2.6mm; line-height: 1.4; color: var(--grey); break-inside: avoid; }}
  .store > .cap {{ grid-column: 1 / -1; color: var(--ink); font-weight: 600; }}
  .store > div {{ display: grid; grid-template-columns: 6mm 1fr; grid-template-rows: min-content 1fr; column-gap: 2.5mm; }}
  .store svg {{ width: 6mm; height: 6mm; grid-row: 1 / 3; fill: none; stroke: var(--ink); stroke-width: 1.6; stroke-linecap: round; stroke-linejoin: round; }}
  .store strong {{ font-size: 2.85mm; }}
</style></head><body>
<div class="bar"><p>Print it, then keep a copy with each seed backup.</p>
<button class="print" onclick="print()"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M6 9V3h12v6"/><rect x="3" y="9" width="18" height="8" rx="2"/><path d="M6 14h12v7H6z"/></svg>Print</button></div>
<main class="sheet">
<div class="alert">This sheet can't spend your bitcoin, but it shows all of it. <span>No seed or private key is on it. Keep it private.</span></div>
<h1>Multisig wallet backup</h1>
<div class="strip">
  <div><span class="cap">Type</span><span>{m} of {n}, <span class="mono">wsh(sortedmulti)</span></span></div>
  <div><span class="cap">Network</span><span>{network}</span></div>
  <div><span class="cap">Made</span><span>{date}</span></div>
  <div><span class="cap">Label</span><span class="line"></span></div>
</div>
<span class="cap sec">Signers</span>
<div class="signers">
{signers}</div>
<ol class="steps">
  <li><strong>Add the wallet</strong><span>In Dove, scan the codes on page 2, in any order. In another wallet app, open the descriptor file or type it in.</span></li>
  <li><strong>Check before funding</strong><span>The first address, and each seed's fingerprint with its passphrase if it has one, must match this sheet.</span></li>
  <li><strong>Sign with any {m}</strong><span>Any {m} of the {n} seeds sign, with their passphrases if any.{fewer}</span></li>
</ol>
<div class="store">
  <span class="cap">Storing it</span>
  <div><svg viewBox="0 0 24 24" aria-hidden="true"><path d="M7 20s-4.5-4.6-4.5-8.3a4.5 4.5 0 0 1 9 0C11.5 15.4 7 20 7 20z"/><circle cx="7" cy="11.7" r="1.5"/><path d="M17 15s-4.5-4.6-4.5-8.3a4.5 4.5 0 0 1 9 0C21.5 10.4 17 15 17 15z"/><circle cx="17" cy="6.7" r="1.5"/></svg><strong>One with each seed</strong><span>Then any {m} of the places, and any passphrases, hold all you need.</span></div>
  <div><svg viewBox="0 0 24 24" aria-hidden="true"><path d="M3 12s3.5-6 9-6 9 6 9 6-3.5 6-9 6-9-6-9-6z"/><circle cx="12" cy="12" r="2.5"/><path d="M4 20 20 4"/></svg><strong>Private, not secret</strong><span>It can't move coins, but it shows your balance and every payment.</span></div>
  <div><svg viewBox="0 0 24 24" aria-hidden="true"><circle cx="9" cy="8" r="3.2"/><path d="M3 20a6 6 0 0 1 12 0"/><circle cx="17" cy="9.5" r="2.5"/><path d="M15.5 14.4A5 5 0 0 1 21 19"/></svg><strong>Plan for heirs</strong><span>Someone you trust should know this sheet and the seeds exist, and where.</span></div>
</div>
<div class="keep"><span class="cap sec">Descriptor, {m} of {n}, {network}</span>
<div class="desc">
  <div><span class="mono">{descriptor}</span>
  <span class="cap" style="margin-top:2mm">First address</span><span class="mono">{address}</span></div>{codes}
</div></div>
</main>
</body></html>
"##,
            network = self.network,
            date = escape(&self.date),
            address = grouped(&self.first_address),
            descriptor = escape(&self.descriptor),
        )
    }
}

// ------------------------------------------------------------ chain

/// Where the wallet syncs, and broadcasts on regtest or when you choose to
/// (else they go to peers over Tor, see [`p2p`]): an Esplora API (`https://…`), an
/// Electrum server (`ssl://host:port`, `tcp://host:port`), your own Bitcoin
/// Core over its RPC (`bitcoind://`, see [`node`]), or Bitcoin's
/// peer-to-peer network with compact block filters (`p2p://`, or
/// `p2p://host:port` for your own node), optionally through a proxy. Proxy
/// `tor` is the built-in Tor ([`tor`]): for `p2p://` and `bitcoind://` it's
/// how other peers are reached. `bitcoind://` always reaches the node
/// directly; `p2p://`, Electrum and Esplora do when it's at a local address
/// ([`local_host`]), as a Tor exit can't reach that. Empty `url` is Private, the default:
/// the peer-to-peer network through the built-in Tor, so no server learns
/// the wallet's addresses. A public server is used only when picked by hand
/// ([`PUBLIC`]), never as a fallback.
#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq)]
pub struct ServerConfig {
    pub url: String,
    pub proxy: String,
    /// Blocks fetched from other peers (`bitcoind://` pruned, `p2p://`) come
    /// with [`node::DECOYS`] random ones each, so a peer can't tell which
    /// are the wallet's, at three times the download. Off unless turned on.
    #[serde(default)]
    pub decoys: bool,
    /// And one at a time, with random waits, so peers watching together
    /// can't link them by when they come. Only through Tor or a proxy:
    /// directly, the IP address links them anyway.
    #[serde(default)]
    pub waits: bool,
    /// The server is on a custom signet, like Mutinynet: set when it's
    /// saved ([`Backend::custom_signet`]). Its peers aren't signet's, so
    /// Broadcast goes to the server.
    #[serde(default)]
    pub custom_signet: bool,
    /// With a server you entered, Broadcast goes to peers over Tor instead
    /// of through it (see `to_peers` in main.rs). Off unless turned on.
    #[serde(default)]
    pub peers: bool,
}


pub enum Backend {
    Esplora(esplora_client::BlockingClient),
    Electrum(BdkElectrumClient<electrum_client::Client>),
    P2p(p2p::P2p),
    /// your own Bitcoin Core, pruned or not
    Node(node::Node),
}

const TIMEOUT_S: u64 = 30;

/// Public Electrum servers. Not Esplora on mempool.space: its `/blocks`,
/// which the Esplora full scan asks for, hangs in minreq (curl gets it in
/// under a second; cause not found yet).
pub fn default_server(network: Network) -> &'static str {
    match network {
        Network::Bitcoin => "ssl://electrum.blockstream.info:50002",
        _ => "ssl://mempool.space:60602",
    }
}

/// The public server's host alone, for Settings to name it.
pub fn default_host(network: Network) -> &'static str {
    let url = default_server(network);
    let host = url.split_once("://").map_or(url, |(_, h)| h);
    host.rsplit_once(':').map_or(host, |(h, _)| h)
}

/// A self-signed certificate is normal on your own node: on .onion, local
/// and private addresses Electrum's TLS is not checked against a domain.
fn own_host(host: &str) -> bool {
    host.trim_start_matches('[').trim_end_matches(']').ends_with(".onion") || local_host(host)
}

/// A host on your own network, going by its address alone: a private,
/// loopback or link-local IP, a shared-space one (100.64.0.0/10, as
/// Tailscale gives out), a `.local` name or `localhost`. Dove reaches it
/// directly even with Tor on, since a Tor exit can't. Other names (`.lan`,
/// a bare name) aren't known to be local, so they go the way Tor says.
pub(crate) fn local_host(host: &str) -> bool {
    let host = host.trim_start_matches('[').trim_end_matches(']').to_ascii_lowercase();
    host.ends_with(".local")
        || host == "localhost"
        || match host.parse::<std::net::IpAddr>() {
            Ok(std::net::IpAddr::V4(ip)) => {
                let [a, b, ..] = ip.octets();
                ip.is_private() || ip.is_loopback() || ip.is_link_local() || (a == 100 && b & 0xc0 == 64)
            }
            Ok(std::net::IpAddr::V6(ip)) => {
                let s = ip.segments()[0];
                ip.is_loopback() || (s & 0xfe00) == 0xfc00 || (s & 0xffc0) == 0xfe80
            }
            Err(_) => false,
        }
}

/// The `url` that picks a public Electrum server for the key's network
/// ([`default_server`]), which learns the wallet's addresses.
pub const PUBLIC: &str = "public";

impl ServerConfig {
    /// The server and proxy this setting connects to: see [`ServerConfig`].
    pub fn resolve(&self, network: Network) -> (&str, &str) {
        match self.url.trim() {
            "" => ("p2p://", "tor"),
            PUBLIC => (default_server(network), self.proxy.trim()),
            url => (url, self.proxy.trim()),
        }
    }

    /// Whether this is a server you entered: neither Private nor Public.
    pub fn entered(&self) -> bool {
        !matches!(self.url.trim(), "" | PUBLIC | "p2p://")
    }

    /// Whether Tor is on: the built-in Tor reaches peers and servers.
    pub fn tor(&self) -> bool {
        self.url.trim().is_empty() || self.proxy.trim() == "tor"
    }

    pub fn connect(&self, network: Network) -> Res<Backend> {
        let (url, proxy) = self.resolve(network);
        let decoys = if self.decoys { node::DECOYS } else { 0 };
        // bitcoind:// always reaches the node directly; other peers (for
        // pruned blocks, or filters without an index) through the proxy, or
        // the built-in Tor, started only once one is needed
        if url.starts_with("bitcoind://") {
            let mut n = node::Node::connect(url, proxy, network)?;
            (n.decoys, n.pace) = (decoys, self.waits);
            return Ok(Backend::Node(n));
        }
        // your own Electrum or Esplora at a local address: a Tor exit can't
        // reach it. (A p2p:// node at one is dialed directly by the p2p
        // client, which still reaches other peers over Tor.)
        let local = ["ssl://", "tcp://", "https://", "http://"]
            .iter()
            .find_map(|p| url.strip_prefix(p))
            .map(|rest| rest.split('/').next().unwrap_or(""))
            .map(|a| a.rsplit_once(':').filter(|(_, p)| p.chars().all(|c| c.is_ascii_digit())).map_or(a, |(h, _)| h))
            .is_some_and(local_host);
        if proxy == "tor" && !local && (url.starts_with("https://") || url.starts_with("http://")) {
            return Err("Esplora can't go through Dove's Tor. Use an Electrum server (ssl://…) or p2p:// with Tor, or turn Tor off and use an HTTP proxy.".into());
        }
        let builtin_tor;
        let proxy = match proxy {
            "tor" if local => "",
            "tor" => {
                builtin_tor = format!("socks5://{}", tor::proxy()?);
                builtin_tor.as_str()
            }
            p => p,
        };
        if url == "p2p" || url.starts_with("p2p://") {
            let mut p = p2p::P2p::new(network, url.trim_start_matches("p2p").trim_start_matches("://"), proxy)?;
            (p.decoys, p.pace) = (decoys, self.waits);
            return Ok(Backend::P2p(p));
        }
        if let Some(rest) = url.strip_prefix("ssl://").or_else(|| url.strip_prefix("tcp://")) {
            let host = rest.rsplit_once(':').map(|(h, _)| h).ok_or("an Electrum server needs a port, like ssl://host:50002")?;
            let mut config = electrum_client::ConfigBuilder::new()
                .timeout(Some(std::time::Duration::from_secs(TIMEOUT_S)))
                .validate_domain(!own_host(host));
            if !proxy.is_empty() {
                if proxy.contains("://") && !proxy.starts_with("socks5://") && !proxy.starts_with("socks5h://") {
                    return Err("an Electrum server takes a SOCKS5 proxy, like socks5://127.0.0.1:9050 (Tor)".into());
                }
                // the client only strips "socks5://"; Tor resolves names either way
                config = config.socks5(Some(electrum_client::Socks5Config::new(proxy.replacen("socks5h://", "", 1))));
            }
            let client = electrum_client::Client::from_config(url, config.build()).map_err(err)?;
            return Ok(Backend::Electrum(BdkElectrumClient::new(client)));
        }
        if !(url.starts_with("https://") || url.starts_with("http://")) {
            return Err("server: use https://… for Esplora, ssl://host:port or tcp://host:port for Electrum, bitcoind://host:port for your own Bitcoin Core, or p2p:// for the peer-to-peer network".into());
        }
        let mut builder = esplora_client::Builder::new(url).timeout(TIMEOUT_S);
        if !proxy.is_empty() {
            if proxy.starts_with("socks") {
                return Err("Esplora takes an HTTP proxy. For Tor, set HTTPTunnelPort 9080 in torrc and use http://127.0.0.1:9080, or use an Electrum server with socks5://127.0.0.1:9050".into());
            }
            builder = builder.proxy(proxy);
        }
        Ok(Backend::Esplora(builder.build_blocking()))
    }
}

/// Suggested fee rates in sat/vB: next block, about an hour, about a day.
#[derive(Serialize, Clone, Debug)]
pub struct FeeRates {
    pub fast: f64,
    pub normal: f64,
    pub slow: f64,
}

impl Backend {
    /// Full scan. The request is built from the wallet beforehand, so a
    /// caller can drop its lock over the network part.
    pub fn full_scan(&self, request: FullScanRequest<KeychainKind>) -> Res<FullScanResponse<KeychainKind>> {
        match self {
            Backend::Esplora(c) => c.full_scan(request, 20, 4).map_err(err),
            Backend::Electrum(c) => c.full_scan(request, 20, 10, true).map_err(err),
            Backend::P2p(_) => Err("p2p syncs through p2p::P2p::sync".into()),
            Backend::Node(_) => Err("a node syncs with Node::sync, not a full scan".into()),
        }
    }

    /// Through the server instead of over Tor: for your own server, or when
    /// Tor or the peers can't be reached and you choose to.
    pub fn broadcast(&self, tx: &Transaction) -> Res<Txid> {
        match self {
            Backend::Esplora(c) => c.broadcast(tx).map_err(err)?,
            Backend::Electrum(c) => {
                c.transaction_broadcast(tx).map_err(err)?;
            }
            Backend::P2p(p) => return p.broadcast(tx),
            Backend::Node(n) => return n.broadcast(tx),
        }
        Ok(tx.compute_txid())
    }

    /// The server's chain, from its genesis block, has to be the wallet's:
    /// a mainnet server shows a test wallet empty, and the other way round.
    pub fn check_network(&self, network: Network) -> Res<()> {
        let genesis = match self {
            // peers on another network fail the handshake
            Backend::P2p(_) => return Ok(()),
            Backend::Node(n) => n.genesis()?,
            Backend::Esplora(c) => c.get_block_hash(0).map_err(err)?,
            Backend::Electrum(c) => c.inner.block_header(0).map_err(err)?.block_hash(),
        };
        network_mismatch(genesis, network).map_or(Ok(()), Err)
    }

    /// Whether the server is on a custom signet, like Mutinynet: same
    /// genesis block as signet, but another block 1, and other peers.
    pub fn custom_signet(&self) -> Res<bool> {
        let (genesis, one) = match self {
            // peers on another network fail the handshake; a node on a
            // custom signet isn't supported (node.rs: its magic isn't known)
            Backend::P2p(_) | Backend::Node(_) => return Ok(false),
            Backend::Esplora(c) => (c.get_block_hash(0).map_err(err)?, c.get_block_hash(1).map_err(err)?),
            Backend::Electrum(c) => (c.inner.block_header(0).map_err(err)?.block_hash(), c.inner.block_header(1).map_err(err)?.block_hash()),
        };
        Ok(is_custom_signet(genesis, one))
    }

    pub fn fee_rates(&self) -> Res<FeeRates> {
        match self {
            Backend::P2p(p) => return p.fee_rates(),
            Backend::Node(n) => return n.fee_rates(),
            _ => {}
        }
        let at = |target: u16| -> Res<f64> {
            match self {
                Backend::Esplora(c) => {
                    // Fetched by hand: mempool.space answers this one with
                    // 203, which the client's get_fee_estimates rejects.
                    let resp = c.get_request("/fee-estimates").map_err(err)?.send().map_err(err)?;
                    if !(200..300).contains(&resp.status_code) {
                        return Err(format!("fee estimates: HTTP {}", resp.status_code));
                    }
                    let map: std::collections::HashMap<String, f64> = serde_json::from_slice(resp.as_bytes()).map_err(err)?;
                    let map = map.into_iter().filter_map(|(k, v)| Some((k.parse::<u16>().ok()?, v)));
                    // the estimate for the nearest target at or above `target`
                    let mut targets: Vec<_> = map.into_iter().collect();
                    targets.sort_by_key(|(t, _)| *t);
                    targets.iter().find(|(t, _)| *t >= target).or(targets.last()).map(|(_, r)| *r).ok_or("no fee estimates".into())
                }
                Backend::P2p(_) | Backend::Node(_) => unreachable!(),
                Backend::Electrum(c) => {
                    // BTC/kvB; -1 when the server has no estimate
                    let btc_kvb = c.inner.estimate_fee(target as usize, None).map_err(err)?;
                    if btc_kvb <= 0.0 { Err("no fee estimates".into()) } else { Ok(btc_kvb * 1e5) }
                }
            }
        };
        let round = |r: f64| (r * 10.0).ceil() / 10.0;
        let (fast, normal, slow) = (at(1)?, at(6)?, at(144)?);
        Ok(FeeRates { fast: round(fast), normal: round(normal.min(fast)), slow: round(slow.min(normal)) })
    }
}

/// Signet's block 1: a chain with signet's genesis and another block 1 is a custom signet.
const SIGNET_BLOCK_1: &str = "00000086d6b2636cb2a392d45edc4ec544a10024d30141c9adf4bfd9de533b53";

fn is_custom_signet(genesis: BlockHash, one: BlockHash) -> bool {
    use bdk_wallet::bitcoin::constants::genesis_block;
    genesis == genesis_block(Network::Signet).block_hash() && one.to_string() != SIGNET_BLOCK_1
}

/// Test networks all count as one: a test key doesn't say which.
fn network_mismatch(genesis: BlockHash, network: Network) -> Option<String> {
    use bdk_wallet::bitcoin::constants::genesis_block;
    let server = [Network::Bitcoin, Network::Testnet, Network::Testnet4, Network::Signet, Network::Regtest]
        .into_iter()
        .find(|n| genesis_block(*n).block_hash() == genesis);
    let name = |n: Network| if n == Network::Bitcoin { "mainnet".to_string() } else { n.to_string() };
    match server {
        Some(s) if (s == Network::Bitcoin) == (network == Network::Bitcoin) => None,
        Some(s) => Some(format!("This server is on {}, but this wallet is on {}.", name(s), name(network))),
        None if network == Network::Bitcoin => Some("This server isn't on mainnet.".into()),
        None => None, // a custom signet
    }
}

#[derive(Serialize, Clone)]
pub struct TxRow {
    pub txid: String,
    /// its own label, else the label of the address of ours it paid
    pub label: Option<String>,
    /// that address, when the label is its: clearing the label clears it there
    pub label_from: Option<String>,
    pub net_sat: i64,
    pub confirmed: bool,
    /// sat/vB it pays, when the wallet knows all its inputs
    pub fee_rate: Option<f64>,
    /// unconfirmed and sent from this wallet: its fee can be raised (RBF)
    pub can_bump: bool,
    /// unix seconds: when its block was mined, or when it was first seen
    pub time: Option<u64>,
}

#[derive(Serialize, Clone)]
pub struct Overview {
    pub network: String,
    pub kind: String,
    pub multisig: bool,
    pub threshold: usize,
    pub fingerprints: Vec<String>,
    pub confirmed_sat: u64,
    pub pending_sat: u64,
    /// unspent, on addresses whose key a spend already showed (quantum check)
    pub exposed_sat: u64,
    /// how many addresses that is on
    pub exposed_addresses: usize,
    pub txs: Vec<TxRow>,
}

pub fn overview(account: &Account, wallet: &Wallet, labels: &Labels) -> Overview {
    let b = wallet.balance();
    let mut txs: Vec<TxRow> = wallet
        .transactions()
        .map(|t| {
            let (sent, received) = wallet.sent_and_received(&t.tx_node.tx);
            let confirmed = t.chain_position.is_confirmed();
            let time = match &t.chain_position {
                bdk_wallet::chain::ChainPosition::Confirmed { anchor, .. } => Some(anchor.confirmation_time),
                bdk_wallet::chain::ChainPosition::Unconfirmed { first_seen, last_seen } => first_seen.or(*last_seen),
            };
            let (label, label_from) = tx_label(wallet, labels, &t.tx_node.tx);
            TxRow {
                txid: t.tx_node.txid.to_string(),
                label,
                label_from,
                net_sat: received.to_sat() as i64 - sent.to_sat() as i64,
                confirmed,
                fee_rate: wallet.calculate_fee_rate(&t.tx_node.tx).ok().map(sat_per_vb),
                can_bump: !confirmed && sent.to_sat() > 0 && t.tx_node.tx.is_explicitly_rbf(),
                time,
            }
        })
        .collect();
    // pending first, then newest first
    txs.sort_by_key(|t| (t.confirmed, std::cmp::Reverse(t.time.unwrap_or(u64::MAX))));
    let shown = key_shown(wallet);
    let exposed: Vec<_> = wallet.list_unspent().filter(|u| shown.contains(&u.txout.script_pubkey)).collect();
    Overview {
        network: account.network.to_string(),
        kind: account.kind(),
        multisig: account.is_multisig(),
        threshold: account.threshold,
        fingerprints: account.fingerprints.clone(),
        confirmed_sat: b.confirmed.to_sat(),
        pending_sat: (b.trusted_pending + b.untrusted_pending).to_sat(),
        exposed_sat: exposed.iter().map(|u| u.txout.value.to_sat()).sum(),
        exposed_addresses: exposed.iter().map(|u| &u.txout.script_pubkey).collect::<std::collections::HashSet<_>>().len(),
        txs,
    }
}

/// One side of a transaction: where the bitcoin came from or went.
#[derive(Serialize, Clone, Debug)]
pub struct TxPart {
    /// its address, or the script in hex when it has none
    pub address: String,
    /// unknown for an input whose previous transaction the wallet doesn't have
    pub sat: Option<u64>,
    /// this wallet's address
    pub mine: bool,
    /// this wallet's change address
    pub change: bool,
}

/// What the Activity list leaves out of a transaction: its fee, size, block
/// and where its bitcoin came from and went.
#[derive(Serialize, Clone, Debug)]
pub struct TxDetails {
    /// when the wallet knows all its inputs
    pub fee_sat: Option<u64>,
    /// sat/vB, as the Activity row has it
    pub fee_rate: Option<f64>,
    pub vsize: u64,
    /// a block reward: its input is newly mined coins, not another wallet's
    pub coinbase: bool,
    pub height: Option<u32>,
    pub confirmations: u32,
    pub inputs: Vec<TxPart>,
    pub outputs: Vec<TxPart>,
}

pub fn tx_details(wallet: &Wallet, txid: &str) -> Res<TxDetails> {
    let txid: Txid = txid.parse().map_err(|_| "not a transaction id")?;
    let t = wallet.get_tx(txid).ok_or("not a transaction of this wallet")?;
    let tx = &t.tx_node.tx;
    let part = |txout: Option<&TxOut>, script: &ScriptBuf| {
        let ours = wallet.derivation_of_spk(script.clone());
        TxPart {
            address: Address::from_script(script, wallet.network())
                .map(|a| a.to_string())
                .unwrap_or_else(|_| script.to_hex_string()),
            sat: txout.map(|o| o.value.to_sat()),
            mine: ours.is_some(),
            change: matches!(ours, Some((KeychainKind::Internal, _))),
        }
    };
    let inputs = tx
        .input
        .iter()
        .map(|i| match wallet.tx_graph().get_txout(i.previous_output) {
            Some(o) => part(Some(o), &o.script_pubkey),
            // the previous transaction isn't ours: say where it came from, without an address
            None => TxPart { address: i.previous_output.to_string(), sat: None, mine: false, change: false },
        })
        .collect();
    let outputs = tx.output.iter().map(|o| part(Some(o), &o.script_pubkey)).collect();
    let height = match &t.chain_position {
        bdk_wallet::chain::ChainPosition::Confirmed { anchor, .. } => Some(anchor.block_id.height),
        _ => None,
    };
    let tip = wallet.latest_checkpoint().height();
    Ok(TxDetails {
        // a block reward pays none (BDK says 0): no Fee row
        fee_sat: wallet.calculate_fee(tx).ok().filter(|_| !tx.is_coinbase()).map(|f| f.to_sat()),
        fee_rate: wallet.calculate_fee_rate(tx).ok().filter(|_| !tx.is_coinbase()).map(sat_per_vb),
        vsize: tx.vsize() as u64,
        coinbase: tx.is_coinbase(),
        height,
        confirmations: height.map_or(0, |h| tip.saturating_sub(h) + 1),
        inputs,
        outputs,
    })
}

// ------------------------------------------------------------ receiving

/// Unused receive addresses in a row that other wallets, and a restore from
/// the seed, keep looking through: Sparrow's default, and Dove's own scan
/// (which also covers every address it has handed out).
pub const GAP_LIMIT: u32 = 20;

/// Receive addresses handed out after the last one that got paid.
pub fn unused_in_a_row(wallet: &Wallet) -> u32 {
    let Some(last) = wallet.derivation_index(KeychainKind::External) else { return 0 };
    match wallet.spk_index().last_used_index(KeychainKind::External) {
        Some(used) => last.saturating_sub(used),
        None => last + 1,
    }
}

/// The address Receive shows: the newest one handed out while nothing has
/// paid to it, else the next one. Never an older unused one, which may
/// already have gone to someone else.
pub fn receive_address(wallet: &mut Wallet) -> bdk_wallet::AddressInfo {
    if let Some(last) = wallet.derivation_index(KeychainKind::External) {
        if !wallet.spk_index().is_used(KeychainKind::External, last) {
            return wallet.peek_address(KeychainKind::External, last);
        }
    }
    wallet.reveal_next_address(KeychainKind::External)
}

/// A fresh address for the next payer, unless GAP_LIMIT are already waiting
/// unused: past that, a restore elsewhere could miss coins sent to it.
pub fn new_receive_address(wallet: &mut Wallet) -> Res<bdk_wallet::AddressInfo> {
    if unused_in_a_row(wallet) >= GAP_LIMIT {
        return Err(format!("{GAP_LIMIT} addresses are waiting unused: use one first"));
    }
    Ok(wallet.reveal_next_address(KeychainKind::External))
}

// ------------------------------------------------------------ spending

#[derive(Serialize, Clone)]
pub struct Recipient {
    pub address: String,
    pub sat: u64,
    /// one of this wallet's own receive addresses (a send to yourself)
    pub yours: bool,
    /// paid before: one of ours that already received, or one this wallet
    /// already sent to. Paying it again links those payments together.
    pub reused: bool,
}

#[derive(Serialize, Clone)]
pub struct Review {
    pub txid: String,
    pub recipients: Vec<Recipient>,
    pub change_sat: u64,
    pub fee_sat: u64,
    pub frames: usize,
}

fn sat_per_vb(r: FeeRate) -> f64 {
    r.to_sat_per_kwu() as f64 / 250.0
}

/// sat/vB, fractions allowed (0.1 sat/vB is relayed by current nodes).
fn fee_rate(sat_per_vb: f64) -> Res<FeeRate> {
    if !(sat_per_vb.is_finite() && sat_per_vb > 0.0 && sat_per_vb < 10_000.0) {
        return Err("fee rate: give ₿/vB between 0.1 and 10,000".into());
    }
    Ok(FeeRate::from_sat_per_kwu((sat_per_vb * 250.0).round() as u64))
}

/// The same payment again at a higher fee rate, replacing the pending `txid`
/// (RBF). Goldfish signs it like any other transaction.
pub fn build_bump(wallet: &mut Wallet, txid: &str, sat_per_vb: f64, frozen: &[OutPoint]) -> Res<Psbt> {
    let txid: Txid = txid.parse().map_err(err)?;
    let rate = fee_rate(sat_per_vb)?;
    // A send made with another app may pay a kind of address Goldfish won't
    // sign for: say so here rather than after the scan.
    let network = wallet.network();
    if wallet.get_tx(txid).is_some_and(|t| {
        t.tx_node.tx.output.iter().any(|o| {
            o.value.to_sat() > 0 && Address::from_script(&o.script_pubkey, network).is_ok_and(|a| !address_in_use(&a))
        })
    }) {
        return Err(UNUSED_ADDRESS_KIND.into());
    }
    // Coins merged into one of your own addresses have no change to pay the
    // higher fee from, and nobody else to shortchange: the fee can come out
    // of that output. A payment to someone else keeps its amount.
    let lone = wallet
        .get_tx(txid)
        .filter(|t| t.tx_node.tx.output.len() == 1)
        .map(|t| t.tx_node.tx.output[0].script_pubkey.clone())
        .filter(|s| wallet.is_mine(s.clone()));
    use bdk_wallet::error::CreateTxError::CoinSelection;
    let psbt = match fee_bump(wallet, txid, rate, None, frozen)? {
        Ok(psbt) => psbt,
        // no other coins to add: the fee comes out of that output instead
        Err(CoinSelection(_)) if lone.is_some() => fee_bump(wallet, txid, rate, lone, frozen)?.map_err(|e| match e {
            CoinSelection(_) => "This one can't be sped up: what it sends can't cover a higher fee.".to_string(),
            e => spend_error(e),
        })?,
        Err(e) => return Err(not_frozen(spend_error(e), frozen)),
    };
    Ok(for_goldfish(wallet, psbt))
}

/// `txid` again at `rate`; with `drain_to`, everything goes to that one script.
fn fee_bump(
    wallet: &mut Wallet,
    txid: Txid,
    rate: FeeRate,
    drain_to: Option<ScriptBuf>,
    frozen: &[OutPoint],
) -> Res<Result<Psbt, bdk_wallet::error::CreateTxError>> {
    use bdk_wallet::error::BuildFeeBumpError::*;
    let mut builder = wallet.build_fee_bump(txid).map_err(|e| match e {
        TransactionConfirmed(_) => "It's already confirmed, so there's nothing to speed up.".to_string(),
        IrreplaceableTransaction(_) => "This one can't be sped up: it wasn't sent as replaceable.".to_string(),
        TransactionNotFound(_) => "That transaction isn't in this wallet any more. Refresh and try again.".to_string(),
        e => e.to_string(),
    })?;
    // a higher fee may add a coin, never a frozen one
    builder.fee_rate(rate).only_witness_utxo().unspendable(frozen.to_vec());
    if let Some(script) = drain_to {
        builder.set_recipients(vec![]).drain_to(script);
    }
    Ok(builder.finish())
}

/// A coin this wallet can spend.
#[derive(Serialize, Clone)]
pub struct Coin {
    /// txid:vout, what build_spend takes to pick it
    pub outpoint: String,
    pub sat: u64,
    pub address: String,
    pub confirmed: bool,
    /// came back as change from a send of ours
    pub change: bool,
    /// its own label, else its address's, else its transaction's
    pub label: Option<String>,
    /// its address was spent from before, so its key (every cosigner's, in a
    /// multisig) is on the chain: what a quantum computer would need
    pub exposed: bool,
    /// left out when Dove picks coins, and can't be ticked
    pub frozen: bool,
    /// tiny and sent by someone else: likely sent to tie your coins
    /// together once it's spent with them
    pub dust: bool,
}

/// Our scripts that a spend has put the key of on the chain. Until then a
/// P2WPKH or P2WSH output shows only a hash; spending shows the key (for
/// P2WSH the script, with every key in it). An address paid again after
/// that has its coins under a public key.
pub fn key_shown(wallet: &Wallet) -> std::collections::HashSet<ScriptBuf> {
    wallet
        .transactions()
        .flat_map(|t| t.tx_node.tx.input.iter().map(|i| i.previous_output).collect::<Vec<_>>())
        .filter_map(|prev| wallet.tx_graph().get_txout(prev).map(|o| o.script_pubkey.clone()))
        .filter(|s| wallet.is_mine(s.clone()))
        .collect()
}

/// A coin at most this big, sent by someone else to an address that has
/// received before, is taken for dust sent to track you (Sparrow's rule
/// and threshold), and frozen unless you unfreeze it: spending it with your
/// other coins would show they're one wallet's.
pub const DUST_ATTACK_SAT: u64 = 1000;

/// Unspent coins, confirmed first, biggest first.
pub fn coins(wallet: &Wallet, labels: &Labels) -> Vec<Coin> {
    let shown = key_shown(wallet);
    // every output the wallet ever got, spent or not
    let ours: std::collections::HashSet<OutPoint> = wallet.list_output().map(|o| o.outpoint).collect();
    let mut received = std::collections::HashMap::<ScriptBuf, usize>::new();
    for o in wallet.list_output() {
        *received.entry(o.txout.script_pubkey).or_default() += 1;
    }
    let mut coins: Vec<Coin> = wallet
        .list_unspent()
        .map(|u| {
            let address = Address::from_script(&u.txout.script_pubkey, wallet.network())
                .map(|a| a.to_string())
                .unwrap_or_else(|_| u.txout.script_pubkey.to_hex_string());
            let outpoint = u.outpoint.to_string();
            let label = [("output", &outpoint), ("addr", &address), ("tx", &u.outpoint.txid.to_string())]
                .iter()
                .find_map(|(kind, r)| labels.get(kind, r))
                .map(str::to_string);
            // Sparrow's rule: tiny, on an address that has received before
            // (an attacker only sees addresses already on chain), and not
            // all paid for by us
            let from_us = wallet
                .get_tx(u.outpoint.txid)
                .is_some_and(|t| t.tx_node.tx.input.iter().all(|i| ours.contains(&i.previous_output)));
            let reused = received.get(&u.txout.script_pubkey).is_some_and(|n| *n > 1);
            let dust = u.txout.value.to_sat() <= DUST_ATTACK_SAT && reused && !from_us;
            // frozen or unfrozen by hand, else dust is frozen
            let frozen = labels.spendable(&outpoint).map_or(dust, |s| !s);
            Coin {
                outpoint,
                sat: u.txout.value.to_sat(),
                address,
                confirmed: u.chain_position.is_confirmed(),
                change: u.keychain == KeychainKind::Internal,
                label,
                exposed: shown.contains(&u.txout.script_pubkey),
                frozen,
                dust,
            }
        })
        .collect();
    coins.sort_by_key(|c| (!c.confirmed, std::cmp::Reverse(c.sat)));
    coins
}

/// The labels file, with dust Dove froze by itself written as frozen, so a
/// wallet that takes the file in doesn't spend it either.
pub fn labels_file(wallet: &Wallet, labels: &Labels) -> String {
    let mut out = labels.clone();
    for c in coins(wallet, labels) {
        if c.dust && c.frozen && labels.spendable(&c.outpoint).is_none() {
            let _ = out.set_spendable(&c.outpoint, false);
        }
    }
    out.export()
}

/// The coins Dove leaves out when it picks.
pub fn frozen_coins(wallet: &Wallet, labels: &Labels) -> Vec<OutPoint> {
    coins(wallet, labels).iter().filter(|c| c.frozen).filter_map(|c| c.outpoint.parse().ok()).collect()
}

// ------------------------------------------------------------ labels

/// One BIP-329 record: a label on a transaction (`tx`, its txid), an address
/// (`addr`) or a coin (`output`, `txid:vout`). Dove writes those three; the
/// other types, and fields Dove doesn't use, come in with an import and go
/// out again with the export unchanged.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct Label {
    #[serde(rename = "type")]
    pub kind: String,
    #[serde(rename = "ref")]
    pub reference: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub label: Option<String>,
    #[serde(flatten)]
    pub other: serde_json::Map<String, serde_json::Value>,
}

/// BIP-329's record types.
const LABEL_TYPES: [&str; 6] = ["tx", "addr", "pubkey", "input", "output", "xpub"];

/// Longest label Dove writes, in characters (Sparrow's limit too).
pub const LABEL_MAX: usize = 255;

/// The wallet's labels, saved with it, in BIP-329's own records.
#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
#[serde(transparent)]
pub struct Labels(pub Vec<Label>);

impl Labels {
    pub fn is_empty(&self) -> bool {
        self.0.is_empty()
    }

    /// The label on `reference`, if it has one that isn't empty.
    pub fn get(&self, kind: &str, reference: &str) -> Option<&str> {
        self.0
            .iter()
            .find(|l| l.kind == kind && l.reference == reference)
            .and_then(|l| l.label.as_deref())
            .filter(|l| !l.is_empty())
    }

    /// Label `reference` (a `tx`, `addr` or `output`); an empty label
    /// takes it off.
    pub fn set(&mut self, kind: &str, reference: &str, label: &str) -> Res<()> {
        if !["tx", "addr", "output"].contains(&kind) {
            return Err(format!("can't label a {kind}"));
        }
        let label = label.trim();
        if label.chars().count() > LABEL_MAX {
            return Err(format!("A label can be {LABEL_MAX} characters at most."));
        }
        let at = self.0.iter().position(|l| l.kind == kind && l.reference == reference);
        match (at, label.is_empty()) {
            (Some(i), true) if self.0[i].other.is_empty() => {
                self.0.remove(i);
            }
            (Some(i), _) => self.0[i].label = Some(label.to_string()).filter(|l| !l.is_empty()),
            (None, true) => {}
            (None, false) => self.0.push(Label {
                kind: kind.into(),
                reference: reference.into(),
                label: Some(label.into()),
                other: Default::default(),
            }),
        }
        Ok(())
    }

    /// A coin's BIP-329 `spendable`: `Some(false)` frozen, `Some(true)`
    /// unfrozen by hand, `None` never set.
    pub fn spendable(&self, outpoint: &str) -> Option<bool> {
        self.0
            .iter()
            .find(|l| l.kind == "output" && l.reference == outpoint)
            .and_then(|l| l.other.get("spendable"))
            .and_then(|v| v.as_bool())
    }

    /// Freeze a coin (`txid:vout`), or unfreeze it, as BIP-329's
    /// `spendable`: Sparrow reads and writes the same.
    pub fn set_spendable(&mut self, outpoint: &str, spendable: bool) -> Res<()> {
        outpoint.parse::<OutPoint>().map_err(|_| format!("not a coin: {outpoint}"))?;
        let i = match self.0.iter().position(|l| l.kind == "output" && l.reference == outpoint) {
            Some(i) => i,
            None => {
                self.0.push(Label { kind: "output".into(), reference: outpoint.into(), label: None, other: Default::default() });
                self.0.len() - 1
            }
        };
        self.0[i].other.insert("spendable".into(), spendable.into());
        Ok(())
    }

    /// Take in a BIP-329 file (one JSON record a line), as Sparrow and other
    /// wallets export it: a record replaces this wallet's for the same
    /// thing. Nothing is taken unless every line reads; records of a type
    /// BIP-329 doesn't have, and with `descriptor`, records whose `origin`
    /// is another wallet's, are left out. How many of those that came in
    /// carry a label (Sparrow also lists every address, unlabelled).
    pub fn import(&mut self, text: &str, descriptor: Option<&str>) -> Res<usize> {
        let ours = descriptor.map(origin_keys);
        let mut got = Vec::new();
        // a byte-order mark, as some Windows editors save, isn't part of line 1
        for (n, line) in text.trim_start_matches('\u{feff}').lines().enumerate() {
            let line = line.trim();
            if line.is_empty() {
                continue;
            }
            let l: Label = serde_json::from_str(line)
                .map_err(|_| format!("Line {} isn't a BIP-329 label. Is this a labels file?", n + 1))?;
            let other_wallet = match (&ours, l.other.get("origin").and_then(|o| o.as_str())) {
                (Some(ours), Some(origin)) => origin_keys(origin) != *ours,
                // an xpub record has no origin: it's ours if the key is
                _ => l.kind == "xpub" && descriptor.is_some_and(|d| !d.contains(&l.reference)),
            };
            if LABEL_TYPES.contains(&l.kind.as_str()) && !other_wallet {
                got.push(l);
            }
        }
        let count = got.iter().filter(|l| l.label.as_deref().is_some_and(|t| !t.is_empty())).count();
        for l in got {
            match self.0.iter_mut().find(|o| o.kind == l.kind && o.reference == l.reference) {
                Some(o) => *o = l,
                None => self.0.push(l),
            }
        }
        Ok(count)
    }

    /// The BIP-329 file: one JSON record a line.
    pub fn export(&self) -> String {
        self.0.iter().map(|l| serde_json::to_string(l).unwrap() + "\n").collect()
    }
}

/// What the Activity row calls `tx`: its own label, else the label of the
/// first address of ours it pays (labelled when it was handed out), with
/// that address.
pub fn tx_label(wallet: &Wallet, labels: &Labels, tx: &Transaction) -> (Option<String>, Option<String>) {
    if let Some(l) = labels.get("tx", &tx.compute_txid().to_string()) {
        return (Some(l.to_string()), None);
    }
    tx.output
        .iter()
        .filter(|o| wallet.is_mine(o.script_pubkey.clone()))
        .filter_map(|o| Address::from_script(&o.script_pubkey, wallet.network()).ok())
        .find_map(|a| labels.get("addr", &a.to_string()).map(|l| (Some(l.to_string()), Some(a.to_string()))))
        .unwrap_or_default()
}

/// A BIP-329 `origin` (or a descriptor) as its script type and key origins,
/// `h` and `'` alike: `wsh(sortedmulti(2,[8b218e81/48h/1h/0h/2h],...))`.
fn origin_keys(s: &str) -> (String, std::collections::BTreeSet<String>) {
    let script = s.split('(').next().unwrap_or("").to_ascii_lowercase();
    let keys = s
        .split('[')
        .skip(1)
        .filter_map(|k| k.split(']').next())
        .map(|k| k.to_ascii_lowercase().replace('\'', "h"))
        .collect();
    (script, keys)
}

/// Where a scanned QR or pasted link asks to pay: the address, and the amount if it names one.
#[derive(Serialize, Debug, PartialEq)]
pub struct PaymentRequest {
    pub address: String,
    pub amount_sat: Option<u64>,
}

/// A QR scanned or a link pasted into Send's To: a plain address or a BIP21 `bitcoin:` link,
/// for `network`. Labels and messages are left out; a link that needs
/// something Dove doesn't do (a `req-` parameter) is refused.
pub fn parse_payment(text: &str, network: Network) -> Res<PaymentRequest> {
    const NOT_AN_ADDRESS: &str = "That isn't a bitcoin address or payment link.";
    let t = text.trim();
    let (addr, query) = match t.get(..8) {
        Some(scheme) if scheme.eq_ignore_ascii_case("bitcoin:") => t[8..].split_once('?').unwrap_or((&t[8..], "")),
        _ => (t, ""),
    };
    let mut amount_sat = None;
    for (key, value) in query.split('&').filter_map(|p| p.split_once('=')) {
        if key.eq_ignore_ascii_case("amount") {
            let amount = Amount::from_str_in(value, bdk_wallet::bitcoin::Denomination::Bitcoin)
                .map_err(|_| "Dove can't read the amount in that payment link.".to_string())?;
            amount_sat = Some(amount.to_sat());
        } else if key.get(..4).is_some_and(|k| k.eq_ignore_ascii_case("req-")) {
            return Err("That payment link asks for something Dove can't do.".into());
        }
    }
    let address = addr
        .parse::<Address<_>>()
        .map_err(|_| NOT_AN_ADDRESS.to_string())?
        .require_network(network)
        .map_err(|_| "That address is for another network than this wallet's.".to_string())?;
    if !address_in_use(&address) {
        return Err(UNUSED_ADDRESS_KIND.into());
    }
    Ok(PaymentRequest { address: address.to_string(), amount_sat })
}

pub fn build_psbt(wallet: &mut Wallet, to: &str, amount_sat: u64, sat_per_vb: f64) -> Res<Psbt> {
    build_spend(wallet, to, Some(amount_sat), sat_per_vb, &[], &[])
}

// Other segwit versions and lengths parse as addresses (BIP350), but have
// no spending rules yet: coins there are any miner's to take. Goldfish
// refuses to sign them too.
fn address_in_use(address: &Address) -> bool {
    use AddressType::*;
    matches!(address.address_type(), Some(P2pkh | P2sh | P2wpkh | P2wsh | P2tr))
}

/// An address in this wallet's history (yours, or one you paid) that `to`
/// is made to look like: different, but with the same first and last
/// characters, as an address poisoning scam grinds them. An address you
/// really used is never one.
fn lookalike(wallet: &Wallet, to: &Address) -> Option<String> {
    let network = wallet.network();
    let mut known = std::collections::BTreeSet::new();
    for t in wallet.transactions() {
        let tx = &t.tx_node.tx;
        let ours_sent = wallet.sent_and_received(tx).0 > Amount::ZERO;
        // what you sent pays its recipients; anything else, only your own
        // outputs count: a stranger's transaction is where the decoy is
        known.extend(
            tx.output
                .iter()
                .filter(|o| ours_sent || wallet.is_mine(o.script_pubkey.clone()))
                .filter_map(|o| Address::from_script(&o.script_pubkey, network).ok())
                .map(|a| a.to_string()),
        );
    }
    let to = to.to_string();
    if known.contains(&to) {
        return None;
    }
    known.into_iter().find(|k| looks_alike(k, &to))
}

/// Two different addresses whose ends match where people check them: 7 or
/// more of their first and last characters together, after the part every
/// address of their kind shares (`bc1q`, `1`, `3`). By chance that's about
/// one pair in 4 billion.
fn looks_alike(a: &str, b: &str) -> bool {
    let bech32 = |s: &str| ["bc1", "tb1", "bcrt1"].iter().any(|p| s.to_ascii_lowercase().starts_with(p));
    // bech32 is the same in either case; base58 isn't, and its length varies
    let both = bech32(a) && bech32(b);
    let (a, b) = if both { (a.to_ascii_lowercase(), b.to_ascii_lowercase()) } else { (a.to_string(), b.to_string()) };
    // bech32: the network part, the 1 and the witness version
    let head = |s: &str| if bech32(s) { s.rfind('1').map_or(1, |i| i + 2) } else { 1 };
    let n = head(&a);
    if a == b || head(&b) != n || (both && a.len() != b.len()) || a[..n] != b[..n] {
        return false;
    }
    let (a, b) = (&a.as_bytes()[n..], &b.as_bytes()[n..]);
    let front = a.iter().zip(b).take_while(|(x, y)| x == y).count();
    let back = a.iter().rev().zip(b.iter().rev()).take_while(|(x, y)| x == y).count();
    front + back >= 7
}

const UNUSED_ADDRESS_KIND: &str = "That's a kind of address bitcoin doesn't use yet. Coins sent there could be lost.";

/// A payment of `amount_sat` to `to`, or with `None` everything less the fee.
/// `coins` (txid:vout) are the only ones it spends; empty lets the wallet
/// choose. Everything from a few coins to one of your own addresses is how
/// they're consolidated.
pub fn build_spend(
    wallet: &mut Wallet,
    to: &str,
    amount_sat: Option<u64>,
    sat_per_vb: f64,
    coins: &[String],
    frozen: &[OutPoint],
) -> Res<Psbt> {
    let address = to
        .trim()
        .parse::<Address<_>>()
        .map_err(err)?
        .require_network(wallet.network())
        .map_err(err)?;
    if !address_in_use(&address) {
        return Err(UNUSED_ADDRESS_KIND.into());
    }
    if let Some(known) = lookalike(wallet, &address) {
        return Err(format!(
            "This address looks like {known} from your wallet's history, but it isn't the same. Scammers send tiny payments from lookalike addresses hoping you'll copy theirs. Check where you got it."
        ));
    }
    // Nodes don't relay outputs below the dust limit: say so before building.
    let min = address.script_pubkey().minimal_non_dust().to_sat();
    if amount_sat.is_some_and(|a| a < min) {
        return Err(format!("That's too small to send. The minimum to this address is ₿{min}."));
    }
    let fee_rate = fee_rate(sat_per_vb)?;
    let picked = coins
        .iter()
        .map(|c| c.parse::<OutPoint>().map_err(|_| format!("not a coin: {c}")))
        .collect::<Res<Vec<_>>>()?;
    if picked.iter().any(|p| frozen.contains(p)) {
        return Err("A coin you picked is frozen. Unfreeze it to spend it.".into());
    }
    let mut builder = wallet.build_tx();
    builder.unspendable(frozen.to_vec());
    match amount_sat {
        Some(a) => {
            builder.add_recipient(address.script_pubkey(), Amount::from_sat(a));
        }
        None => {
            builder.drain_to(address.script_pubkey());
            if picked.is_empty() {
                builder.drain_wallet();
            }
        }
    }
    if !picked.is_empty() {
        builder
            .add_utxos(&picked)
            .map_err(|_| "A coin you picked is spent or gone. Refresh and pick again.".to_string())?
            .manually_selected_only();
    }
    builder
        .fee_rate(fee_rate)
        // Previous transactions are added by for_goldfish, only when needed.
        .only_witness_utxo();
    let picked_any = !picked.is_empty();
    let psbt = builder.finish().map_err(|e| match e {
        // sending everything: what's short is only what's left after the fee
        bdk_wallet::error::CreateTxError::CoinSelection(_) if amount_sat.is_none() => {
            "That's too small to send once the fee is paid.".to_string()
        }
        e => {
            let e = spend_error(e);
            if picked_any { e.replace("the wallet has", "the coins you picked have") } else { not_frozen(e, frozen) }
        }
    })?;
    Ok(for_goldfish(wallet, psbt))
}

/// "The wallet has" counts only coins that aren't frozen: say so when some are.
fn not_frozen(e: String, frozen: &[OutPoint]) -> String {
    if frozen.is_empty() { e } else { e.replace("the wallet has", "the coins that aren't frozen have") }
}

/// What Goldfish needs to check the fee. A segwit signature covers only its
/// own input's amount, so with several inputs Goldfish refuses any whose
/// whole previous transaction is missing: amounts given falsely over two
/// signings could otherwise hide a fee. A single coin's amount is in its
/// only signature, so it stays bare for a shorter QR.
fn for_goldfish(wallet: &Wallet, psbt: Psbt) -> Psbt {
    if psbt.inputs.len() > 1 { psbt_for_export(wallet, &psbt) } else { psbt }
}

/// BDK's errors in words: the two a person can act on.
fn spend_error(e: bdk_wallet::error::CreateTxError) -> String {
    use bdk_wallet::error::CreateTxError::*;
    match e {
        CoinSelection(f) => format!(
            "Not enough bitcoin. This needs ₿{} with the fee, and the wallet has ₿{}.",
            f.needed.to_sat(),
            f.available.to_sat()
        ),
        OutputBelowDustLimit(_) => "That's too small to send.".into(),
        FeeRateTooLow { required } => format!("Pick at least {:.1} ₿/vB.", required.to_sat_per_kwu() as f64 / 250.0),
        FeeTooLow { required } => format!("The fee has to be at least ₿{}.", required.to_sat()),
        e => e.to_string(),
    }
}

/// Whether `script` already got paid in this wallet's history: any output to
/// it if it's ours, a send of ours if it isn't. Transactions sharing an input
/// with `psbt` don't count, so a fee bump doesn't warn about its own payment.
fn used_before(wallet: &Wallet, psbt: &Psbt, script: &ScriptBuf, ours: bool) -> bool {
    let spends = |tx: &Transaction| {
        tx.input
            .iter()
            .any(|i| psbt.unsigned_tx.input.iter().any(|p| p.previous_output == i.previous_output))
    };
    wallet.transactions().any(|t| {
        let tx = &t.tx_node.tx;
        tx.output.iter().any(|o| &o.script_pubkey == script)
            && !spends(tx)
            && (ours || wallet.sent_and_received(tx).0.to_sat() > 0)
    })
}

pub fn review(wallet: &Wallet, psbt: &Psbt, frames: usize) -> Review {
    let mut recipients = vec![];
    let mut change_sat = 0;
    for out in &psbt.unsigned_tx.output {
        // Change is only what goes back to the change chain: a payment to one
        // of our own receive addresses is still the amount being sent.
        let ours = wallet.derivation_of_spk(out.script_pubkey.clone());
        if matches!(ours, Some((KeychainKind::Internal, _))) {
            change_sat += out.value.to_sat();
        } else {
            let address = Address::from_script(&out.script_pubkey, wallet.network())
                .map(|a| a.to_string())
                .unwrap_or_else(|_| out.script_pubkey.to_hex_string());
            let reused = used_before(wallet, psbt, &out.script_pubkey, ours.is_some());
            recipients.push(Recipient { address, sat: out.value.to_sat(), yours: ours.is_some(), reused });
        }
    }
    Review {
        txid: psbt.unsigned_tx.compute_txid().to_string(),
        recipients,
        change_sat,
        fee_sat: psbt.fee().map(|f| f.to_sat()).unwrap_or(0),
        frames,
    }
}

/// Who has signed so far: the fingerprints whose key signed every input.
#[derive(Serialize, Clone, Debug, Default)]
pub struct Signatures {
    pub signers: Vec<String>,
    pub have: usize,
    pub needed: usize,
}

/// Every partial signature must sign this transaction's input with its key:
/// a bad one would count toward m of n and only fail at broadcast.
fn verify_signatures(psbt: &Psbt) -> Res<()> {
    let secp = bdk_wallet::bitcoin::secp256k1::Secp256k1::verification_only();
    let mut cache = bdk_wallet::bitcoin::sighash::SighashCache::new(&psbt.unsigned_tx);
    for (i, input) in psbt.inputs.iter().enumerate() {
        if input.partial_sigs.is_empty() {
            continue;
        }
        let (msg, _) = psbt.sighash_ecdsa(i, &mut cache).map_err(err)?;
        for (pk, sig) in &input.partial_sigs {
            if secp.verify_ecdsa(&msg, &sig.signature, &pk.inner).is_err() {
                let who = input.bip32_derivation.get(&pk.inner).map(|(fp, _)| fp.to_string()).unwrap_or_else(|| "a cosigner".into());
                return Err(format!("The signature from {who} doesn't check out. Sign again on that device."));
            }
        }
    }
    Ok(())
}

/// Inputs another wallet already finalized (Sparrow, once it has enough
/// signatures), back to partial signatures: each one in the witness must
/// check out against one of `ours`' keys for that input, and the witness must
/// end in our own script (or key, for one signer). The finished witness is
/// dropped; ours is built again from our script on finalizing, so a witness
/// in the wrong shape can't slip through or stick.
fn unfinalize(merged: &mut Psbt, ours: &Psbt) -> Res<()> {
    let bad = || "A signer sent back a finished transaction that doesn't check out. Sign again on that device.".to_string();
    let secp = bdk_wallet::bitcoin::secp256k1::Secp256k1::verification_only();
    let mut cache = bdk_wallet::bitcoin::sighash::SighashCache::new(&ours.unsigned_tx);
    for (i, (input, our)) in merged.inputs.iter_mut().zip(&ours.inputs).enumerate() {
        let Some(witness) = input.final_script_witness.take() else { continue };
        input.final_script_sig = None;
        let items: Vec<&[u8]> = witness.iter().collect();
        let (last, sigs) = items.split_last().ok_or_else(bad)?;
        let script_ok = match &our.witness_script {
            Some(script) => script.as_bytes() == *last,
            None => our.bip32_derivation.keys().any(|k| k.serialize()[..] == **last),
        };
        if !script_ok {
            return Err(bad());
        }
        let (msg, _) = ours.sighash_ecdsa(i, &mut cache).map_err(err)?;
        for sig in sigs.iter().filter(|s| !s.is_empty()) {
            let sig = bdk_wallet::bitcoin::ecdsa::Signature::from_slice(sig).map_err(|_| bad())?;
            let pk = our.bip32_derivation.keys().find(|pk| secp.verify_ecdsa(&msg, &sig.signature, pk).is_ok()).ok_or_else(bad)?;
            input.partial_sigs.insert(bdk_wallet::bitcoin::PublicKey::new(*pk), sig);
        }
    }
    Ok(())
}

/// Merge a signed copy of `psbt` (from Goldfish or another cosigner) into
/// it. Once `needed` keys have signed every input, also the finished
/// transaction, ready to broadcast.
pub fn add_signatures(wallet: &Wallet, psbt: &mut Psbt, mut signed: Psbt, needed: usize) -> Res<(Signatures, Option<Transaction>)> {
    if signed.unsigned_tx.compute_txid() != psbt.unsigned_tx.compute_txid() {
        return Err("That's a different transaction. Sign this one, then bring it back.".into());
    }
    // previous transactions an export added: not on to the next QR
    for (input, ours) in signed.inputs.iter_mut().zip(&psbt.inputs) {
        if ours.non_witness_utxo.is_none() {
            input.non_witness_utxo = None;
        }
    }
    let mut merged = psbt.clone();
    merged.combine(signed).map_err(err)?;
    unfinalize(&mut merged, psbt)?;
    verify_signatures(&merged)?;
    *psbt = merged;
    let per_input: Vec<std::collections::BTreeSet<String>> = psbt
        .inputs
        .iter()
        .map(|i| i.partial_sigs.keys().filter_map(|pk| i.bip32_derivation.get(&pk.inner).map(|(fp, _)| fp.to_string())).collect())
        .collect();
    let signers: Vec<String> = match per_input.split_first() {
        Some((first, rest)) => first.iter().filter(|fp| rest.iter().all(|s| s.contains(*fp))).cloned().collect(),
        None => vec![],
    };
    let have = per_input.iter().map(|s| s.len()).min().unwrap_or(0);
    let sigs = Signatures { signers, have: have.min(needed), needed };
    if have < needed {
        return Ok((sigs, None));
    }
    let mut done = psbt.clone();
    let opts = SignOptions { trust_witness_utxo: true, ..Default::default() };
    if !wallet.finalize_psbt(&mut done, opts).map_err(err)? {
        return Err("the signatures are there, but the transaction doesn't finalize".into());
    }
    Ok((sigs, Some(done.extract_tx().map_err(err)?)))
}

/// For tests without a chain: a confirmed coin of `sat` on receive address 0.
pub fn fund_for_demo(wallet: &mut Wallet, sat: u64) {
    fund_address(wallet, 0, sat)
}

/// A confirmed coin of `sat` on receive address `index`, from someone else.
fn fund_address(wallet: &mut Wallet, index: u32, sat: u64) {
    let addr = wallet.peek_address(KeychainKind::External, index).address;
    let tx = Transaction {
        version: transaction::Version::TWO,
        lock_time: absolute::LockTime::ZERO,
        input: vec![TxIn {
            previous_output: OutPoint::new(
                "0707070707070707070707070707070707070707070707070707070707070707".parse().unwrap(),
                sat as u32, // another amount, another coin
            ),
            ..Default::default()
        }],
        output: vec![TxOut { value: Amount::from_sat(sat), script_pubkey: addr.script_pubkey() }],
    };
    let block = BlockId {
        height: 1000,
        hash: "0000000000000000000000000000000000000000000000000000000000000abc"
            .parse::<BlockHash>()
            .unwrap(),
    };
    let tip = wallet.latest_checkpoint().insert(block);
    let mut tx_update = TxUpdate::default();
    tx_update.anchors = [(ConfirmationBlockTime { block_id: block, confirmation_time: 1 }, tx.compute_txid())].into();
    tx_update.txs = vec![Arc::new(tx)];
    wallet
        .apply_update(Update { chain: Some(tip), tx_update, ..Default::default() })
        .expect("demo funding");
}

// ------------------------------------------------------------ QR / UR

/// Fragment length of everything Dove plays for a signer's camera (a PSBT,
/// the multisig descriptor): 25 bytes, which keeps each QR at 33 modules a
/// side (version 4), easy for its 240x180 view.
pub const UR_FRAGMENT_LEN: usize = 25;
/// Longer animations take bigger parts instead of more of them, so a cycle
/// stays about ten seconds.
pub const UR_MAX_PARTS: usize = 40;
/// The largest fragment Goldfish reads (`ur.cpp`); past 40 of these an
/// animation gets more parts instead, up to the 64 its largest message
/// (16384 bytes) needs, inside the 128 it accepts.
pub const UR_MAX_FRAGMENT_LEN: usize = 256;

/// The fragment length for a message of `len` bytes.
fn fragment_len(len: usize) -> usize {
    len.div_ceil(UR_MAX_PARTS).clamp(UR_FRAGMENT_LEN, UR_MAX_FRAGMENT_LEN)
}

fn cbor_bytes(data: &[u8]) -> Vec<u8> {
    let n = data.len();
    let mut v = Vec::with_capacity(n + 5);
    match n {
        0..=23 => v.push(0x40 | n as u8),
        24..=0xff => v.extend([0x58, n as u8]),
        0x100..=0xffff => {
            v.push(0x59);
            v.extend((n as u16).to_be_bytes());
        }
        _ => {
            v.push(0x5a);
            v.extend((n as u32).to_be_bytes());
        }
    }
    v.extend_from_slice(data);
    v
}

fn cbor_unbytes(c: &[u8]) -> Res<&[u8]> {
    let bad = || "crypto-psbt: not a CBOR byte string".to_string();
    let (&head, rest) = c.split_first().ok_or_else(bad)?;
    if head >> 5 != 2 {
        return Err(bad());
    }
    let (n, body) = match head & 0x1f {
        n @ 0..=23 => (n as usize, rest),
        24 => (*rest.first().ok_or_else(bad)? as usize, &rest[1..]),
        25 if rest.len() >= 2 => (u16::from_be_bytes([rest[0], rest[1]]) as usize, &rest[2..]),
        26 if rest.len() >= 4 => (u32::from_be_bytes(rest[..4].try_into().unwrap()) as usize, &rest[4..]),
        _ => return Err(bad()),
    };
    body.get(..n).ok_or_else(bad)
}

pub fn psbt_encoder(psbt: &Psbt) -> Res<ur::Encoder<'static>> {
    let cbor = cbor_bytes(&psbt.serialize());
    ur::Encoder::new(&cbor, fragment_len(cbor.len()), "crypto-psbt").map_err(err)
}

/// Text (a descriptor) as a `bytes` UR, which Goldfish and Dove read: the
/// codes the backup sheet prints, in parts of 100 bytes to keep them few.
pub fn text_encoder(text: &str) -> Res<ur::Encoder<'static>> {
    ur::Encoder::bytes(&cbor_bytes(text.as_bytes()), 100).map_err(err)
}

/// A CBOR head: major type and argument.
fn cbor_head(out: &mut Vec<u8>, major: u8, n: u64) {
    let m = major << 5;
    match n {
        0..=23 => out.push(m | n as u8),
        24..=0xff => out.extend([m | 24, n as u8]),
        0x100..=0xffff => {
            out.push(m | 25);
            out.extend((n as u16).to_be_bytes());
        }
        0x1_0000..=0xffff_ffff => {
            out.push(m | 26);
            out.extend((n as u32).to_be_bytes());
        }
        _ => {
            out.push(m | 27);
            out.extend(n.to_be_bytes());
        }
    }
}

/// A multisig descriptor as `crypto-output` CBOR (BCR-2020-010), the way
/// Sparrow writes it: wsh (401), sortedmulti (407), { 1: threshold, 2: the
/// keys }, each a crypto-hdkey (303) { 3: key, 4: chain code, 5: coin info
/// (testnet only), 6: origin, 8: parent fingerprint }, without children:
/// Goldfish, SeedSigner and Sparrow all take that as receive and change
/// (SeedSigner's UR library can't read a `<0;1>` pair).
pub fn output_cbor(descriptor: &str) -> Res<Vec<u8>> {
    let (threshold, keys) = descriptor_keys(descriptor)?;
    let mut o = Vec::new();
    cbor_head(&mut o, 6, 401);
    cbor_head(&mut o, 6, 407);
    cbor_head(&mut o, 5, 2);
    cbor_head(&mut o, 0, 1);
    cbor_head(&mut o, 0, threshold as u64);
    cbor_head(&mut o, 0, 2);
    cbor_head(&mut o, 4, keys.len() as u64);
    for k in &keys {
        cbor_head(&mut o, 6, 303);
        cbor_head(&mut o, 5, if k.mainnet { 4 } else { 5 });
        cbor_head(&mut o, 0, 3);
        o.extend(cbor_bytes(&k.xpub.public_key.serialize()));
        cbor_head(&mut o, 0, 4);
        o.extend(cbor_bytes(k.xpub.chain_code.as_bytes()));
        if !k.mainnet {
            // crypto-coininfo (305) { 2: network 1, testnet }
            cbor_head(&mut o, 0, 5);
            cbor_head(&mut o, 6, 305);
            o.extend([0xa1, 0x02, 0x01]);
        }
        // crypto-keypath (304) { 1: [index, hardened, …], 2: the root's fingerprint, 3: depth }
        let steps: Vec<&str> = k.path.split('/').collect();
        cbor_head(&mut o, 0, 6);
        cbor_head(&mut o, 6, 304);
        cbor_head(&mut o, 5, 3);
        cbor_head(&mut o, 0, 1);
        cbor_head(&mut o, 4, 2 * steps.len() as u64);
        for step in &steps {
            let hardened = step.ends_with('h');
            let index: u32 = step.trim_end_matches('h').parse().map_err(|_| format!("not a path: {}", k.path))?;
            cbor_head(&mut o, 0, index as u64);
            o.push(if hardened { 0xf5 } else { 0xf4 });
        }
        cbor_head(&mut o, 0, 2);
        cbor_head(&mut o, 0, u32::from_str_radix(&k.fingerprint, 16).map_err(err)? as u64);
        cbor_head(&mut o, 0, 3);
        cbor_head(&mut o, 0, steps.len() as u64);
        cbor_head(&mut o, 0, 8);
        cbor_head(&mut o, 0, u32::from_be_bytes(k.xpub.parent_fingerprint.to_bytes()) as u64);
    }
    Ok(o)
}

/// The multisig descriptor as an animated `crypto-output` UR, for Connect
/// your signers: Goldfish and SeedSigner both read it, as they do Sparrow's.
pub fn output_encoder(descriptor: &str) -> Res<ur::Encoder<'static>> {
    let cbor = output_cbor(descriptor)?;
    ur::Encoder::new(&cbor, fragment_len(cbor.len()), "crypto-output").map_err(err)
}

/// Parts in one cycle of the animation (the pure fragments).
pub fn fragment_count(first_part: &str) -> usize {
    part_indices(first_part).map(|(_, n)| n).unwrap_or(1)
}

pub fn part_indices(part: &str) -> Option<(usize, usize)> {
    let seq = part.to_lowercase();
    let seq = seq.strip_prefix("ur:")?.split('/').nth(1)?.to_string();
    let (i, n) = seq.split_once('-')?;
    Some((i.parse().ok()?, n.parse().ok()?))
}

/// Upper case, as Sparrow shows it: QR alphanumeric mode, a smaller code.
/// Square modules and finder eyes, as plain as Goldfish's camera needs them
/// (rounded eyes stop it reading the code); only the ink is Dove's navy.
pub fn qr_svg(text: &str) -> Res<String> {
    let text = if text.to_lowercase().starts_with("ur:") { text.to_uppercase() } else { text.to_string() };
    let code = qrcode::QrCode::with_error_correction_level(text, qrcode::EcLevel::L).map_err(err)?;
    Ok(code
        .render::<qrcode::render::svg::Color>()
        .dark_color(qrcode::render::svg::Color("#14222B"))
        .min_dimensions(320, 320)
        .quiet_zone(true)
        .build())
}

/// Collects a PSBT from what the camera reads: an animated or single-part
/// `ur:crypto-psbt`, or a base64 PSBT in one QR.
#[derive(Default)]
pub struct PsbtScanner {
    decoder: ur::Decoder,
    seen: std::collections::BTreeSet<usize>,
    total: usize,
}

#[derive(Serialize, Clone, Debug)]
pub struct ScanProgress {
    pub percent: u8,
    pub done: bool,
    /// of an animated QR: the parts of the message known so far, of `total`
    /// (0 of 0 before the first part, or for a QR read in one go)
    pub parts: usize,
    pub total: usize,
}

impl PsbtScanner {
    /// Feed one decoded QR. Ok(Some) once a whole PSBT is in.
    pub fn receive(&mut self, text: &str) -> Res<Option<Psbt>> {
        let t = text.trim();
        if t.starts_with("cHNidP") {
            let raw = B64.decode(t).map_err(err)?;
            return Psbt::deserialize(&raw).map(Some).map_err(err);
        }
        let lower = t.to_lowercase();
        if !lower.starts_with("ur:crypto-psbt/") {
            return Err("That QR isn't a signed transaction.".into());
        }
        let cbor = match part_indices(&lower) {
            None => ur::decode(&lower).map_err(err)?.1,
            Some((i, n)) => {
                // Parts of another animation: start over.
                if self.total != 0 && self.total != n {
                    *self = Self::default();
                }
                self.total = n;
                self.seen.insert(i);
                if self.decoder.receive(&lower).is_err() {
                    // A part of a different message with the same part count (the
                    // decoder pins the first message's checksum): start over with it.
                    *self = Self::default();
                    self.total = n;
                    self.seen.insert(i);
                    self.decoder.receive(&lower).map_err(err)?;
                }
                match self.decoder.message().map_err(err)? {
                    Some(m) if self.decoder.complete() => m,
                    _ => return Ok(None),
                }
            }
        };
        Psbt::deserialize(cbor_unbytes(&cbor)?).map(Some).map_err(err)
    }

    pub fn progress(&self) -> ScanProgress {
        let got = self.decoder.resolved_fragment_count().unwrap_or(0).min(self.total);
        let percent = if self.total == 0 { 0 } else { (100 * got / self.total).min(99) as u8 };
        ScanProgress { percent, done: false, parts: got, total: self.total }
    }
}

/// Just enough CBOR to read a `crypto-account`.
enum Cbor {
    Int(u64),
    Bytes(Vec<u8>),
    Bool(bool),
    Array(Vec<Cbor>),
    Map(Vec<(Cbor, Cbor)>),
    Tag(u64, Box<Cbor>),
    Other,
}

impl Cbor {
    fn read(c: &mut &[u8], depth: usize) -> Res<Cbor> {
        fn take<'a>(c: &mut &'a [u8], n: u64) -> Res<&'a [u8]> {
            if (c.len() as u64) < n {
                return Err("damaged CBOR".into());
            }
            let (head, rest) = c.split_at(n as usize);
            *c = rest;
            Ok(head)
        }
        let head = take(c, 1)?[0];
        let arg = match head & 0x1f {
            n @ 0..=23 => n as u64,
            n @ 24..=27 => take(c, 1 << (n - 24))?.iter().fold(0, |a, &b| a << 8 | b as u64),
            _ => return Err("damaged CBOR".into()),
        };
        if depth > 16 {
            return Err("damaged CBOR".into());
        }
        let items = |n: u64, c: &mut &[u8]| (0..n).map(|_| Cbor::read(c, depth + 1)).collect::<Res<Vec<_>>>();
        Ok(match head >> 5 {
            0 => Cbor::Int(arg),
            2 => Cbor::Bytes(take(c, arg)?.to_vec()),
            3 => {
                take(c, arg)?;
                Cbor::Other
            }
            4 => Cbor::Array(items(arg, c)?),
            5 => {
                let mut map = Vec::new();
                for _ in 0..arg {
                    map.push((Cbor::read(c, depth + 1)?, Cbor::read(c, depth + 1)?));
                }
                Cbor::Map(map)
            }
            6 => Cbor::Tag(arg, Box::new(Cbor::read(c, depth + 1)?)),
            7 if head == 0xf4 || head == 0xf5 => Cbor::Bool(head == 0xf5),
            _ => Cbor::Other,
        })
    }

    /// The value under a map's integer key.
    fn get(&self, key: u64) -> Option<&Cbor> {
        let Cbor::Map(map) = self else { return None };
        map.iter().find(|(k, _)| matches!(k, Cbor::Int(n) if *n == key)).map(|(_, v)| v)
    }

    fn int(&self, key: u64) -> Option<u64> {
        match self.get(key) {
            Some(Cbor::Int(n)) => Some(*n),
            _ => None,
        }
    }

    /// What a tag wraps, if it is that tag.
    fn tagged(&self, tag: u64) -> Option<&Cbor> {
        match self {
            Cbor::Tag(t, inner) if *t == tag => Some(inner),
            _ => None,
        }
    }
}

/// The key in a `crypto-account`, the UR SeedSigner shows for Export Xpub,
/// spelled `[fingerprint/path]xpub…`. An account may hold one key per script
/// type: the native segwit multisig one (`wsh`) if there, else the first.
fn account_key(cbor: &[u8]) -> Res<String> {
    let bad = || "That QR isn't a key Dove can read.".to_string();
    let account = Cbor::read(&mut &cbor[..], 0).map_err(|_| bad())?;
    let Some(Cbor::Array(outputs)) = account.get(2) else { return Err(bad()) };
    // an output is a crypto-hdkey (303) inside its script's tags: wsh alone is 401
    let hdkey = |o: &'_ Cbor, tag| o.tagged(tag).and_then(|o| o.tagged(303)).is_some();
    let output = outputs.iter().find(|o| hdkey(o, 401)).or(outputs.first()).ok_or_else(bad)?;
    let mut key = output;
    while let Cbor::Tag(_, inner) = key {
        key = inner;
    }
    let (Some(Cbor::Bytes(public)), Some(Cbor::Bytes(chain_code))) = (key.get(3), key.get(4)) else { return Err(bad()) };
    // a public key, never a private one (is-private, 2, with 0x00 and the secret)
    if key.get(2).is_some_and(|p| matches!(p, Cbor::Bool(true)))
        || public.len() != 33
        || !matches!(public[0], 2 | 3)
        || chain_code.len() != 32
    {
        return Err(bad());
    }
    // crypto-coininfo (305): network 1 is testnet
    let testnet = key.get(5).and_then(|i| i.tagged(305)).and_then(|i| i.int(2)) == Some(1);
    // crypto-keypath (304): the path as index, hardened pairs, and the key it starts from
    let origin = key.get(6).and_then(|o| o.tagged(304)).ok_or_else(bad)?;
    let Some(Cbor::Array(steps)) = origin.get(1) else { return Err(bad()) };
    let path = steps
        .chunks(2)
        .map(|s| match s {
            [Cbor::Int(i), Cbor::Bool(hardened)] if *i < 1 << 31 => Ok((*i as u32, *hardened)),
            _ => Err(bad()),
        })
        .collect::<Res<Vec<_>>>()?;
    let fingerprint = u32::try_from(origin.int(2).or(account.int(1)).ok_or_else(bad)?).map_err(|_| bad())?;
    let &(child, hardened) = path.last().ok_or_else(bad)?;
    let mut raw = Vec::with_capacity(78);
    raw.extend(if testnet { TPUB } else { XPUB });
    raw.push(u8::try_from(origin.int(3).unwrap_or(path.len() as u64)).map_err(|_| bad())?);
    raw.extend(u32::try_from(key.int(8).unwrap_or(0)).map_err(|_| bad())?.to_be_bytes());
    raw.extend((child | (hardened as u32) << 31).to_be_bytes());
    raw.extend(chain_code);
    raw.extend(public);
    let path: Vec<String> = path.iter().map(|(i, h)| format!("{i}{}", if *h { "h" } else { "" })).collect();
    Ok(format!("[{fingerprint:08x}/{}]{}", path.join("/"), base58::encode_check(&raw)))
}

/// Collects a cosigner's key or a descriptor from what the camera reads: the
/// text of one QR, a `bytes` UR in parts, as the backup sheet prints the
/// descriptor (scanned in any order), or a key the way SeedSigner shows it:
/// a `crypto-account` UR, whole or in parts, which comes out as
/// `[fingerprint/path]xpub…`, or the key's text in `p1of3 …` pieces (its
/// Specter legacy format).
#[derive(Default)]
pub struct TextScanner {
    decoder: ur::Decoder,
    total: usize,
    /// the `pXofY` pieces read so far
    pieces: Vec<Option<String>>,
    /// the pieces made no key once already, and were read again from the newest on
    reread: bool,
}

/// A key as SeedSigner's text spells it, `[fingerprint/84'/0'/0']zpub…`,
/// respelled as its UR comes out and as descriptors have it:
/// `[fingerprint/84h/0h/0h]xpub…`. Any other text as it is.
fn seedsigner_text(text: &str) -> String {
    let key = text.split_once(']').filter(|(origin, key)| origin.contains('\'') && !key.contains('/'));
    match key.and_then(|_| Key::parse(text).ok()) {
        Some(key) => key.plain(),
        None => text.to_string(),
    }
}

/// `p2of3 …`: which piece of how many, and the piece.
fn text_piece(text: &str) -> Option<(usize, usize, &str)> {
    let (head, piece) = text.split_once(' ')?;
    let (i, n) = head.strip_prefix('p')?.split_once("of")?;
    let (i, n): (usize, usize) = (i.parse().ok()?, n.parse().ok()?);
    ((1..=n).contains(&i) && n <= 99).then_some((i, n, piece))
}

impl TextScanner {
    /// Feed one decoded QR. Ok(Some) once the whole text is in; Ok(None) while
    /// parts are missing or one was damaged (skipped, keeping what we have);
    /// Err once a whole message isn't a key or text, to say so.
    pub fn receive(&mut self, text: &str) -> Res<Option<String>> {
        let t = text.trim();
        if let Some((i, n, piece)) = text_piece(t) {
            // pieces of another text: start over with them
            if self.pieces.len() != n {
                *self = Self { pieces: vec![None; n], ..Self::default() };
            }
            self.pieces[i - 1] = Some(piece.to_string());
            let Some(whole) = self.pieces.iter().cloned().collect::<Option<Vec<_>>>().map(|p| p.concat()) else {
                return Ok(None);
            };
            // Pieces of two keys with as many pieces (the signer went on to
            // another key mid-scan) make no key: keep the newest, which is the
            // key shown now, and read the rest again. If that makes no key
            // either, it is what the QR says: hand it on, to be told so.
            if Key::parse(&whole).is_err() && !self.reread {
                let mut pieces = vec![None; n];
                pieces[i - 1] = Some(piece.to_string());
                *self = Self { pieces, reread: true, ..Self::default() };
                return Ok(None);
            }
            *self = Self::default();
            return Ok(Some(seedsigner_text(&whole)));
        }
        let lower = t.to_lowercase();
        let account = lower.starts_with("ur:crypto-account/");
        if !account && !lower.starts_with("ur:bytes/") {
            return Ok(Some(seedsigner_text(t)));
        }
        let cbor = match part_indices(&lower) {
            None => match ur::decode(&lower) {
                Ok((_, cbor)) => cbor,
                Err(_) => return Ok(None),
            },
            Some((_, n)) => {
                // parts of another text: start over with them
                if self.total != n {
                    *self = Self { total: n, ..Self::default() };
                }
                if self.decoder.receive(&lower).is_err() {
                    // a part of another text with as many parts starts over
                    // with it; a damaged one is skipped, keeping what we have
                    let mut fresh = ur::Decoder::default();
                    if fresh.receive(&lower).is_err() {
                        return Ok(None);
                    }
                    *self = Self { decoder: fresh, total: n, ..Self::default() };
                }
                match self.decoder.message() {
                    Ok(Some(m)) if self.decoder.complete() => m,
                    _ => return Ok(None),
                }
            }
        };
        let got = if account {
            account_key(&cbor)
        } else {
            cbor_unbytes(&cbor)
                .ok()
                .and_then(|b| String::from_utf8(b.to_vec()).ok())
                .ok_or_else(|| "That QR isn't a key or descriptor Dove can read.".to_string())
        };
        // read whole, good or not: the next parts start over, so another
        // key with as many parts isn't answered with this one
        *self = Self::default();
        got.map(Some)
    }
}

pub fn psbt_base64(psbt: &Psbt) -> String {
    B64.encode(psbt.serialize())
}

pub fn psbt_from_base64(s: &str) -> Res<Psbt> {
    Psbt::deserialize(&B64.decode(s.trim()).map_err(err)?).map_err(err)
}

/// `psbt` for a signer that isn't Goldfish (a .psbt file, or copied as
/// text): with each input's whole previous transaction, which Trezor and
/// Ledger ask for. Goldfish's QR has them only with several inputs
/// (for_goldfish), to stay small.
pub fn psbt_for_export(wallet: &Wallet, psbt: &Psbt) -> Psbt {
    let mut out = psbt.clone();
    for (input, txin) in out.inputs.iter_mut().zip(&psbt.unsigned_tx.input) {
        if input.non_witness_utxo.is_none() {
            input.non_witness_utxo = wallet.get_tx(txin.previous_output.txid).map(|t| (*t.tx_node.tx).clone());
        }
    }
    out
}

/// A signed file from another wallet, for `unsigned`: a PSBT, binary
/// (Sparrow, Coldcard), base64 or hex, or the finished transaction itself
/// (Coldcard's .txn once it completes the signatures), binary or hex. A
/// finished transaction comes back as `unsigned` with each input finalized.
pub fn signed_from_file(bytes: &[u8], unsigned: &Psbt) -> Res<Psbt> {
    use bdk_wallet::bitcoin::hex::FromHex;
    let not = || "That file isn't a signed transaction.".to_string();
    let text = std::str::from_utf8(bytes).map(str::trim).unwrap_or("");
    let raw = match Vec::<u8>::from_hex(text) {
        Ok(raw) if !raw.is_empty() => raw,
        _ if text.starts_with("cHNidP") => return psbt_from_base64(text).map_err(|_| not()),
        _ => bytes.to_vec(),
    };
    if raw.starts_with(b"psbt\xff") {
        return Psbt::deserialize(&raw).map_err(|_| not());
    }
    let tx: Transaction = bdk_wallet::bitcoin::consensus::encode::deserialize(&raw).map_err(|_| not())?;
    if tx.compute_txid() != unsigned.unsigned_tx.compute_txid() {
        // another of this wallet's transactions, or just not one at all
        let ours = tx.input.iter().any(|i| unsigned.unsigned_tx.input.iter().any(|u| u.previous_output == i.previous_output));
        return Err(if ours { "That's a different transaction. Sign this one, then bring it back.".into() } else { not() });
    }
    let mut psbt = unsigned.clone();
    for (input, txin) in psbt.inputs.iter_mut().zip(&tx.input) {
        if !txin.witness.is_empty() {
            input.final_script_witness = Some(txin.witness.clone());
        }
    }
    Ok(psbt)
}

/// scrypt's cost for the password: 2^18 (256 MiB; well under a second on a
/// desktop, slow enough to make guessing expensive). Fixed,
/// not age's default of timing this computer: a file locked on a fast, idle
/// machine would otherwise be refused as too much work on a slow or busy one.
const SCRYPT_LOG_N: u8 = 18;

/// `plain` locked with `password`: the age format, scrypt passphrase.
pub fn seal(plain: &[u8], password: &str) -> Res<Vec<u8>> {
    let mut recipient = age::scrypt::Recipient::new(password.to_owned().into());
    recipient.set_work_factor(SCRYPT_LOG_N);
    age::encrypt(&recipient, plain).map_err(err)
}

pub fn unseal(sealed: &[u8], password: &str) -> Res<Vec<u8>> {
    let mut identity = age::scrypt::Identity::new(password.to_owned().into());
    identity.set_max_work_factor(SCRYPT_LOG_N);
    age::decrypt(&identity, sealed).map_err(|e| match e {
        age::DecryptError::DecryptionFailed | age::DecryptError::NoMatchingKeys => "wrong password".into(),
        e => err(e),
    })
}

/// Save the settings in `dir`: settings.json, or with a password, locked in
/// settings.age. `remove_other_settings` then deletes the other one.
pub fn write_settings(dir: &std::path::Path, plain: &[u8], password: Option<&str>) -> Res<()> {
    let (bytes, ext) = match password {
        Some(pw) => (seal(plain, pw)?, "age"),
        None => (plain.to_vec(), "json"),
    };
    std::fs::create_dir_all(dir).map_err(err)?;
    let path = dir.join("settings").with_extension(ext);
    // write a copy, then swap it in: a crash mid-write can't eat the saved wallet
    let tmp = path.with_extension(format!("{ext}.tmp"));
    std::fs::write(&tmp, bytes).map_err(err)?;
    std::fs::rename(&tmp, &path).map_err(err)
}

/// After `write_settings`, so only one of the two files is ever there.
pub fn remove_other_settings(dir: &std::path::Path, locked: bool) -> Res<()> {
    let other = dir.join("settings").with_extension(if locked { "json" } else { "age" });
    match std::fs::remove_file(&other) {
        Err(e) if e.kind() != std::io::ErrorKind::NotFound => {
            Err(format!("saved, but couldn't delete the old {}: {e}", other.display()))
        }
        _ => Ok(()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use bdk_wallet::bitcoin::bip32::{DerivationPath, Xpriv};
    use bdk_wallet::bitcoin::secp256k1::Secp256k1;
    use bdk_wallet::bitcoin::NetworkKind;

    /// The BIP-84 test vector's account key ("abandon … about"), spelled as a zpub,
    /// the way Goldfish's Connect wallet shows a mainnet key.
    fn abandon_export() -> String {
        let seed = bdk_wallet::bip39::Mnemonic::parse(
            "abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon about",
        )
        .unwrap()
        .to_seed("");
        let secp = Secp256k1::new();
        let root = Xpriv::new_master(NetworkKind::Main, &seed).unwrap();
        let path: DerivationPath = "m/84h/0h/0h".parse().unwrap();
        let mut raw = Xpub::from_priv(&secp, &root.derive_priv(&secp, &path).unwrap()).encode();
        raw[..4].copy_from_slice(&ZPUB);
        format!("[73c5da0a/84h/0h/0h]{}", base58::encode_check(&raw))
    }

    #[test]
    fn key_export_parses() {
        let a = parse_key_export(&abandon_export()).unwrap();
        assert_eq!(a.network, Network::Bitcoin);
        let mut w = a.wallet().unwrap();
        assert_eq!(
            w.reveal_next_address(KeychainKind::External).address.to_string(),
            "bc1qcr8te4kr609gcawutmrza0j4xv80jy8z306fyu"
        );
        assert!(parse_key_export("[73c5da0a/84h/1h/0h]xpub661MyMwAqRbcF").is_err());
    }

    #[test]
    fn psbt_round_trips_through_ur() {
        let a = parse_key_export(&abandon_export()).unwrap();
        let mut w = a.wallet().unwrap();
        fund_for_demo(&mut w, 100_000);
        let to = w.peek_address(KeychainKind::External, 5).address.to_string();
        let psbt = build_psbt(&mut w, &to, 30_000, 2.0).unwrap();
        let mut enc = psbt_encoder(&psbt).unwrap();
        let mut scan = PsbtScanner::default();
        let mut got = None;
        for _ in 0..200 {
            if let Some(p) = scan.receive(&enc.next_part().unwrap().to_uppercase()).unwrap() {
                got = Some(p);
                break;
            }
        }
        assert_eq!(got.unwrap(), psbt);
    }
    #[test]
    fn animated_psbt_reads_through_the_webcam_with_progress() {
        // Goldfish's signed QR: 30-byte fragments, a part every 300 ms. Each
        // part as a webcam sees it (2.5 pixels a module, a little turned and
        // blurred), every third one missed as if the decoder were still busy:
        // the fountain parts make up for it, and the part count only grows.
        let a = parse_key_export(&abandon_export()).unwrap();
        let mut w = a.wallet().unwrap();
        fund_for_demo(&mut w, 100_000);
        let to = w.peek_address(KeychainKind::External, 5).address.to_string();
        let psbt = build_psbt(&mut w, &to, 30_000, 2.0).unwrap();
        let mut enc = ur::Encoder::new(&cbor_bytes(&psbt.serialize()), 30, "crypto-psbt").unwrap();
        let mut scan = PsbtScanner::default();
        let (mut seen, mut parts, mut got) = (std::collections::HashSet::new(), 0, None);
        for n in 0..300 {
            let part = enc.next_part().unwrap().to_uppercase();
            if n % 3 == 2 {
                continue;
            }
            let frame = crate::camera::tests::shot(&[(&part, 260.0)], 2.5, 3.0);
            let Some(text) = crate::camera::read_frame(&frame, 640, 480, &seen, false).0 else { continue };
            assert_eq!(text, part);
            seen.insert(text.clone());
            if let Some(p) = scan.receive(&text).unwrap() {
                got = Some(p);
                break;
            }
            let p = scan.progress();
            assert!(p.total > 1 && p.parts >= parts && p.parts < p.total, "{} of {}", p.parts, p.total);
            parts = p.parts;
        }
        assert_eq!(got.unwrap(), psbt);
        assert!(parts > 0);
    }

    #[test]
    fn own_hosts_skip_domain_check() {
        for h in ["abc.onion", "umbrel.local", "localhost", "192.168.1.20", "10.0.0.5", "127.0.0.1", "[::1]", "[fd00::1]"] {
            assert!(own_host(h), "{h}");
        }
        for h in ["electrum.blockstream.info", "8.8.8.8", "[2001:db8::1]", "umbrel.lan", "mynode"] {
            assert!(!own_host(h), "{h}");
        }
        for h in ["umbrel.local", "Node.LOCAL", "localhost", "192.168.1.20", "172.16.0.9", "169.254.1.1", "100.101.102.103", "[::1]", "[fd00::1]", "[fe80::1]"] {
            assert!(local_host(h), "{h}");
        }
        for h in ["abc.onion", "umbrel.lan", "node.home.arpa", "mynode", "100.128.0.1", "8.8.8.8", "[2001:db8::1]"] {
            assert!(!local_host(h), "{h}");
        }
    }

    /// No setting, and settings saved before Private was the default, sync
    /// privately; a public server only when picked.
    #[test]
    fn private_unless_a_public_server_is_picked() {
        for n in [Network::Bitcoin, Network::Signet, Network::Testnet4, Network::Regtest] {
            assert_eq!(ServerConfig::default().resolve(n), ("p2p://", "tor"));
            let old: ServerConfig = serde_json::from_str(r#"{"url":"","proxy":""}"#).unwrap();
            assert_eq!(old.resolve(n), ("p2p://", "tor"));
            let public = ServerConfig { url: PUBLIC.into(), proxy: String::new(), ..Default::default() };
            assert_eq!(public.resolve(n), (default_server(n), ""));
        }
        let own = ServerConfig { url: "ssl://10.0.0.2:50002".into(), proxy: String::new(), ..Default::default() };
        assert_eq!(own.resolve(Network::Bitcoin), ("ssl://10.0.0.2:50002", ""));
    }

    /// Settings names the public server; only a server you entered gets
    /// payments to broadcast (`to_peers` in main.rs), and older settings
    /// without the box keep it unticked.
    #[test]
    fn public_host_is_named_and_entered_servers_are_told_apart() {
        assert_eq!(default_host(Network::Bitcoin), "electrum.blockstream.info");
        assert_eq!(default_host(Network::Signet), "mempool.space");
        for url in ["", PUBLIC, "p2p://"] {
            assert!(!ServerConfig { url: url.into(), ..Default::default() }.entered(), "{url}");
        }
        for url in ["tcp://electrum.mutinynet.com:50001", "bitcoind://127.0.0.1:8332", "p2p://10.0.0.2:8333"] {
            assert!(ServerConfig { url: url.into(), ..Default::default() }.entered(), "{url}");
        }
        let old: ServerConfig = serde_json::from_str(r#"{"url":"ssl://10.0.0.2:50002","proxy":""}"#).unwrap();
        assert!(!old.peers);
    }

    #[test]
    fn server_urls_are_checked() {
        let bad = |url: &str, proxy: &str| ServerConfig { url: url.into(), proxy: proxy.into(), ..Default::default() }.connect(Network::Signet).err().unwrap();
        assert!(bad("electrum.example.com:50002", "").contains("ssl://"));
        assert!(bad("ssl://electrum.example.com", "").contains("port"));
        assert!(bad("https://mempool.space/api", "socks5://127.0.0.1:9050").contains("HTTPTunnelPort"));
        assert!(bad("ssl://127.0.0.1:1", "http://127.0.0.1:8080").contains("SOCKS5"));
        // checked before the built-in Tor starts
        assert!(bad("https://esplora.example.com/api", "tor").contains("Electrum"));
        // your Bitcoin Core with Tor on: connected without starting Tor (here
        // it couldn't start: no folder for it), which only other peers need
        let core = ServerConfig { url: "bitcoind://u:p@127.0.0.1:1".into(), proxy: "tor".into(), ..Default::default() };
        assert!(matches!(core.connect(Network::Signet), Ok(Backend::Node(n)) if n.route() == p2p::Route::Tor));
        // building an Esplora client doesn't touch the network
        let esplora = ServerConfig { url: "https://mempool.space/signet/api".into(), proxy: String::new(), ..Default::default() };
        assert!(matches!(esplora.connect(Network::Signet), Ok(Backend::Esplora(_))));
    }

    #[test]
    fn server_on_another_chain_is_refused() {
        use bdk_wallet::bitcoin::constants::genesis_block;
        let g = |n: Network| genesis_block(n).block_hash();
        assert_eq!(
            network_mismatch(g(Network::Bitcoin), Network::Signet).unwrap(),
            "This server is on mainnet, but this wallet is on signet."
        );
        assert!(network_mismatch(g(Network::Signet), Network::Bitcoin).unwrap().contains("on signet"));
        assert!(network_mismatch("00".repeat(32).parse::<BlockHash>().unwrap(), Network::Bitcoin).is_some());
        for n in [Network::Signet, Network::Testnet4, Network::Regtest] {
            assert!(network_mismatch(g(n), Network::Signet).is_none(), "{n}");
        }
        assert!(network_mismatch(g(Network::Bitcoin), Network::Bitcoin).is_none());
        assert!(network_mismatch("00".repeat(32).parse::<BlockHash>().unwrap(), Network::Signet).is_none());
    }

    #[test]
    fn custom_signet_is_told_from_signet() {
        use bdk_wallet::bitcoin::constants::genesis_block;
        let h = |s: &str| s.parse::<BlockHash>().unwrap();
        let signet = genesis_block(Network::Signet).block_hash();
        // Mutinynet's block 1
        assert!(is_custom_signet(signet, h("000002855893a0a9b24eaffc5efc770558a326fee4fc10c9da22fc19cd2954f9")));
        assert!(!is_custom_signet(signet, h(SIGNET_BLOCK_1)));
        // another test network's block 1 isn't signet's either
        assert!(!is_custom_signet(genesis_block(Network::Testnet4).block_hash(), h(&"11".repeat(32))));
    }

    /// Against Mutinynet's servers: `cargo test mutinynet -- --ignored`.
    #[test]
    #[ignore]
    fn mutinynet_servers_are_custom_signet() {
        for url in ["tcp://electrum.mutinynet.com:50001", "https://mutinynet.com/api"] {
            let b = ServerConfig { url: url.into(), ..Default::default() }.connect(Network::Signet).unwrap();
            b.check_network(Network::Signet).unwrap();
            assert!(b.custom_signet().unwrap(), "{url}");
        }
        let signet = ServerConfig { url: PUBLIC.into(), ..Default::default() }.connect(Network::Signet).unwrap();
        assert!(!signet.custom_signet().unwrap());
    }

    /// A wallet that can sign for itself stands in for Goldfish here.
    fn signing_wallet() -> Wallet {
        let seed = bdk_wallet::bip39::Mnemonic::parse(
            "abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon about",
        )
        .unwrap()
        .to_seed("");
        let root = Xpriv::new_master(NetworkKind::Test, &seed).unwrap();
        Wallet::create(format!("wpkh({root}/84h/1h/0h/0/*)"), format!("wpkh({root}/84h/1h/0h/1/*)"))
            .network(Network::Signet)
            .create_wallet_no_persist()
            .unwrap()
    }

    #[test]
    fn pending_send_can_be_bumped() {
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 100_000);
        let to = "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl"; // this seed's own first address: a send to yourself
        let mut psbt = build_psbt(&mut w, to, 30_000, 1.5).unwrap();
        #[allow(deprecated)]
        let signed = w.sign(&mut psbt, SignOptions { trust_witness_utxo: true, ..Default::default() }).unwrap();
        assert!(signed);
        let (old_fee, old_input) = (psbt.fee().unwrap(), psbt.unsigned_tx.input[0].previous_output);
        let tx = psbt.extract_tx().unwrap();
        let txid = tx.compute_txid();
        w.apply_unconfirmed_txs([(tx, 2)]);

        let row = overview(&abandon_account(), &w, &Labels::default())
            .txs
            .into_iter()
            .find(|t| t.txid == txid.to_string())
            .unwrap();
        assert!(row.can_bump && !row.confirmed);
        assert!((row.fee_rate.unwrap() - 1.5).abs() < 0.2, "{:?}", row.fee_rate);

        let bump = build_bump(&mut w, &txid.to_string(), 5.0, &[]).unwrap();
        assert_eq!(bump.unsigned_tx.input[0].previous_output, old_input);
        assert!(bump.fee().unwrap() > old_fee);
        assert!(build_bump(&mut w, &txid.to_string(), 0.0, &[]).is_err());
    }

    #[test]
    fn a_send_shows_where_it_went_and_its_fee() {
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 100_000);
        let to = "tb1qw508d6qejxtdg4y5r3zarvary0c5xw7kxpjzsx"; // BIP173's, not this seed's
        let mut psbt = build_psbt(&mut w, to, 30_000, 2.0).unwrap();
        #[allow(deprecated)]
        w.sign(&mut psbt, SignOptions { trust_witness_utxo: true, ..Default::default() }).unwrap();
        let fee = psbt.fee().unwrap().to_sat();
        let tx = psbt.extract_tx().unwrap();
        let txid = tx.compute_txid().to_string();
        w.apply_unconfirmed_txs([(tx, 2)]);

        let d = tx_details(&w, &txid).unwrap();
        assert_eq!((d.fee_sat, d.height, d.confirmations), (Some(fee), None, 0));
        assert!((d.fee_rate.unwrap() - 2.0).abs() < 0.2, "{:?}", d.fee_rate);
        assert!(d.inputs.iter().all(|i| i.mine && i.sat.is_some()));
        let paid = d.outputs.iter().find(|o| o.address == to).unwrap();
        assert!(!paid.mine && paid.sat == Some(30_000));
        let change = d.outputs.iter().find(|o| o.mine).unwrap();
        assert!(change.change);
        let ins: u64 = d.inputs.iter().filter_map(|i| i.sat).sum();
        let outs: u64 = d.outputs.iter().filter_map(|o| o.sat).sum();
        assert_eq!(ins - outs, fee);
        assert!(tx_details(&w, "00").is_err());

        // the payment that funded it: in the tip's block, from outside the wallet
        let funding = w.transactions().find(|t| t.chain_position.is_confirmed()).unwrap().tx_node.txid;
        let d = tx_details(&w, &funding.to_string()).unwrap();
        assert_eq!((d.height, d.confirmations, d.fee_sat), (Some(1000), 1, None));
        assert!(!d.inputs[0].mine && d.inputs[0].sat.is_none() && !d.coinbase);
        assert!(d.outputs[0].mine && !d.outputs[0].change);
    }

    #[test]
    fn a_block_reward_is_newly_mined() {
        let mut w = signing_wallet();
        let tx = Transaction {
            version: transaction::Version::TWO,
            lock_time: absolute::LockTime::ZERO,
            input: vec![TxIn { previous_output: OutPoint::null(), ..Default::default() }],
            output: vec![TxOut {
                value: Amount::from_sat(5_000_000_000),
                script_pubkey: w.peek_address(KeychainKind::External, 0).address.script_pubkey(),
            }],
        };
        let txid = tx.compute_txid();
        // a coinbase is only ever in a block
        let block = BlockId { height: 1000, hash: "0000000000000000000000000000000000000000000000000000000000000abc".parse().unwrap() };
        let tip = w.latest_checkpoint().insert(block);
        let mut tx_update = TxUpdate::default();
        tx_update.anchors = [(ConfirmationBlockTime { block_id: block, confirmation_time: 1 }, txid)].into();
        tx_update.txs = vec![Arc::new(tx)];
        w.apply_update(Update { chain: Some(tip), tx_update, ..Default::default() }).unwrap();
        let d = tx_details(&w, &txid.to_string()).unwrap();
        assert!(d.coinbase);
        assert_eq!(d.inputs.len(), 1);
        assert!(d.inputs[0].sat.is_none() && !d.inputs[0].mine);
        assert_eq!((d.fee_sat, d.fee_rate), (None, None));
    }

    #[test]
    fn coins_on_spent_from_addresses_have_their_key_shown() {
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 100_000);
        let exposed = |w: &Wallet| overview(&abandon_account(), w, &Labels::default()).exposed_sat;
        assert_eq!(exposed(&w), 0, "a hash until it's spent from");

        // spending from address 0 shows its key, even before a block
        let to = "tb1qw508d6qejxtdg4y5r3zarvary0c5xw7kxpjzsx"; // BIP-173's, not ours
        let mut psbt = build_psbt(&mut w, to, 30_000, 1.0).unwrap();
        #[allow(deprecated)]
        let signed = w.sign(&mut psbt, SignOptions { trust_witness_utxo: true, ..Default::default() }).unwrap();
        assert!(signed);
        w.apply_unconfirmed_txs([(psbt.extract_tx().unwrap(), 2)]);
        assert_eq!(exposed(&w), 0, "the change goes to a fresh address");

        // paid again to address 0: that coin sits under a public key
        fund_for_demo(&mut w, 50_000);
        assert_eq!(exposed(&w), 50_000);
        assert_eq!(overview(&abandon_account(), &w, &Labels::default()).exposed_addresses, 1);
        let flagged: Vec<_> = coins(&w, &Labels::default()).into_iter().map(|c| (c.sat, c.exposed)).collect();
        assert!(flagged.contains(&(50_000, true)), "{flagged:?}");
        assert_eq!(flagged.iter().filter(|c| c.1).count(), 1, "{flagged:?}");
    }

    #[test]
    fn reused_addresses_are_flagged() {
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 100_000);
        let reused = |w: &mut Wallet, to: &str| {
            let psbt = build_psbt(w, to, 10_000, 1.0).unwrap();
            let r = review(w, &psbt, 1);
            (r.recipients[0].yours, r.recipients[0].reused)
        };
        // our receive address 0 got the funding; address 5 never got anything
        let funded = w.peek_address(KeychainKind::External, 0).address.to_string();
        let fresh = w.peek_address(KeychainKind::External, 5).address.to_string();
        assert_eq!(reused(&mut w, &funded), (true, true));
        assert_eq!(reused(&mut w, &fresh), (true, false));

        // BIP 173's test vectors: someone else, and someone never paid
        let to = "tb1qw508d6qejxtdg4y5r3zarvary0c5xw7kxpjzsx";
        let other = "tb1qrp33g0q5c5txsp9arysrx4k6zdkfs4nce4xj0gdcccefvpysxf3q0sl5k7";
        assert_eq!(reused(&mut w, to), (false, false));
        let mut psbt = build_psbt(&mut w, to, 30_000, 1.5).unwrap();
        #[allow(deprecated)]
        let signed = w.sign(&mut psbt, SignOptions { trust_witness_utxo: true, ..Default::default() }).unwrap();
        assert!(signed);
        let tx = psbt.extract_tx().unwrap();
        let txid = tx.compute_txid();
        w.apply_unconfirmed_txs([(tx, 2)]);
        assert_eq!(reused(&mut w, to), (false, true));
        assert_eq!(reused(&mut w, other), (false, false));

        // a fee bump pays the same recipient again by design: no warning
        let bump = build_bump(&mut w, &txid.to_string(), 5.0, &[]).unwrap();
        assert!(!review(&w, &bump, 1).recipients[0].reused);
    }

    #[test]
    fn receive_keeps_the_newest_address_until_it_is_paid() {
        let mut w = abandon_account().wallet().unwrap();
        assert_eq!(receive_address(&mut w).index, 0);
        assert_eq!(receive_address(&mut w).index, 0, "showing it again hands out nothing new");
        assert_eq!(new_receive_address(&mut w).unwrap().index, 1);
        assert_eq!(receive_address(&mut w).index, 1, "not back to the unused #0");
        assert_eq!(unused_in_a_row(&w), 2);

        // #0 gets paid: #1 is still waiting
        fund_for_demo(&mut w, 10_000);
        assert_eq!(unused_in_a_row(&w), 1);
        assert_eq!(receive_address(&mut w).index, 1);
    }

    #[test]
    fn new_addresses_stop_at_the_gap_limit() {
        let mut w = abandon_account().wallet().unwrap();
        receive_address(&mut w);
        for i in 1..GAP_LIMIT {
            assert_eq!(new_receive_address(&mut w).unwrap().index, i);
        }
        assert_eq!(unused_in_a_row(&w), GAP_LIMIT);
        assert!(new_receive_address(&mut w).is_err());
        assert_eq!(w.derivation_index(KeychainKind::External), Some(GAP_LIMIT - 1));

        // a payment to #0 makes room for one more
        fund_for_demo(&mut w, 10_000);
        assert_eq!(new_receive_address(&mut w).unwrap().index, GAP_LIMIT);
        assert!(new_receive_address(&mut w).is_err());
    }

    #[test]
    fn a_paid_newest_address_is_replaced() {
        let mut w = abandon_account().wallet().unwrap();
        fund_for_demo(&mut w, 10_000); // pays #0, as a sync would find it
        assert_eq!(unused_in_a_row(&w), 0);
        assert_eq!(receive_address(&mut w).index, 1);
    }

    fn abandon_account() -> Account {
        parse_key_export(&abandon_export()).unwrap()
    }

    /// A test cosigner: its root key and its BIP-48 multisig key export.
    fn cosigner(words: &str) -> (Xpriv, String) {
        let secp = Secp256k1::new();
        let seed = bdk_wallet::bip39::Mnemonic::parse(words).unwrap().to_seed("");
        let root = Xpriv::new_master(NetworkKind::Test, &seed).unwrap();
        let path: DerivationPath = "m/48h/1h/0h/2h".parse().unwrap();
        let xpub = Xpub::from_priv(&secp, &root.derive_priv(&secp, &path).unwrap());
        (root, format!("[{}/48h/1h/0h/2h]{xpub}", root.fingerprint(&secp)))
    }

    #[test]
    fn a_saved_wallet_opens_with_its_history() {
        let account = abandon_account();
        let mut w = account.wallet().unwrap();
        fund_for_demo(&mut w, 50_000);
        // through JSON, the way settings.json keeps it
        let json = serde_json::to_vec(&w.take_staged().unwrap()).unwrap();
        let saved: bdk_wallet::ChangeSet = serde_json::from_slice(&json).unwrap();
        let back = account.wallet_from(Some(saved.clone())).unwrap();
        assert_eq!(back.balance().total(), Amount::from_sat(50_000));
        assert_eq!(back.latest_checkpoint().block_id(), w.latest_checkpoint().block_id());
        // another wallet's history isn't used
        let other = parse_descriptor(&format!(
            "wsh(sortedmulti(2,{}))",
            three_cosigners().iter().map(|(_, k)| format!("{k}/<0;1>/*")).collect::<Vec<_>>().join(",")
        ))
        .unwrap();
        let fresh = other.wallet_from(Some(saved)).unwrap();
        assert_eq!(fresh.balance().total(), Amount::ZERO);
    }

    fn three_cosigners() -> Vec<(Xpriv, String)> {
        [
            "crew marble private differ race truly blush basket crater affair prepare unique",
            "zoo zoo zoo zoo zoo zoo zoo zoo zoo zoo zoo wrong",
            "legal winner thank year wave sausage worth useful legal winner thank yellow",
        ]
        .iter()
        .map(|w| cosigner(w))
        .collect()
    }

    #[test]
    fn multisig_from_keys_and_descriptors() {
        let c = three_cosigners();
        let keys: Vec<&str> = c.iter().map(|(_, k)| k.as_str()).collect();
        let a = multisig_from_keys(2, &keys).unwrap();
        assert_eq!((a.threshold, a.fingerprints.len(), a.network), (2, 3, Network::Signet));
        assert_eq!(a.kind(), "2 of 3 multisig");
        assert!(a.descriptor.starts_with("wsh(sortedmulti(2,[") && a.descriptor.contains("/<0;1>/*") && a.descriptor.contains('#'));

        // the same wallet in every spelling wallet apps use
        let body = a.descriptor.split('#').next().unwrap();
        for spelling in [
            a.descriptor.clone(),
            body.to_string(),
            body.replace("/<0;1>/*", "/0/*"),
            body.replace("/<0;1>/*", "/{0,1}/*"),
            body.replace("/<0;1>/*", ""),
            format!("  {}\n", a.descriptor),
        ] {
            assert_eq!(parse_wallet(&spelling).unwrap().descriptor, a.descriptor, "{spelling}");
        }

        // Goldfish's own multisig key comes as a Vpub (SLIP-132)
        let mut raw = base58::decode_check(c[0].1.split(']').nth(1).unwrap()).unwrap();
        raw[..4].copy_from_slice(&VPUB_MS);
        let vpub = format!("{}]{}", c[0].1.split(']').next().unwrap(), base58::encode_check(&raw));
        assert!(vpub.contains("]Vpub"));
        assert_eq!(multisig_from_keys(2, &[vpub.as_str(), keys[1], keys[2]]).unwrap().descriptor, a.descriptor);

        // what's refused
        let mut damaged = a.descriptor.clone();
        let last = damaged.pop().unwrap();
        damaged.push(if last == 'q' { 'p' } else { 'q' });
        assert!(parse_wallet(&damaged).unwrap_err().contains("checksum"));
        assert!(parse_wallet(&body.replace("sortedmulti", "multi")).unwrap_err().contains("sortedmulti"));
        assert!(multisig_from_keys(4, &keys).is_err());
        assert!(multisig_from_keys(2, &[keys[0], keys[0]]).unwrap_err().contains("twice"));
        let bare = keys[1].split(']').nth(1).unwrap();
        assert!(multisig_from_keys(2, &[keys[0], bare]).unwrap_err().contains("fingerprint"));
        assert!(parse_key_export(keys[0]).unwrap_err().contains("multisig"));
    }

    /// Two cosigners' keys, in either order, give the descriptor Sparrow shows
    /// for that wallet: Sparrow lists the keys by their first receive key
    /// (drongo's OutputDescriptor.sortExtendedPubKeys), and so does Dove.
    /// Connect your signers' animation: small QRs, and the descriptor back from them.
    #[test]
    fn the_descriptor_plays_in_small_parts() {
        let a = "[73c5da0a/48h/0h/0h/2h]xpub6DkFAXWQ2dHxq2vatrt9qyA3bXYU4ToWQwCHbf5XB2mSTexcHZCeKS1VZYcPoBd5X8yVcbXFHJR9R8UCVpt82VX1VhR28mCyxUFL4r6KFrf";
        let b = "[88c196bf/48h/0h/0h/2h]xpub6EsLMYNeVSDhB771PHyPNagz2H3N7sFAHUiBVPEdhKCXp7anjDkPb4Te7iR4pwmJ2ogRKi6Sga6bbs58FX9dWCGw47v5qT1vvetPM1P2JR8";
        let descriptor = multisig_from_keys(2, &[a, b]).unwrap().descriptor;
        let mut encoder = output_encoder(&descriptor).unwrap();
        let mut decoder = ur::Decoder::default();
        let mut parts = 0;
        while !decoder.complete() {
            let part = encoder.next_part().unwrap();
            assert!(part.starts_with("ur:crypto-output/"));
            // as qr_svg draws it: 33 modules a side (version 4), where 100-byte parts took 45
            let code = qrcode::QrCode::with_error_correction_level(part.to_uppercase(), qrcode::EcLevel::L).unwrap();
            assert_eq!(code.width(), 33);
            decoder.receive(&part).unwrap();
            parts += 1;
        }
        let cbor = decoder.message().unwrap().unwrap();
        assert_eq!(cbor, output_cbor(&descriptor).unwrap());
        // these bytes, played as above, were read by SeedSigner's own decoder (its decode_qr.py
        // at cffdf24) as this 2-of-2, with the first address Dove shows for it
        let hex: String = cbor.iter().map(|b| format!("{b:02x}")).collect();
        assert_eq!(hex, "d90191d90197a201020282d9012fa403582102ce6299b6f9e7ec6b0413e5267f2ae6d86a93ca256adddb58b1e70c258ba1de90045820aa255cc4649a7aa9aaf6268b61a717c9a52dabf5919de0755e1d12f7cf71cd5d06d90130a301881830f500f500f502f5021a88c196bf0304081ab5a0e811d9012fa4035821021a3bf5fbf737d0f36993fd46dc4913093beb532d654fe0dfd98bd27585dc9f29045820bba0c7ca160a870efeb940ab90d0f4284fea1b5e0d2117677e823fc37e2d576306d90130a301881830f500f500f502f5021a73c5da0a0304081a1cf29716");
        // a testnet key says so (coin info), as SeedSigner's and Sparrow's do
        let testnet = multisig_from_keys(1, &[&three_cosigners()[0].1, &three_cosigners()[1].1]).unwrap().descriptor;
        let cbor = output_cbor(&testnet).unwrap();
        assert!(cbor.windows(6).any(|w| w == [0x05, 0xd9, 0x01, 0x31, 0xa1, 0x02]));
        assert_eq!(parts, 9);

        // a PSBT plays the same way: 33 modules a side
        let mut w = abandon_account().wallet().unwrap();
        fund_for_demo(&mut w, 100_000);
        let own = w.peek_address(KeychainKind::External, 3).address.to_string();
        let psbt = build_psbt(&mut w, &own, 30_000, 2.0).unwrap();
        let mut encoder = psbt_encoder(&psbt).unwrap();
        let n = encoder.fragment_count();
        assert!(n > 3 && n <= UR_MAX_PARTS, "{n} parts");
        for _ in 0..10 * n {
            let part = encoder.next_part().unwrap().to_uppercase();
            assert_eq!(qrcode::QrCode::with_error_correction_level(&part, qrcode::EcLevel::L).unwrap().width(), 33);
        }
        // a long one takes bigger parts, up to the 256 bytes Goldfish reads, then more
        // parts, never past the 128 it accepts, up to its largest message (16384 bytes)
        for len in [1_200usize, 1_201, 5_000, 10_000, 10_240, 10_241, 11_000, 16_384] {
            let parts = len.div_ceil(fragment_len(len));
            assert!(parts <= 128 && fragment_len(len) <= 256, "{len}: {parts} parts of {}", fragment_len(len));
            assert_eq!(parts <= UR_MAX_PARTS, len <= 10_240, "{len}: {parts} parts");
        }
        assert_eq!((fragment_len(11_000), 11_000usize.div_ceil(256), 16_384 / 256), (256, 43, 64));
        // such a PSBT's parts are ones a UR decoder puts back together
        let cbor = cbor_bytes(&vec![7u8; 11_000]);
        let mut encoder = ur::Encoder::new(&cbor, fragment_len(cbor.len()), "crypto-psbt").unwrap();
        let mut decoder = ur::Decoder::default();
        while !decoder.complete() {
            decoder.receive(&encoder.next_part().unwrap()).unwrap();
        }
        assert_eq!(decoder.message().unwrap().unwrap(), cbor);
        assert_eq!((fragment_len(400), fragment_len(1_000), fragment_len(4_000)), (25, 25, 100));
    }

    #[test]
    fn keys_make_the_descriptor_sparrow_shows() {
        let a = "[73c5da0a/48h/0h/0h/2h]xpub6DkFAXWQ2dHxq2vatrt9qyA3bXYU4ToWQwCHbf5XB2mSTexcHZCeKS1VZYcPoBd5X8yVcbXFHJR9R8UCVpt82VX1VhR28mCyxUFL4r6KFrf";
        let b = "[88c196bf/48h/0h/0h/2h]xpub6EsLMYNeVSDhB771PHyPNagz2H3N7sFAHUiBVPEdhKCXp7anjDkPb4Te7iR4pwmJ2ogRKi6Sga6bbs58FX9dWCGw47v5qT1vvetPM1P2JR8";
        let sparrow = format!("wsh(sortedmulti(2,{b}/<0;1>/*,{a}/<0;1>/*))#t0vl7rhw");
        for keys in [[a, b], [b, a]] {
            let account = multisig_from_keys(2, &keys).unwrap();
            assert_eq!(account.descriptor, sparrow);
            assert_eq!(account.fingerprints, ["88c196bf", "73c5da0a"]);
        }
        // spelled as SeedSigner and Goldfish show their keys, the same descriptor
        let seedsigner = slip132(a, ZPUB_MS);
        let goldfish = slip132(b, ZPUB_MS).replace('\'', "h");
        assert_eq!(multisig_from_keys(2, &[&seedsigner, &goldfish]).unwrap().descriptor, sparrow);
        // a descriptor given whole keeps its order, text and checksum; the wallet is the same
        let other = format!("wsh(sortedmulti(2,{a}/<0;1>/*,{b}/<0;1>/*))#sa8gmy4p");
        let kept = parse_wallet(&other).unwrap();
        assert_eq!(kept.descriptor, other);
        let first = |d: &Account| d.wallet().unwrap().peek_address(KeychainKind::External, 0).address.to_string();
        assert_eq!(first(&kept), first(&parse_wallet(&sparrow).unwrap()));
    }

    #[test]
    fn multisig_backup_lists_every_cosigner() {
        let c = three_cosigners();
        let keys: Vec<&str> = c.iter().map(|(_, k)| k.as_str()).collect();
        let a = multisig_from_keys(2, &keys).unwrap();
        let b = backup_sheet(&a, "2026-11-28").unwrap();
        assert_eq!((b.threshold, b.cosigners.len(), b.network.as_str()), (2, 3, "Signet"));
        assert_eq!(b.first_address, a.wallet().unwrap().peek_address(KeychainKind::External, 0).address.to_string());
        for cs in &b.cosigners {
            assert!(cs.xpub.starts_with("tpub") && cs.path == "m/48h/1h/0h/2h", "{cs:?}");
            assert!(a.descriptor.contains(&format!("[{}/{}]{}/<0;1>/*", cs.fingerprint, &cs.path[2..], cs.xpub)));
            // each key typed is one of them, in the descriptor's order, not the order typed
            assert_eq!(keys.iter().filter(|k| k.starts_with(&format!("[{}/", cs.fingerprint))).count(), 1);
        }

        // the file is the descriptor with its checksum, and reads back as the same wallet
        assert_eq!(b.text().trim(), a.descriptor);
        assert_eq!(parse_wallet(&b.text()).unwrap().descriptor, a.descriptor);

        // the sheet: every key, the first address, the descriptor (its <0;1> escaped), no secrets
        let html = b.html();
        // keys and address come in groups of four: strip the tags to find them whole
        let plain = html.replace("<i>", "").replace("</i>", "");
        for cs in &b.cosigners {
            assert!(plain.contains(&cs.fingerprint) && plain.contains(&cs.xpub));
        }
        assert!(plain.contains(&b.first_address) && html.contains("2026-11-28") && html.contains("Sign with any 2"));
        assert!(html.contains(&a.descriptor.replace('<', "&lt;").replace('>', "&gt;")) && !html.contains("<0;1>"));
        assert!(html.contains("No seed or private key") && html.contains("only 2 of the 3 seeds") && html.contains("<svg"));
        // a seed with a passphrase needs it too, and the restored fingerprints are checked first
        assert!(html.contains("Any 2 of the 3 seeds sign, with their passphrases if any.") && html.contains("and any passphrases, hold all you need"));
        assert!(html.contains("each seed's fingerprint with its passphrase if it has one, must match this sheet"));
        assert!(html.contains(&format!("<i>{}</i><i>{}</i>", &b.cosigners[0].fingerprint[..4], &b.cosigners[0].fingerprint[4..])));
        assert!(!html.contains("tprv") && !html.contains("src=") && !html.contains("<link"));

        // n of n: no "only" line; one signer: nothing to back up
        let all = backup_sheet(&multisig_from_keys(3, &keys).unwrap(), "2026-11-28").unwrap();
        assert!(!all.html().contains("only 3 of the 3"));
        assert!(backup_sheet(&abandon_account(), "2026-11-28").is_err());
    }

    #[test]
    fn the_sheet_prints_the_descriptor_in_parts_goldfish_can_read() {
        let mut c = three_cosigners();
        c.push(cosigner("abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon about"));
        c.push(cosigner("letter advice cage absurd amount doctor acoustic avoid letter advice cage above"));
        let keys: Vec<&str> = c.iter().map(|(_, k)| k.as_str()).collect();
        for (m, n) in [(2, 3), (3, 5)] {
            // each part of the descriptor's bytes UR, a small code of its own,
            // and together they give the descriptor back
            let sheet = backup_sheet(&multisig_from_keys(m, &keys[..n]).unwrap(), "2026-12-01").unwrap();
            let html = sheet.html();
            let mut encoder = text_encoder(&sheet.descriptor).unwrap();
            let parts = encoder.fragment_count();
            assert!(parts > 1 && html.contains(&format!("1 of {parts}<")) && html.contains(&format!("{parts} of {parts}<")));
            assert!(html.contains("Scan each code, in any order, with Dove or Goldfish") && html.matches("<figure>").count() == parts);
            let mut decoder = ur::Decoder::default();
            for part in (0..parts).map(|_| encoder.next_part().unwrap()).collect::<Vec<_>>().iter().rev() {
                assert!(html.contains(&qr_svg(part).unwrap()));
                // version 10 at most: the board reads it well short of filling its view
                assert!(qrcode::QrCode::with_error_correction_level(part.to_uppercase(), qrcode::EcLevel::L).unwrap().width() <= 57);
                decoder.receive(part).unwrap();
            }
            assert_eq!(cbor_unbytes(&decoder.message().unwrap().unwrap()).unwrap(), sheet.descriptor.as_bytes());
            // Dove's own scanner reads them too, in any order, and the text links
            let mut scanner = TextScanner::default();
            let mut encoder = text_encoder(&sheet.descriptor).unwrap();
            let mut parts: Vec<String> = (0..parts).map(|_| encoder.next_part().unwrap().to_uppercase()).collect();
            parts.rotate_left(2);
            let last = parts.pop().unwrap();
            for part in &parts {
                assert_eq!(scanner.receive(part).unwrap(), None);
            }
            let text = scanner.receive(&last).unwrap().unwrap();
            assert_eq!(parse_wallet(&text).unwrap().descriptor, sheet.descriptor);
        }
    }

    #[test]
    fn the_text_scanner_passes_plain_text_and_starts_over_on_other_parts() {
        let mut scanner = TextScanner::default();
        assert_eq!(scanner.receive("  [d4ff2c22/48h/1h/0h/2h]tpubABC \n").unwrap().as_deref(), Some("[d4ff2c22/48h/1h/0h/2h]tpubABC"));
        let long = "x".repeat(450);
        let mut a = text_encoder(&long).unwrap();
        let mut b = text_encoder(&"y".repeat(450)).unwrap();
        assert_eq!(a.fragment_count(), b.fragment_count());
        assert_eq!(scanner.receive(&a.next_part().unwrap()).unwrap(), None);
        // a part of another text of the same length: that one from here on
        let mut got = None;
        for _ in 0..b.fragment_count() {
            got = scanner.receive(&b.next_part().unwrap()).unwrap();
        }
        assert_eq!(got.as_deref(), Some("y".repeat(450).as_str()));

        // a damaged part is skipped: the parts already read are kept
        let mut scanner = TextScanner::default();
        let mut c = text_encoder(&long).unwrap();
        let parts: Vec<String> = (0..c.fragment_count()).map(|_| c.next_part().unwrap()).collect();
        assert_eq!(scanner.receive(&parts[0]).unwrap(), None);
        let mut damaged = parts[1].clone();
        let at = damaged.len() - 3;
        damaged.replace_range(at..at + 1, if &damaged[at..at + 1] == "a" { "b" } else { "a" });
        assert_eq!(scanner.receive(&damaged).unwrap(), None);
        let mut got = None;
        for part in &parts[1..] {
            got = scanner.receive(part).unwrap();
        }
        assert_eq!(got.as_deref(), Some(long.as_str()));
    }

    #[test]
    fn the_text_scanner_reads_seedsigners_key() {
        use bdk_wallet::bitcoin::hex::FromHex;
        // crypto-account CBOR made with urtypes the way SeedSigner's UrXpubQrEncoder
        // does, for "abandon … about", and the same key as text from embit:
        // a multisig key, one on testnet, and a single-sig one
        let vectors = [
            ("a2011a73c5da0a0281d90191d9012fa4035821021a3bf5fbf737d0f36993fd46dc4913093beb532d654fe0dfd98bd27585dc9f29045820bba0c7ca160a870efeb940ab90d0f4284fea1b5e0d2117677e823fc37e2d576306d90130a301881830f500f500f502f5021a73c5da0a0304081a1cf29716",
             "[73c5da0a/48h/0h/0h/2h]xpub6DkFAXWQ2dHxq2vatrt9qyA3bXYU4ToWQwCHbf5XB2mSTexcHZCeKS1VZYcPoBd5X8yVcbXFHJR9R8UCVpt82VX1VhR28mCyxUFL4r6KFrf"),
            ("a2011a73c5da0a0281d90191d9012fa503582103568ea1f36051916ed1b690c39e12a8e70603b280bd30ce5f281f2918a55363aa0458201d4fbebdd967e1af714c0997d38fcf670b5ce9d301c0440bbcc3b6a20eb7721c05d90131a1020106d90130a301881830f501f500f502f5021a73c5da0a0304081abac14839",
             "[73c5da0a/48h/1h/0h/2h]tpubDFH9dgzveyD8zTbPUFuLrGmCydNvxehyNdUXKJAQN8x4aZ4j6UZqGfnqFrD4NqyaTVGKbvEW54tsvPTK2UoSbCC1PJY8iCNiwTL3RWZEheQ"),
            ("a2011a73c5da0a0281d90194d9012fa403582102707a62fdacc26ea9b63b1c197906f56ee0180d0bcf1966e1a2da34f5f3a09a9b0458204a53a0ab21b9dc95869c4e92a161194e03c0ef3ff5014ac692f433c4765490fc06d90130a301861854f500f500f5021a73c5da0a0303081a7ef32bdb",
             "[73c5da0a/84h/0h/0h]xpub6CatWdiZiodmUeTDp8LT5or8nmbKNcuyvz7WyksVFkKB4RHwCD3XyuvPEbvqAQY3rAPshWcMLoP2fMFMKHPJ4ZeZXYVUhLv1VMrjPC7PW6V"),
        ];
        for (cbor, key) in vectors {
            let cbor = Vec::<u8>::from_hex(cbor).unwrap();
            // in parts as small as SeedSigner's (4 for the first), upper case as its QR has them
            let mut encoder = ur::Encoder::new(&cbor, 30, "crypto-account").unwrap();
            assert!(encoder.fragment_count() >= 4);
            let mut scanner = TextScanner::default();
            let mut got = None;
            for _ in 0..encoder.fragment_count() {
                assert_eq!(got, None);
                got = scanner.receive(&encoder.next_part().unwrap().to_uppercase()).unwrap();
            }
            assert_eq!(got.as_deref(), Some(key));
            // cut short, it is an error, not a key
            assert!(account_key(&cbor[..100]).is_err());
        }
        // the key takes its place next to Goldfish's in a wallet
        let account = multisig_from_keys(2, &[vectors[1].1, &three_cosigners()[0].1]).unwrap();
        assert!(account.fingerprints.contains(&"73c5da0a".to_string()));
        // the single-sig key links a single-sig wallet, as Goldfish's Connect wallet key does
        let account = parse_wallet(vectors[2].1).unwrap();
        assert!(account.descriptor.starts_with("wpkh([73c5da0a/84h/0h/0h]xpub6CatW"));
        assert_eq!(account.network, Network::Bitcoin);
        // its details show the key as Goldfish does, though it was linked as an xpub
        assert_eq!(account.single_key(), Some(("m/84h/0h/0h".into(), abandon_export())));
        assert_eq!(parse_wallet(&abandon_export()).unwrap().single_key().unwrap().1, abandon_export());
        assert_eq!(multisig_from_keys(2, &[vectors[1].1, &three_cosigners()[0].1]).unwrap().single_key(), None);
        // and says what it is among multisig keys
        assert!(multisig_from_keys(2, &[vectors[2].1, vectors[0].1]).unwrap_err().contains("isn't a multisig key"));

        // not a key Dove can read: said in plain words, never as a key
        let single = vectors[2].0;
        let unreadable = [
            "a2011a73c5da0a0280".to_string(),                       // no outputs
            single.replace("d9012fa403", "d9012fa502f503"),         // is-private
            single.replace("0358210270", "0358210070"),             // 0x00 key data: a secret
            single.replace("f5021a73c5da0a", "f5021b0000000173c5da0a"), // fingerprint past 32 bits
            single[..100].to_string(),                              // cut short
        ];
        for hex in &unreadable {
            let cbor = Vec::<u8>::from_hex(hex).unwrap();
            assert_eq!(account_key(&cbor).unwrap_err(), "That QR isn't a key Dove can read.", "{hex}");
        }
        // read whole through the scanner, it says so, then starts over for the next one
        let cbor = Vec::<u8>::from_hex(&unreadable[1]).unwrap();
        let mut encoder = ur::Encoder::new(&cbor, 30, "crypto-account").unwrap();
        let mut scanner = TextScanner::default();
        for _ in 1..encoder.fragment_count() {
            assert_eq!(scanner.receive(&encoder.next_part().unwrap()).unwrap(), None);
        }
        assert!(scanner.receive(&encoder.next_part().unwrap()).is_err());
        let cbor = Vec::<u8>::from_hex(single).unwrap();
        let mut encoder = ur::Encoder::new(&cbor, 30, "crypto-account").unwrap();
        let mut got = None;
        for _ in 0..encoder.fragment_count() {
            got = scanner.receive(&encoder.next_part().unwrap()).unwrap();
        }
        assert_eq!(got.as_deref(), Some(vectors[2].1));
    }

    /// `key` with its version bytes swapped, as SLIP-132 spells it.
    fn slip132(key: &str, version: [u8; 4]) -> String {
        let (origin, xpub) = key.split_once(']').unwrap();
        let mut raw = base58::decode_check(xpub).unwrap();
        raw[..4].copy_from_slice(&version);
        format!("{}]{}", origin.replace('h', "'"), base58::encode_check(&raw))
    }

    /// Every form SeedSigner shows a key in (its encode_qr.py), read by the
    /// scanner both the single-sig and the multisig scan use.
    #[test]
    fn the_text_scanner_reads_every_key_qr_seedsigner_shows() {
        use bdk_wallet::bitcoin::hex::FromHex;
        // "abandon … about": the single-sig key and the multisig one, as above
        let single = ("a2011a73c5da0a0281d90194d9012fa403582102707a62fdacc26ea9b63b1c197906f56ee0180d0bcf1966e1a2da34f5f3a09a9b0458204a53a0ab21b9dc95869c4e92a161194e03c0ef3ff5014ac692f433c4765490fc06d90130a301861854f500f500f5021a73c5da0a0303081a7ef32bdb",
             "[73c5da0a/84h/0h/0h]xpub6CatWdiZiodmUeTDp8LT5or8nmbKNcuyvz7WyksVFkKB4RHwCD3XyuvPEbvqAQY3rAPshWcMLoP2fMFMKHPJ4ZeZXYVUhLv1VMrjPC7PW6V", ZPUB);
        let multi = ("a2011a73c5da0a0281d90191d9012fa4035821021a3bf5fbf737d0f36993fd46dc4913093beb532d654fe0dfd98bd27585dc9f29045820bba0c7ca160a870efeb940ab90d0f4284fea1b5e0d2117677e823fc37e2d576306d90130a301881830f500f500f502f5021a73c5da0a0304081a1cf29716",
             "[73c5da0a/48h/0h/0h/2h]xpub6DkFAXWQ2dHxq2vatrt9qyA3bXYU4ToWQwCHbf5XB2mSTexcHZCeKS1VZYcPoBd5X8yVcbXFHJR9R8UCVpt82VX1VhR28mCyxUFL4r6KFrf", ZPUB_MS);
        for (cbor, key, version) in [single, multi] {
            let cbor = Vec::<u8>::from_hex(cbor).unwrap();
            let mut scans: Vec<(String, Vec<String>)> = Vec::new();
            // the UR at each density (10, 30 and 120 bytes a part), upper case,
            // from the first part and from wherever the camera happens to start
            for (len, skip) in [(10, 0), (10, 57), (30, 0), (30, 206), (120, 0), (120, 3)] {
                let mut encoder = ur::Encoder::new(&cbor, len, "crypto-account").unwrap();
                let parts: Vec<String> = (0..skip + 4 * encoder.fragment_count() + 20)
                    .map(|_| encoder.next_part().unwrap().to_uppercase())
                    .skip(skip)
                    .collect();
                scans.push((format!("ur in {len}-byte parts from part {}", skip + 1), parts));
            }
            // the UR as one QR, not animated
            scans.push(("ur in one QR".into(), vec![ur::encode(&cbor, &ur::Type::Custom("crypto-account")).to_uppercase()]));
            // static: one QR with the key's text, ' for h and zpub or Zpub
            let text = slip132(key, version);
            assert!(text.contains("/0']") || text.contains("/2']"));
            scans.push(("static".into(), vec![text.clone()]));
            // Specter legacy: the text in pXofY pieces at each density, from any piece on
            for len in [40, 65, 90] {
                let chars: Vec<char> = text.chars().collect();
                let n = chars.len().div_ceil(len);
                assert!(n > 1);
                let mut pieces: Vec<String> = chars
                    .chunks(len)
                    .enumerate()
                    .map(|(i, c)| format!("p{}of{n} {}", i + 1, c.iter().collect::<String>()))
                    .collect();
                scans.push((format!("legacy in {n} pieces"), pieces.clone()));
                pieces.rotate_left(1);
                scans.push((format!("legacy in {n} pieces from the second"), pieces));
            }
            for (name, parts) in scans {
                let mut scanner = TextScanner::default();
                let mut got = None;
                for part in &parts {
                    got = scanner.receive(part).unwrap_or_else(|e| panic!("{name}: {e}"));
                    if got.is_some() {
                        break;
                    }
                }
                let got = got.unwrap_or_else(|| panic!("{name}: never whole"));
                // the same text whichever way it was shown: h and xpub
                assert_eq!(got, key, "{name}");
                // the same wallet as from the key spelled plainly
                if version == ZPUB {
                    let account = parse_wallet(&got).unwrap_or_else(|e| panic!("{name}: {e}"));
                    assert_eq!(account.descriptor, parse_wallet(key).unwrap().descriptor, "{name}");
                    assert!(account.descriptor.starts_with("wpkh([73c5da0a/84h/0h/0h]xpub"), "{name}");
                    assert_eq!(account.network, Network::Bitcoin, "{name}");
                } else {
                    let cosigner = format!("[5c9e228d/48h/0h/0h/2h]{}", single.1.split_once(']').unwrap().1);
                    let account = multisig_from_keys(2, &[&got, &cosigner]).unwrap_or_else(|e| panic!("{name}: {e}"));
                    assert_eq!(account.descriptor, multisig_from_keys(2, &[key, &cosigner]).unwrap().descriptor, "{name}");
                    assert!(account.descriptor.contains("[73c5da0a/48h/0h/0h/2h]xpub"), "{name}");
                }
            }
        }
        // a second key's pieces after half of the first: it starts over with them
        let mut scanner = TextScanner::default();
        assert_eq!(scanner.receive("p1of3 [73c5").unwrap(), None);
        assert_eq!(scanner.receive("p2of2 cd").unwrap(), None);
        // pieces that make no key are read once more from the newest on, then handed on as they are
        assert_eq!(scanner.receive("p1of2 ab").unwrap(), None);
        assert_eq!(scanner.receive("p2of2 cd").unwrap().as_deref(), Some("abcd"));
        // a piece of one key, then another key in as many pieces: the stale piece
        // doesn't end the scan as a broken key; the key shown now is read whole
        let pieces = |key: &str, version| -> Vec<String> {
            let chars: Vec<char> = slip132(key, version).chars().collect();
            let n = chars.len().div_ceil(40);
            chars.chunks(40).enumerate().map(|(i, c)| format!("p{}of{n} {}", i + 1, c.iter().collect::<String>())).collect()
        };
        let (first, second) = (pieces(single.1, ZPUB), pieces(multi.1, ZPUB_MS));
        assert_eq!((first.len(), second.len()), (4, 4));
        assert_eq!(scanner.receive(&first[3]).unwrap(), None);
        for piece in &second[..3] {
            assert_eq!(scanner.receive(piece).unwrap(), None);
        }
        assert_eq!(scanner.receive(&second[3]).unwrap(), None);
        assert_eq!(scanner.receive(&second[0]).unwrap(), None);
        assert_eq!(scanner.receive(&second[1]).unwrap().as_deref(), Some(multi.1));
        // Goldfish's own keys and a descriptor stay as they are shown
        for text in [
            slip132(single.1, ZPUB).replace('\'', "h"),
            format!("wsh(sortedmulti(1,{}/<0;1>/*))", slip132(multi.1, ZPUB_MS)),
            "it's not a key".to_string(),
        ] {
            assert_eq!(scanner.receive(&text).unwrap(), Some(text));
        }
        // text that only looks like a piece is text
        assert_eq!(scanner.receive("p4of3 x").unwrap().as_deref(), Some("p4of3 x"));
    }

    /// SeedSigner's own output (its encode_qr.py at cffdf24, for "abandon …
    /// about"): Static, Specter legacy and UR, at each QR density, single-sig
    /// and multisig, mainnet and testnet, the animated ones from the 8th part on.
    #[test]
    fn the_text_scanner_reads_seedsigners_own_key_qrs() {
        #[derive(serde::Deserialize)]
        struct Scan {
            name: String,
            multisig: bool,
            testnet: bool,
            parts: Vec<String>,
        }
        let scans: Vec<Scan> = serde_json::from_str(include_str!("../tests/fixtures/seedsigner_keys.json")).unwrap();
        assert_eq!(scans.len(), 36);
        let read = |scan: &Scan| {
            let mut scanner = TextScanner::default();
            for part in &scan.parts {
                if let Some(text) = scanner.receive(part).unwrap_or_else(|e| panic!("{}: {e}", scan.name)) {
                    return text;
                }
            }
            panic!("{}: never whole", scan.name)
        };
        // the wallet a scan links: single-sig as Scan QR does, multisig with a second cosigner
        let wallet = |scan: &Scan, text: &str| {
            if !scan.multisig {
                return parse_wallet(text).unwrap_or_else(|e| panic!("{}: {e}", scan.name));
            }
            let coin = if scan.testnet { 1 } else { 0 };
            let cosigner = scans.iter().find(|s| !s.multisig && s.testnet == scan.testnet).unwrap();
            let cosigner = format!("[5c9e228d/48h/{coin}h/0h/2h]{}", read(cosigner).split_once(']').unwrap().1);
            multisig_from_keys(2, &[text, &cosigner]).unwrap_or_else(|e| panic!("{}: {e}", scan.name))
        };
        for scan in &scans {
            let text = read(scan);
            let account = wallet(scan, &text);
            // the same wallet as from the key SeedSigner shows as plain text
            let plain = scans.iter().find(|s| s.parts.len() == 1 && s.parts[0].starts_with('[') && (s.multisig, s.testnet) == (scan.multisig, scan.testnet)).unwrap();
            // and the very same text, whichever way SeedSigner showed it: h and xpub or tpub
            assert_eq!(text, read(plain), "{}", scan.name);
            assert!(!text.contains('\'') && (text.contains("]xpub") || text.contains("]tpub")), "{}: {text}", scan.name);
            // the single-sig wallet's descriptor is the one Sparrow shows for this seed
            if (scan.multisig, scan.testnet) == (false, false) {
                assert_eq!(account.descriptor, "wpkh([73c5da0a/84h/0h/0h]xpub6CatWdiZiodmUeTDp8LT5or8nmbKNcuyvz7WyksVFkKB4RHwCD3XyuvPEbvqAQY3rAPshWcMLoP2fMFMKHPJ4ZeZXYVUhLv1VMrjPC7PW6V/<0;1>/*)#qf45pmyh", "{}", scan.name);
            }
            assert_eq!(account.descriptor, wallet(plain, &plain.parts[0]).descriptor, "{}", scan.name);
            assert_eq!(account.network, if scan.testnet { Network::Signet } else { Network::Bitcoin }, "{}", scan.name);
            let path = match (scan.multisig, scan.testnet) {
                (false, false) => "wpkh([73c5da0a/84h/0h/0h]xpub",
                (false, true) => "wpkh([73c5da0a/84h/1h/0h]tpub",
                (true, false) => "[73c5da0a/48h/0h/0h/2h]xpub",
                (true, true) => "[73c5da0a/48h/1h/0h/2h]tpub",
            };
            assert!(account.descriptor.contains(path), "{}: {}", scan.name, account.descriptor);
        }
    }

    #[test]
    fn two_of_three_collects_signatures() {
        let secp = Secp256k1::new();
        let c = three_cosigners();
        let keys: Vec<&str> = c.iter().map(|(_, k)| k.as_str()).collect();
        let a = multisig_from_keys(2, &keys).unwrap();
        let mut w = a.wallet().unwrap();
        fund_for_demo(&mut w, 100_000);
        let mut psbt = build_psbt(&mut w, "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl", 30_000, 2.0).unwrap();

        let signed_by = |root: &Xpriv, base: &Psbt| {
            let mut p = base.clone();
            p.sign(root, &secp).unwrap();
            p
        };
        let first = signed_by(&c[0].0, &psbt);
        let (sigs, tx) = add_signatures(&w, &mut psbt, first.clone(), a.threshold).unwrap();
        assert!(tx.is_none());
        assert_eq!((sigs.have, sigs.needed), (1, 2));
        assert_eq!(sigs.signers, vec![c[0].0.fingerprint(&secp).to_string()]);
        // the same signature again changes nothing
        assert_eq!(add_signatures(&w, &mut psbt, first, a.threshold).unwrap().0.have, 1);

        let third = signed_by(&c[2].0, &psbt);
        let (sigs, tx) = add_signatures(&w, &mut psbt, third, a.threshold).unwrap();
        assert_eq!(sigs.have, 2);
        assert_eq!(tx.unwrap().input[0].witness.len(), 4); // empty, two signatures, the script
    }


    #[test]
    fn a_send_to_yourself_is_not_change() {
        let mut w = abandon_account().wallet().unwrap();
        fund_for_demo(&mut w, 100_000);
        let own = w.peek_address(KeychainKind::External, 3).address.to_string();
        let psbt = build_psbt(&mut w, &own, 10_000, 1.0).unwrap();
        let r = review(&w, &psbt, 1);
        assert_eq!(r.recipients.len(), 1);
        assert_eq!((r.recipients[0].sat, r.recipients[0].yours), (10_000, true));
        assert!(r.change_sat > 0 && r.change_sat < 90_000);
    }


    #[test]
    fn too_small_and_too_much_say_so() {
        let mut w = abandon_account().wallet().unwrap();
        fund_for_demo(&mut w, 100_000);
        let to = w.peek_address(KeychainKind::External, 1).address.to_string(); // P2WPKH: dust below 294
        assert!(build_psbt(&mut w, &to, 100, 1.0).unwrap_err().contains("₿294"));
        assert!(build_psbt(&mut w, &to, 294, 1.0).is_ok());
        assert!(build_psbt(&mut w, &to, 200_000, 1.0).unwrap_err().starts_with("Not enough bitcoin"));
    }


    #[test]
    fn only_address_kinds_in_use_are_paid() {
        let mut w = abandon_account().wallet().unwrap();
        fund_for_demo(&mut w, 100_000);
        let net = w.network();
        let segwit = |version: u8, len: usize| {
            let mut s = vec![if version == 0 { 0 } else { 0x50 + version }, len as u8];
            s.extend(vec![0x4e; len]);
            Address::from_script(&ScriptBuf::from_bytes(s), net).unwrap().to_string()
        };
        // version 2 and 16, version 1 that isn't taproot's 32 bytes, pay-to-anchor
        let anchor = Address::from_script(&ScriptBuf::from_bytes(vec![0x51, 2, 0x4e, 0x73]), net).unwrap().to_string();
        for to in [segwit(2, 32), segwit(16, 2), segwit(1, 20), anchor] {
            assert!(build_psbt(&mut w, &to, 10_000, 1.0).unwrap_err().contains("doesn't use yet"), "{to}");
            assert!(build_spend(&mut w, &to, None, 1.0, &[], &[]).unwrap_err().contains("doesn't use yet"), "{to}");
        }
        let p2pkh = Address::from_script(&ScriptBuf::from_bytes([&[0x76, 0xa9, 20][..], &[0x44; 20], &[0x88, 0xac]].concat()), net).unwrap().to_string();
        let p2sh = Address::from_script(&ScriptBuf::from_bytes([&[0xa9, 20][..], &[0x55; 20], &[0x87]].concat()), net).unwrap().to_string();
        for to in [segwit(0, 20), segwit(0, 32), segwit(1, 32), p2pkh, p2sh] {
            assert!(build_psbt(&mut w, &to, 10_000, 1.0).is_ok(), "{to}");
        }
    }

    #[test]
    fn a_pending_send_to_an_unused_address_kind_isnt_sped_up() {
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 100_000);
        let to = "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl"; // someone else
        // as another app on the same wallet might have sent it: to version 2
        let mut psbt = build_psbt(&mut w, to, 30_000, 1.5).unwrap();
        let paid = to.parse::<Address<_>>().unwrap().assume_checked().script_pubkey();
        let out = psbt.unsigned_tx.output.iter_mut().find(|o| o.script_pubkey == paid).unwrap();
        out.script_pubkey = ScriptBuf::from_bytes([&[0x52, 32][..], &[0x4e; 32]].concat());
        #[allow(deprecated)]
        let signed = w.sign(&mut psbt, SignOptions { trust_witness_utxo: true, ..Default::default() }).unwrap();
        assert!(signed);
        let tx = psbt.extract_tx().unwrap();
        let txid = tx.compute_txid();
        w.apply_unconfirmed_txs([(tx, 2)]);
        assert!(build_bump(&mut w, &txid.to_string(), 5.0, &[]).unwrap_err().contains("doesn't use yet"));
    }

    #[test]
    fn a_bad_signature_is_refused() {
        let secp = Secp256k1::new();
        let c = three_cosigners();
        let keys: Vec<&str> = c.iter().map(|(_, k)| k.as_str()).collect();
        let a = multisig_from_keys(2, &keys).unwrap();
        let mut w = a.wallet().unwrap();
        fund_for_demo(&mut w, 100_000);
        let mut psbt = build_psbt(&mut w, "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl", 30_000, 2.0).unwrap();
        let mut signed = psbt.clone();
        signed.sign(&c[0].0, &secp).unwrap();
        // the same signature, claimed for another cosigner's key
        let (_, sig) = signed.inputs[0].partial_sigs.iter().next().map(|(k, v)| (*k, *v)).unwrap();
        let other = *signed.inputs[0].bip32_derivation.keys().find(|k| !signed.inputs[0].partial_sigs.keys().any(|p| p.inner == **k)).unwrap();
        signed.inputs[0].partial_sigs.clear();
        signed.inputs[0].partial_sigs.insert(bdk_wallet::bitcoin::PublicKey::new(other), sig);
        assert!(add_signatures(&w, &mut psbt, signed, 2).unwrap_err().contains("doesn't check out"));
        assert!(psbt.inputs[0].partial_sigs.is_empty(), "nothing merged");
    }

    #[test]
    fn several_coins_carry_their_previous_transactions() {
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 100_000);
        fund_for_demo(&mut w, 50_000);
        let to = "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl";
        // both coins: each input with the transaction that made its coin
        let both = build_psbt(&mut w, to, 120_000, 1.0).unwrap();
        assert_eq!(both.inputs.len(), 2);
        for (input, txin) in both.inputs.iter().zip(&both.unsigned_tx.input) {
            let prev = input.non_witness_utxo.as_ref().expect("Goldfish refuses several coins without them");
            assert_eq!(prev.compute_txid(), txin.previous_output.txid);
        }
        // one coin: its amount is in its only signature, the QR stays small
        let one = build_psbt(&mut w, to, 30_000, 1.0).unwrap();
        assert_eq!(one.inputs.len(), 1);
        assert!(one.inputs[0].non_witness_utxo.is_none());
    }

    #[test]
    fn dust_is_frozen_and_frozen_coins_stay_put() {
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 100_000);
        fund_for_demo(&mut w, 50_000);
        fund_for_demo(&mut w, 600);
        let to = "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl";
        let mut labels = Labels::default();
        let c = coins(&w, &labels);
        let flags = |c: &[Coin]| c.iter().map(|c| (c.sat, c.dust, c.frozen)).collect::<Vec<_>>();
        assert_eq!(flags(&c), [(100_000, false, false), (50_000, false, false), (600, true, true)]);
        let dust = c[2].outpoint.clone();
        // sending everything leaves the dust where it is
        let frozen = frozen_coins(&w, &labels);
        let all = build_spend(&mut w, to, None, 1.0, &[], &frozen).unwrap();
        assert_eq!(all.unsigned_tx.input.len(), 2);
        assert!(all.unsigned_tx.input.iter().all(|i| i.previous_output.to_string() != dust));
        // and it can't be picked
        let frozen = frozen_coins(&w, &labels);
        let e = build_spend(&mut w, to, Some(10_000), 1.0, &[dust.clone()], &frozen).unwrap_err();
        assert!(e.contains("frozen"), "{e}");
        // unfrozen by hand it's spendable, still marked as dust
        labels.set_spendable(&dust, true).unwrap();
        assert_eq!(flags(&coins(&w, &labels))[2], (600, true, false));
        // any coin can be frozen: then Dove has only the small one
        labels.set_spendable(&c[0].outpoint, false).unwrap();
        let frozen = frozen_coins(&w, &labels);
        let e = build_spend(&mut w, to, Some(80_000), 1.0, &[], &frozen).unwrap_err();
        assert!(e.starts_with("Not enough bitcoin") && e.contains("the coins that aren't frozen have"), "{e}");
        // dust Dove froze by itself goes out frozen; unfrozen by hand, as it is
        assert!(labels_file(&w, &labels).contains(&format!(r#"{{"type":"output","ref":"{dust}","spendable":true}}"#)));
        let fresh = Labels::default();
        assert!(labels_file(&w, &fresh).contains(&format!(r#"{{"type":"output","ref":"{dust}","spendable":false}}"#)));
        assert!(fresh.is_empty(), "the wallet's own labels stay as they are");
        // a tiny coin to a fresh address is someone you gave it to
        fund_address(&mut w, 5, 700);
        assert!(coins(&w, &labels).iter().any(|c| (c.sat, c.dust, c.frozen) == (700, false, false)));
        // BIP-329's spendable, as Sparrow writes it, goes out with the labels
        let out = labels.export();
        assert!(out.contains(&format!(r#"{{"type":"output","ref":"{}","spendable":false}}"#, c[0].outpoint)), "{out}");
        let mut again = Labels::default();
        again.import(&out, None).unwrap();
        assert_eq!(again.spendable(&c[0].outpoint), Some(false));
        assert!(labels.set_spendable("nope", false).is_err());
    }

    #[test]
    fn speeding_up_never_adds_a_frozen_coin() {
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 100_000);
        fund_for_demo(&mut w, 50_000);
        let mut labels = Labels::default();
        let c = coins(&w, &labels);
        labels.set_spendable(&c[1].outpoint, false).unwrap();
        let frozen = frozen_coins(&w, &labels);
        assert_eq!(frozen, [c[1].outpoint.parse::<OutPoint>().unwrap()]);
        // almost all of the big coin: little change left for a higher fee
        let to = "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl";
        let mut psbt = build_spend(&mut w, to, Some(99_000), 1.0, &[], &frozen).unwrap();
        assert_eq!(psbt.unsigned_tx.input.len(), 1);
        #[allow(deprecated)]
        w.sign(&mut psbt, SignOptions { trust_witness_utxo: true, ..Default::default() }).unwrap();
        let tx = psbt.extract_tx().unwrap();
        let txid = tx.compute_txid().to_string();
        w.apply_unconfirmed_txs([(tx, 1)]);
        // the frozen coin could pay it, but stays where it is
        let e = build_bump(&mut w, &txid, 20.0, &frozen).unwrap_err();
        assert!(e.starts_with("Not enough bitcoin"), "{e}");
        // unfrozen, it's what pays the higher fee
        let bump = build_bump(&mut w, &txid, 20.0, &[]).unwrap();
        assert_eq!(bump.unsigned_tx.input.len(), 2);
    }

    #[test]
    fn send_refuses_a_lookalike_of_an_address_paid() {
        use bdk_wallet::bitcoin::hashes::Hash;
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 100_000);
        let paid = "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl";
        let mut psbt = build_spend(&mut w, paid, Some(30_000), 1.0, &[], &[]).unwrap();
        #[allow(deprecated)]
        w.sign(&mut psbt, SignOptions { trust_witness_utxo: true, ..Default::default() }).unwrap();
        w.apply_unconfirmed_txs([(psbt.extract_tx().unwrap(), 1)]);
        // Grind a decoy as a scammer would: the paid address's first bytes
        // (its first 4 characters after tb1q), then other bytes until the
        // checksum ends in the same 3 characters.
        let program = paid.parse::<Address<_>>().unwrap().assume_checked().script_pubkey().as_bytes()[2..].to_vec();
        let decoy = (0u32..)
            .map(|n| {
                let mut p = [0xa5; 20];
                p[..3].copy_from_slice(&program[..3]);
                p[16..].copy_from_slice(&n.to_be_bytes());
                let hash = bdk_wallet::bitcoin::WPubkeyHash::from_byte_array(p);
                Address::from_script(&ScriptBuf::new_p2wpkh(&hash), Network::Signet).unwrap().to_string()
            })
            .find(|a| a != paid && a.ends_with(&paid[paid.len() - 3..]))
            .unwrap();
        assert_eq!(decoy[..8], paid[..8]);
        assert_ne!(decoy[8..20], paid[8..20], "the middle is another address's");
        let e = build_spend(&mut w, &decoy, Some(10_000), 1.0, &[], &[]).unwrap_err();
        assert!(e.starts_with(&format!("This address looks like {paid}")), "{e}");
        // the real one is fine to pay again
        assert!(build_spend(&mut w, paid, Some(10_000), 1.0, &[], &[]).is_ok());
    }

    #[test]
    fn lookalike_addresses_are_refused() {
        let real = "bc1qar0srrr7xfkvy5l643lydnw9re59gtzzwf5mdq";
        // same first and last characters, different middle: a poisoning decoy
        assert!(looks_alike(real, "bc1qar0sxxxxxxxxxxxxxxxxxxxxxxxxxxxzwf5mdq"));
        assert!(looks_alike(real, "bc1qxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxzwf5mdq"), "the last 7 alone");
        assert!(!looks_alike(real, real), "the same address isn't a lookalike");
        assert!(!looks_alike(real, "bc1qxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxmdq"), "3 by chance");
        // bc1q itself counts for nothing
        assert!(!looks_alike(real, "bc1qzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"));
        assert!(!looks_alike(real, "bc1par0srrr7xfkvy5l643lydnw9re59gtzzwf5mdq"), "another kind");
        assert!(looks_alike("1BoatSLRHtKNngkdXEeobR76b53LETtpyT", "1BoatxxxxxxxxxxxxxxxxxxxxxxxxxtpyT"));
        // base58: a character short, or another letter case, still looks alike
        assert!(looks_alike("1BoatSLRHtKNngkdXEeobR76b53LETtpyT", "1BoatxxxxxxxxxxxxxxxxxxxxxxxxtpyT"));
        assert!(looks_alike("1BoatSLRHtKNngkdXEeobR76b53LETtpyT", "1boatSLRHtKNngkdXEeobR76b53LETtpyT"));
        // bech32 in capitals is the same address
        assert!(!looks_alike(real, &real.to_uppercase()));

        // the wallet's own address and one it paid are known; a stranger's isn't
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 100_000);
        let paid = "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl";
        let mut psbt = build_spend(&mut w, paid, Some(30_000), 1.0, &[], &[]).unwrap();
        #[allow(deprecated)]
        w.sign(&mut psbt, SignOptions { trust_witness_utxo: true, ..Default::default() }).unwrap();
        w.apply_unconfirmed_txs([(psbt.extract_tx().unwrap(), 1)]);
        let ours = w.peek_address(KeychainKind::External, 0).address;
        let addr = |s: &str| s.parse::<Address<_>>().unwrap().assume_checked();
        assert_eq!(lookalike(&w, &addr(paid)), None, "paying it again is fine");
        assert_eq!(lookalike(&w, &ours), None);
        assert_eq!(lookalike(&w, &addr("tb1qw508d6qejxtdg4y5r3zarvary0c5xw7kxpjzsx")), None);
    }

    #[test]
    fn picked_coins_are_the_only_ones_spent() {
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 100_000);
        fund_for_demo(&mut w, 50_000);
        let to = "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl";
        let c = coins(&w, &Labels::default());
        assert_eq!(c.iter().map(|c| c.sat).collect::<Vec<_>>(), [100_000, 50_000], "biggest first");
        // left alone, the wallet would take the big one
        let small = &c[1].outpoint;
        let psbt = build_spend(&mut w, to, Some(30_000), 1.0, &[small.clone()], &[]).unwrap();
        assert_eq!(psbt.unsigned_tx.input.len(), 1);
        assert_eq!(&psbt.unsigned_tx.input[0].previous_output.to_string(), small);
        // and no more than them, even when they're not enough
        let e = build_spend(&mut w, to, Some(80_000), 1.0, &[small.clone()], &[]).unwrap_err();
        assert!(e.contains("the coins you picked have ₿50000"), "{e}");
        let gone = format!("{}:0", "00".repeat(32));
        assert!(build_spend(&mut w, to, Some(10_000), 1.0, &[gone], &[]).unwrap_err().contains("spent or gone"));
    }

    #[test]
    fn consolidating_sends_everything_to_yourself() {
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 100_000);
        fund_for_demo(&mut w, 50_000);
        fund_for_demo(&mut w, 20_000);
        let own = receive_address(&mut w).address.to_string();
        // all of them, nothing back as change
        let all = build_spend(&mut w, &own, None, 1.0, &[], &[]).unwrap();
        assert_eq!((all.unsigned_tx.input.len(), all.unsigned_tx.output.len()), (3, 1));
        let r = review(&w, &all, 1);
        assert_eq!((r.recipients[0].yours, r.change_sat), (true, 0));
        assert_eq!(r.recipients[0].sat + r.fee_sat, 170_000);
        // just the two picked
        let c = coins(&w, &Labels::default());
        let two = [c[1].outpoint.clone(), c[2].outpoint.clone()];
        let some = build_spend(&mut w, &own, None, 1.0, &two, &[]).unwrap();
        assert_eq!((some.unsigned_tx.input.len(), some.unsigned_tx.output.len()), (2, 1));
        assert_eq!(some.unsigned_tx.output[0].value.to_sat() + some.fee().unwrap().to_sat(), 70_000);
    }

    #[test]
    fn a_send_of_everything_can_be_sped_up() {
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 100_000);
        fund_for_demo(&mut w, 50_000);
        let own = receive_address(&mut w).address.to_string();
        let mut psbt = build_spend(&mut w, &own, None, 1.0, &[], &[]).unwrap();
        let sent = psbt.unsigned_tx.output[0].value.to_sat();
        #[allow(deprecated)]
        let signed = w.sign(&mut psbt, SignOptions { trust_witness_utxo: true, ..Default::default() }).unwrap();
        assert!(signed);
        let tx = psbt.extract_tx().unwrap();
        let txid = tx.compute_txid();
        w.apply_unconfirmed_txs([(tx, 1)]);
        let bump = build_bump(&mut w, &txid.to_string(), 5.0, &[]).unwrap();
        assert_eq!((bump.unsigned_tx.input.len(), bump.unsigned_tx.output.len()), (2, 1));
        assert!(bump.unsigned_tx.output[0].value.to_sat() < sent, "the higher fee comes out of it");
        assert!(build_bump(&mut w, &txid.to_string(), 5000.0, &[]).unwrap_err().contains("can't be sped up"));
    }

    #[test]
    fn a_payment_without_change_keeps_its_amount_when_sped_up() {
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 100_000);
        let to = "tb1qw508d6qejxtdg4y5r3zarvary0c5xw7kxpjzsx"; // BIP173's: not this wallet's
        // all of it: one output, no change, like a payment whose change was dust
        let mut psbt = build_spend(&mut w, to, None, 1.0, &[], &[]).unwrap();
        #[allow(deprecated)]
        let signed = w.sign(&mut psbt, SignOptions { trust_witness_utxo: true, ..Default::default() }).unwrap();
        assert!(signed);
        let tx = psbt.extract_tx().unwrap();
        let txid = tx.compute_txid();
        w.apply_unconfirmed_txs([(tx, 1)]);
        assert!(build_bump(&mut w, &txid.to_string(), 5.0, &[]).unwrap_err().starts_with("Not enough bitcoin"));
    }

    #[test]
    fn all_of_too_little_says_so() {
        let mut w = signing_wallet();
        fund_for_demo(&mut w, 500);
        let to = "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl";
        assert_eq!(build_spend(&mut w, to, None, 5.0, &[], &[]).unwrap_err(), "That's too small to send once the fee is paid.");
    }

    #[test]
    fn a_cosigner_signs_from_a_file() {
        let secp = Secp256k1::new();
        let c = three_cosigners();
        let keys: Vec<&str> = c.iter().map(|(_, k)| k.as_str()).collect();
        let mut w = multisig_from_keys(2, &keys).unwrap().wallet().unwrap();
        fund_for_demo(&mut w, 100_000);
        let mut psbt = build_psbt(&mut w, "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl", 30_000, 2.0).unwrap();
        assert!(psbt.inputs[0].non_witness_utxo.is_none());
        let export = psbt_for_export(&w, &psbt);
        assert!(export.inputs[0].non_witness_utxo.is_some(), "the previous transaction, for Trezor and Ledger");
        // read back as a binary file, base64 and hex
        assert_eq!(signed_from_file(&export.serialize(), &psbt).unwrap(), export);
        assert_eq!(signed_from_file(format!("{}\n", psbt_base64(&export)).as_bytes(), &psbt).unwrap(), export);
        let hex: String = export.serialize().iter().map(|b| format!("{b:02x}")).collect();
        assert_eq!(signed_from_file(hex.as_bytes(), &psbt).unwrap(), export);
        assert_eq!(signed_from_file(b"hello", &psbt).unwrap_err(), "That file isn't a signed transaction.");
        let mut signed = export;
        signed.sign(&c[1].0, &secp).unwrap();
        let (sigs, tx) = add_signatures(&w, &mut psbt, signed, 2).unwrap();
        assert_eq!((sigs.have, tx.is_none()), (1, true));
        assert!(psbt.inputs[0].non_witness_utxo.is_none(), "the next QR stays small");
    }

    /// Sparrow (or a Coldcard) adds the last signature and finalizes: the
    /// finished inputs count, after their signatures are checked.
    #[test]
    fn a_finalized_psbt_or_transaction_completes_the_signatures() {
        let secp = Secp256k1::new();
        let c = three_cosigners();
        let keys: Vec<&str> = c.iter().map(|(_, k)| k.as_str()).collect();
        let mut w = multisig_from_keys(2, &keys).unwrap().wallet().unwrap();
        fund_for_demo(&mut w, 100_000);
        let unsigned = build_psbt(&mut w, "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl", 30_000, 2.0).unwrap();
        let mut first = unsigned.clone();
        first.sign(&c[0].0, &secp).unwrap();
        let mut ours = unsigned.clone();
        add_signatures(&w, &mut ours, first, 2).unwrap();
        // the other wallet signs and finalizes: no partial signatures left
        let mut finished = ours.clone();
        finished.sign(&c[1].0, &secp).unwrap();
        assert!(w.finalize_psbt(&mut finished, SignOptions { trust_witness_utxo: true, ..Default::default() }).unwrap());
        assert!(finished.inputs[0].partial_sigs.is_empty());
        let tx = finished.clone().extract_tx().unwrap();
        let (sigs, done) = add_signatures(&w, &mut ours.clone(), finished.clone(), 2).unwrap();
        assert_eq!(sigs.have, 2);
        assert_eq!(done.unwrap().compute_wtxid(), tx.compute_wtxid());
        // the finished transaction as a file (Coldcard's .txn), hex
        let hex: String = bdk_wallet::bitcoin::consensus::encode::serialize(&tx).iter().map(|b| format!("{b:02x}")).collect();
        let from_txn = signed_from_file(hex.as_bytes(), &unsigned).unwrap();
        let (sigs, done) = add_signatures(&w, &mut ours.clone(), from_txn, 2).unwrap();
        assert_eq!((sigs.have, done.unwrap().compute_wtxid()), (2, tx.compute_wtxid()));
        // the signatures in the wrong order: rebuilt from our script, it still completes
        let mut swapped = finished.clone();
        let mut items: Vec<Vec<u8>> = swapped.inputs[0].final_script_witness.as_ref().unwrap().to_vec();
        items.swap(1, 2);
        swapped.inputs[0].final_script_witness = Some(items.into());
        let (_, done) = add_signatures(&w, &mut ours.clone(), swapped, 2).unwrap();
        assert_eq!(done.unwrap().compute_wtxid(), tx.compute_wtxid());
        // a finalized witness with a signature that doesn't check out is refused
        let mut forged = finished;
        let mut items: Vec<Vec<u8>> = forged.inputs[0].final_script_witness.as_ref().unwrap().to_vec();
        let n = items[1].len();
        items[1][n - 3] ^= 1;
        forged.inputs[0].final_script_witness = Some(items.into());
        assert!(add_signatures(&w, &mut ours.clone(), forged, 2).unwrap_err().contains("doesn't check out"));
    }

    #[test]
    fn scanner_starts_over_on_another_message_of_the_same_length() {
        let a = parse_key_export(&abandon_export()).unwrap();
        let mut w = a.wallet().unwrap();
        fund_for_demo(&mut w, 100_000);
        let to = w.peek_address(KeychainKind::External, 5).address.to_string();
        let first = build_psbt(&mut w, &to, 30_000, 2.0).unwrap();
        let second = build_psbt(&mut w, &to, 31_000, 2.0).unwrap();
        let (mut e1, mut e2) = (psbt_encoder(&first).unwrap(), psbt_encoder(&second).unwrap());
        let mut scan = PsbtScanner::default();
        scan.receive(&e1.next_part().unwrap()).unwrap();
        let mut got = None;
        for _ in 0..200 {
            if let Some(p) = scan.receive(&e2.next_part().unwrap()).unwrap() {
                got = Some(p);
                break;
            }
        }
        assert_eq!(got.unwrap(), second);
    }

    #[test]
    fn socks5h_and_non_multisig_keys() {
        let c = three_cosigners();
        let single = c[0].1.replace("/48h/1h/0h/2h]", "/84h/1h/0h]");
        let keys = [single.as_str(), c[1].1.as_str(), c[2].1.as_str()];
        assert!(multisig_from_keys(2, &keys).unwrap_err().contains("isn't a multisig key"));
        let bad = ServerConfig { url: "ssl://127.0.0.1:1".into(), proxy: "socks5h://127.0.0.1:1".into(), ..Default::default() };
        assert!(!bad.connect(Network::Signet).err().unwrap_or_default().contains("SOCKS5 proxy, like"));
    }

    #[test]
    fn sealed_settings_open_only_with_the_password() {
        let plain = br#"{"key":"[73c5da0a/84h/0h/0h]zpub...","server":{"url":"","proxy":""}}"#;
        let sealed = seal(plain, "correct horse").unwrap();
        assert!(sealed.starts_with(b"age-encryption.org/v1"));
        assert!(!sealed.windows(4).any(|w| w == b"zpub"));
        assert_eq!(unseal(&sealed, "correct horse").unwrap(), plain);
        assert_eq!(unseal(&sealed, "wrong horse").unwrap_err(), "wrong password");
    }

    #[test]
    fn a_password_swaps_the_plain_file_for_a_locked_one() {
        let dir = std::env::temp_dir().join(format!("companion-settings-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        let plain = br#"{"key":"k"}"#;
        let save = |pw: Option<&str>| {
            write_settings(&dir, plain, pw).unwrap();
            remove_other_settings(&dir, pw.is_some()).unwrap();
        };
        save(None);
        assert_eq!(std::fs::read(dir.join("settings.json")).unwrap(), plain);
        save(Some("pw"));
        assert!(!dir.join("settings.json").exists());
        assert_eq!(unseal(&std::fs::read(dir.join("settings.age")).unwrap(), "pw").unwrap(), plain);
        save(None);
        assert!(!dir.join("settings.age").exists());
        assert_eq!(std::fs::read(dir.join("settings.json")).unwrap(), plain);
        std::fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn own_node_urls_need_a_login_or_cookie() {
        let s = ServerConfig { url: "bitcoind://u:p@127.0.0.1:1".into(), proxy: "".into(), ..Default::default() };
        assert!(matches!(s.connect(Network::Signet), Ok(Backend::Node(_))));
        assert!(!s.tor());
        let s = ServerConfig { url: "bitcoind://u:p@127.0.0.1:1".into(), proxy: "http://127.0.0.1:9080".into(), ..Default::default() };
        assert!(s.connect(Network::Signet).err().unwrap().contains("SOCKS5"));
        assert!(ServerConfig { url: "".into(), proxy: "".into(), ..Default::default() }.tor());
        // saved before Advanced existed: no decoys, no waits
        let old: ServerConfig = serde_json::from_str(r#"{"url":"p2p://","proxy":"tor"}"#).unwrap();
        assert!(!old.decoys && !old.waits);
        assert!(!ServerConfig { url: "p2p://".into(), proxy: "".into(), ..Default::default() }.tor());
    }

    #[test]
    fn payment_from_a_scanned_qr() {
        let main = "bc1qcr8te4kr609gcawutmrza0j4xv80jy8z306fyu";
        let r = |t: &str| parse_payment(t, Network::Bitcoin);
        let to = |amount_sat| Ok(PaymentRequest { address: main.into(), amount_sat });
        assert_eq!(r(main), to(None));
        assert_eq!(r(&format!(" {main}\n")), to(None));
        // wallets show bech32 in capitals in a QR, for a smaller code
        assert_eq!(r(&format!("BITCOIN:{}", main.to_uppercase())), to(None));
        assert_eq!(r(&format!("bitcoin:{main}?amount=0.00012345&label=Coffee")), to(Some(12_345)));
        assert_eq!(r(&format!("bitcoin:{main}?message=hi&AMOUNT=21")), to(Some(2_100_000_000)));
        assert_eq!(r(&format!("bitcoin:{main}?amount=50.12345678")), to(Some(5_012_345_678)));
        assert_eq!(r(&format!("bitcoin:{main}?lightning=lnbc1")), to(None));
        assert!(r(&format!("bitcoin:{main}?amount=0.000000001")).is_err());
        assert!(r(&format!("bitcoin:{main}?amount=1,5")).is_err());
        assert!(r(&format!("bitcoin:{main}?req-pop=1")).is_err());
        // a key not cut at a character boundary by its first 4 bytes
        assert_eq!(r(&format!("bitcoin:{main}?abc\u{e9}=1")), to(None));
        assert!(r("bitcoin:?lightning=lnbc1").is_err());
        assert!(r("hello").is_err());
        assert!(r("ur:crypto-psbt/abc").is_err());
        // another network's address
        assert!(r("tb1qw508d6qejxtdg4y5r3zarvary0c5xw7kxpjzsx").is_err());
        assert!(parse_payment("tb1qw508d6qejxtdg4y5r3zarvary0c5xw7kxpjzsx", Network::Signet).is_ok());
        assert!(parse_payment(main, Network::Signet).is_err());
    }


    #[test]
    fn labels_set_get_and_clear() {
        let mut l = Labels::default();
        l.set("tx", "ab", "  Coffee  ").unwrap();
        assert_eq!(l.get("tx", "ab"), Some("Coffee"));
        assert_eq!(l.get("addr", "ab"), None);
        l.set("tx", "ab", "Rent").unwrap();
        assert_eq!(l.0.len(), 1);
        l.set("tx", "ab", " ").unwrap();
        assert!(l.is_empty());
        assert!(l.set("xpub", "x", "a").is_err());
        assert!(l.set("tx", "ab", &"a".repeat(LABEL_MAX + 1)).is_err());
    }

    #[test]
    fn labels_import_and_export_bip329() {
        // BIP-329's own example records, plus one of a type it doesn't have
        let file = r#"{"type":"tx","ref":"f91d0a8a78462bc59398f2c5d7a84fcff491c26ba54c4833478b202796c8aafd","label":"Transaction","origin":"wpkh([d0ff6c5f/84'/0'/0'])"}
{"type":"addr","ref":"bc1q34aq5drpuwy3wgl9lhup9892qp6svr8ldzyy7c","label":"Address"}

{"type":"output","ref":"f91d0a8a78462bc59398f2c5d7a84fcff491c26ba54c4833478b202796c8aafd:0","label":"Output","spendable":false}
{"type":"xpub","ref":"xpub661MyMwAqRbcFtXgS5sYJABqqG9YLmC4Q1Rdap9gSE8NqtwybGhePY2gZ29ESFjqJoCu1Rupje8YtGqsefD265TMg7usUDFdp6W1EGMcet8","label":"Extended Public Key"}
{"keypath":"/0/1","heights":[],"type":"addr","ref":"tb1pzhqhazrlyelk0tn62hynslpfhjwnc06wv9sq6y2qwsvgjf0jaces3lfa3g","origin":"tr([d4ff2c22/86h/1h/0h])"}
{"type":"future","ref":"x","label":"?"}
"#;
        let mut l = Labels::default();
        l.set("addr", "bc1q34aq5drpuwy3wgl9lhup9892qp6svr8ldzyy7c", "Old").unwrap();
        assert_eq!(l.import(file, None).unwrap(), 4);
        assert_eq!(l.0.len(), 5);
        assert_eq!(l.get("addr", "bc1q34aq5drpuwy3wgl9lhup9892qp6svr8ldzyy7c"), Some("Address"));
        // fields Dove doesn't use go out again as they came in
        let out = l.export();
        assert!(out.contains(r#""origin":"wpkh([d0ff6c5f/84'/0'/0'])""#));
        assert!(out.contains(r#""spendable":false"#));
        let mut again = Labels::default();
        again.import(&out, None).unwrap();
        assert_eq!(again, l);
        // relabelling keeps the rest of the record; clearing it too
        l.set("output", "f91d0a8a78462bc59398f2c5d7a84fcff491c26ba54c4833478b202796c8aafd:0", "").unwrap();
        assert!(l.export().contains(r#""spendable":false"#));
        // a file that isn't one changes nothing
        let before = l.clone();
        assert!(l.import("{\"type\":\"tx\",\"ref\":\"a\"}\nnot json", None).is_err());
        assert_eq!(l, before);
    }

    #[test]
    fn a_payment_shows_its_address_label_and_coins_inherit() {
        let a = abandon_account();
        let mut w = a.wallet().unwrap();
        fund_for_demo(&mut w, 10_000); // pays receive address #0
        let addr = w.peek_address(KeychainKind::External, 0).address.to_string();
        let mut l = Labels::default();
        l.set("addr", &addr, "From Alice").unwrap();
        let o = overview(&a, &w, &l);
        assert_eq!(o.txs[0].label.as_deref(), Some("From Alice"));
        assert_eq!(o.txs[0].label_from.as_deref(), Some(addr.as_str()));
        assert_eq!(coins(&w, &l)[0].label.as_deref(), Some("From Alice"));
        // the transaction's own label wins, and the coin's own over both
        let txid = o.txs[0].txid.clone();
        l.set("tx", &txid, "Invoice 12").unwrap();
        assert_eq!(overview(&a, &w, &l).txs[0].label.as_deref(), Some("Invoice 12"));
        assert_eq!(overview(&a, &w, &l).txs[0].label_from, None);
        assert_eq!(coins(&w, &l)[0].label.as_deref(), Some("From Alice"));
        l.set("output", &coins(&w, &l)[0].outpoint, "Savings").unwrap();
        assert_eq!(coins(&w, &l)[0].label.as_deref(), Some("Savings"));
    }

    #[test]
    fn an_import_skips_other_wallets_and_a_byte_order_mark() {
        let ours = "wsh(sortedmulti(2,[8b218e81/48h/1h/0h/2h]tpubA/<0;1>/*,[acf204d1/48'/1'/0'/2']tpubB/<0;1>/*))";
        // Sparrow's origin: same keys, other order and spelling
        let file = "\u{feff}{\"type\":\"tx\",\"ref\":\"aa\",\"label\":\"Ours\",\"origin\":\"wsh(sortedmulti(2,[acf204d1/48h/1h/0h/2h],[8b218e81/48'/1'/0'/2']))\"}
{\"type\":\"tx\",\"ref\":\"bb\",\"label\":\"Theirs\",\"origin\":\"wpkh([d4ff2c22/84h/1h/0h])\"}
{\"type\":\"tx\",\"ref\":\"cc\",\"label\":\"No origin\"}
{\"type\":\"xpub\",\"ref\":\"tpubB\",\"label\":\"Our key\"}
{\"type\":\"xpub\",\"ref\":\"tpubC\",\"label\":\"Their key\"}
";
        let mut l = Labels::default();
        assert_eq!(l.import(file, Some(ours)).unwrap(), 3);
        assert_eq!(l.get("xpub", "tpubB"), Some("Our key"));
        assert_eq!(l.get("xpub", "tpubC"), None);
        assert_eq!(l.get("tx", "aa"), Some("Ours"));
        assert_eq!(l.get("tx", "bb"), None);
        assert_eq!(l.get("tx", "cc"), Some("No origin"));
    }
}
