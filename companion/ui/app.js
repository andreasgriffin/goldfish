// Goldfish Companion page. All wallet logic is in Rust (src-tauri); this only
// switches views and calls commands.
const { invoke } = window.__TAURI__.core;
const { listen } = window.__TAURI__.event;

const $ = (id) => document.getElementById(id);
const VIEWS = ["unlock", "link", "wallet", "receive", "send", "tx", "bump", "settings", "update", "show", "key", "sign", "ready", "sent"];
let waiting = null; // txid of a signed transaction not broadcast yet
let current = null; // the linked wallet's overview
let showTimer = null;
let server = { url: "", proxy: "" };
let birthday = ""; // "YYYY-MM-DD": when the wallet was created, if said
// Private: Bitcoin's peer-to-peer network with compact block filters,
// through the Tor built into Dove. It's also what no setting means, so a
// public server (url "public") is only ever one picked in Settings.
// Without Tor, the same network directly (proxy empty). The Use Tor switch
// sets proxy "tor" for every mode: how other peers, and servers that aren't
// on the local network, are reached.
const PRIVATE = { url: "p2p://", proxy: "tor" };
const PUBLIC = { url: "public", proxy: "" };
const modeOf = (s) =>
  s.url === PUBLIC.url ? "public" : !s.url || (s.url === PRIVATE.url && (s.proxy === "tor" || !s.proxy)) ? "private" : "own";
