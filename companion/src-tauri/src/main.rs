// Goldfish Companion: a watch-only wallet that builds transactions for
// Goldfish to sign over QR codes. Nothing here can spend on its own.
#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

use std::sync::Mutex;

use std::path::PathBuf;

use bdk_wallet::bitcoin::{Psbt, Transaction};
use bdk_wallet::{AddressInfo, KeychainKind, Wallet};
use companion::camera::Camera;
use companion::*;
use age::secrecy::{ExposeSecret, SecretString};
use serde::{Deserialize, Serialize};
use tauri::{AppHandle, Emitter, Manager, State};

/// What survives a restart: the watch-only key, the server and the wallet's
/// history. Saved as
/// settings.json in the app's data folder, or, with a password, locked in
/// settings.age (age format, scrypt). The seed is never here.
#[derive(Default, Clone, Serialize, Deserialize)]
struct Settings {
    key: Option<String>,
    server: ServerConfig,
    /// what the wallet knew at the last sync: its transactions and the last
    /// block synced. Nothing the key doesn't already show anyone who has it.
    #[serde(default)]
    chain: Option<bdk_wallet::ChangeSet>,
    /// "this wallet is new": nothing was ever paid to it, so its first p2p
    /// sync skips the scan of past blocks. Cleared once it has synced.
    #[serde(default)]
    new_wallet: bool,
    /// The newest receive address handed out, so a restart doesn't show an
    /// older one again before any coins have reached it.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    receive_index: Option<u32>,
    /// When the wallet was created ("YYYY-MM-DD"), if the user said: its
    /// first p2p sync scans from about then, not from segwit's activation.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    birthday: Option<String>,
    /// How far a sync on your own node's filter index (`bitcoind://`) has
    /// tested the wallet's scripts, so it goes on from there.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    node_scan: Option<node::NodeScan>,
    /// The camera picked under the preview (a `list_cameras` device).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    camera: Option<String>,
    /// Labels on the wallet's transactions, addresses and coins (BIP-329).
    #[serde(default, skip_serializing_if = "Labels::is_empty")]
    labels: Labels,
}

/// Move the wallet's changes since the last call into the saved settings.
/// The caller saves them.
fn keep_changes(app: &mut App) {
    if let Some(cs) = app.wallet.as_mut().and_then(|w| w.take_staged()) {
        use bdk_wallet::chain::Merge;
        app.settings.chain.get_or_insert_with(Default::default).merge(cs);
    }
}

fn settings_path(h: &AppHandle, ext: &str) -> Res<PathBuf> {
    Ok(h.path().app_data_dir().map_err(|e| e.to_string())?.join("settings").with_extension(ext))
}

fn load_settings(h: &AppHandle) -> Settings {
    settings_path(h, "json")
        .ok()
        .and_then(|p| std::fs::read(p).ok())
        .and_then(|b| serde_json::from_slice(&b).ok())
        .unwrap_or_default()
}

fn is_locked_on_disk(h: &AppHandle) -> bool {
    settings_path(h, "age").map(|p| p.exists()).unwrap_or(false)
}

fn unlocked(app: &App) -> Res<()> {
    if app.locked {
        return Err("Dove is locked: enter your password first".into());
    }
    Ok(())
}

/// One save at a time, so an older snapshot can't overwrite a newer one.
static SAVING: Mutex<()> = Mutex::new(());

/// Save the settings as they are now. Call with SAVING held and the app
/// unlocked (state lock not held): the snapshot is taken under the app lock,
/// then sealed and written without it, since scrypt takes a while and the
/// camera thread needs the lock meanwhile. Err((written, e)): `written` when
/// the new file is in place and only the other one couldn't be deleted.
fn save_holding(h: &AppHandle) -> Result<(), (bool, String)> {
    let (plain, password) = {
        let shared = h.state::<Shared>();
        let app = shared.lock().unwrap();
        unlocked(&app).map_err(|e| (false, e))?;
        (serde_json::to_vec_pretty(&app.settings).unwrap(), app.password.clone())
    };
    let dir = h.path().app_data_dir().map_err(|e| (false, e.to_string()))?;
    let password = password.as_ref().map(|p| p.expose_secret());
    write_settings(&dir, &plain, password).map_err(|e| (false, e))?;
    remove_other_settings(&dir, password.is_some()).map_err(|e| (true, e))
}

fn save_settings(h: &AppHandle) -> Res<()> {
    let _saving = SAVING.lock().unwrap();
    save_holding(h).map_err(|(_, e)| e)
}

/// Open the saved wallet in `settings`, if any.
fn open_settings(app: &mut App, settings: Settings) {
    if let Some(key) = settings.key.clone() {
        if let Ok(account) = parse_wallet(&key) {
            app.wallet = account.wallet_from(settings.chain.clone()).ok();
            app.electrum = None;
            if let (Some(w), Some(i)) = (app.wallet.as_mut(), settings.receive_index) {
                let _ = w.reveal_addresses_to(KeychainKind::External, i);
            }
            app.account = app.wallet.as_ref().map(|_| account);
        }
    }
    app.settings = settings;
}

#[derive(Default)]
struct App {
    settings: Settings,
    account: Option<Account>,
    wallet: Option<Wallet>,
    unsigned: Option<Psbt>,
    encoder: Option<ur::Encoder<'static>>,
    wallet_encoder: Option<ur::Encoder<'static>>,
    sigs: Signatures,
    scanner: PsbtScanner,
    signed: Option<Transaction>,
    camera: Option<Camera>,
    /// counts scan starts and stops: a camera that took a while to open
    /// (macOS's permission prompt) is dropped if the scan moved on meanwhile
    scan_gen: u64,
    /// settings.age is there but not opened yet
    locked: bool,
    /// kept while the app runs, to lock the settings again on each save
    password: Option<SecretString>,
    /// the label for the transaction on screen (its txid, the label, and
    /// the txid it replaces on Speed up): saved once it's broadcast, so a
    /// send that's never sent leaves no label behind
    pending_label: Option<(String, String, Option<String>)>,
    /// the checked firmware.uf2, waiting for the board's drive
    firmware: Option<Vec<u8>>,
    /// set to stop the p2p sync running now
    stop_sync: std::sync::Arc<std::sync::atomic::AtomicBool>,
    /// an Electrum server kept open across refreshes, with the wallet's
    /// addresses subscribed: dropped when the wallet starts over
    electrum: Option<std::sync::Arc<companion::electrum::Watch>>,
    /// the key of an Electrum server whose first sync failed: the next watch
    /// on it subscribes one address at a time
    electrum_slow: Option<String>,
}

type Shared = Mutex<App>;

/// Held by the sync running now: one at a time, so a sync that was stopped
/// has ended before the next one starts.
static SYNC: Mutex<()> = Mutex::new(());

/// Stop the sync running now, if any: what it would find is stale (another
/// server, birthday or wallet). From here on it changes nothing and tells
/// the page nothing.
fn stop_sync(app: &App) {
    app.stop_sync.store(true, std::sync::atomic::Ordering::Relaxed);
}

fn loaded<'a>(app: &'a mut App) -> Res<(&'a Account, &'a mut Wallet)> {
    match (&app.account, &mut app.wallet) {
        (Some(a), Some(w)) => Ok((a, w)),
        _ => Err("no wallet yet: scan Goldfish's Connect wallet QR".into()),
    }
}

/// Load the wallet for `text` (a Connect wallet key). The caller saves it,
/// after letting go of the app lock.
fn link(app: &mut App, text: &str) -> Res<Overview> {
    link_account(app, parse_wallet(text)?)
}

fn link_account(app: &mut App, account: Account) -> Res<Overview> {
    unlocked(app)?;
    let mut wallet = account.wallet()?;
    let saved = account.saved.clone();
    // The same key may have been saved in another spelling: Goldfish showed a
    // zpub up to v0.5.2, an xpub since.
    let same = app.settings.key.as_deref().and_then(|k| parse_wallet(k).ok())
        .is_some_and(|a| a.descriptor == account.descriptor);
    if !same {
        app.settings.labels = Labels::default();
        (app.settings.receive_index, app.settings.birthday) = (None, None);
    }
    if let Some(i) = app.settings.receive_index {
        let _ = wallet.reveal_addresses_to(KeychainKind::External, i);
    }
    let overview = overview(&account, &wallet, &app.settings.labels);
    (app.account, app.wallet) = (Some(account), Some(wallet));
    (app.unsigned, app.encoder, app.signed) = (None, None, None);
    app.scanner = PsbtScanner::default();
    stop_sync(app);
    app.settings.key = Some(saved);
    (app.settings.chain, app.settings.node_scan) = (None, None);
    app.settings.new_wallet = false;
    Ok(overview)
}

