//! An Electrum server, kept open across refreshes.
//!
//! The first refresh subscribes to the wallet's addresses: every one handed
//! out, and [`GAP_LIMIT`] past the last one used on each side. From then on
//! the server says when one changes (a payment in its mempool, or mined),
//! so a refresh asks only about those, and the new blocks. A full scan asks
//! for every address's history each time, which electrs works out anew for
//! an address nobody subscribed to: minutes for a wallet with history on a
//! slow server.
//!
//! Transactions the wallet has already are put in the client's cache, so
//! none is downloaded twice.

use std::collections::{BTreeMap, BTreeSet};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;

use bdk_electrum::electrum_client::{self, ElectrumApi};
use bdk_electrum::BdkElectrumClient;
use bdk_wallet::bitcoin::ScriptBuf;
use bdk_wallet::chain::spk_client::SyncRequest;
use bdk_wallet::{KeychainKind, Update};

use crate::node::SyncTarget;
use crate::{Res, GAP_LIMIT};

type Id = (KeychainKind, u32);

/// Addresses per subscribe request. electrs answers a batch once all of it
/// is done, and works out each address's whole history to subscribe it: a
/// long batch of busy addresses can outlast the client's timeout (then the
/// next watch subscribes one at a time, see [`Watch::new`]).
pub const BATCH: usize = 10;

pub struct Watch {
    /// the server, proxy and wallet this watches: another one needs a new Watch
    pub key: String,
    client: BdkElectrumClient<electrum_client::Client>,
    subscribed: Mutex<BTreeMap<Id, ScriptBuf>>,
    /// addresses the server said changed, not synced yet
    changed: Mutex<BTreeSet<Id>>,
    /// the wallet's transactions are in the client's cache
    cached: AtomicBool,
    /// the connection dropped, or a call failed: don't use this one again
    broken: AtomicBool,
    /// a first sync went through: every address in `subscribed` is in the wallet
    ready: AtomicBool,
    /// addresses per subscribe request
    batch: usize,
}

impl Watch {
    /// `batch` addresses per subscribe request: [`BATCH`], or 1 for a server
    /// that was too slow for a batch.
    pub fn new(key: String, client: BdkElectrumClient<electrum_client::Client>, batch: usize) -> Watch {
        Watch {
            key,
            client,
            subscribed: Default::default(),
            changed: Default::default(),
            cached: AtomicBool::new(false),
            broken: AtomicBool::new(false),
            ready: AtomicBool::new(false),
            batch: batch.max(1),
        }
    }

    pub fn broken(&self) -> bool {
        self.broken.load(Ordering::Relaxed)
    }

    /// Whether a first sync went through.
    pub fn ready(&self) -> bool {
        self.ready.load(Ordering::Relaxed)
    }

    /// Marks the watch broken when `r` failed.
    fn check<T, E: std::fmt::Display>(&self, r: Result<T, E>) -> Res<T> {
        r.map_err(|e| {
            self.broken.store(true, Ordering::Relaxed);
            e.to_string()
        })
    }

    /// Read what the server said meanwhile (a ping, which also keeps the
    /// connection open): whether it sent a change notice. Addresses a failed
    /// sync put back don't count until the server says something new.
    pub fn poll(&self) -> Res<bool> {
        let r = self.client.inner.ping();
        self.check(r)?;
        let news = self.take_pushes()?;
        // new blocks: the addresses they touch are in the notices already
        while let Ok(Some(_)) = self.client.inner.block_headers_pop() {}
        Ok(news)
    }

    /// The server's change notices, read with the last answer, into
    /// `changed`: whether there was one.
    fn take_pushes(&self) -> Res<bool> {
        let subscribed = self.subscribed.lock().unwrap().clone();
        let mut changed = self.changed.lock().unwrap();
        let mut news = false;
        for (id, spk) in &subscribed {
            loop {
                // NotSubscribed: the client reconnected on its own, without the subscriptions
                match self.check(self.client.inner.script_pop(spk))? {
                    Some(_) => {
                        changed.insert(*id);
                        news = true;
                    }
                    None => break,
                }
            }
        }
        Ok(news)
    }