const torOf = (s) => !s.url || s.proxy === "tor";
// syncs with progress: the peer-to-peer network, or your node's filters
const onNetwork = () => !server.url || server.url.startsWith("p2p") || server.url.startsWith("bitcoind");
// The top bar says how Dove finds payments, and who could see the wallet's
// addresses on the way.
const CONN = {
  private: ["i-shield", "Private · Tor", "Payments are found over Tor. No server sees your addresses."],
  direct: ["i-shield", "Private", "Payments are found on the Bitcoin network, without Tor. No server sees your addresses, but peers see your IP address."],
  own: ["i-server", "Server", "Payments are found through the server you entered."],
  public: ["i-eye", "Public server", "This public server sees your addresses. Pick Private in Settings to stop that."],
  // p2p:// through a proxy of your own (an older setting): Private, not a server
  proxied: ["i-shield", "Private · proxy", "Payments are found on the Bitcoin network through your proxy. No server sees your addresses."],
};
// The host a server address names, for the top bar: no scheme, port, path,
// and never a login (bitcoind://user:password@host).
function hostOf(url) {
  let h = url.replace(/^[a-z][a-z0-9+.-]*:\/\//i, "").replace(/\?cookie=.*$/, "");
  h = h.slice(h.lastIndexOf("@") + 1).split(/[/?#]/)[0];
  return h.startsWith("[") ? h.slice(0, h.indexOf("]") + 1) : h.replace(/:\d+$/, "");
}
function renderConn() {
  const mode = modeOf(server);
  const proxied = mode === "own" && server.url === PRIVATE.url;
  let [icon, label, tip] = CONN[proxied ? "proxied" : mode === "private" && !torOf(server) ? "direct" : mode];
  const host = mode === "own" && hostOf(server.url);
  if (host) {
    // a long .onion name by its start
    label = host.endsWith(".onion") && host.length > 20 ? `${host.slice(0, 8)}….onion` : host;
    tip = `Payments are found through ${host}.`;
  }
  $("conn").className = `pill conn ${proxied ? "private" : mode}`;
  $("conn").title = tip;
  $("conn").setAttribute("aria-label", `${label}: ${tip}`);
  $("conn").querySelector("use").setAttribute("href", `#${icon}`);
  $("conn-label").textContent = label;
}
let hasPassword = false;
let frameTimer = null;
let scanning = false;
let fwTimer = null; // looks for Goldfish's RP2350 drive while Update is open
let fwRelease = null; // the checked release, once downloaded
let fwBusy = false; // copying: drive polls still in flight must not touch the button

// On a wide window the wallet stays put and every other screen opens as a
// dialog over it; on a narrow one each screen takes the whole window.
const wide = matchMedia("(min-width: 900px)");
let currentView = "link";
function layout() {
  const dialog = wide.matches && !!current && currentView !== "wallet" && currentView !== "link";
  for (const v of VIEWS) $("v-" + v).hidden = !(v === currentView || (dialog && v === "wallet"));
  document.body.classList.toggle("dialog-open", dialog);
  $("backdrop").hidden = !dialog;
  $("v-" + currentView).setAttribute("role", dialog ? "dialog" : "region");
}
wide.addEventListener("change", layout);
$("backdrop").onclick = () => show("wallet");
document.addEventListener("keydown", (e) => {
  if (e.key === "Escape" && !$("sign-menu").hidden) return menu(false);
  if (e.key === "Escape" && !$("ready-menu").hidden) return otherMenu(false);
  if (e.key === "Escape" && document.body.classList.contains("dialog-open")) show("wallet");
});

function show(view) {
  currentView = view;
  layout();
  if (view !== "sign") stopFrames();
  if (view !== "show") clearInterval(showTimer);
  if (view !== "update") clearInterval(fwTimer);
  if (view === "wallet") $("w-waiting").hidden = !waiting;
  if (scanning) stopScan();
  error("");
  window.scrollTo(0, 0);
}

// Errors in words a person can act on, with the technical detail under it,
// shown under the open screen's header.
function friendly(raw) {
  const s = String(raw);
  if (/^Can't reach your node/.test(s)) return [s, ""]; // bitcoind://: it says which node
  if (/timed out|timeout|refused|unreachable|could not connect|failed to lookup|dns error|resolve|os error (101|110|111|113)|IoError|Minreq|HttpResponse|ConnectionReset|broken pipe|no peers|halted execution|no answer from the network|tor didn't connect|^tor:/i.test(s))
    return [onNetwork()
      ? "Can't reach the Bitcoin network. Check your internet connection."
      : "Can't reach the server. Check your internet connection, or the server in Settings.", s];
  return [s.charAt(0).toUpperCase() + s.slice(1), ""];
}
function error(e) {
  const el = $("error");
  el.hidden = !e;
  if (!e) return;
  const [text, detail] = friendly(e);
  $("error-text").textContent = text;
  $("error-detail").textContent = detail;
  // the screen in front: the dialog when one is open, not the wallet behind it
  const open = $("v-" + currentView);
  const bar = open?.querySelector(".bar");
  if (bar) bar.after(el);
  else if (open) open.prepend(el);
}
$("error-close").onclick = () => error("");

async function call(cmd, args) {
  error("");
  try {
    return await invoke(cmd, args);
  } catch (e) {
    error(e);
    throw e;
  }
}

// Amounts as Goldfish shows them: BIP177 ₿ (whole sats), BTC underneath.
const btc = (sat) => "₿" + Math.abs(sat).toLocaleString("en-US");
const inBtc = (sat) => (sat / 1e8).toFixed(8) + " BTC";
const fingerprint = (fp) => fp.slice(0, 4) + " " + fp.slice(4);
const groups = (a) => a.match(/.{1,4}/g).join(" ");
// "14:02" today, "26 Nov" this year, "26 Nov 2025" before
function when(t) {
  if (!t) return "";
  const d = new Date(t * 1000);
  const now = new Date();
  if (d.toDateString() === now.toDateString()) return d.toLocaleTimeString("en-GB", { hour: "2-digit", minute: "2-digit" });
  return d.toLocaleDateString("en-GB", { day: "numeric", month: "short", year: d.getFullYear() === now.getFullYear() ? undefined : "numeric" });
}
// "4/11" padded to " 4/11" with a figure space, so the caption keeps its width
const partOf = (f) => String(f.part).padStart(String(f.total).length, "\u2007") + "/" + f.total;
const shortId = (id) => id.slice(0, 8) + "…" + id.slice(-4);

function button(el, label, busy) {
  el.disabled = busy;
  el.querySelector("span").textContent = label;
}

// ---- link
// Changes with every scan started, stopped or finished: a camera that took
// a while to open (macOS's permission prompt) while the person moved on, or
// after a code was already read, is not shown.
let scanId = 0;
// "key" and "psbt" come off the signer's screen, "text" may be paper.
let scanMode = "";
// True once the camera runs for this scan.
async function startScan(mode) {
  const id = ++scanId;
  lastScanMode = mode;
  // scanning from here on, so leaving this screen while the last camera
  // stops or this one opens stops it
  const was = scanning;
  scanning = true;
  camera(false);
  if (was) await invoke("scan_stop");
  if (id !== scanId) return false;
  // shown before the camera opens, so a camera that won't can be swapped
  await showCameras();
  if (id !== scanId) return false;
  try {
    await call("scan_start", { mode });
  } catch (e) {
    if (id === scanId) scanning = false;
    return false;
  }
  if (id !== scanId) return false;
  // reset only now: until camera(true) shows the box, the preview listener
  // drops frames, so none from the last camera counts for this one
  scanMode = mode;
  darkSince = firstPreview = 0;
  screenSeen = false;
  camera(true);
  return true;
}
async function stopScan() {
  camera(false);
  scanId++;
  if (!scanning) return;
  scanning = false;
  await invoke("scan_stop");
}
// A code read ends the scan the same way.
function scanDone() {
  scanning = false;
  scanId++;
  camera(false);
  invoke("scan_stop");
}

// ---- which camera: a picker under the preview when there's more than one
let cameras = [];
let lastScanMode = "";
async function showCameras() {
  const { cameras: list, current } = await invoke("list_cameras").catch(() => ({ cameras: [] }));
  cameras = list;
  const pick = $("v-" + currentView).querySelector(".cam-pick");
  if (!pick || cameras.length < 2) return;
  const select = pick.querySelector("select");
  select.replaceChildren(...cameras.map((c) => new Option(c.name, c.device)));
  // the one the scan opens (Rust decides, so the two never disagree)
  select.value = current;
  pick.hidden = false;
}
for (const s of document.querySelectorAll(".cam-pick select")) s.onchange = async () => {
  await call("set_camera", { device: s.value }).catch(() => {});
  // again with the button that started it, so it says what it's doing
  // (enabled again first: busy, it ignores clicks)
  camera(false);
  const again = { key: "link-scan", psbt: "sign-scan", text: currentView === "link" ? "ms-scan" : "s-scan" };
  $(again[lastScanMode]).click();
};

// ---- camera preview
let darkSince = 0;
let firstPreview = 0;
let screenSeen = false;
// The hint's QR: a 9x9 code of the marks' modules (9 on a 10 pitch, rx 2),
// its finders a ring and a centre like the Goldfish eye.
{
  const rows = ["...1.1...", "....1....", "...11....", "1.1..11.1", ".11.1..1.", "1..11.1.1", "....1.11.", "...1..1.1", "....11.1."];
  let mods = "";
  rows.forEach((r, y) => [...r].forEach((c, x) => {
    if (c === "1") mods += `<rect class="mod" style="--row:${y}" x="${x * 10}" y="${y * 10}" width="9" height="9" rx="2"/>`;
  }));
  for (const [x, y] of [[0, 0], [60, 0], [0, 60]])
    mods += `<rect class="mod" style="--row:${y / 10}" x="${x + 1.5}" y="${y + 1.5}" width="26" height="26" rx="5" fill="none" stroke-width="3"/>`
      + `<rect class="mod" style="--row:${y / 10 + 1}" x="${x + 10}" y="${y + 10}" width="9" height="9" rx="2"/>`;
  const corners = ["M-14 2v-16h16", "M87 -14h16v16", "M103 87v16h-16", "M2 103h-16v-16"]
    .map((d) => `<path class="corner" d="${d}"/>`).join("");
  for (const svg of document.querySelectorAll(".cam-qr"))
    svg.innerHTML = corners + `<g class="code">${mods}</g><rect class="line" x="-10" y="-3" width="109" height="3" rx="1.5"/>`;
}
function camera(on) {
  for (const h of document.querySelectorAll(".cam-hint")) h.hidden = true;
  // only the camera box of the screen in front: Link and Review each have one
  for (const c of document.querySelectorAll(".cam, .cam-cancel, .cam-msg, .cam-pick")) c.hidden = true;
  if (on) for (const c of $("v-" + currentView).querySelectorAll(".cam, .cam-cancel" + (cameras.length > 1 ? ", .cam-pick" : ""))) c.hidden = false;
  // on Link, the camera takes the steps' place (the multisig panel keeps its own)
  if ($("link-ms").hidden && $("link-paste").hidden) $("link-intro").hidden = on;
  $("sign-show").hidden = on;
  if (!on) {
    button($("link-scan"), "Scan QR", false);
    button($("ms-scan"), "Scan a key or descriptor", false);
    button($("s-scan"), "Scan QR", false);
    button($("sign-scan"), $("sign-scan").dataset.label || "Scan signed QR", false);
  }
}
for (const b of document.querySelectorAll(".cam-cancel")) b.onclick = () => stopScan();
listen("preview", ({ payload: p }) => {
  const canvas = $("v-" + currentView).querySelector(".cam:not([hidden]) canvas");
  if (!canvas) return;
  canvas.width = p.width;
  canvas.height = p.height;
  const ctx = canvas.getContext("2d");
  const grey = atob(p.grey);
  const img = ctx.createImageData(p.width, p.height);
  let lit = 0;
  for (let i = 0; i < grey.length; i++) {
    const v = grey.charCodeAt(i);
    if (v > 90) lit++;
    img.data[4 * i] = img.data[4 * i + 1] = img.data[4 * i + 2] = v;
    img.data[4 * i + 3] = 255;
  }
  ctx.putImageData(img, 0, 0);
  // A screen scan's short exposure leaves the room near black: until a lit
  // screen or a code first comes in, show how to hold the QR. Once one has,
  // the preview stays for the rest of the scan, dark moments and all. The
  // first frames can still be at the camera's own exposure (a bright room),
  // so brightness counts only from 0.5 s in.
  if (!firstPreview) firstPreview = Date.now();
  const settled = Date.now() - firstPreview >= 500;
  if (p.codes.length || (settled && lit >= grey.length * 0.01)) screenSeen = true;
  const hint = scanMode !== "text" && !screenSeen;
  if (!hint) darkSince = 0;
  else if (!darkSince) darkSince = Date.now();
  canvas.parentElement.querySelector(".cam-hint").hidden = !darkSince || Date.now() - darkSince < 600;
  ctx.lineWidth = 3;
  ctx.lineJoin = "round";
  for (const code of p.codes) {
    ctx.strokeStyle = code.read ? "#15803D" : "#0A7ED0";
    ctx.beginPath();
    code.corners.forEach(([x, y], i) => (i ? ctx.lineTo(x, y) : ctx.moveTo(x, y)));
    ctx.closePath();
    ctx.stroke();
  }
});

// An Activity row's title is its label, or Received / Sent; a click (or
// Enter) edits the label in place (Enter or leaving keeps it, Escape
// doesn't). A label that comes from the address it paid is cleared there.
function noteable(title, t, changed) {
  const what = (t.net_sat >= 0 ? "Received" : "Sent") + (t.confirmed ? "" : " · pending");
  title.textContent = t.label ? t.label + (t.confirmed ? "" : " · pending") : what;
  title.className = "note-title";
  title.title = "Add a label";
  title.tabIndex = 0;
  title.setAttribute("role", "button");
  title.onkeydown = (e) => {
    if (e.key === "Enter" || e.key === " ") {
      e.preventDefault();
      title.onclick();
    }
  };
  title.onclick = () => {
    const input = document.createElement("input");
    input.className = "note";
    input.maxLength = 255;
    input.value = t.label || "";
    input.placeholder = what;
    input.setAttribute("aria-label", "Label");
    let done = false;
    const finish = async (keep) => {
      if (done) return;
      done = true;
      const label = input.value.trim();
      if (keep && label !== (t.label || "")) {
        try {
          if (!label && t.label_from) await call("set_label", { kind: "addr", reference: t.label_from, label });
          else await call("set_label", { kind: "tx", reference: t.txid, label });
          [t.label, t.label_from] = [label || null, null];
          changed?.();
        } catch (_) {}
      }
      input.replaceWith(title);
      noteable(title, t, changed);
    };
    input.onkeydown = (e) => {
      if (e.key === "Enter") finish(true);
      if (e.key === "Escape") {
        e.stopPropagation(); // the edit only, not the dialog it's in
        finish(false);
      }
    };
    input.onblur = () => finish(true);
    title.replaceWith(input);
    input.focus();
  };
}

function renderOverview(o) {
  current = o;
  // "2 of 3" (+ " multisig" where there's room), or the single key's fingerprint
  $("fp").textContent = o.multisig ? o.kind.replace(" multisig", "") : fingerprint(o.fingerprints[0]);
  $("fp-more").textContent = o.multisig ? " multisig" : "";
  $("fp-pill").classList.toggle("mono", !o.multisig);
  $("fp-pill").title = o.multisig ? o.kind : "Wallet details";
  $("fp-pill").querySelector("use").setAttribute("href", o.multisig ? "#i-users" : "#i-fingerprint");
  $("w-show").hidden = !o.multisig;
  $("net").hidden = o.network === "bitcoin";
  $("net").textContent = o.network.charAt(0).toUpperCase() + o.network.slice(1); // "Signet"
  $("bal").textContent = btc(o.confirmed_sat);
  $("bal-btc").textContent = inBtc(o.confirmed_sat);
  $("bal-pending").hidden = !o.pending_sat;
  // unconfirmed, either way: incoming, or the change of our own send
  $("bal-pending").textContent = `${btc(o.pending_sat)} unconfirmed`;
  $("w-waiting").hidden = !waiting;
  $("txs").replaceChildren(
    ...o.txs.map((t) => {
      const incoming = t.net_sat >= 0;
      const li = document.createElement("li");
      li.innerHTML = `<span class="ic"><svg><use href="#i-out"/></svg></span>
        <span class="what"><span></span><small></small></span><span class="right"><span class="amt"></span></span>`;
      if (t.can_bump) {
        const b = document.createElement("button");
        b.className = "bump";
        b.innerHTML = `<svg><use href="#i-zap"/></svg>Speed up`;
        b.onclick = () => openBump(t);
        li.querySelector(".right").append(b);
      }
      if (incoming) {
        li.querySelector(".ic").classList.add("in");
        li.querySelector("use").setAttribute("href", "#i-in");
        li.querySelector(".amt").classList.add("in");
      }
      noteable(li.querySelector(".what span"), t);
      li.querySelector(".what small").textContent = [
        shortId(t.txid),
        when(t.time),
        !incoming && t.fee_rate ? `${t.fee_rate.toFixed(1)} ₿/vB` : "",
      ].filter(Boolean).join(" · ");
      li.querySelector(".amt").textContent = (incoming ? "+" : "−") + btc(t.net_sat);
      // the row opens its details; its label and Speed up do their own thing
      li.className = "tx-row";
      li.tabIndex = 0;
      li.onclick = (e) => !e.target.closest(".note-title, input, .bump") && openTx(t);
      li.onkeydown = (e) => e.target === li && e.key === "Enter" && openTx(t);
      return li;
    }),
  );
  renderEmpty();
}

// ---- one transaction's details
const TX_DATE = { day: "numeric", month: "short", year: "numeric", hour: "2-digit", minute: "2-digit" };
// "bc1q w508 d6qe … f3t4", the whole address on hover
const shortAddr = (a) => (a.length > 24 ? groups(a.slice(0, 12)) + " … " + a.slice(-4) : a);
let openTxid = null;
let txAsk = 0; // the newest openTx: an older answer is for a screen that's gone
// again: the same transaction after a sync, kept where it was scrolled to
async function openTx(t, again) {
  const ask = ++txAsk;
  const d = await call("tx_details", { txid: t.txid });
  if (ask !== txAsk) return;
  // moved on while it loaded: from the wallet to another screen, or off this one
  if (again ? currentView !== "tx" || openTxid !== t.txid : currentView !== "wallet") return;
  openTxid = t.txid;
  const scroll = again && $("v-tx").scrollTop;
  if (!again) show("tx");
  const incoming = t.net_sat >= 0;
  $("tx-ic").classList.toggle("in", incoming);
  $("tx-ic").querySelector("use").setAttribute("href", incoming ? "#i-in" : "#i-out");
  $("tx-amt").textContent = (incoming ? "+" : "−") + btc(t.net_sat);
  $("tx-amt").classList.toggle("in", incoming);
  $("tx-btc").textContent = inBtc(Math.abs(t.net_sat));
  noteable($("tx-label"), t, () => {
    // a sync since may have replaced the row Activity draws from
    const row = current.txs.find((x) => x.txid === t.txid);
    if (row) [row.label, row.label_from] = [t.label, t.label_from];
    renderOverview(current);
    // and a refresh skipped while the label was being edited happens now
    if (row && currentView === "tx") openTx(row, true);
  });
  const rows = [
    ["Status", t.confirmed ? "Confirmed" : "Pending", t.confirmed ? "ok" : "pending"],
    [t.confirmed ? "Date" : "First seen", t.time ? new Date(t.time * 1000).toLocaleString("en-GB", TX_DATE) : "Unknown"],
    d.height !== null && ["Block", `${d.height.toLocaleString("en-US")} · ${d.confirmations.toLocaleString("en-US")} confirmation${d.confirmations === 1 ? "" : "s"}`],
    d.fee_sat !== null && ["Fee", `${btc(d.fee_sat)} · ${d.fee_rate.toFixed(1)} ₿/vB`],
    ["Size", `${d.vsize.toLocaleString("en-US")} vB`],
    ["Transaction ID", shortId(t.txid), "mono"],
  ].filter(Boolean);
  $("tx-kv").replaceChildren(
    ...rows.flatMap(([k, v, tone]) => {
      const dt = document.createElement("dt");
      const dd = document.createElement("dd");
      dt.textContent = k;
      dd.textContent = v;
      if (tone === "mono") dd.className = "mono tx-id";
      else if (tone) dd.className = "tx-status " + tone;
      if (k === "Transaction ID") {
        dd.title = t.txid;
        const b = document.createElement("button");
        b.className = "icon tx-copy";
        b.title = b.ariaLabel = "Copy transaction ID";
        b.innerHTML = `<svg><use href="#i-copy"/></svg>`;
        b.onclick = async () => {
          if (!(await copyText(t.txid))) return;
          b.querySelector("use").setAttribute("href", "#i-check");
          setTimeout(() => b.querySelector("use").setAttribute("href", "#i-copy"), 1600);
        };
        dd.append(b);
      }
      return [dt, dd];
    }),
  );
  // inputs from coins that were never this wallet's: one line says so
  const outside = d.inputs.filter((p) => p.sat === null).length;
  const fromOutside = d.coinbase
    ? [{ address: "Newly mined coins", sat: null }]
    : outside ? [{ address: outside === 1 ? "Another wallet" : `${outside} coins from another wallet`, sat: null }] : [];
  folded($("tx-in"), [...d.inputs.filter((p) => p.sat !== null), ...fromOutside]);
  folded($("tx-out"), d.outputs);
  // folded away; drawn when opened, at the width it then has
  if (!again) $("tx-more").open = false;
  $("tx-flow").replaceChildren();
  $("tx-more").ontoggle = () => {
    const open = $("tx-more").open;
    $("tx-more").querySelector("summary").textContent = open ? "Hide diagram" : "Show diagram";
    if (open) $("tx-flow").innerHTML = txFlow(d, incoming);
  };
  if ($("tx-more").open) $("tx-more").ontoggle();
  $("tx-bump").hidden = !t.can_bump;
  $("tx-bump").onclick = () => openBump(t);
  if (again) $("v-tx").scrollTop = scroll;
}
// A big transaction (a batch payout) has hundreds of outputs: lists and the
// diagram show this wallet's on top, up to FOLD in all, and the rest as one
// "N more" that the list can open.
const FOLD = 5;
function fold(parts) {
  const order = [...parts.filter((p) => p.mine), ...parts.filter((p) => !p.mine)];
  if (order.length <= FOLD + 1) return [parts, []];
  return [order.slice(0, FOLD), order.slice(FOLD)];
}
const sumSat = (ps) => ps.reduce((s, p) => s + (p.sat || 0), 0);
function folded(ul, parts) {
  const [shown, rest] = fold(parts);
  const items = shown.map(part);
  if (rest.length) {
    const li = document.createElement("li");
    li.className = "tx-fold";
    li.tabIndex = 0;
    li.setAttribute("role", "button");
    li.innerHTML = `<span class="dot f-other"></span><span class="what"><span></span></span><span class="amt"></span>`;
    li.querySelector(".what span").textContent = `${rest.length.toLocaleString("en-US")} more`;
    li.querySelector(".amt").textContent = btc(sumSat(rest));
    li.onclick = li.onkeydown = (e) => {
      if (e.type === "keydown" && e.key !== "Enter") return;
      ul.replaceChildren(...parts.map(part));
    };
    items.push(li);
  }
  ul.replaceChildren(...items);
}
// Whose a coin is, for its colour in the flow and its dot in the lists
const tone = (p) => (p.change ? "f-change" : p.mine ? "f-mine" : "f-other");
// The transaction as a flow: coins in on the left, payments (and the fee)
// out on the right, each band as thick as its amount, each bar saying whose
// it is and how much. Coins from another wallet are one bar; when the wallet
// doesn't know their amount, they're drawn as what the outputs leave over.
function txFlow(d, incoming) {
  const W = Math.max(240, $("tx-flow").clientWidth - 28), BAR = 6, GAP = 6, MIN = 30, PAD = 2;
  const who = (p) => (p.change ? "Change" : p.mine ? "This wallet" : incoming ? "Someone else" : "Paid");
  const more = (rest) => ({ v: sumSat(rest), c: "f-other", name: `${rest.length.toLocaleString("en-US")} more`, amt: btc(sumSat(rest)), t: `${rest.length} more` });
  const [outShown, outRest] = fold(d.outputs);
  const outs = outShown.map((p) => ({ v: p.sat, c: tone(p), name: who(p), amt: btc(p.sat), t: p.address }));
  if (outRest.length) outs.push(more(outRest));
  if (d.fee_sat) outs.push({ v: d.fee_sat, c: "f-fee", name: "Fee", amt: btc(d.fee_sat), t: "Fee" });
  const total = outs.reduce((s, o) => s + o.v, 0);
  const [inShown, inRest] = fold(d.inputs.filter((p) => p.sat !== null));
  const ins = inShown.map((p) => ({ v: p.sat, c: tone(p), name: p.mine ? "This wallet" : "Another wallet", amt: btc(p.sat), t: p.address }));
  if (inRest.length) ins.push(more(inRest));
  const unknown = d.inputs.filter((p) => p.sat === null).length;
  if (unknown) {
    const v = Math.max(total - ins.reduce((s, x) => s + x.v, 0), 1);
    ins.push(d.coinbase
      ? { v, c: "f-other", name: "Newly mined", amt: "", t: "Newly mined coins" }
      : { v, c: "f-other", name: "Another wallet", amt: unknown > 1 ? `${unknown} coins` : "", t: "Coins from another wallet" });
  }
  // room for every bar's label, and more for the amounts to show in
  const n = Math.max(ins.length, outs.length);
  const H = Math.max(150, n * (MIN + GAP) + 40);
  const stack = (side) => {
    const room = H - 2 * PAD - GAP * (side.length - 1);
    const sum = side.reduce((s, x) => s + x.v, 0) || 1;
    // the bars that get MIN take it from the rest, in proportion
    let hs = side.map((x) => (x.v / sum) * room);
    const small = hs.filter((h) => h < MIN).length;
    const big = hs.filter((h) => h >= MIN).reduce((s, h) => s + h, 0);
    const k = big ? (room - small * MIN) / big : 1;
    hs = hs.map((h) => (h < MIN ? MIN : h * k));
    let y = PAD;
    return side.map((x, i) => ((x.y = y), (x.h = hs[i]), (y += hs[i] + GAP), x));
  };
  const L = stack(ins), R = stack(outs);
  // the bands meet in the middle as one narrower stream, centred
  const meet = (side) => {
    const sum = side.reduce((s, x) => s + x.v, 0) || 1;
    const hm = H * 0.35;
    let y = (H - hm) / 2;
    side.forEach((x) => ((x.my = y), (x.mh = (x.v / sum) * hm), (y += x.mh)));
  };
  meet(L);
  meet(R);
  const mid = W / 2;
  const band = (x0, y0, h0, x1, y1, h1) => {
    const c = (x0 + x1) / 2;
    return `M${x0},${y0} C${c},${y0} ${c},${y1} ${x1},${y1} L${x1},${y1 + h1} C${c},${y1 + h1} ${c},${y0 + h0} ${x0},${y0 + h0} Z`;
  };
  const esc = (t) => String(t).replace(/&/g, "&amp;").replace(/</g, "&lt;");
  const label = (x, left) => {
    const tx = left ? BAR + 8 : W - BAR - 8;
    const cy = x.y + x.h / 2;
    const one = !x.amt;
    return `<text class="fl-name" x="${tx}" y="${one ? cy + 4 : cy - 2}" text-anchor="${left ? "start" : "end"}">${esc(x.name)}</text>` +
      (one ? "" : `<text class="fl-amt" x="${tx}" y="${cy + 12}" text-anchor="${left ? "start" : "end"}">${esc(x.amt)}</text>`);
  };
  const side = (xs, left) =>
    xs.map((x) => {
      const b = left ? band(BAR, x.y, x.h, mid, x.my, x.mh) : band(mid, x.my, x.mh, W - BAR, x.y, x.h);
      return `<g><title>${esc(x.t)}</title><path class="fl-band ${x.c}" d="${b}"/>` +
        `<rect class="fl-bar ${x.c}" x="${left ? 0 : W - BAR}" y="${x.y}" width="${BAR}" height="${x.h}" rx="2"/>${label(x, left)}</g>`;
    });
  return `<svg width="${W}" height="${H}" viewBox="0 0 ${W} ${H}" role="img" aria-label="Where this transaction's bitcoin came from and went">${[...side(L, true), ...side(R, false)].join("")}</svg>`;
}
function part(p) {
  const li = document.createElement("li");
  li.innerHTML = `<span class="dot ${p.sat === null ? "f-other" : tone(p)}"></span><span class="what"><span></span></span><span class="amt"></span>`;
  const what = li.querySelector(".what span");
  if (p.sat === null) {
    what.textContent = p.address;
    what.className = "muted";
  } else {
    what.textContent = shortAddr(p.address);
    what.title = p.address;
    what.className = "mono";
  }
  if (p.mine) {
    const tag = document.createElement("small");
    tag.className = "yours";
    tag.textContent = p.change ? "Change" : "This wallet";
    li.querySelector(".what").append(tag);
  }
  li.querySelector(".amt").textContent = p.sat === null ? "" : btc(p.sat);
  return li;
}

// What the Activity list says while it has nothing to list: still looking,
// nothing there, or the server out of reach.
let syncState = "idle"; // "syncing" | "ok" | "failed" | "idle"
let syncError = ""; // why the last sync failed
const EMPTY = {
  syncing: {
    icon: "i-sync", spin: true,
    title: "Looking for transactions",
    text: "This can take a minute the first time.",
  },
  ok: {
    icon: "i-in",
    title: "No transactions yet",
    text: "Bitcoin you receive to this wallet shows up here.",
    actions: [["receive", "secondary", "i-in", "Receive"]],
  },
  failed: {
    icon: "i-cloud-off", tone: "warn",
    title: "Can't reach the server",
    text: "Your wallet is fine. Check your connection, or pick another server in Settings.",
    actions: [["retry", "secondary", "i-sync", "Try again"], ["settings", "link", null, "Settings"]],
  },
};
// On the peer-to-peer network: progress while syncing, and no mempool, so a
// payment shows once it's in a block.
let progress = null;
let syncStarted = 0;
// Time left from how fast the sync has gone so far; none until there's
// enough to go on.
function timeLeft() {
  const spent = (Date.now() - syncStarted) / 1000;
  if (!progress || progress.percent === null || progress.overall < 2 || spent < 20) return "";
  const s = (spent * (100 - progress.overall)) / progress.overall;
  if (s < 60) return "Less than a minute left";
  if (s < 3600) return `About ${Math.round(s / 60)} min left`;
  return `About ${Math.round(s / 360) / 10} h left`;
}
// Where other peers stand in for your node, and how they're reached.
const ROUTE = { tor: "over Tor", proxy: "through your proxy", direct: "directly, and see your IP address" };
function viaNote(p) {
  const how = ROUTE[p.route] || ROUTE.tor;
  if (p.via === "no_filters")
    return `Your node doesn't share block filters, so other peers send them ${how}. Headers and blocks come from your node, or from those peers where it has pruned them.`;
  if (p.via === "pruned_node") return `Your node is pruned: other peers send the blocks it no longer has ${how}.`;
  if (p.via === "no_index")
    return `Your node has no block filter index, so other peers send the filters ${how}. Blocks, unconfirmed payments and fees come from your node${server.peers ? "" : ", and payments are sent through it"}.`;
  if (p.via === "no_index_pruned")
    return `Your node is pruned and has no block filter index, so other peers send the filters ${how}, and any old blocks it no longer has. Recent blocks, unconfirmed payments and fees come from your node${server.peers ? "" : ", and payments are sent through it"}.`;
  if (p.via === "pruned")
    return `Your node has pruned these blocks, so other peers send them ${how}${server.decoys ? ", each mixed with random other blocks" : ""}.`;
  return "";
}
const DATE = new Intl.DateTimeFormat("en-GB", { day: "numeric", month: "short", year: "numeric", timeZone: "UTC" });
// What the sync is doing, in plain words, under the one bar for the whole sync.
const PLAIN = {
  connecting: () => "Connecting to the network",
  headers: () => "Catching up with the network",
  filters: () => "Catching up with the network",
  checking: (p) => (p.first ? "Searching past blocks" : "Checking new blocks"),
  mempool: () => "Checking unconfirmed payments",
};
// On the network the sync shows only as "Syncing 11%" next to Activity; a
// click on it opens this: what it's doing in plain words, one bar for the
// whole sync, its percent and the time left once there's enough to go on
// (before anything can be measured the bar sweeps instead), and how peers
// stand in for a node where they do. On the first sync it offers to skip the
// past blocks or start them nearer the wallet's creation; with a date set,
// it shows the date.
// The card is built once and then updated in place: rebuilt on every
// progress event, its bar restarted each time, and a click on the date's
// pencil was lost when the button was replaced under the pointer.
const SYNC_CARD = `<div class="sync">
    <b data-k="plain"></b>
    <span class="sync-bar" data-k="bar"><i></i></span>
    <span class="sync-row sync-note"><span data-k="pct"></span><span data-k="left"></span></span>
    <span class="sync-row sync-note sync-date" data-k="date-row"><span data-k="date"></span><button class="link" data-act="birthday" aria-label="Change when the wallet was created" title="Change the date"><svg><use href="#i-edit"/></svg></button></span>
    <span class="sync-row sync-note sync-wrap" data-k="note-row"><span data-k="note"></span></span>
  </div>`;
function updateSync(root) {
  const p = progress || { step: "connecting", percent: 0, height: 0, first: false, number: 1, steps: 4, overall: 0, peers: 0, peers_needed: 2 };
  const k = (name) => root.querySelector(`[data-k="${name}"]`);
  const set = (name, text) => {
    if (k(name).textContent !== text) k(name).textContent = text;
  };
  const measured = p.step !== "connecting" && p.percent !== null;
  set("plain", PLAIN[p.step](p));
  const bar = k("bar");
  bar.classList.toggle("busy", !measured);
  bar.firstElementChild.style.width = `${measured ? Math.max(p.overall, 2) : 100}%`;
  set("pct", measured ? `${p.overall}%` : p.percent === null ? `Block ${p.height.toLocaleString("en-US")}` : "");
  set("left", timeLeft());
  // the first scan, with a creation date set: the date, and a way to change it
  k("date-row").hidden = !(p.first && birthday);
  set("date", birthday ? `Wallet created ${DATE.format(new Date(birthday))}` : "");
  const note = viaNote(p);
  k("note-row").hidden = !note;
  set("note", note);
}
const syncPop = () => $("sync-pop");
function renderSyncPop() {
  const pop = syncPop();
  if (syncState !== "syncing" || !onNetwork()) {
    pop.hidden = true;
    return;
  }
  // only before the past blocks are all checked: later, a skip would restart a finished scan
  const ask = progress?.first && ["headers", "filters", "checking"].includes(progress.step) && !birthday;
  const html = SYNC_CARD + (ask
    ? `<span class="sync-actions"><button class="secondary" data-act="skip">It's a new wallet</button><button class="secondary" data-act="birthday">Set start date</button></span>`
    : "");
  if (pop.dataset.html !== html) {
    pop.dataset.html = html;
    pop.innerHTML = html;
    for (const b of pop.querySelectorAll("button[data-act]"))
      b.onclick = () => {
        pop.hidden = true;
        ({ skip: skipScan, birthday: openBirthday })[b.dataset.act]();
      };
  }
  updateSync(pop.querySelector(".sync"));
}
document.addEventListener("click", (ev) => {
  if (!syncPop().hidden && !syncPop().contains(ev.target) && !$("w-sync").contains(ev.target)) syncPop().hidden = true;
});
document.addEventListener("keydown", (ev) => {
  if (ev.key === "Escape") syncPop().hidden = true;
});
const NETWORK = {
  // the progress is next to Activity; here only what the person can do meanwhile
  syncing: () => ({
    title: "Looking for your payments",
    text: "This can take a while the first time. You can already receive.",
    actions: [["receive", "secondary", "i-in", "Receive"]],
  }),
  // your node's mempool shows a payment at once; the network only once it's in a block
  ok: () => (server.url.startsWith("bitcoind") ? {} : { text: "Bitcoin you receive shows up here once it's in a block." }),
  // a reason Dove knows (say, your node doesn't share filters) in its own words
  failed: () => {
    const [reason, reach] = friendly(syncError);
    return !syncError || reach
      ? { title: "Can't reach the Bitcoin network", text: "Your wallet is fine. Check your connection, or pick another option in Settings." }
      : { title: "Can't sync", text: escapeHtml(reason) };
  },
};
const escapeHtml = (s) => String(s).replace(/[&<>"']/g, (c) => `&#${c.charCodeAt(0)};`);
function renderEmpty() {
  const el = $("txs-empty");
  el.hidden = (current?.txs.length ?? 0) > 0;
  if (el.hidden) return;
  const base = EMPTY[syncState] || EMPTY.ok;
  const st = onNetwork() ? { ...base, ...(NETWORK[syncState] || NETWORK.ok)() } : base;
  const html = `<span class="empty-badge${st.spin ? " spin" : ""}${st.tone ? " " + st.tone : ""}"><svg><use href="#${st.icon}"/></svg></span>
    <b>${st.title}</b>${st.text ? `<span>${st.text}</span>` : ""}
    ${st.actions ? `<span class="empty-actions">${st.actions
      .map(([act, cls, icon, label]) => `<button class="${cls}" data-act="${act}">${icon ? `<svg><use href="#${icon}"/></svg>` : ""}${label}</button>`)
      .join("")}</span>` : ""}`;
  // only what changed: the same card stays, and only its numbers move
  if (el.dataset.html !== html) {
    el.dataset.html = html;
    el.innerHTML = html;
    for (const b of el.querySelectorAll("button"))
      b.onclick = () => ({ receive: () => $("w-receive").click(), retry: sync, settings: () => openSettings("find") })[b.dataset.act]();
  }
}

function linked(o) {
  syncState = "syncing";
  renderOverview(o);
  show("wallet");
  sync();
}

// ---- first use: welcome, how many signers, link, backup (multisig), password, check on Goldfish
const STEPS = ["welcome", "type", "link", "backup", "password", "done"];
// one signer has nothing to back up here: its seed is the backup
const flow = () => STEPS.filter((s) => s !== "backup" || wzMultisig);
let wzStep = "welcome";
let wzMultisig = false;
function step(name) {
  wzStep = name;
  clearInterval(showTimer);
  if (scanning) stopScan();
  error("");
  for (const s of STEPS) $("wz-" + s).hidden = s !== name;
  const steps = flow();
  const i = steps.indexOf(name);
  // a dot for each step after the welcome
  $("wz-dots").hidden = i === 0;
  $("wz-dots").replaceChildren(...steps.slice(1).map((_, j) => Object.assign(document.createElement("i"), { className: j < i ? "on" : "" })));
  $("wz-back").hidden = i === 0;
  $("wz-next").hidden = !["welcome", "backup", "password", "done"].includes(name);
  button($("wz-next"), { welcome: "Get started", backup: "I saved it", password: "Set password", done: "Open wallet" }[name] || "", false);
  $("wz-skip").hidden = name !== "password";
  if (name === "password") {
    $("wz-pw").value = $("wz-pw-again").value = "";
    $("wz-pw").focus();
  }
  $("link-scan").hidden = $("link-alt").hidden = true;
  if (name === "link") linkPanel(wzMultisig ? "ms" : null);
  if (name === "backup") showBackup();
  if (name === "done") showDone();
  window.scrollTo(0, 0);
}
$("wz-back").onclick = () => {
  if (wzStep === "link" && !$("link-paste").hidden) return linkPanel(null);
  // the password step is passed over once there is one
  const steps = flow();
  step(steps[steps.indexOf(wzStep === "done" && hasPassword ? "password" : wzStep) - 1]);
};
$("wz-next").onclick = async () => {
  if (wzStep === "welcome") step("type");
  else if (wzStep === "backup") step(hasPassword ? "done" : "password");
  else if (wzStep === "password") savePassword();
  else if (wzStep === "done") openWallet();
};
$("wz-skip").onclick = () => step("done");
$("wz-password").onsubmit = (ev) => {
  ev.preventDefault();
  savePassword();
};
async function savePassword() {
  if (!$("wz-pw").value) return error("Enter a password, or skip this step.");
  if ($("wz-pw").value !== $("wz-pw-again").value) return error("The two passwords don't match.");
  button($("wz-next"), "Locking…", true);
  try {
    await call("set_password", { password: $("wz-pw").value });
  } catch (_) {
    return button($("wz-next"), "Set password", false); // shown in the error line
  }
  hasPassword = true;
  step("done");
}
for (const b of document.querySelectorAll("[data-type]"))
  b.onclick = () => {
    wzMultisig = b.dataset.type === "ms";
    step("link");
  };
// Private is the default: with no server picked yet (Settings has the
// others), the wallet opens on the peer-to-peer network through Tor.
async function openWallet() {
  renderConn();
  linked(current);
}
// Multisig: the descriptor as text, to keep with the seed backups
async function showBackup() {
  $("backup-text").textContent = "";
  $("backup-copy").dataset.text = "";
  $("backup-copy").disabled = true; // until the descriptor is here: never a "Copied" with nothing copied
  const w = await call("wallet_descriptor");
  if (wzStep !== "backup") return;
  $("backup-text").textContent = w.descriptor;
  $("backup-copy").dataset.text = w.descriptor;
  $("backup-copy").disabled = false;
}
// The last step: for one signer, the first address to check on Goldfish;
// for multisig, the wallet for each Goldfish to scan.
async function showDone() {
  const ms = !!current?.multisig;
  $("done-title").textContent = ms ? "Connect your signers" : "Make sure it's yours";
  $("done-hint").innerHTML = ms
    ? "Choose <b>Load multisig</b> to scan this with each Goldfish, then tap <b>Use wallet</b> if the details match."
    : "On Goldfish, tap <b>Scan QR</b> and scan this. It should say <b>Address verified</b>.";
  $("done-addr").hidden = ms;
  $("done-kv").hidden = !ms;
  $("done-qr").innerHTML = "";
  if (ms) {
    const w = await call("wallet_descriptor");
    if (wzStep === "done" && currentView === "link") showDescriptor(w, "done-qr", "done-kv");
    return;
  }
  const r = await call("receive_address");
  if (wzStep === "done") renderAddress(r, "done-qr", "done-addr");
}

$("link-scan").onclick = async () => {
  if (await startScan("key")) button($("link-scan"), "Looking for the QR…", true);
};
// One of: the intro (steps), the paste panel, the multisig panel.
function linkPanel(name) {
  $("link-intro").hidden = !!name;
  $("link-paste").hidden = name !== "paste";
  $("link-ms").hidden = name !== "ms";
  $("link-scan").hidden = !!name;
  $("link-alt").hidden = !!name;
}
$("link-paste-toggle").onclick = () => linkPanel("paste");
// linked: render it, then on to the backup (multisig) or password step
function linkedFirst(o) {
  renderOverview(o);
  wzMultisig = !!o.multisig; // a descriptor pasted as one signer's key is multisig too
  step(wzMultisig ? "backup" : hasPassword ? "done" : "password");
}
$("link-import").onclick = async () => linkedFirst(await call("import_key", { text: $("link-text").value }));
listen("key", (e) => {
  scanDone();
  button($("link-scan"), "Scan QR", false);
  linkedFirst(e.payload);
});

// ---- multisig: link from a descriptor or the cosigners' keys
$("ms-keys").oninput = () => ($("ms-threshold-field").hidden = $("ms-keys").value.includes("multi("));
$("ms-scan").onclick = async () => {
  if (await startScan("text")) button($("ms-scan"), "Looking for the QR…", true);
};
listen("text", (e) => {
  if (!scanning) return; // read as its scan was stopped: not for this screen any more
  scanDone();
  if (currentView === "send") return fillPayment(e.payload);
  button($("ms-scan"), "Scan a key or descriptor", false);
  const text = e.payload.trim();
  $("ms-keys").value = text.includes("multi(") ? text : ($("ms-keys").value.trim() + "\n" + text).trim();
  $("ms-keys").oninput();
});
$("ms-link").onclick = async () =>
  linkedFirst(await call("link_multisig", { threshold: Number($("ms-threshold").value), keys: $("ms-keys").value }));

// ---- the wallet's details from its pill: single-sig's key and path, or multisig's descriptor
$("fp-pill").onclick = async () => {
  if (current.multisig) return $("w-show").onclick();
  const k = await call("wallet_key");
  show("key");
  $("k-kv").replaceChildren(
    ...[
      ["Wallet", "Single-sig"],
      ["Fingerprint", fingerprint(k.fingerprint)],
      ["Path", k.path],
      ["First address", groups(k.first_address)],
    ].flatMap(([key, v]) => {
      const dt = document.createElement("dt");
      const dd = document.createElement("dd");
      dt.textContent = key;
      dd.textContent = v;
      dd.className = "mono";
      return [dt, dd];
    }),
  );
  quantumCheck("k-quantum");
  $("k-key").textContent = k.key;
  $("k-copy").dataset.text = k.key;
};

// Quantum check: an address shows only a hash of its key until a payment
// spends from it, which puts the key on the chain. Coins paid to it after
// that sit under a public key; moving them to a fresh address hides it again.
function quantumCheck(box) {
  const exposed = current.exposed_sat;
  const card = document.createElement("div");
  card.className = "card q-card" + (exposed ? " exposed" : "");
  card.innerHTML = `<span class="q-ic"><svg><use href="#${exposed ? "i-eye" : "i-shield"}"/></svg></span>
    <span class="q-text"><b></b><small></small></span>`;
  const many = current.exposed_addresses > 1;
  card.querySelector("b").textContent = !exposed
    ? "No keys on the chain"
    : many
      ? `${btc(exposed)} is on ${current.exposed_addresses} used addresses`
      : `${btc(exposed)} is on a used address`;
  card.querySelector("small").textContent = !exposed
    ? "Your coins are on addresses you haven't spent from, so a quantum computer has nothing to work with."
    : many
      ? "You spent from these addresses before, so their keys are on the chain. Move these coins to a fresh address to be safe."
      : "You spent from this address before, so its key is on the chain. Move these coins to a fresh address to be safe.";
  const head = document.createElement("p");
  head.className = "label";
  head.textContent = "Quantum check";
  $(box).replaceChildren(head, card);
  if (exposed) {
    const move = document.createElement("button");
    move.className = "secondary wide";
    move.innerHTML = '<svg><use href="#i-out"/></svg><span>Move to a fresh address</span>';
    move.onclick = () => openSend(true);
    $(box).append(move);
  }
}

// ---- show the multisig wallet to Goldfish
$("w-show").onclick = async () => {
  const w = await call("wallet_descriptor");
  show("show");
  showDescriptor(w, "sh-qr", "sh-kv");
  quantumCheck("sh-quantum");
};
function showDescriptor(w, qr, kv) {
  const rows = [
    ["Wallet", w.kind],
    ...w.fingerprints.map((fp, i) => [i ? "" : "Cosigners", fingerprint(fp)]),
    ["First address", groups(w.first_address)],
  ];
  $(kv).replaceChildren(
    ...rows.flatMap(([k, v]) => {
      const dt = document.createElement("dt");
      const dd = document.createElement("dd");
      dt.textContent = k;
      dd.textContent = v;
      dd.className = "mono";
      if (!k) dt.className = "cont"; // another cosigner: same row group
      if (k === "Cosigners" || (!k && v)) {
        // each cosigner's key fingerprint, with the fingerprint icon Goldfish shows beside its own
        dd.classList.add("cosigner");
        dd.insertAdjacentHTML("afterbegin", '<svg><use href="#i-fingerprint"/></svg>');
      }
      return [dt, dd];
    }),
  );
  const tick = async () => {
    const f = await invoke("next_wallet_frame");
    $(qr).innerHTML = f.svg; // SVG made by the qrcode crate from our own descriptor
  };
  tick();
  clearInterval(showTimer);
  showTimer = setInterval(tick, 250);
}

// signatures so far: how many are still needed, one row per cosigner,
// and the scan button counts along ("Scan signature 2 of 2")
function renderSigs(sigs) {
  const el = $("sign-sigs");
  el.hidden = !current?.multisig;
  if (el.hidden) return;
  const left = sigs.needed - sigs.have;
  const head = document.createElement("span");
  head.className = "sig-head";
  head.innerHTML = `<b></b><span></span>`;
  head.querySelector("b").textContent = `${left} more signature${left === 1 ? "" : "s"} needed`;
  head.querySelector("span").textContent = `${sigs.have} of ${sigs.needed}`;
  const bar = document.createElement("span");
  bar.className = "sig-bar";
  for (let i = 0; i < sigs.needed; i++) bar.append(Object.assign(document.createElement("i"), { className: i < sigs.have ? "on" : "" }));
  el.replaceChildren(
    head,
    bar,
    ...current.fingerprints.map((fp) => {
      const on = sigs.signers.includes(fp);
      const row = document.createElement("span");
      row.className = "signer" + (on ? " on" : "");
      row.innerHTML = `<span class="fp"><svg><use href="#i-fingerprint"/></svg><span></span></span><span class="state"></span>`;
      row.querySelector(".fp span").textContent = fingerprint(fp);
      row.querySelector(".state").innerHTML = on ? `<svg><use href="#i-check"/></svg>Signed` : "Waiting";
      return row;
    }),
  );
  const label = `Scan signature ${sigs.have + 1} of ${sigs.needed}`;
  $("sign-scan").dataset.label = label;
  button($("sign-scan"), label, false);
}

// ---- wallet
listen("sync-progress", ({ payload }) => {
  progress = payload;
  if (syncState !== "syncing") return;
  if (progress.step !== "connecting") button($("w-sync"), onNetwork() ? `Syncing ${progress.overall}%` : `Refreshing ${progress.overall}%`, !onNetwork());
  renderEmpty();
  renderSyncPop();
});
// the Electrum server says a payment came or was mined: refresh, or once the
// one running now is done
let syncAgain = false;
listen("wallet-changed", () => {
  if (syncState === "syncing") syncAgain = true;
  else sync();
});
let inflight = null;
let syncRun = 0; // a newer sync supersedes (and stops) an older one
// "45 s", "4 min 12 s", "1 h 5 min"
function took(ms) {
  const s = Math.round(ms / 1000);
  if (s < 60) return `${s} s`;
  if (s < 3600) return `${Math.floor(s / 60)} min ${s % 60} s`;
  return `${Math.floor(s / 3600)} h ${Math.floor((s % 3600) / 60)} min`;
}
async function sync() {
  const run = ++syncRun;
  syncAgain = false; // this one sees the change
  // on the network a sync can take long: its button opens the progress instead
  button($("w-sync"), onNetwork() ? "Syncing…" : "Refreshing…", !onNetwork());
  progress = null;
  syncStarted = Date.now();
  $("w-synced").hidden = true;
  syncState = "syncing";
  renderEmpty();
  renderSyncPop();
  try {
    const o = await (inflight = call("sync"));
    if (run !== syncRun) return;
    syncState = "ok";
    scanned = true;
    // how long this whole sync took, from the tap (or the start) to done
    $("w-synced").textContent = `Synced in ${took(Date.now() - syncStarted)}`;
    $("w-synced").title = `Finished at ${new Date().toLocaleTimeString()}`;
    $("w-synced").hidden = false;
    renderOverview(o);
    // an open transaction shows what the sync found (confirmed, or replaced
    // by a Speed up), unless its label is being edited
    if (currentView === "tx" && !$("v-tx").querySelector("input.note")) {
      const row = o.txs.find((x) => x.txid === openTxid);
      if (row) openTx(row, true);
      else show("wallet");
    }
    // payments just found may move Receive on, or allow more new addresses
    if (currentView === "receive") call("receive_address").then(showReceive, () => {});
    if (currentView === "send") loadCoins(true); // spent coins go, new ones come
  } catch (e) {
    if (run !== syncRun || String(e) === "stopped") return error(""); // superseded or skipped: another sync follows
    syncState = "failed";
    syncError = String(e);
    // with nothing to list, the Activity card says it; otherwise the error line does
    if (!current?.txs.length) error("");
    renderEmpty();
  } finally {
    if (run === syncRun) {
      button($("w-sync"), "Refresh", false);
      renderSyncPop();
      if (syncAgain) {
        syncAgain = false;
        sync();
      }
    }
  }
}
$("w-sync").onclick = () => {
  if (syncState !== "syncing") return sync();
  syncPop().hidden = !syncPop().hidden;
  renderSyncPop();
};
// "This wallet is new": stop checking past blocks, then follow new ones only.
async function skipScan() {
  await call("skip_scan");
  await inflight?.catch(() => {});
  sync();
}
$("w-receive").onclick = async () => {
  showReceive(await call("receive_address"));
  show("receive");
};
// a fresh address for each payer, so two payments can't be linked by it
$("r-new").onclick = async () => {
  button($("r-new"), "Making one…", true);
  try {
    showReceive(await call("new_receive_address"));
  } catch (_) {
    $("r-new").disabled = false;
  } finally {
    $("r-new").querySelector("span").textContent = "New address";
  }
};
function showReceive(r) {
  $("r-label").textContent = `Address #${r.index}`;
  $("r-note").value = $("r-note").dataset.saved = r.label || "";
  $("r-note").dataset.address = r.address;
  renderAddress(r, "r-qr", "r-addr");
  $("r-copy").dataset.text = r.address;
  $("r-new").disabled = !r.more;
  $("r-full").hidden = r.more;
}
function renderAddress(r, qr, addr) {
  $(qr).innerHTML = r.qr; // SVG made by the qrcode crate from our own address
  // groups of four, every other one lighter, to compare against Goldfish's screen
  $(addr).replaceChildren(
    ...r.address.match(/.{1,4}/g).map((g, i) => {
      const span = document.createElement("span");
      span.textContent = g;
      if (i % 2) span.className = "alt";
      return span;
    }),
  );
}
// the address's label, kept as it's typed; a payment to it shows it in Activity
// (a save that fails puts the saved one back)
$("r-note").onchange = async () => {
  const note = $("r-note");
  try {
    await call("set_label", { kind: "addr", reference: note.dataset.address, label: note.value });
    note.dataset.saved = note.value;
  } catch (_) {
    note.value = note.dataset.saved;
  }
};
$("w-send").onclick = () => openSend(false);
// exposed: tick the coins whose key is public, to move them to a fresh address
function openSend(exposed) {
  show("send");
  sendAll(false);
  loadRates("s-rates", "s-fee");
  loadCoins(false, exposed);
}
// Settings is a list of rows; each opens its own page, filled afresh from
// what is saved, so a page left without saving shows what holds.
let setPage = "list";
function openSettings(page = "list") {
  show("settings");
  settingsPage(page);
}
function settingsPage(page) {
  setPage = page;
  for (const el of document.querySelectorAll("#v-settings .set-page")) el.hidden = el.id !== "sp-" + page;
  $("set-title").textContent = $("sp-" + page).dataset.title || "Settings";
  $("set-forget").dataset.sure = "";
  $("set-forget").querySelector("b").textContent = "Forget this wallet";
  if (page === "list") {
    const mode = modeOf(server);
    $("row-find").textContent = CONN[mode === "private" && !torOf(server) ? "direct" : mode][1];
    $("row-created").textContent = birthday ? DATE.format(new Date(birthday)) : "Not set";
    $("row-password").textContent = hasPassword ? "On" : "Off";
    $("set-backup").hidden = !current?.multisig;
  }
  // while a save runs, the form keeps what it is saving
  if (page === "find" && !$("set-save").disabled) {
    $("set-url").value = modeOf(server) === "own" ? server.url : "";
    $("set-proxy").value = modeOf(server) === "own" && server.proxy !== "tor" ? server.proxy : "";
    $("set-tor").checked = torOf(server);
    $("set-decoys").checked = !!server.decoys;
    $("set-waits").checked = !!server.waits;
    $("set-advanced").open = !!server.decoys || !!server.waits;
    $("set-peers").checked = !!server.peers;
    showExamples(false);
    invoke("public_host").then((host) => ($("set-public").textContent = `Quickest, but ${host} sees your addresses.`));
    pickSetServer(modeOf(server));
    $("set-ok").hidden = true;
  }
  if (page === "created") {
    $("bd-date").value = birthday;
    $("bd-ok").hidden = true;
    $("bd-clear").hidden = !birthday;
    $("bd-rescan").hidden = !scanned;
    bdReset();
  }
  if (page === "password") passwordSection();
  error("");
  window.scrollTo(0, 0);
}
for (const b of document.querySelectorAll("#sp-list [data-page]")) b.onclick = () => settingsPage(b.dataset.page);
$("conn").onclick = () => openSettings("find");
$("w-settings").onclick = () => openSettings();
// An earlier date has the next sync check the blocks from it up to the old
// one: once the wallet has synced, saving one takes a second tap. A later
// one checks nothing again, and what was found stays.
let scanned = false;
const earlier = (date) => date < birthday; // "" is 2017, before any date
function bdReset() {
  $("set-rescan").dataset.sure = "";
  $("set-rescan").classList.remove("danger");
  $("set-rescan").querySelector("span").textContent = "Sync from scratch";
  $("set-rescan-hint").textContent = "Missing a payment? Dove can forget what syncs found and look again from the date above.";
  $("bd-clear").dataset.sure = "";
  $("bd-clear").classList.remove("danger");
  $("bd-clear").textContent = "Clear";
  $("bd-clear-hint").hidden = true;
  $("bd-save").dataset.sure = "";
  $("bd-save").querySelector("span").textContent = "Save date";
}
// a date field can't be emptied in every webview: clear it and save
$("bd-clear").onclick = () => {
  if (scanned && $("bd-clear").dataset.sure !== "1") {
    $("bd-clear").dataset.sure = "1";
    $("bd-clear").classList.add("danger");
    $("bd-clear").textContent = "Tap again";
    $("bd-clear-hint").hidden = false;
    return;
  }
  bdReset();
  $("bd-date").value = "";
  $("bd-save").dataset.sure = "1"; // asked already
  $("bd-form").requestSubmit();
};
$("bd-date").oninput = bdReset;
// from the first scan's card: Settings, at the wallet's creation date
function openBirthday() {
  openSettings("created");
  $("bd-date").focus();
}
$("bd-form").onsubmit = async (ev) => {
  ev.preventDefault();
  const date = $("bd-date").value.trim();
  if (scanned && earlier(date) && $("bd-save").dataset.sure !== "1") {
    $("bd-save").dataset.sure = "1";
    $("bd-save").querySelector("span").textContent = `Tap again: the blocks from ${date ? "this date" : "2017"} up to the old one are checked`;
    return;
  }
  const was = birthday;
  $("bd-save").dataset.sure = "";
  button($("bd-save"), "Saving…", true);
  try {
    const r = await call("set_birthday", { date });
    birthday = date;
    $("bd-clear").hidden = !birthday;
    const from = !date ? "2017" : r.height ? `block ${r.height.toLocaleString("en-US")}` : "";
    $("bd-ok").textContent = !scanned
      ? !date
        ? "Saved. The first sync looks at every block since 2017."
        : r.height
          ? `Saved. The first sync looks from block ${r.height.toLocaleString("en-US")} on.`
          : "Saved. Test networks are short, so Dove still looks from their first block."
      : date === was
        ? "Saved."
        : date < was
          ? from
            ? `Saved. The next sync checks the blocks from ${from} up to where it looked before.`
            : "Saved. Test networks are short, so Dove already looked from their first block."
          : "Saved. Nothing to check again: the payments found stay.";
    $("bd-ok").hidden = false;
    current = await call("startup").then((s) => {
      scanned = s.scanned;
      return s.wallet || current;
    });
    $("bd-rescan").hidden = !scanned;
    if (current) renderOverview(current);
    sync();
  } catch (_) {
    // shown in the error line
  } finally {
    button($("bd-save"), "Save date", false);
  }
};
// Everything again: what syncs found is forgotten (and the kept block
// headers), then a sync from the creation date. Two taps.
$("set-rescan").onclick = async () => {
  if ($("set-rescan").dataset.sure !== "1") {
    $("set-rescan").dataset.sure = "1";
    $("set-rescan").classList.add("danger");
    $("set-rescan").querySelector("span").textContent = "Tap again to sync from scratch";
    $("set-rescan-hint").textContent = "Dove forgets what syncs found and looks for your payments all over again, which can take a long time.";
    return;
  }
  bdReset();
  try {
    await call("rescan_all");
    $("bd-ok").textContent = "Starting over: the next sync looks for your payments all over again.";
    $("bd-ok").hidden = false;
    current = await call("startup").then((s) => {
      scanned = s.scanned;
      return s.wallet || current;
    });
    $("bd-rescan").hidden = !scanned;
    if (current) renderOverview(current);
    sync();
  } catch (_) {
    // shown in the error line
  }
};
window.__TAURI__.app.getVersion().then((v) => { $("set-version").textContent = `Dove ${v}`; }, () => {});

// ---- fee suggestions: chips that fill the fee field
let ratesAsked = 0; // the newest request; an older answer belongs to a form that's gone
async function loadRates(chips, input) {
  const ask = ++ratesAsked;
  $(input).dataset.edited = "";
  // the chips hold their place while the estimates load, so the form doesn't jump
  for (const b of $(chips).querySelectorAll("button")) {
    b.querySelector("span").textContent = "…";
    b.disabled = true;
    b.setAttribute("aria-pressed", "false");
  }
  $(chips).hidden = false;
  let rates;
  try {
    rates = await invoke("fee_rates");
  } catch (_) {
    if (ask === ratesAsked) $(chips).hidden = true;
    return; // no estimates: the field keeps what it has
  }
  if (ask !== ratesAsked) return;
  for (const b of $(chips).querySelectorAll("button")) {
    const r = rates[b.dataset.rate];
    b.querySelector("span").textContent = `${r} ₿/vB`;
    b.onclick = () => pick(chips, input, b, r);
    b.disabled = false;
  }
  const normal = $(chips).querySelector('[data-rate="normal"]');
  if (input === "s-fee" && !$(input).dataset.edited) pick(chips, input, normal, rates.normal); // a rate typed while waiting stays
  return rates;
}
function pick(chips, input, button, rate) {
  $(input).value = rate;
  for (const b of $(chips).querySelectorAll("button")) b.setAttribute("aria-pressed", String(b === button));
}
for (const id of ["s-fee", "b-fee"]) {
  $(id).oninput = () => {
    $(id).dataset.edited = "1";
    for (const b of $(id === "s-fee" ? "s-rates" : "b-rates").querySelectorAll("button")) b.setAttribute("aria-pressed", "false");
  };
}

// ---- speed up (RBF)
let bumping = null;
async function openBump(t) {
  bumping = t;
  show("bump");
  $("b-txid").textContent = shortId(t.txid);
  $("b-now").textContent = t.fee_rate ? `${t.fee_rate.toFixed(1)} ₿/vB` : "unknown";
  $("b-fee").value = t.fee_rate ? Math.ceil(t.fee_rate + 1) : "";
  const rates = await loadRates("b-rates", "b-fee");
  if (rates && !$("b-fee").dataset.edited && t.fee_rate && rates.fast > t.fee_rate) pick("b-rates", "b-fee", $("b-rates").querySelector('[data-rate="fast"]'), rates.fast);
}
$("b-form").onsubmit = async (ev) => {
  ev.preventDefault();
  showReview(await call("create_bump", { txid: bumping.txid, satPerVb: Number($("b-fee").value) }));
};

// ---- settings
let setServer = "public";
// each kind of server's usual address on the wallet's network: picking one
// fills it in with the host selected, to type over
const RPC_PORTS = { bitcoin: 8332, testnet: 18332, testnet4: 48332, signet: 38332, regtest: 18443 };
const HOST = "192.168.1.10";
const LOCAL = "127.0.0.1";
function serverExample(kind) {
  const rpc = RPC_PORTS[current?.network] || RPC_PORTS.bitcoin;
  return {
    // on this computer: no login, Dove reads the node's cookie
    bitcoind: `bitcoind://${LOCAL}:${rpc}`,
    electrum: `ssl://${HOST}:50002`,
  }[kind];
}
function showExamples(open) {
  $("set-examples").hidden = !open;
  $("set-examples-show").textContent = open ? "Hide examples" : "Examples";
  $("set-examples-show").setAttribute("aria-expanded", open);
}
$("set-examples-show").onclick = () => showExamples($("set-examples").hidden);
for (const b of $("set-examples").querySelectorAll("button")) {
  b.onclick = () => {
    showExamples(false);
    const url = serverExample(b.dataset.kind);
    const input = $("set-url");
    input.value = url;
    input.focus();
    const host = url.includes(HOST) ? HOST : LOCAL;
    const at = url.indexOf(host);
    input.setSelectionRange(at, at + host.length);
  };
}
function pickSetServer(kind) {
  setServer = kind;
  for (const r of document.querySelectorAll("[name=set-mode]")) r.checked = r.value === kind;
  $("set-own").hidden = kind !== "own";
  for (const b of $("set-examples").querySelectorAll("button")) b.querySelector(":scope > code").textContent = serverExample(b.dataset.kind);
  // a proxy of your own only stands in for Tor
  $("set-proxy-row").hidden = kind !== "own" || $("set-tor").checked;
  // a public server sends no blocks; waits need Tor or a proxy
  $("set-advanced").hidden = kind === "public";
  $("set-waits").disabled = !viaProxy();
}
function viaProxy() {
  return $("set-tor").checked || (setServer === "own" && $("set-proxy").value.trim() !== "");
}
$("set-tor").onchange = () => pickSetServer(setServer);
$("set-proxy").oninput = () => ($("set-waits").disabled = !viaProxy());
for (const r of document.querySelectorAll("[name=set-mode]"))
  r.onchange = () => {
    pickSetServer(r.value);
    if (setServer === "own") $("set-url").focus();
  };
$("set-form").onsubmit = async (ev) => {
  ev.preventDefault();
  const tor = $("set-tor").checked;
  const proxy = tor ? "tor" : setServer === "own" ? $("set-proxy").value.trim() : "";
  const blocks = { decoys: $("set-decoys").checked, waits: $("set-waits").checked, peers: false };
  const next =
    setServer === "private"
      ? { ...PRIVATE, proxy, ...blocks }
      : setServer === "own"
        ? { url: $("set-url").value.trim(), proxy, ...blocks, peers: $("set-peers").checked }
        : { ...PUBLIC, proxy, ...blocks };
  if (setServer === "own" && !next.url) return error("Enter your server's address, or pick another option.");
  // p2p:// with no node is Private's: here it has to name your node
  if (setServer === "own" && /^p2p(:\/\/)?\/*$/i.test(next.url))
    return error("Enter your node's address and port, like p2p://192.168.1.10:8333. For peers found on the network, pick Private.");
  button($("set-save"), tor ? "Starting Tor…" : "Checking the server…", true);
  try {
    const r = await call("set_server", next);
    server = next;
    renderConn();
    $("set-ok").textContent = r.rates
      ? `Connected and saved. Fees now ${r.rates.fast} / ${r.rates.normal} / ${r.rates.slow} ₿/vB.${r.about ? " " + r.about : ""}`
      : r.about
        ? `Connected and saved. ${r.about}`
        : "Saved. Dove now finds your payments on the Bitcoin network.";
    $("set-ok").hidden = false;
    sync();
  } catch (_) {
    // shown in the error line
  } finally {
    button($("set-save"), "Save", false);
  }
};
$("set-forget").onclick = async () => {
  const label = $("set-forget").querySelector("b");
  if ($("set-forget").dataset.sure !== "1") {
    $("set-forget").dataset.sure = "1";
    label.textContent = "Tap again to forget";
    return;
  }
  await call("forget_wallet");
  $("set-forget").dataset.sure = "";
  label.textContent = "Forget this wallet";
  current = null;
  for (const id of ["link-text", "ms-keys"]) $(id).value = "";
  wzMultisig = false;
  show("link");
  step("welcome");
};
for (const b of document.querySelectorAll(".back")) b.onclick = () => show("wallet");
// a Settings page goes back to the list, and so does Update Goldfish
$("v-settings").querySelector(".back").onclick = () => (setPage === "list" ? show("wallet") : settingsPage("list"));
$("v-update").querySelector(".back").onclick = () => openSettings();

// ---- update Goldfish: check, update mode, install. Nothing goes to GitHub
// until Check for update.
const UP_STEPS = ["check", "found", "connect", "done"];
let upStep = "check";
function upGo(name) {
  upStep = name;
  clearInterval(fwTimer);
  for (const s of UP_STEPS) $("up-" + s).hidden = s !== name;
  $("up-btn").hidden = false;
  if (name === "check") button($("up-btn"), "Check for update", false);
  if (name === "found") button($("up-btn"), "Continue", false);
  if (name === "done") button($("up-btn"), "Done", false);
  if (name === "connect") {
    const poll = async () => {
      const drive = await invoke("firmware_drive");
      if (fwBusy || upStep !== "connect") return;
      $("up-status").textContent = drive ? "Found Goldfish in update mode." : "Looking for Goldfish…";
      $("up-status").classList.toggle("found", !!drive);
      button($("up-btn"), `Install ${fwRelease.tag}`, !drive);
    };
    poll();
    fwTimer = setInterval(poll, 1000);
  }
}
$("set-update").onclick = () => {
  show("update");
  upGo("check");
};
$("up-tag").onclick = () => window.__TAURI__.opener.openUrl(fwRelease.url).catch(error);
$("up-btn").onclick = async () => {
  if (upStep === "check") {
    button($("up-btn"), "Downloading…", true);
    try {
      fwRelease = await invoke("firmware_check");
    } catch (e) {
      // the network errors friendly() knows would point at the wallet's server
      const offline = friendly(e)[0].startsWith("Can't reach");
      error(offline ? "Can't reach GitHub. Check your internet connection, or the proxy in Settings." : e);
      button($("up-btn"), "Check for update", false);
      return;
    }
    $("up-title").textContent = `Goldfish ${fwRelease.tag}`;
    $("up-tag").textContent = fwRelease.tag;
    $("up-sha").textContent = fwRelease.sha256;
    upGo("found");
  } else if (upStep === "found") {
    upGo("connect");
  } else if (upStep === "connect") {
    clearInterval(fwTimer);
    fwBusy = true;
    button($("up-btn"), "Installing…", true);
    $("up-status").textContent = "Keep Goldfish plugged in.";
    try {
      await call("firmware_install");
    } catch (_) {
      upGo("connect");
      return;
    } finally {
      fwBusy = false;
    }
    $("up-done-text").textContent = `Goldfish restarts by itself. Its home screen should now show ${fwRelease.tag} in the corner.`;
    upGo("done");
  } else {
    show("wallet");
  }
};

// ---- send
$("s-form").onsubmit = async (ev) => {
  ev.preventDefault();
  if (coinsLoading) return; // the ticks aren't known yet: none would mean every coin
  const all = $("s-all").getAttribute("aria-pressed") === "true";
  const r = await call("create_send", {
    to: $("s-to").value.trim(),
    amountSat: all ? null : Number($("s-amount").value),
    satPerVb: Number($("s-fee").value),
    coins: pickedCoins().map((c) => c.outpoint),
    // put on the transaction once it's broadcast
    label: $("s-note").value,
  });
  showReview(r);
};

// To from a QR or a pasted bitcoin: link, which may name the amount.
// One that can't be paid here leaves the form as it was.
$("s-scan").onclick = async () => {
  if (await startScan("text")) button($("s-scan"), "Looking…", true);
};
$("s-to").onpaste = (e) => {
  const text = e.clipboardData.getData("text").trim();
  if (!/^bitcoin:/i.test(text)) return; // a plain address pastes as it is
  e.preventDefault();
  fillPayment(text);
};
async function fillPayment(text) {
  const p = await call("payment_request", { text });
  $("s-to").value = p.address;
  if (p.amount_sat != null) {
    sendAll(false);
    $("s-amount").value = p.amount_sat;
  }
}

// "All": everything in the picked coins (or the wallet), less the fee
function sendAll(on) {
  $("s-all").setAttribute("aria-pressed", String(on));
  $("s-amount").disabled = on;
  $("s-amount").required = !on;
  $("s-amount").placeholder = on ? "All, less the fee" : "10,000";
  if (on) $("s-amount").value = "";
}
$("s-all").onclick = () => sendAll($("s-all").getAttribute("aria-pressed") !== "true");

// Coins: none ticked lets Dove choose; ticked ones are the only ones spent
let coinList = [];
let coinsLoading = false;
let coinsAsked = 0; // the newest request; an older answer is stale
// keepTicks: after a sync, ticks stay on the coins that are still there
async function loadCoins(keepTicks, tickExposed = false) {
  const ask = ++coinsAsked;
  const keep = new Set(keepTicks ? pickedCoins().map((c) => c.outpoint) : []);
  // Review waits for the list: submitted meanwhile, old or missing ticks
  // could spend the wrong coins
  coinsLoading = true;
  $("s-form").querySelector("button.primary").disabled = true;
  if (!keepTicks) {
    // a fresh Send starts with nothing ticked
    coinList = [];
    $("s-coin-list").replaceChildren();
    $("s-coins").hidden = true;
    $("s-coins").open = false;
  }
  let fresh;
  try {
    fresh = await invoke("list_coins");
  } catch (_) {
    fresh = keepTicks ? null : []; // a failed refresh keeps the list it had
  }
  if (ask !== coinsAsked) return;
  coinsLoading = false;
  $("s-form").querySelector("button.primary").disabled = false;
  if (!fresh) return;
  coinList = fresh;
  $("s-coin-list").replaceChildren(
    ...coinList.map((c) => {
      const li = document.createElement("li");
      const box = document.createElement("input");
      box.type = "checkbox";
      // a frozen coin is never spent, picked or not
      box.checked = (keep.has(c.outpoint) || (tickExposed && c.exposed)) && !c.frozen;
      box.disabled = c.frozen;
      box.onchange = coinsChanged;
      const what = document.createElement("span");
      what.className = "what";
      const amt = document.createElement("span");
      amt.className = "amt";
      amt.textContent = btc(c.sat);
      const sub = document.createElement("small");
      sub.textContent = [c.label, shortId(c.address), c.change ? "change" : "", c.exposed ? "used address" : "", c.confirmed ? "" : "pending", c.frozen ? "frozen" : ""]
        .filter(Boolean)
        .join(" · ");
      const top = document.createElement("span");
      top.className = "amt-line";
      top.append(amt);
      if (c.dust) {
        const warn = document.createElement("span");
        warn.className = "dust";
        warn.title = `Someone sent a tiny amount to an address you've used, likely to link your coins once you spend it with them. ${c.frozen ? "Dove keeps it frozen." : "You unfroze it."}`;
        warn.innerHTML = '<svg><use href="#i-alert"/></svg>Possible dust attack';
        top.append(warn);
      }
      what.append(top, sub);
      const label = document.createElement("label");
      label.append(box, what);
      const freeze = document.createElement("button");
      freeze.type = "button";
      freeze.className = "bump freeze";
      freeze.textContent = c.frozen ? "Unfreeze" : "Freeze";
      freeze.onclick = async () => {
        await call("set_frozen", { outpoint: c.outpoint, frozen: !c.frozen });
        loadCoins(true);
      };
      li.append(label, freeze);
      return li;
    }),
  );
  // even one coin can be frozen
  $("s-coins").hidden = coinList.length === 0;
  if (tickExposed) $("s-coins").open = !$("s-coins").hidden;
  coinsChanged();
}
function pickedCoins() {
  const boxes = [...$("s-coin-list").querySelectorAll("input")];
  return coinList.filter((_, i) => boxes[i]?.checked);
}
function coinsChanged() {
  const picked = pickedCoins();
  const sum = picked.reduce((s, c) => s + c.sat, 0);
  const frozen = coinList.filter((c) => c.frozen).length;
  $("s-coins-sum").textContent = [picked.length ? `${picked.length} picked · ${btc(sum)}` : "Dove picks", frozen ? `${frozen} frozen` : ""]
    .filter(Boolean)
    .join(" · ");
}

function showReview(r) {
  const paying = r.recipients.reduce((s, x) => s + x.sat, 0);
  show("sign");
  $("rv-amount").textContent = btc(paying);
  $("rv-btc").textContent = inBtc(paying);
  const rows = [
    ...r.recipients.map((x) => [r.recipients.length > 1 ? btc(x.sat) : "To", groups(x.address), x.yours, x.reused]),
    ["Fee", btc(r.fee_sat)],
    ["Change", r.change_sat ? btc(r.change_sat) : "None"],
  ];
  $("review").replaceChildren(
    ...rows.flatMap(([k, v, yours, reused]) => {
      const dt = document.createElement("dt");
      const dd = document.createElement("dd");
      dt.textContent = k;
      dd.textContent = v;
      if (v.length > 20) dd.className = "mono";
      if (yours) {
        // a send to one of this wallet's own addresses
        const tag = document.createElement("span");
        tag.className = "yours";
        tag.textContent = "This wallet";
        dd.append(tag);
      }
      if (reused) {
        // paid before: allowed, but say what it costs
        const tag = document.createElement("span");
        tag.className = "reused";
        tag.textContent = "Used before";
        tag.title = "Paying it again links these payments together.";
        dd.append(tag);
      }
      return [dt, dd];
    }),
  );
  $("sign-progress").hidden = true;
  $("sign-paste").hidden = true;
  menu(false);
  signTxid = r.txid;
  button($("sign-scan"), "Scan signed QR", false);
  $("sign-who").textContent = "Scan with Goldfish";
  $("sign-fish").hidden = false;
  $("sign-cap").classList.add("gf-cap");
  waiting = null; // a new transaction replaces one signed but not broadcast
  $("sign-scan").dataset.label = "Scan signed QR";
  renderSigs({ have: 0, needed: current?.threshold ?? 1, signers: [] });
  startFrames();
}

function startFrames() {
  stopFrames();
  const tick = async () => {
    try {
      const f = await invoke("next_frame");
      $("sign-qr").innerHTML = f.svg;
      $("sign-part").textContent = partOf(f);
    } catch (_) {
      stopFrames();
    }
  };
  tick();
  frameTimer = setInterval(tick, 250);
}
function stopFrames() {
  clearInterval(frameTimer);
  frameTimer = null;
}

// A problem with what the camera sees goes right under the camera, and goes
// away once a good QR is being read; anything else uses the error line.
function camMsg(text) {
  for (const m of document.querySelectorAll(".cam-msg")) m.hidden = true;
  const m = $("v-" + currentView).querySelector(".cam-msg");
  if (!m || !text) return;
  m.textContent = friendly(text)[0];
  m.hidden = false;
}
// How much of an animated QR is in: the bar and "7 of 12 parts", from the
// first part read, so a slow scan is seen to move.
function showProgress(ev) {
  const box = $("sign-progress");
  box.hidden = false;
  box.querySelector("progress").value = Math.max(ev.percent, 2);
  box.querySelector("span").textContent =
    ev.total > 1 ? `${ev.parts} of ${ev.total} parts` : `${ev.percent}%`;
}
function onScan(ev) {
  if (ev.rejected) {
    // a whole signed PSBT, refused: the scan ends (Dove stopped the camera)
    // and the reason stays up until the next scan
    if (scanning) scanDone();
    $("sign-progress").hidden = true;
    if (ev.sigs) renderSigs(ev.sigs); // signatures kept, though their QR couldn't be made
    error(ev.error);
    return;
  }
  if (ev.error) scanning ? camMsg(ev.error) : error(ev.error);
  else if (ev.percent) camMsg("");
  if (ev.total > 1 || ev.percent) showProgress(ev);
  if (ev.sigs && !ev.signed_txid) {
    // a cosigner signed, more are needed: the QR now carries their signature
    scanDone();
    renderSigs(ev.sigs);
    $("sign-progress").hidden = true;
    $("sign-who").textContent = "Show to the next signer";
    $("sign-fish").hidden = true; // the next signer may not be a Goldfish
    $("sign-cap").classList.remove("gf-cap");
    return;
  }
  if (ev.signed_txid) {
    waiting = ev.signed_txid;
    openReady();
  }
}
$("sign-scan").onclick = async () => {
  if (await startScan("psbt")) button($("sign-scan"), "Reading the QR…", true);
};
$("sign-use").onclick = async () => {
  for (const line of $("sign-text").value.split(/\s+/).filter(Boolean)) {
    const ev = await call("scan_text", { text: line });
    onScan(ev);
    // a whole PSBT is in: the next line's call would clear what it said
    if (ev.rejected || ev.sigs) break;
  }
};
listen("scan", (e) => onScan(e.payload));

// Another signer (Sparrow with a Trezor or Ledger, a Coldcard's SD card), from
// the ⋮ menu: the PSBT with the signatures so far as text or a .psbt file, and
// the signed one back as a file or pasted
let signTxid = "";
function menu(open) {
  $("sign-menu").hidden = !open;
  $("sign-more").setAttribute("aria-expanded", open);
}
$("sign-more").onclick = (e) => {
  e.stopPropagation();
  menu($("sign-menu").hidden);
};
document.addEventListener("click", (e) => {
  if (!$("sign-menu").hidden && !$("sign-menu").contains(e.target)) menu(false);
});
const psbtFilter = [{ name: "PSBT", extensions: ["psbt", "txn", "txt"] }];
$("sign-copy").onclick = async () => {
  const label = $("sign-copy").querySelector("span");
  try {
    label.textContent = (await copyText(await call("psbt_text"))) ? "Copied" : "Couldn't copy";
    await new Promise((r) => setTimeout(r, 700));
  } catch (_) {
    // shown in the error line
  } finally {
    menu(false);
    label.textContent = "Copy transaction";
  }
};
$("sign-save").onclick = async () => {
  menu(false);
  try {
    const path = await window.__TAURI__.dialog.save({ defaultPath: `dove-${signTxid.slice(0, 8)}.psbt`, filters: psbtFilter });
    if (path) await call("save_psbt", { path });
  } catch (e) {
    error(e);
  }
};
$("sign-open").onclick = async () => {
  menu(false);
  try {
    const path = await window.__TAURI__.dialog.open({ filters: psbtFilter });
    if (path) onScan(await call("open_psbt", { path }));
  } catch (e) {
    error(e);
  }
};
$("sign-paste-item").onclick = () => {
  menu(false);
  $("sign-paste").hidden = !$("sign-paste").hidden;
  if (!$("sign-paste").hidden) $("sign-text").focus();
};

// ---- broadcast
let sendRun = 0; // the newest try; a way chosen while Tor still tries supersedes it
let sendVia = null; // what the newest try sends through: "", "server" or "direct"
let sendHow = ""; // "tor", "proxy" or "server"
let offerTimer = null;
// Tor may be blocked here: the other ways show up after this long, while
// Tor keeps trying, instead of only once it gave up (up to 5 minutes)
const OFFER_AFTER = 30000;
function openReady() {
  show("ready");
  $("ready-txid").textContent = shortId(waiting);
  $("ready-txid").title = waiting;
  $("ready-more").hidden = true;
  otherMenu(false);
  // Tor started with the payment; this starts it again for a transaction
  // left waiting (Dove restarted, or Tor gave up). A failure shows when
  // Broadcast asks again
  invoke("tor_ready").catch(() => {});
}
$("w-waiting").onclick = openReady;
$("ready-copy").onclick = async () => {
  const label = $("ready-copy").querySelector("span");
  try {
    label.textContent = (await copyText(await call("signed_hex"))) ? "Copied" : "Couldn't copy";
    setTimeout(() => (label.textContent = "Copy signed transaction"), 1600);
  } catch (_) {
    // shown in the error line
  }
};
function offerOthers() {
  if (sendHow === "server") return; // a server you entered, regtest or a custom signet: the server gets it itself
  $("ready-server").hidden = modeOf(server) === "private"; // Private has no server
  $("ready-more").hidden = false;
}
// the other ways, in a menu above the caret next to Broadcast
function otherMenu(open) {
  $("ready-menu").hidden = !open;
  $("ready-more").setAttribute("aria-expanded", open);
}
$("ready-more").onclick = (e) => {
  e.stopPropagation();
  otherMenu($("ready-menu").hidden);
};
document.addEventListener("click", (e) => {
  if (!$("ready-menu").hidden && !$("ready-menu").contains(e.target)) otherMenu(false);
});
// what the broadcast is doing, from p2p::broadcast
listen("broadcast-progress", ({ payload: [via, stage] }) => {
  if (via !== sendVia || $("ready-sending").hidden) return;
  const tor = sendHow === "tor" && !via ? " over Tor" : "";
  $("ready-sending").textContent = stage === "peers" ? `Looking for Bitcoin peers${tor}…` : "A peer took it…";
});
// Payments go to peers over Tor whatever Use Tor says (or through your own
// SOCKS5 proxy), except through a server you entered unless its box says so: quick, and what ties a transaction to an IP address. via,
// chosen when Tor is slow or failed: "server" (the wallet's), or "direct"
// (peers, from here). A Tor try still running then goes on unseen: the
// transaction may go out twice, which is harmless.
async function broadcast(via = "") {
  const run = ++sendRun;
  sendVia = via;
  const status = $("ready-sending");
  $("ready-send").disabled = true;
  // while Tor tries, the other ways stay usable
  $("ready-more").disabled = !!via;
  otherMenu(false);
  status.hidden = false;
  clearTimeout(offerTimer);
  if (!via) offerTimer = setTimeout(() => run === sendRun && offerOthers(), OFFER_AFTER);
  error("");
  try {
    if (!via) {
      status.textContent = "Connecting to Tor…";
      sendHow = ""; // this try's way, not the last one's (Settings may have changed)
      sendHow = await invoke("tor_ready");
    }
    if (run !== sendRun) return;
    status.textContent = via === "server" || sendHow === "server" ? "Sending to your server…" : "Connecting to Bitcoin peers…";
    const txid = await invoke("broadcast_signed", { via });
    if (run !== sendRun) return;
    waiting = null;
    $("s-note").value = ""; // the next payment gets its own
    show("sent");
    $("sent-txid").textContent = groups(txid);
    $("sent-copy").dataset.text = txid;
    // No link to a block explorer: opening it from this computer right
    // after the broadcast would tie its IP to the transaction, which is
    // what sending over Tor avoids. The ID can be looked up anywhere.
    sync();
  } catch (e) {
    if (run !== sendRun) return;
    error(e);
    if (!via) offerOthers();
  } finally {
    if (run === sendRun) {
      clearTimeout(offerTimer);
      $("ready-send").disabled = $("ready-more").disabled = false;
      status.hidden = true;
    }
  }
}
$("ready-send").onclick = () => broadcast();
$("ready-server").onclick = () => broadcast("server");
$("ready-direct").onclick = () => broadcast("direct");

async function copyText(text) {
  try {
    await navigator.clipboard.writeText(text);
    return true;
  } catch (_) {
    // WebKitGTK may refuse the async clipboard; the old way still works there
    const t = document.createElement("textarea");
    t.value = text;
    t.style.position = "fixed";
    t.style.opacity = "0";
    document.body.append(t);
    t.select();
    const ok = document.execCommand("copy");
    t.remove();
    return ok;
  }
}

// Copy buttons: the text is in data-text; the label says it worked.
for (const b of document.querySelectorAll("button.copy")) {
  b.onclick = async () => {
    const label = b.querySelector("span");
    const was = label.dataset.was || (label.dataset.was = label.textContent);
    label.textContent = (await copyText(b.dataset.text)) ? "Copied" : "Couldn't copy: select the text instead";
    setTimeout(() => (label.textContent = was), 1600);
  };
}

// ---- password: locks the saved wallet and server on this computer
function passwordSection() {
  $("pw-hint").textContent = hasPassword
    ? "Dove asks for it when it opens. Forgot it? Link the wallet again from your signer."
    : "Lock this wallet and the server on this computer. Dove asks for it when it opens.";
  $("pw-new-label").textContent = hasPassword ? "New password" : "Password";
  button($("pw-save"), hasPassword ? "Change password" : "Set password", false);
  $("pw-remove").hidden = !hasPassword;
  $("pw-remove").dataset.sure = "";
  $("pw-remove").textContent = "Remove password";
  $("pw-new").value = $("pw-again").value = "";
  $("pw-ok").hidden = true;
}
$("pw-form").onsubmit = async (ev) => {
  ev.preventDefault();
  $("pw-ok").hidden = true;
  if (!$("pw-new").value) return error("Enter a password first.");
  if ($("pw-new").value !== $("pw-again").value) return error("The two passwords don't match.");
  button($("pw-save"), "Locking…", true);
  try {
    await call("set_password", { password: $("pw-new").value });
    hasPassword = true;
    passwordSection();
    $("pw-ok").textContent = "Password set. Dove asks for it next time.";
    $("pw-ok").hidden = false;
  } catch (_) {
    button($("pw-save"), hasPassword ? "Change password" : "Set password", false);
  }
};
$("pw-remove").onclick = async () => {
  if ($("pw-remove").dataset.sure !== "1") {
    $("pw-remove").dataset.sure = "1";
    $("pw-remove").textContent = "Tap again to remove";
    return;
  }
  try {
    await call("set_password", { password: "" });
  } catch (_) {
    passwordSection(); // back to asking twice; the error says what failed
    return;
  }
  hasPassword = false;
  passwordSection();
  $("pw-ok").textContent = "Password removed.";
  $("pw-ok").hidden = false;
};

function started(s) {
  server = s.server;
  birthday = s.birthday || "";
  scanned = s.scanned;
  renderConn();
  hasPassword = s.has_password;
  if (s.locked) {
    show("unlock");
    $("unlock-pw").focus();
  } else if (s.wallet) linked(s.wallet);
  else {
    show("link");
    step("welcome");
  }
}
$("unlock-form").onsubmit = async (ev) => {
  ev.preventDefault();
  button($("unlock-go"), "Unlocking…", true);
  try {
    started(await call("unlock", { password: $("unlock-pw").value }));
    $("unlock-pw").value = "";
  } catch (_) {
    $("unlock-pw").select();
  } finally {
    button($("unlock-go"), "Unlock", false);
  }
};
$("unlock-reset").onclick = async () => {
  if ($("unlock-reset").dataset.sure !== "1") {
    $("unlock-reset").dataset.sure = "1";
    $("unlock-reset").textContent = "Start over";
    $("unlock-reset").classList.add("danger");
    $("unlock-reset-hint").hidden = false;
    return;
  }
  try {
    await call("start_over");
  } catch (_) {
    $("unlock-reset").dataset.sure = "";
    $("unlock-reset").textContent = "Forgot password?";
    $("unlock-reset").classList.remove("danger");
    $("unlock-reset-hint").hidden = true;
    return;
  }
  hasPassword = false;
  show("link");
  step("welcome");
};

// ---- multisig backup: the descriptor as a .txt, or the sheet to print (it opens in the browser)
for (const b of document.querySelectorAll("button[data-backup]")) {
  b.onclick = async () => {
    const sheet = b.dataset.backup === "sheet";
    const d = new Date();
    const date = `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, "0")}-${String(d.getDate()).padStart(2, "0")}`; // local day
    try {
      const path = await window.__TAURI__.dialog.save(
        sheet
          ? { defaultPath: `wallet-backup-${date}.html`, filters: [{ name: "Web page", extensions: ["html"] }] }
          : { defaultPath: "wallet-descriptor.txt", filters: [{ name: "Text", extensions: ["txt"] }] },
      );
      if (!path) return;
      await call(sheet ? "save_backup_sheet" : "save_descriptor", sheet ? { path, date } : { path });
      const label = b.querySelector("span");
      const was = label.dataset.was || (label.dataset.was = label.textContent);
      label.textContent = sheet ? "Saved: print it from your browser" : "Saved";
      setTimeout(() => (label.textContent = was), 2400);
    } catch (e) {
      error(e); // the dialog's own errors; call() has shown its already
    }
  };
}

// ---- labels: BIP-329 files to and from other wallets
const labelFilter = [{ name: "BIP-329 labels", extensions: ["jsonl", "json"] }];
function saidOnButton(b, text) {
  const label = b.querySelector("span");
  const was = label.dataset.was || (label.dataset.was = label.textContent);
  label.textContent = text;
  setTimeout(() => (label.textContent = was), 2400);
}
$("lb-import").onclick = async () => {
  try {
    const path = await window.__TAURI__.dialog.open({ filters: labelFilter });
    if (!path) return;
    const [count, o] = await call("import_labels", { path });
    renderOverview(o);
    saidOnButton($("lb-import"), !count ? "No labels for this wallet" : count === 1 ? "1 label imported" : `${count} labels imported`);
  } catch (e) {
    error(e);
  }
};
$("lb-export").onclick = async () => {
  try {
    const path = await window.__TAURI__.dialog.save({ defaultPath: "dove-labels.jsonl", filters: labelFilter });
    if (!path) return;
    await call("export_labels", { path });
    saidOnButton($("lb-export"), "Saved");
  } catch (e) {
    error(e);
  }
};

// ---- start: reopen the saved wallet, if any
invoke("startup")
  .then(started)
  .catch((e) => {
    show("link");
    step("welcome");
    error(e);
  });