/// A multisig wallet from its cosigners' keys (one per line) and how many
/// must sign; or, when `keys` holds a whole descriptor, from that.
#[tauri::command]
fn link_multisig(threshold: usize, keys: String, handle: AppHandle, state: State<Shared>) -> Res<Overview> {
    let account = if keys.contains("multi(") {
        parse_descriptor(&keys)?
    } else {
        multisig_from_keys(threshold, &keys.lines().collect::<Vec<_>>())?
    };
    let overview = link_account(&mut state.lock().unwrap(), account)?;
    save_settings(&handle)?;
    Ok(overview)
}

#[derive(Serialize)]
struct ShowWallet {
    descriptor: String,
    kind: String,
    fingerprints: Vec<String>,
    first_address: String,
}

/// The multisig descriptor for Goldfish's Scan QR, so it can check
/// transactions and change against the wallet. The page plays it with
/// `next_wallet_frame` as an animated `crypto-output` UR, which Goldfish and
/// SeedSigner both read: even a 2-of-2's descriptor
/// in one QR is too dense for Goldfish's camera.
#[tauri::command]
fn wallet_descriptor(state: State<Shared>) -> Res<ShowWallet> {
    let mut app = state.lock().unwrap();
    let (a, w) = loaded(&mut app)?;
    let a = a.clone();
    let first_address = w.peek_address(KeychainKind::External, 0).address.to_string();
    app.wallet_encoder = Some(output_encoder(&a.descriptor)?);
    Ok(ShowWallet { descriptor: a.descriptor.clone(), kind: a.kind(), fingerprints: a.fingerprints.clone(), first_address })
}

#[derive(Serialize)]
struct WalletKey {
    key: String,
    fingerprint: String,
    path: String,
    first_address: String,
}

/// Single-sig: the key Dove watches, as Goldfish's Connect wallet shows it,
/// to check against the signer.
#[tauri::command]
fn wallet_key(state: State<Shared>) -> Res<WalletKey> {
    let mut app = state.lock().unwrap();
    let (a, w) = loaded(&mut app)?;
    let (path, key) = a.single_key().ok_or("not a single-sig wallet")?;
    Ok(WalletKey {
        key,
        fingerprint: a.fingerprints[0].clone(),
        path,
        first_address: w.peek_address(KeychainKind::External, 0).address.to_string(),
    })
}

/// Multisig backup, saved at `path`: the descriptor as a text file, or the
/// sheet to print (`date` is today's, from the page), which then opens in
/// the browser.
fn backup(state: &State<Shared>, date: &str) -> Res<BackupSheet> {
    let mut app = state.lock().unwrap();
    backup_sheet(loaded(&mut app)?.0, date)
}

/// The save dialog doesn't always add the filter's extension; the sheet
/// needs `.html` to open in the browser.
fn with_extension(path: String, ext: &str) -> PathBuf {
    let p = PathBuf::from(path);
    if p.extension().is_some() { p } else { p.with_extension(ext) }
}

#[tauri::command]
fn save_descriptor(path: String, state: State<Shared>) -> Res<()> {
    let path = with_extension(path, "txt");
    std::fs::write(&path, backup(&state, "")?.text()).map_err(|e| format!("Couldn't save the file: {e}"))
}

#[tauri::command]
fn save_backup_sheet(path: String, date: String, state: State<Shared>) -> Res<()> {
    let path = with_extension(path, "html");
    std::fs::write(&path, backup(&state, &date)?.html()).map_err(|e| format!("Couldn't save the file: {e}"))?;
    tauri_plugin_opener::open_path(&path, None::<&str>).map_err(|e| format!("Saved, but couldn't open it: {e}"))
}

#[tauri::command]
fn next_wallet_frame(state: State<Shared>) -> Res<Frame> {
    let mut app = state.lock().unwrap();
    let enc = app.wallet_encoder.as_mut().ok_or("no animated descriptor")?;
    let part = enc.next_part().map_err(|e| e.to_string())?;
    let (i, n) = part_indices(&part).unwrap_or((1, 1));
    Ok(Frame { svg: qr_svg(&part)?, part: (i - 1) % n + 1, total: n })
}

#[tauri::command]
fn import_key(text: String, handle: AppHandle, state: State<Shared>) -> Res<Overview> {
    let overview = link(&mut state.lock().unwrap(), &text)?;
    save_settings(&handle)?;
    Ok(overview)
}

#[derive(Serialize)]
struct Startup {
    wallet: Option<Overview>,
    server: ServerConfig,
    /// the settings are locked: ask for the password first
    locked: bool,
    has_password: bool,
    /// the wallet's birthday, "YYYY-MM-DD"
    birthday: Option<String>,
    /// a sync has found or tested something, which a new birthday throws
    /// away (the page asks first)
    scanned: bool,
}

fn startup_of(app: &App) -> Startup {
    let wallet = match (&app.account, &app.wallet) {
        (Some(a), Some(w)) => Some(overview(a, w, &app.settings.labels)),
        _ => None,
    };
    Startup {
        wallet,
        server: app.settings.server.clone(),
        locked: app.locked,
        has_password: app.password.is_some(),
        birthday: app.settings.birthday.clone(),
        scanned: app.settings.chain.is_some() || app.settings.node_scan.is_some(),
    }
}

/// What the page shows first: the saved wallet, if there is one.
#[tauri::command]
fn startup(state: State<Shared>) -> Startup {
    startup_of(&state.lock().unwrap())
}

/// Open settings.age with `password`, then the wallet in it.
#[tauri::command(async)]
fn unlock(password: String, handle: AppHandle, state: State<Shared>) -> Res<Startup> {
    let sealed = std::fs::read(settings_path(&handle, "age")?).map_err(|e| e.to_string())?;
    let plain = unseal(&sealed, &password)?;   // scrypt takes a while: no lock held
    let settings: Settings = serde_json::from_slice(&plain).map_err(|e| e.to_string())?;
    let mut app = state.lock().unwrap();
    open_settings(&mut app, settings);
    (app.locked, app.password) = (false, Some(password.into()));
    Ok(startup_of(&app))
}

/// Forgot the password: delete settings.age. Only the watch-only key and the
/// server were in it; the wallet links again from the signer.
#[tauri::command]
fn start_over(handle: AppHandle, state: State<Shared>) -> Res<()> {
    let mut app = state.lock().unwrap();
    match std::fs::remove_file(settings_path(&handle, "age")?) {
        Err(e) if e.kind() != std::io::ErrorKind::NotFound => return Err(e.to_string()),
        _ => {}
    }
    app.locked = false;
    Ok(())
}

/// Lock the settings with `password`, or, when it's empty, save them plain.
#[tauri::command(async)]
fn set_password(password: String, handle: AppHandle, state: State<Shared>) -> Res<()> {
    let password = (!password.is_empty()).then(|| SecretString::from(password));
    let _saving = SAVING.lock().unwrap();
    let before = {
        let mut app = state.lock().unwrap();
        unlocked(&app)?;
        std::mem::replace(&mut app.password, password)
    };
    match save_holding(&handle) {
        // nothing written: the old file and password still go together
        Err((false, e)) => {
            state.lock().unwrap().password = before;
            Err(e)
        }
        r => r.map_err(|(_, e)| e),
    }
}

/// Unlink: drop the saved key (and the wallet in memory). The server stays.
#[tauri::command]
fn forget_wallet(handle: AppHandle, state: State<Shared>) -> Res<()> {
    {
        let mut app = state.lock().unwrap();
        unlocked(&app)?;
        stop_sync(&app);
        (app.account, app.wallet, app.unsigned, app.encoder, app.signed) = (None, None, None, None, None);
        (app.settings.key, app.settings.receive_index, app.settings.birthday) = (None, None, None);
        app.settings.labels = Labels::default();
        (app.settings.chain, app.settings.node_scan) = (None, None);
        app.settings.new_wallet = false;
    }
    save_settings(&handle)
}

/// What Settings shows once a server is saved.
#[derive(Serialize)]
struct ServerCheck {
    /// the server's fee rates (none for the peer-to-peer network)
    rates: Option<FeeRates>,
    /// your own node (`bitcoind://`, `p2p://host:port`): what it offers,
    /// and where a sync gets what
    about: Option<String>,
}