    /// Bring the wallet up to date: subscribe to addresses not subscribed
    /// yet, then sync the ones that have history or changed, until no more
    /// addresses come into the gap. A first sync that fails (stopped, too)
    /// leaves the watch broken: its subscriptions aren't all in the wallet.
    pub fn sync(&self, t: &mut dyn SyncTarget) -> Res<()> {
        let r = self.sync_all(t);
        match &r {
            Ok(()) => self.ready.store(true, Ordering::Relaxed),
            Err(_) if !self.ready() => self.broken.store(true, Ordering::Relaxed),
            Err(_) => {}
        }
        r
    }

    fn sync_all(&self, t: &mut dyn SyncTarget) -> Res<()> {
        if !self.cached.load(Ordering::Relaxed) {
            t.with(&mut |w, _| {
                self.client.populate_tx_cache(w.tx_graph().full_txs().map(|tx| tx.tx.clone()));
                Ok(())
            })?;
            self.cached.store(true, Ordering::Relaxed);
        }
        let r = self.client.inner.ping();
        self.check(r)?;
        self.take_pushes()?;
        let mut synced = false;
        loop {
            // every address handed out, and the gap past the last one used
            let mut new: Vec<(Id, ScriptBuf)> = vec![];
            t.with(&mut |w, _| {
                let subscribed = self.subscribed.lock().unwrap();
                for k in [KeychainKind::External, KeychainKind::Internal] {
                    let used = w.spk_index().last_used_index(k).map_or(0, |i| i + 1);
                    let end = (used + GAP_LIMIT).max(w.derivation_index(k).map_or(0, |i| i + 1));
                    for i in 0..end {
                        if !subscribed.contains_key(&(k, i)) {
                            new.push(((k, i), w.peek_address(k, i).script_pubkey()));
                        }
                    }
                }
                Ok(())
            })?;
            for chunk in new.chunks(self.batch) {
                let statuses = self.client.inner.batch_script_subscribe(chunk.iter().map(|(_, s)| s.as_script()));
                let statuses = self.check(statuses)?;
                let mut subscribed = self.subscribed.lock().unwrap();
                let mut changed = self.changed.lock().unwrap();
                for ((id, spk), status) in chunk.iter().zip(statuses) {
                    subscribed.insert(*id, spk.clone());
                    // no status: no history
                    if status.is_some() {
                        changed.insert(*id);
                    }
                }
            }
            let changed = std::mem::take(&mut *self.changed.lock().unwrap());
            if new.is_empty() && changed.is_empty() {
                if synced {
                    return Ok(());
                }
                // nothing changed: a sync only for a new block, when there is one
                let tip = self.client.inner.block_headers_subscribe();
                let tip = self.check(tip)?.header.block_hash();
                let mut ours = None;
                t.with(&mut |w, _| {
                    ours = Some(w.local_chain().tip().hash());
                    Ok(())
                })?;
                if ours == Some(tip) {
                    return Ok(());
                }
            }
            if let Err(e) = self.sync_some(&changed, t) {
                // asked again next time
                self.changed.lock().unwrap().extend(changed);
                return Err(e);
            }
            synced = true;
        }
    }

    /// Sync `changed` (none: only the new blocks) into the wallet.
    fn sync_some(&self, changed: &BTreeSet<Id>, t: &mut dyn SyncTarget) -> Res<()> {
        let subscribed = self.subscribed.lock().unwrap().clone();
        let mut request = None;
        t.with(&mut |w, _| {
            let spks: Vec<(Id, ScriptBuf)> = changed.iter().filter_map(|id| Some((*id, subscribed.get(id)?.clone()))).collect();
            let wanted: BTreeSet<&ScriptBuf> = spks.iter().map(|(_, s)| s).collect();
            // unconfirmed ones the server no longer has are marked gone
            let expected: Vec<_> = w
                .tx_graph()
                .list_expected_spk_txids(w.local_chain(), w.local_chain().tip().block_id(), w.spk_index(), ..)
                .filter(|(s, _)| wanted.contains(s))
                .collect();
            request = Some(
                SyncRequest::builder()
                    .chain_tip(w.local_chain().tip())
                    .spks_with_indexes(spks.clone())
                    .expected_spk_txids(expected)
                    .build(),
            );
            Ok(())
        })?;
        let request = request.ok_or("no wallet")?;
        // the server's answer, with no lock held over the network
        let update = self.client.sync(request, 10, true);
        let update = self.check(update)?;
        let mut update = Some(update);
        t.with(&mut |w, _| w.apply_update(Update::from(update.take().ok_or("applied twice")?)).map_err(|e| e.to_string()))?;
        Ok(())
    }
}