/// Check the server answers, then save it. The peer-to-peer network isn't
/// asked for fees here (before a first sync that means fetching years of
/// block headers); its built-in Tor is started, so a Tor problem shows now.
#[tauri::command(async)]
fn set_server(url: String, proxy: String, decoys: bool, waits: bool, peers: bool, handle: AppHandle, state: State<Shared>) -> Res<ServerCheck> {
    let mut server = ServerConfig { url: url.trim().into(), proxy: proxy.trim().into(), decoys, waits, custom_signet: false, peers };
    let network = state.lock().unwrap().account.as_ref().map(|a| a.network).unwrap_or(bdk_wallet::bitcoin::Network::Signet);
    let backend = server.connect(network)?;
    backend.check_network(network)?;
    server.custom_signet = backend.custom_signet()?;
    let check = match &backend {
        Backend::P2p(p) => ServerCheck { rates: None, about: p.describe()? },
        Backend::Node(n) => ServerCheck { rates: Some(n.fee_rates()?), about: Some(n.describe()?) },
        b => ServerCheck { rates: Some(b.fee_rates()?), about: None },
    };
    {
        let mut app = state.lock().unwrap();
        unlocked(&app)?;
        stop_sync(&app);
        let old = std::mem::replace(&mut app.settings.server, server);
        drop(app);
        // not saved: keep the old setting, which Settings still shows, so
        // Broadcast doesn't take a way that wasn't saved
        if let Err(e) = save_settings(&handle) {
            state.lock().unwrap().settings.server = old;
            return Err(e);
        }
    }
    Ok(check)
}

/// The public server on the wallet's network, for Settings to name it.
#[tauri::command]
fn public_host(state: State<Shared>) -> &'static str {
    let network = state.lock().unwrap().account.as_ref().map(|a| a.network).unwrap_or(bdk_wallet::bitcoin::Network::Signet);
    companion::default_host(network)
}

/// "YYYY-MM-DD" as unix seconds at midnight UTC.
fn parse_date(date: &str) -> Res<u64> {
    let bad = || format!("{date:?} isn't a date like 2024-03-31");
    let mut parts = date.trim().splitn(3, '-').map(|p| p.parse::<i64>().map_err(|_| bad()));
    let (y, m, d) = (parts.next().ok_or_else(bad)??, parts.next().ok_or_else(bad)??, parts.next().ok_or_else(bad)??);
    if !(2009..=9999).contains(&y) || !(1..=12).contains(&m) || !(1..=31).contains(&d) {
        return Err(bad());
    }
    // days since 1970-01-01 (Howard Hinnant's days_from_civil)
    let y = if m <= 2 { y - 1 } else { y };
    let era = y.div_euclid(400);
    let yoe = y - era * 400;
    let doy = (153 * ((m + 9) % 12) + 2) / 5 + d - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    Ok(((era * 146_097 + doe - 719_468) * 86_400) as u64)
}

/// Where a first scan starts with a birthday: the block, for Settings to show.
#[derive(Serialize)]
struct ScanStart {
    height: u32,
}

/// The wallet's birthday ("YYYY-MM-DD", or empty for none): its first p2p
/// sync scans from the last checkpoint before it. A wallet that has synced
/// keeps what it found: an earlier birthday has the next sync test only the
/// blocks from it up to where the last scan began, a later one changes
/// nothing found. A sync running now stops, and the page syncs again.
/// Returns where the scan starts.
#[tauri::command]
fn set_birthday(date: String, handle: AppHandle, state: State<Shared>) -> Res<ScanStart> {
    let date = date.trim().to_string();
    let birthday = if date.is_empty() { None } else { Some(parse_date(&date)?) };
    if birthday.is_some_and(|b| b > std::time::UNIX_EPOCH.elapsed().map_or(0, |n| n.as_secs()) + 86_400) {
        return Err("That date is in the future.".into());
    }
    let start = {
        let mut app = state.lock().unwrap();
        unlocked(&app)?;
        let account = app.account.clone().ok_or("no wallet yet")?;
        stop_sync(&app);
        if app.settings.birthday.as_deref() != (!date.is_empty()).then_some(date.as_str()) {
            // a scan saved before it said where it began began where the
            // old date says: kept, so the next sync knows what's new
            let old = app.settings.birthday.as_deref().and_then(|d| parse_date(d).ok());
            if let Some(scan) = app.settings.node_scan.as_mut().filter(|s| s.from.is_none()) {
                let mut p = p2p::P2p::new(account.network, "", "")?;
                p.birthday = old;
                scan.from = Some(p.scan_from().height.max(node::earliest_for(account.network)));
            }
            // a date set after "this wallet is new": the blocks from it are
            // checked after all
            if let Some(scan) = app.settings.node_scan.as_mut() {
                scan.skipped = false;
            }
            app.settings.new_wallet = false;
        }
        app.settings.birthday = (!date.is_empty()).then_some(date);
        let mut p = p2p::P2p::new(account.network, "", "")?;
        p.birthday = birthday;
        ScanStart { height: p.scan_from().height }
    };
    save_settings(&handle)?;
    Ok(start)
}

/// Check every block again from the wallet's creation date, as if it were
/// new here: what syncs found is forgotten, and so are the kept block
/// headers. A sync running now stops; the page syncs again.
#[tauri::command]
fn rescan_all(handle: AppHandle, state: State<Shared>) -> Res<()> {
    {
        let mut app = state.lock().unwrap();
        unlocked(&app)?;
        let account = app.account.clone().ok_or("no wallet yet")?;
        stop_sync(&app);
        let mut wallet = account.wallet()?;
        if let Some(i) = app.settings.receive_index {
            let _ = wallet.reveal_addresses_to(KeychainKind::External, i);
        }
        app.wallet = Some(wallet);
        app.electrum = None;
        (app.settings.chain, app.settings.node_scan) = (None, None);
        app.settings.new_wallet = false;
        p2p::forget_headers(account.network);
        node::forget_mempool();
    }
    save_settings(&handle)
}

/// "This wallet is new", during a first p2p sync: stop scanning past blocks
/// and follow only new ones. The page syncs again once the scan has stopped.
#[tauri::command]
fn skip_scan(handle: AppHandle, state: State<Shared>) -> Res<()> {
    {
        let mut app = state.lock().unwrap();
        app.settings.new_wallet = true;
        stop_sync(&app);
    }
    save_settings(&handle)
}

fn backend(state: &State<Shared>) -> Res<Backend> {
    let (server, network, start, birthday, new) = {
        let mut app = state.lock().unwrap();
        let server = app.settings.server.clone();
        let birthday = app.settings.birthday.as_deref().and_then(|d| parse_date(d).ok());
        let new = app.settings.new_wallet;
        let (a, w) = loaded(&mut app)?;
        (server, a.network, p2p::start_for(w), birthday, new)
    };
    let mut backend = server.connect(network)?;
    match &mut backend {
        Backend::P2p(p) => (p.start, p.birthday) = (start, birthday),
        Backend::Node(n) => {
            // the same block a p2p sync would start at, so the page can say which
            n.start = birthday.and_then(|b| p2p::birthday_checkpoint(network, b)).map(|c| c.height);
            n.new_wallet = new;
        }
        _ => {}
    }
    backend.check_network(network)?;
    Ok(backend)
}

#[tauri::command(async)]
fn fee_rates(state: State<Shared>) -> Res<FeeRates> {
    backend(&state)?.fee_rates()
}

#[tauri::command(async)]
fn sync(handle: AppHandle, state: State<Shared>) -> Res<Overview> {
    let stop = {
        // a sync still running (say, from before a new birthday) stops: its
        // result would be stale
        let mut app = state.lock().unwrap();
        stop_sync(&app);
        app.stop_sync = Default::default();
        app.stop_sync.clone()
    };
    // and ends before this one starts (no app lock held while waiting)
    let _one = SYNC.lock().unwrap_or_else(|e| e.into_inner());
    let stopped = || stop.load(std::sync::atomic::Ordering::Relaxed);
    // a newer one came meanwhile
    if stopped() {
        return Err(p2p::STOPPED.into());
    }
    // whatever a stopped sync ends with, it ends as stopped
    let began = std::time::Instant::now();
    let r = sync_holding(&handle, &state, &stop);
    let how = match &r {
        _ if stopped() => "stopped".to_string(),
        Ok(_) => "done".to_string(),
        Err(e) => format!("failed ({e})"),
    };
    eprintln!("companion: sync {how} after {:.1?}", began.elapsed());
    if stopped() { Err(p2p::STOPPED.into()) } else { r }
}

fn sync_holding(handle: &AppHandle, state: &State<Shared>, stop: &std::sync::Arc<std::sync::atomic::AtomicBool>) -> Res<Overview> {
    let target = || -> Res<AppTarget> {
        let mut app = state.lock().unwrap();
        Ok(AppTarget { handle, descriptor: loaded(&mut app)?.0.descriptor.clone(), stop: stop.clone() })
    };
    // an Electrum server already open for this wallet: only what changed
    if let Some(watch) = electrum_watch(state) {
        match watch.sync(&mut target()?) {
            Ok(()) => return finish_sync(handle, state, stop),
            // dropped meanwhile (a sleep, the server restarted): a new one below
            Err(e) if watch.broken() && !stop.load(std::sync::atomic::Ordering::Relaxed) => {
                eprintln!("companion: the Electrum server's connection broke ({e}): connecting again");
                state.lock().unwrap().electrum = None;
            }
            Err(e) => return Err(e),
        }
    }
    let mut backend = match backend(state)? {
        // kept open from now on, its addresses subscribed
        Backend::Electrum(client) => {
            let (key, batch) = {
                let mut app = state.lock().unwrap();
                let key = electrum_key(&mut app)?;
                let batch = if app.electrum_slow.as_ref() == Some(&key) { 1 } else { companion::electrum::BATCH };
                (key, batch)
            };
            let watch = std::sync::Arc::new(companion::electrum::Watch::new(key.clone(), client, batch));
            state.lock().unwrap().electrum = Some(watch.clone());
            watch_electrum(handle.clone(), std::sync::Arc::downgrade(&watch));
            match watch.sync(&mut target()?) {
                // the server too slow to answer a batch in time: next time
                // one address per request
                Err(e) if timed_out(&e) && !stop.load(std::sync::atomic::Ordering::Relaxed) => {
                    state.lock().unwrap().electrum_slow = Some(key);
                    return Err(e);
                }
                Err(e) => return Err(e),
                // batches went through: not too slow for them (one address
                // at a time going through says nothing about batches)
                Ok(()) if batch > 1 => state.lock().unwrap().electrum_slow = None,
                Ok(()) => {}
            }
            return finish_sync(handle, state, stop);
        }
        b => b,
    };
    match &mut backend {
        // headers from the network, then the same scan as a node's: filters
        // and blocks from your node where it has them, other peers for the rest
        Backend::P2p(p) => {
            let new = state.lock().unwrap().settings.new_wallet;
            p.sync(&mut target()?, new)?;
        }
        // filters from its index, or from peers without one
        Backend::Node(n) => n.sync(&mut target()?)?,
        _ => {
            let request = {
                let mut app = state.lock().unwrap();
                loaded(&mut app)?.1.start_full_scan().build()
            };
            let update = backend.full_scan(request)?;   // no lock held over the network
            let mut app = state.lock().unwrap();
            if stop.load(std::sync::atomic::Ordering::Relaxed) {
                return Err(p2p::STOPPED.into());
            }
            loaded(&mut app)?.1.apply_update(bdk_wallet::Update::from(update)).map_err(|e| e.to_string())?;
            keep_changes(&mut app);
        }
    }
    finish_sync(handle, state, stop)
}

fn finish_sync(handle: &AppHandle, state: &State<Shared>, stop: &std::sync::Arc<std::sync::atomic::AtomicBool>) -> Res<Overview> {
    let overview = {
        let mut app = state.lock().unwrap();
        if stop.load(std::sync::atomic::Ordering::Relaxed) {
            return Err(p2p::STOPPED.into());
        }
        app.settings.new_wallet = false;
        loaded(&mut app)?;
        let App { account, wallet, settings, .. } = &*app;
        overview(account.as_ref().unwrap(), wallet.as_ref().unwrap(), &settings.labels)
    };
    save_settings(handle)?;
    Ok(overview)
}

/// What an Electrum [`companion::electrum::Watch`] is for: the server
/// setting and the wallet.
fn electrum_key(app: &mut App) -> Res<String> {
    let server = serde_json::to_string(&app.settings.server).map_err(|e| e.to_string())?;
    Ok(format!("{server} {}", loaded(app)?.0.descriptor))
}

/// A read that waited past the client's timeout, by the OS error code in
/// its text (also inside the client's "all attempts errored"), since the
/// words are translated on Windows: EAGAIN (11 on Linux, 35 on macOS),
/// ETIMEDOUT (110 on Linux, 60 on macOS) and WSAETIMEDOUT (10060).
fn timed_out(e: &str) -> bool {
    ["11", "35", "60", "110", "10060"].iter().any(|code| e.contains(&format!("(os error {code})")))
}

/// The Electrum server kept open, if it's still for this server and wallet.
fn electrum_watch(state: &State<Shared>) -> Option<std::sync::Arc<companion::electrum::Watch>> {
    let mut app = state.lock().unwrap();
    let key = electrum_key(&mut app).ok()?;
    match &app.electrum {
        Some(w) if w.key == key && !w.broken() => Some(w.clone()),
        _ => {
            app.electrum = None;
            None
        }
    }
}

/// Seconds between pings to a kept-open Electrum server: they keep the
/// connection open and read its change notices.
const ELECTRUM_POLL_S: u64 = 15;

/// While `watch` is the app's, ping its server now and then; when an
/// address changed, the page refreshes ("wallet-changed").
fn watch_electrum(handle: AppHandle, watch: std::sync::Weak<companion::electrum::Watch>) {
    std::thread::spawn(move || loop {
        std::thread::sleep(std::time::Duration::from_secs(ELECTRUM_POLL_S));
        let Some(w) = watch.upgrade() else { return };
        // replaced (another server, a wallet that started over)
        let current = handle.state::<Shared>().lock().unwrap().electrum.as_ref().is_some_and(|c| std::sync::Arc::ptr_eq(c, &w));
        if !current || w.broken() {
            return;
        }
        match w.poll() {
            Ok(true) => {
                let _ = handle.emit("wallet-changed", ());
            }
            Ok(false) => {}
            Err(e) => {
                eprintln!("companion: the Electrum server's connection broke ({e}); the next refresh connects again");
                return;
            }
        }
    });
}

/// The wallet and its scan state, for a filter sync (`bitcoind://`, `p2p://`) that runs
/// without the app's lock and takes it for each step; refuses if another
/// wallet was linked meanwhile.
struct AppTarget<'a> {
    handle: &'a AppHandle,
    descriptor: String,
    stop: std::sync::Arc<std::sync::atomic::AtomicBool>,
}

impl node::SyncTarget for AppTarget<'_> {
    fn with(&mut self, f: &mut dyn FnMut(&mut Wallet, &mut Option<node::NodeScan>) -> Res<()>) -> Res<()> {
        let shared = self.handle.state::<Shared>();
        let mut app = shared.lock().unwrap();
        let app = &mut *app;
        // stopped: the wallet may have been reset since (a new birthday)
        if self.stopped() {
            return Err(p2p::STOPPED.into());
        }
        let r = match (&app.account, app.wallet.as_mut()) {
            (Some(a), Some(w)) if a.descriptor == self.descriptor => f(w, &mut app.settings.node_scan),
            _ => Err("the wallet changed while it was syncing".into()),
        };
        keep_changes(app);
        r
    }

    /// On a thread of its own, so the scan goes on meanwhile (with a
    /// password, sealing takes most of a second). One waits at most: a
    /// save asked for while one waits is the same save, as the snapshot is
    /// taken once it has the turn. The sync's last save, when it ends, is
    /// done in place.
    fn save(&mut self) -> Res<()> {
        static WAITING: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);
        if WAITING.swap(true, std::sync::atomic::Ordering::SeqCst) {
            return Ok(());
        }
        let h = self.handle.clone();
        std::thread::spawn(move || {
            let _saving = SAVING.lock().unwrap();
            WAITING.store(false, std::sync::atomic::Ordering::SeqCst);
            if let Err((_, e)) = save_holding(&h) {
                eprintln!("companion: saving during the sync: {e}");
            }
        });
        Ok(())
    }

    fn progress(&mut self, p: p2p::Progress) {
        // a stopped sync's would mix with the next one's on the page
        if !self.stopped() {
            let _ = self.handle.emit("sync-progress", p);
        }
    }

    fn stop(&self) -> std::sync::Arc<std::sync::atomic::AtomicBool> {
        self.stop.clone()
    }
}

#[derive(Serialize)]
struct Receive {
    address: String,
    index: u32,
    qr: String,
    /// false once GAP_LIMIT addresses are waiting unused
    more: bool,
    label: Option<String>,
}

/// Show the address `pick` chooses, saving how far addresses have been
/// handed out when that grew.
fn show_receive(handle: AppHandle, state: State<Shared>, pick: fn(&mut Wallet) -> Res<AddressInfo>) -> Res<Receive> {
    let (receive, grew) = {
        let mut app = state.lock().unwrap();
        let (_, w) = loaded(&mut app)?;
        let info = pick(w)?;
        let more = unused_in_a_row(w) < GAP_LIMIT;
        let address = info.address.to_string();
        // The QR is what Goldfish's Scan QR reads to verify the address is its own.
        let label = app.settings.labels.get("addr", &address).map(str::to_string);
        let receive = Receive { qr: qr_svg(&address)?, address, index: info.index, more, label };
        let grew = app.settings.receive_index < Some(info.index);
        if grew {
            app.settings.receive_index = Some(info.index);
        }
        (receive, grew)
    };
    if grew {
        save_settings(&handle)?;
    }
    Ok(receive)
}

#[tauri::command(async)]
fn receive_address(handle: AppHandle, state: State<Shared>) -> Res<Receive> {
    show_receive(handle, state, |w| Ok(companion::receive_address(w)))
}

#[tauri::command(async)]
fn new_receive_address(handle: AppHandle, state: State<Shared>) -> Res<Receive> {
    show_receive(handle, state, companion::new_receive_address)
}

/// The coins Send can pick from.
#[tauri::command]
fn list_coins(state: State<Shared>) -> Res<Vec<Coin>> {
    let app = state.lock().unwrap();
    let App { wallet, settings, .. } = &*app;
    let w = wallet.as_ref().ok_or("no wallet yet: scan Goldfish's Connect wallet QR")?;
    Ok(coins(w, &settings.labels))
}

/// A transaction's fee, size, block, inputs and outputs, for its details screen.
#[tauri::command]
fn tx_details(txid: String, state: State<Shared>) -> Res<TxDetails> {
    let mut app = state.lock().unwrap();
    let (_, w) = loaded(&mut app)?;
    companion::tx_details(w, &txid)
}

/// Label a transaction, address or coin (`kind` `tx`, `addr` or `output`);
/// an empty label takes it off.
#[tauri::command(async)]
fn set_label(kind: String, reference: String, label: String, handle: AppHandle, state: State<Shared>) -> Res<()> {
    {
        let mut app = state.lock().unwrap();
        unlocked(&app)?;
        loaded(&mut app)?;
        app.settings.labels.set(&kind, &reference, &label)?;
    }
    save_settings(&handle)
}

/// Freeze a coin (`txid:vout`) so Dove never spends it, or unfreeze it.
#[tauri::command(async)]
fn set_frozen(outpoint: String, frozen: bool, handle: AppHandle, state: State<Shared>) -> Res<()> {
    {
        let mut app = state.lock().unwrap();
        unlocked(&app)?;
        loaded(&mut app)?;
        app.settings.labels.set_spendable(&outpoint, !frozen)?;
    }
    save_settings(&handle)
}

/// The wallet's labels as a BIP-329 file, for Sparrow and other wallets.
#[tauri::command]
fn export_labels(path: String, state: State<Shared>) -> Res<()> {
    let text = {
        let app = state.lock().unwrap();
        match &app.wallet {
            Some(w) => labels_file(w, &app.settings.labels),
            None => app.settings.labels.export(),
        }
    };
    std::fs::write(with_extension(path, "jsonl"), text).map_err(|e| format!("Couldn't save the file: {e}"))
}

/// Take in a BIP-329 file: how many labels came in, and the wallet with them.
#[tauri::command(async)]
fn import_labels(path: String, handle: AppHandle, state: State<Shared>) -> Res<(usize, Overview)> {
    let text = std::fs::read_to_string(&path).map_err(|e| format!("Couldn't open the file: {e}"))?;
    let got = {
        let mut app = state.lock().unwrap();
        unlocked(&app)?;
        loaded(&mut app)?;
        let descriptor = app.account.as_ref().unwrap().descriptor.clone();
        let count = app.settings.labels.import(&text, Some(&descriptor))?;
        let App { account, wallet, settings, .. } = &*app;
        (count, overview(account.as_ref().unwrap(), wallet.as_ref().unwrap(), &settings.labels))
    };
    save_settings(&handle)?;
    Ok(got)
}

/// A QR scanned or a link pasted into Send's To: the address and any amount it asks for.
#[tauri::command]
fn payment_request(text: String, state: State<Shared>) -> Res<PaymentRequest> {
    let mut app = state.lock().unwrap();
    let (_, w) = loaded(&mut app)?;
    parse_payment(&text, w.network())
}

/// `amount_sat` none sends everything (of `coins`, or of the wallet);
/// `label` goes on the transaction once it's broadcast.
#[tauri::command]
fn create_send(to: String, amount_sat: Option<u64>, sat_per_vb: f64, coins: Vec<String>, label: String, state: State<Shared>) -> Res<Review> {
    let mut app = state.lock().unwrap();
    loaded(&mut app)?;
    let App { wallet, settings, .. } = &mut *app;
    let w = wallet.as_mut().unwrap();
    let frozen = frozen_coins(w, &settings.labels);
    let psbt = build_spend(w, &to, amount_sat, sat_per_vb, &coins, &frozen)?;
    let review = to_sign(&mut app, psbt)?;
    let label = label.trim().to_string();
    app.pending_label = Some((review.txid.clone(), label, None)).filter(|p| !p.1.is_empty());
    Ok(review)
}

/// Replace pending `txid` with the same payment at `sat_per_vb` (RBF).
#[tauri::command]
fn create_bump(txid: String, sat_per_vb: f64, state: State<Shared>) -> Res<Review> {
    let mut app = state.lock().unwrap();
    loaded(&mut app)?;
    let App { wallet, settings, .. } = &mut *app;
    let w = wallet.as_mut().unwrap();
    let frozen = frozen_coins(w, &settings.labels);
    let psbt = build_bump(w, &txid, sat_per_vb, &frozen)?;
    let review = to_sign(&mut app, psbt)?;
    // the replacement keeps the label of the payment it replaces
    let label = app.settings.labels.get("tx", &txid).map(str::to_string);
    app.pending_label = label.map(|l| (review.txid.clone(), l, Some(txid)));
    Ok(review)
}

/// Make `psbt` the transaction on screen for Goldfish to sign.
fn to_sign(app: &mut App, psbt: Psbt) -> Res<Review> {
    let w = app.wallet.as_ref().ok_or("no wallet")?;
    let mut encoder = psbt_encoder(&psbt)?;
    let frames = fragment_count(&encoder.next_part().map_err(|e| e.to_string())?);
    let review = review(w, &psbt, frames);
    app.unsigned = Some(psbt);
    app.encoder = Some(encoder);
    app.scanner = PsbtScanner::default();
    app.signed = None;
    app.pending_label = None;
    app.sigs = Signatures { needed: app.account.as_ref().map(|a| a.threshold).unwrap_or(1), ..Default::default() };
    // start Tor while the PSBT goes to the signer and back, so Broadcast
    // doesn't wait for it; only once a payment is on the way, not for
    // someone just looking at the wallet
    static WARMING: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);
    if over_tor(app) && !WARMING.swap(true, std::sync::atomic::Ordering::Relaxed) {
        std::thread::spawn(|| {
            if let Err(e) = tor::proxy() {
                eprintln!("tor: {e}");
            }
            WARMING.store(false, std::sync::atomic::Ordering::Relaxed);
        });
    }
    Ok(review)
}

#[derive(Serialize)]
struct Frame {
    svg: String,
    part: usize,
    total: usize,
}

/// The next frame of the animated PSBT, as SVG, and which of the pure
/// fragments it stands for ("2/8", as Goldfish shows under its own).
/// The page asks every ~250 ms.
#[tauri::command]
fn next_frame(state: State<Shared>) -> Res<Frame> {
    let mut app = state.lock().unwrap();
    let enc = app.encoder.as_mut().ok_or("nothing to sign")?;
    let part = enc.next_part().map_err(|e| e.to_string())?;
    let (i, n) = part_indices(&part).unwrap_or((1, 1));
    Ok(Frame { svg: qr_svg(&part)?, part: (i - 1) % n + 1, total: n })
}

#[derive(Serialize, Clone, Default)]
struct ScanEvent {
    percent: u8,
    /// of an animated QR: parts of the message known, of `total` (0 of 0
    /// until the first part is read)
    parts: usize,
    total: usize,
    error: Option<String>,
    signed_txid: Option<String>,
    /// set when a signed PSBT came in: who has signed so far
    sigs: Option<Signatures>,
    /// a whole signed PSBT came in and was refused (a signer not in this
    /// wallet, another transaction): the scan ends with `error`
    rejected: bool,
}

fn feed(app: &mut App, text: &str) -> ScanEvent {
    let got = match app.scanner.receive(text) {
        Ok(got) => got,
        Err(e) => return ScanEvent { error: Some(e), ..app_progress(app) },
    };
    let Some(signed) = got else { return app_progress(app) };
    app.scanner = PsbtScanner::default();
    take_signed(app, signed)
}

/// A signed PSBT, whole: from the camera, pasted text or a file.
fn take_signed(app: &mut App, signed: Psbt) -> ScanEvent {
    let needed = app.account.as_ref().map(|a| a.threshold).unwrap_or(1);
    let result = match (&app.wallet, &mut app.unsigned) {
        (Some(w), Some(psbt)) => add_signatures(w, psbt, signed, needed),
        _ => Err("scanned a signed PSBT, but nothing was sent to sign".into()),
    };
    match result {
        Ok((sigs, Some(tx))) => {
            let txid = tx.compute_txid().to_string();
            app.signed = Some(tx);
            app.encoder = None;
            app.sigs = sigs.clone();
            ScanEvent { percent: 100, signed_txid: Some(txid), sigs: Some(sigs), ..Default::default() }
        }
        Ok((sigs, None)) => {
            // Not enough yet: from now on show the PSBT with the signatures
            // so far, for the next cosigner. They are kept either way, so
            // the list shows them even if that QR can't be made.
            app.sigs = sigs.clone();
            if let Some(psbt) = &app.unsigned {
                match psbt_encoder(psbt) {
                    Ok(enc) => app.encoder = Some(enc),
                    Err(e) => return ScanEvent { error: Some(e), rejected: true, sigs: Some(sigs), ..Default::default() },
                }
            }
            ScanEvent { percent: 100, sigs: Some(sigs), ..Default::default() }
        }
        Err(e) => ScanEvent { error: Some(e), rejected: true, ..Default::default() },
    }
}

fn app_progress(app: &App) -> ScanEvent {
    let p = app.scanner.progress();
    ScanEvent { percent: p.percent, parts: p.parts, total: p.total, ..Default::default() }
}

/// Pasted text, for when there is no camera (or for tests).
#[tauri::command]
fn scan_text(text: String, state: State<Shared>) -> ScanEvent {
    feed(&mut state.lock().unwrap(), &text)
}

/// The PSBT to sign, with the signatures so far, for a signer that isn't
/// Goldfish: as base64 text to copy, or saved as a binary .psbt at `path`.
fn export(app: &App) -> Res<Psbt> {
    let psbt = app.unsigned.as_ref().ok_or("nothing to sign")?;
    let w = app.wallet.as_ref().ok_or("no wallet")?;
    Ok(psbt_for_export(w, psbt))
}

#[tauri::command]
fn psbt_text(state: State<Shared>) -> Res<String> {
    Ok(psbt_base64(&export(&state.lock().unwrap())?))
}

#[tauri::command]
fn save_psbt(path: String, state: State<Shared>) -> Res<()> {
    let psbt = export(&state.lock().unwrap())?;
    std::fs::write(&path, psbt.serialize()).map_err(|e| format!("Couldn't save the file: {e}"))
}

/// A signed PSBT file from another signer (Sparrow, a Coldcard's SD card).
#[tauri::command]
fn open_psbt(path: String, state: State<Shared>) -> ScanEvent {
    let read = std::fs::read(&path).map_err(|e| format!("Couldn't open the file: {e}"));
    let mut app = state.lock().unwrap();
    let Some(unsigned) = &app.unsigned else {
        return ScanEvent { error: Some("nothing to sign".into()), ..Default::default() };
    };
    match read.and_then(|b| signed_from_file(&b, unsigned)) {
        Ok(signed) => take_signed(&mut app, signed),
        Err(e) => ScanEvent { error: Some(e), ..Default::default() },
    }
}

/// One QR of the single-sig key scan: Goldfish's Connect wallet key, or a
/// key the way SeedSigner shows it, which may come in parts (None until
/// whole). Then the wallet it links, or why not.
fn scan_key(app: &mut App, texts: &mut TextScanner, text: &str) -> Option<Res<Overview>> {
    match texts.receive(text) {
        Ok(Some(whole)) => Some(link(app, &whole)),
        Ok(None) => None,
        Err(e) => Some(Err(e)),
    }
}

/// `mode` "key": Goldfish's Connect wallet QR, or SeedSigner's key
/// (emits "key" with the wallet).
/// `mode` "psbt": the signed transaction (emits "scan" with progress).
#[tauri::command(async)]
fn scan_start(mode: String, handle: AppHandle, state: State<Shared>) -> Res<()> {
    let picked = state.lock().unwrap().settings.camera.clone();
    let device = camera_to_open(picked, &companion::camera::list_cameras());
    let gen = {
        let mut app = state.lock().unwrap();
        app.scan_gen += 1;
        app.scan_gen
    };
    let h = handle.clone();
    let preview_handle = handle.clone();
    let mut texts = TextScanner::default();
    // the key and the signed PSBT come off Goldfish's screen; "text" may be paper
    let screen = mode != "text";
    let camera = Camera::start(&device, screen, move |text| {
        let shared = h.state::<Shared>();
        // A scan stopped or started again since (it can read a code before
        // scan_start below sees that) leaves the wallet alone; true stops it.
        if mode == "text" {
            // a cosigner's key or a descriptor (the backup sheet's in parts), for the page to place
            return match texts.receive(&text) {
                Ok(Some(text)) => {
                    // the last part may finish after the scan was stopped
                    if shared.lock().unwrap().scan_gen == gen {
                        let _ = h.emit("text", text);
                    }
                    true
                }
                Ok(None) => false, // more parts to come, or a damaged one: keep looking
                Err(e) => {
                    // read whole, but not a key or descriptor: say so and keep looking
                    if shared.lock().unwrap().scan_gen == gen {
                        let _ = h.emit("scan", ScanEvent { error: Some(e), ..Default::default() });
                    }
                    false
                }
            };
        }
        if mode == "key" {
            let linked = {
                let mut app = shared.lock().unwrap();
                if app.scan_gen != gen {
                    return true;
                }
                // a key in parts (SeedSigner's) isn't whole yet: keep looking
                match scan_key(&mut app, &mut texts, &text) {
                    Some(linked) => linked,
                    None => return false,
                }
            };
            let linked = linked.and_then(|ov| save_settings(&h).map(|_| ov));
            return match linked {
                Ok(ov) => {
                    let _ = h.emit("key", ov);
                    true
                }
                Err(e) => {
                    let _ = h.emit("scan", ScanEvent { error: Some(e), ..Default::default() });
                    false
                }
            };
        }
        let event = {
            let mut app = shared.lock().unwrap();
            if app.scan_gen != gen {
                return true;
            }
            feed(&mut app, &text)
        };
        // stop once a whole signed PSBT is in, enough signatures or not, or
        // refused: the next cosigner's QR is another scan, and Goldfish
        // looping the refused one would only read it again
        let done = event.sigs.is_some() || event.rejected;
        let _ = h.emit("scan", event);
        done
    }, move |preview| {
        let _ = preview_handle.emit("preview", preview);
    })?;
    // Take any old camera out under the lock, but drop it after: its thread
    // may be waiting on this same lock in its callback. If the scan was
    // stopped or started again while this camera opened, drop this one.
    let unused = {
        let mut app = state.lock().unwrap();
        if app.scan_gen == gen {
            std::mem::replace(&mut app.camera, Some(camera))
        } else {
            Some(camera)
        }
    };
    drop(unused);
    Ok(())
}

#[derive(Serialize)]
struct Cameras {
    cameras: Vec<companion::camera::CameraChoice>,
    current: String,
}

/// Which camera a scan opens: the one picked under the preview while it's
/// plugged in, else GOLDFISH_CAMERA, else the default if it gives a
/// picture, else the first that does. An empty list (macOS before it may
/// use the camera) says nothing about what's plugged in.
fn camera_to_open(picked: Option<String>, list: &[companion::camera::CameraChoice]) -> String {
    use companion::camera::DEFAULT_DEVICE;
    let listed = |d: &str| list.is_empty() || list.iter().any(|c| c.device == d);
    picked
        .filter(|p| listed(p))
        .or_else(|| std::env::var("GOLDFISH_CAMERA").ok())
        .or_else(|| listed(DEFAULT_DEVICE).then(|| DEFAULT_DEVICE.into()))
        .or_else(|| list.first().map(|c| c.device.clone()))
        .unwrap_or_else(|| DEFAULT_DEVICE.into())
}

/// The cameras to pick from under the preview, and the one a scan opens.
#[tauri::command(async)]
fn list_cameras(state: State<Shared>) -> Cameras {
    let cameras = companion::camera::list_cameras();
    let picked = state.lock().unwrap().settings.camera.clone();
    Cameras { current: camera_to_open(picked, &cameras), cameras }
}

/// Remember the camera picked under the preview, for the next scans too.
#[tauri::command(async)]
fn set_camera(device: String, handle: AppHandle, state: State<Shared>) -> Res<()> {
    state.lock().unwrap().settings.camera = Some(device);
    save_settings(&handle)
}

#[tauri::command(async)]
fn scan_stop(state: State<Shared>) {
    // Take it out first: the camera thread locks the state, so it can't be
    // joined while we hold the lock.
    let camera = {
        let mut app = state.lock().unwrap();
        app.scan_gen += 1;
        app.camera.take()
    };
    drop(camera);
}

/// Whether Broadcast goes to peers over the built-in Tor (see p2p.rs),
/// whatever Use Tor says: sending is quick and one-off, and the peer that
/// hears it first could tie the transaction to this computer's IP address.
/// A server you entered gets it itself, unless you ticked its box. Not on
/// regtest, which has no public peers, nor with a SOCKS5 proxy of your own (Use Tor off),
/// which it goes through instead.
fn over_tor(app: &App) -> bool {
    to_peers(app) && own_socks(app).is_none()
}

/// The SOCKS5 proxy you set (Use Tor off), if any.
fn own_socks(app: &App) -> Option<std::net::SocketAddr> {
    let proxy = app.settings.server.proxy.trim();
    proxy.strip_prefix("socks5h://").or_else(|| proxy.strip_prefix("socks5://"))?.parse().ok()
}

/// A broadcast goes to peers, not to the server: on Private there is none,
/// and a public one would see which IP it came from. A server you entered
/// gets it, since running it over Tor is up to whoever runs it, unless its
/// Send to peers over Tor box is ticked: a node relays it from its own IP
/// address unless it runs over Tor (Umbrel's doesn't by default). Not for
/// regtest, whose peers are only local, nor a custom signet like Mutinynet,
/// whose peers aren't the ones Dove knows.
fn to_peers(app: &App) -> bool {
    let server = &app.settings.server;
    (!server.entered() || server.peers)
        && !server.custom_signet
        && app.wallet.as_ref().is_some_and(|w| w.network() != bdk_wallet::bitcoin::Network::Regtest)
}

/// How Broadcast will send, for the Signed screen: "tor" (once Tor is up;
/// at once if it already is), "proxy" (your own SOCKS5 proxy) or "server"
/// (a server you entered, regtest or a custom signet: the server gets it).
#[tauri::command(async)]
fn tor_ready(state: State<Shared>) -> Res<&'static str> {
    {
        let app = state.lock().unwrap();
        if !to_peers(&app) {
            return Ok("server");
        }
        if !over_tor(&app) {
            return Ok("proxy");
        }
    }
    tor::proxy().map(|_| "tor")
}

/// The signed transaction as hex, to broadcast some other way.
#[tauri::command]
fn signed_hex(state: State<Shared>) -> Res<String> {
    let app = state.lock().unwrap();
    Ok(bdk_wallet::bitcoin::consensus::encode::serialize_hex(app.signed.as_ref().ok_or("nothing signed")?))
}

/// `via`: "" to peers (over the built-in Tor, or your own SOCKS5 proxy;
/// on regtest the server gets it itself), or, when that's slow or failed
/// and the user chose to, "server" (the wallet's server) or "direct"
/// (peers, from this computer's IP address).
#[tauri::command(async)]
fn broadcast_signed(via: String, handle: AppHandle, state: State<Shared>) -> Res<String> {
    let (tx, network, start, to_peers, tor, socks) = {
        let mut app = state.lock().unwrap();
        let to_peers = via != "server" && to_peers(&app);
        let tor = via.is_empty() && over_tor(&app);
        let socks = if via.is_empty() { own_socks(&app) } else { None };
        let tx = app.signed.clone().ok_or("nothing signed")?;
        let w = loaded(&mut app)?.1;
        (tx, w.network(), p2p::broadcast_start(w), to_peers, tor, socks)
    };
    let txid = if to_peers {
        let (h, via) = (handle.clone(), via.clone());
        let progress = move |stage: &'static str| {
            let _ = h.emit("broadcast-progress", (&via, stage));
        };
        p2p::broadcast(network, start, if tor { Some(tor::proxy()?) } else { socks }, &tx, progress)?
    } else {
        backend(&state)?.broadcast(&tx)?
    };
    let mut app = state.lock().unwrap();
    if let Some(w) = app.wallet.as_mut() {
        w.apply_unconfirmed_txs([(tx, std::time::UNIX_EPOCH.elapsed().unwrap().as_secs())]);
    }
    // a try that ends after another way already sent it (the screen lets
    // you pick one while Tor still tries) mustn't clear a newer payment
    let ours = app.signed.as_ref().is_some_and(|s| s.compute_txid() == txid)
        || app.unsigned.as_ref().is_some_and(|p| p.unsigned_tx.compute_txid() == txid);
    if ours {
        app.signed = None;
        app.unsigned = None;
    }
    if let Some((id, label, replaces)) = app.pending_label.take_if(|p| p.0 == txid.to_string()) {
        let _ = app.settings.labels.set("tx", &id, &label);
        if let Some(old) = replaces {
            let _ = app.settings.labels.set("tx", &old, "");
        }
    }
    keep_changes(&mut app);
    drop(app);
    // it's sent either way; an unsaved change goes with the next save
    let _ = save_settings(&handle);
    Ok(txid.to_string())
}

/// Download the latest release's firmware and check it; kept until installed.
/// Through the wallet's proxy: Private's is the built-in Tor, so GitHub
/// doesn't see this computer's IP either.
#[tauri::command(async)]
fn firmware_check(state: State<Shared>) -> Res<firmware::Release> {
    let server = state.lock().unwrap().settings.server.clone();
    let proxy = match server.resolve(bdk_wallet::bitcoin::Network::Bitcoin).1 {
        "tor" => format!("http://{}", tor::proxy()?),
        p => p.to_string(),
    };
    let (release, uf2) = firmware::download_latest(&proxy)?;
    state.lock().unwrap().firmware = Some(uf2);
    Ok(release)
}

/// The board's RP2350 drive, once Goldfish restarted into it. Off the main
/// thread: a mount going away as the board restarts can block for a moment.
#[tauri::command(async)]
fn firmware_drive() -> Option<String> {
    firmware::find_drive(&firmware::mount_roots()).map(|p| p.display().to_string())
}

#[tauri::command(async)]
fn firmware_install(state: State<Shared>) -> Res<()> {
    let drive = firmware::find_drive(&firmware::mount_roots()).ok_or("Goldfish's drive is gone. Restart it into the update screen again.")?;
    let uf2 = state.lock().unwrap().firmware.clone().ok_or("Check for the update first")?;
    firmware::write(&drive, &uf2)
}

fn main() {
    tauri::Builder::default()
        .plugin(tauri_plugin_opener::init())
        .plugin(tauri_plugin_dialog::init())
        .manage(Shared::default())
        .setup(|app| {
            if let Ok(dir) = app.path().app_data_dir() {
                tor::set_dir(dir.join("tor"));
                node::set_dir(dir.clone());
            }
            // Reopen the saved watch-only wallet, if any; a locked one waits
            // for the password.
            let shared = app.state::<Shared>();
            let mut state = shared.lock().unwrap();
            if is_locked_on_disk(app.handle()) {
                state.locked = true;
            } else {
                open_settings(&mut state, load_settings(app.handle()));
            }
            Ok(())
        })
        .invoke_handler(tauri::generate_handler![
            startup,
            unlock,
            start_over,
            set_password,
            forget_wallet,
            rescan_all,
            link_multisig,
            wallet_descriptor,
            wallet_key,
            next_wallet_frame,
            save_descriptor,
            save_backup_sheet,
            set_server,
            public_host,
            fee_rates,
            skip_scan,
            set_birthday,
            create_bump,
            import_key,
            sync,
            receive_address,
            new_receive_address,
            list_coins,
            tx_details,
            set_label,
            set_frozen,
            export_labels,
            import_labels,
            payment_request,
            create_send,
            next_frame,
            scan_text,
            psbt_text,
            save_psbt,
            open_psbt,
            scan_start,
            scan_stop,
            list_cameras,
            set_camera,
            tor_ready,
            signed_hex,
            broadcast_signed,
            firmware_check,
            firmware_drive,
            firmware_install,
        ])
        .build(tauri::generate_context!())
        .expect("error while running Goldfish Companion")
        .run(|app, event| {
            // Quit mid-scan: stop the camera so it gets its own settings
            // back (screen scans set exposure and focus by hand).
            if let tauri::RunEvent::Exit = event {
                scan_stop(app.state::<Shared>());
            }
        });
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn timeouts_are_told_by_their_os_error() {
        assert!(timed_out("Resource temporarily unavailable (os error 11)"));
        assert!(timed_out("Made one or multiple attempts, all errored:\n\t- Resource temporarily unavailable (os error 35)\n"));
        assert!(timed_out("Eine Verbindung konnte nicht hergestellt werden … (os error 10060)"));
        assert!(!timed_out("Connection reset by peer (os error 104)"));
        assert!(!timed_out("Not subscribed to the notifications of an address"));
        assert!(!timed_out("stopped"));
    }

    #[test]
    fn camera_to_open_prefers_a_plugged_in_pick() {
        use companion::camera::{CameraChoice, DEFAULT_DEVICE};
        if std::env::var("GOLDFISH_CAMERA").is_ok() {
            return;
        }
        let cam = |d: &str| CameraChoice { device: d.into(), name: d.into() };
        let list = [cam("/dev/video2"), cam("/dev/video4")];
        assert_eq!(camera_to_open(Some("/dev/video4".into()), &list), "/dev/video4");
        // unplugged, and no default in the list: the first that gives a picture
        assert_eq!(camera_to_open(Some("/dev/video9".into()), &list), "/dev/video2");
        assert_eq!(camera_to_open(None, &[cam(DEFAULT_DEVICE), cam("/dev/video2")]), DEFAULT_DEVICE);
        // nothing listed (macOS before permission): the pick stands
        assert_eq!(camera_to_open(Some("1".into()), &[]), "1");
        assert_eq!(camera_to_open(None, &[]), DEFAULT_DEVICE);
    }

    #[test]
    fn dates_parse_to_midnight_utc() {
        assert_eq!(parse_date("2017-08-24"), Ok(1_503_532_800));
        assert_eq!(parse_date("2024-02-29"), Ok(1_709_164_800));
        assert_eq!(parse_date(" 2026-12-06 "), Ok(1_796_515_200));
        for bad in ["", "2024", "2024-13-01", "24-01-01", "2024-01-xx", "1999-01-01"] {
            assert!(parse_date(bad).is_err(), "{bad}");
        }
    }

    /// The single-sig Scan QR with SeedSigner's own key QRs (the fixture of
    /// lib.rs's test): every part before the last links nothing and says
    /// nothing, then the wallet is linked.
    #[test]
    fn the_key_scan_links_seedsigners_single_sig_key_in_every_form() {
        let scans: Vec<serde_json::Value> =
            serde_json::from_str(include_str!("../tests/fixtures/seedsigner_keys.json")).unwrap();
        let mut seen = 0;
        // what Dove keeps for the key: the same text however SeedSigner showed it
        let mut kept = std::collections::BTreeSet::new();
        for scan in scans.iter().filter(|s| s["multisig"] == false) {
            let name = scan["name"].as_str().unwrap();
            let mut app = App::default();
            let mut texts = TextScanner::default();
            let mut linked = None;
            for part in scan["parts"].as_array().unwrap() {
                linked = scan_key(&mut app, &mut texts, part.as_str().unwrap());
                if linked.is_some() {
                    break;
                }
                assert!(app.account.is_none(), "{name}");
            }
            linked.unwrap_or_else(|| panic!("{name}: never whole")).unwrap_or_else(|e| panic!("{name}: {e}"));
            let account = app.account.as_ref().unwrap();
            let coin = if scan["testnet"] == true { "1h" } else { "0h" };
            assert!(account.descriptor.starts_with(&format!("wpkh([73c5da0a/84h/{coin}/0h]")), "{name}: {}", account.descriptor);
            assert!(!account.is_multisig(), "{name}");
            kept.insert(app.settings.key.clone().unwrap());
            seen += 1;
        }
        assert_eq!(seen, 18);
        // one for mainnet, one for testnet
        assert_eq!(kept.len(), 2, "{kept:?}");
        assert!(kept.contains("[73c5da0a/84h/0h/0h]xpub6CatWdiZiodmUeTDp8LT5or8nmbKNcuyvz7WyksVFkKB4RHwCD3XyuvPEbvqAQY3rAPshWcMLoP2fMFMKHPJ4ZeZXYVUhLv1VMrjPC7PW6V"));
        // a multisig key scanned there says what it is, once whole
        let scan = scans.iter().find(|s| s["multisig"] == true && s["name"].as_str().unwrap().starts_with("UrXpub")).unwrap();
        let (mut app, mut texts) = (App::default(), TextScanner::default());
        let said = scan["parts"].as_array().unwrap().iter().find_map(|p| scan_key(&mut app, &mut texts, p.as_str().unwrap()));
        assert!(said.unwrap().err().unwrap().contains("multisig key"));
        assert!(app.account.is_none());
        // then the single-sig key, in as many parts, on the same scan: that one is linked,
        // not the multisig key answered again
        let parts = scan["parts"].as_array().unwrap().len();
        let next = scans
            .iter()
            .find(|s| s["multisig"] == false && s["testnet"] == scan["testnet"] && s["name"].as_str().unwrap().starts_with("UrXpub") && s["parts"].as_array().unwrap().len() == parts)
            .unwrap();
        let linked = next["parts"].as_array().unwrap().iter().find_map(|p| scan_key(&mut app, &mut texts, p.as_str().unwrap()));
        assert!(linked.unwrap().is_ok());
        assert!(app.account.as_ref().unwrap().descriptor.starts_with("wpkh([73c5da0a/84h/"));
    }

    #[test]
    fn the_same_key_in_another_spelling_keeps_labels_and_birthday() {
        const ZPUB: &str = "[73c5da0a/84h/0h/0h]zpub6rFR7y4Q2AijBEqTUquhVz398htDFrtymD9xYYfG1m4wAcvPhXNfE3EfH1r1ADqtfSdVCToUG868RvUUkgDKf31mGDtKsAYz2oz2AGutZYs";
        const XPUB: &str = "[73c5da0a/84h/0h/0h]xpub6CatWdiZiodmUeTDp8LT5or8nmbKNcuyvz7WyksVFkKB4RHwCD3XyuvPEbvqAQY3rAPshWcMLoP2fMFMKHPJ4ZeZXYVUhLv1VMrjPC7PW6V";
        const TESTNET: &str = "[73c5da0a/84h/1h/0h]vpub5Y6cjg78GGuNLsaPhmYsiw4gYX3HoQiRBiSwDaBXKUafCt9bNwWQiitDk5VZ5BVxYnQdwoTyXSs2JHRPAgjAvtbBrf8ZhDYe2jWAqvZVnsc";
        let txid = "ab".repeat(32);
        let mut app = App::default();
        link(&mut app, ZPUB).unwrap();
        app.settings.labels.set("tx", &txid, "rent").unwrap();
        (app.settings.receive_index, app.settings.birthday) = (Some(7), Some("2024-02-29".into()));
        link(&mut app, XPUB).unwrap();
        assert_eq!(app.settings.key.as_deref(), Some(XPUB));
        assert_eq!(app.settings.labels.get("tx", &txid), Some("rent"));
        assert_eq!((app.settings.receive_index, app.settings.birthday.as_deref()), (Some(7), Some("2024-02-29")));
        // and Receive goes on from there, not from the first address again
        assert_eq!(companion::receive_address(app.wallet.as_mut().unwrap()).index, 7);
        // another wallet starts without them
        link(&mut app, TESTNET).unwrap();
        assert_eq!(app.settings.labels.get("tx", &txid), None);
        assert_eq!((app.settings.receive_index, app.settings.birthday.as_deref()), (None, None));
        assert_eq!(app.wallet.as_ref().unwrap().derivation_index(KeychainKind::External), None);
    }

    #[test]
    fn a_refused_psbt_ends_the_scan_but_a_stray_qr_does_not() {
        use bdk_wallet::bitcoin::{absolute::LockTime, base64::prelude::*, transaction::Version};
        let mut app = App::default();
        let stray = feed(&mut app, "hello");
        assert!(stray.error.is_some() && !stray.rejected);
        // a whole signed PSBT with nothing sent to sign: refused
        let tx = Transaction { version: Version::TWO, lock_time: LockTime::ZERO, input: vec![], output: vec![] };
        let psbt = BASE64_STANDARD.encode(Psbt::from_unsigned_tx(tx).unwrap().serialize());
        let refused = feed(&mut app, &psbt);
        assert!(refused.error.is_some() && refused.rejected);
    }

    #[test]
    fn another_transaction_is_refused_and_this_one_kept() {
        use bdk_wallet::bitcoin::{base64::prelude::*, bip32::Xpriv, NetworkKind};
        let root = Xpriv::new_master(NetworkKind::Test, &[7u8; 32]).unwrap();
        let mut w = Wallet::create(format!("wpkh({root}/84h/1h/0h/0/*)"), format!("wpkh({root}/84h/1h/0h/1/*)"))
            .network(bdk_wallet::bitcoin::Network::Signet)
            .create_wallet_no_persist()
            .unwrap();
        fund_for_demo(&mut w, 100_000);
        let to = w.peek_address(KeychainKind::External, 1).address.to_string();
        let ours = build_psbt(&mut w, &to, 30_000, 2.0).unwrap();
        let other = build_psbt(&mut w, &to, 40_000, 2.0).unwrap();
        let mut app = App { wallet: Some(w), unsigned: Some(ours.clone()), ..Default::default() };
        let ev = feed(&mut app, &BASE64_STANDARD.encode(other.serialize()));
        assert!(ev.rejected && ev.error.unwrap().contains("different transaction"));
        assert_eq!(app.unsigned.unwrap().unsigned_tx.compute_txid(), ours.unsigned_tx.compute_txid());
    }
}
