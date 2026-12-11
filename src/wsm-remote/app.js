// WSM Remote: the Mac's desktop in a browser (see docs/REMOTE.md).
// This file is the shell: sign-in, connection, input, view scaling, toolbar and panel.
// Decoding and drawing the stream is stream.js; key tables are keys.js.

import { qemuKeycode, keysymOf, charToKey, SHORTCUTS, KEY_TO_CODE } from "./keys.js";
import { createRenderer } from "./stream.js";

const $ = (id) => document.getElementById(id);
const root = document.documentElement;

let prefs = {};
try { prefs = JSON.parse(localStorage.getItem("wsm-remote") || "{}") || {}; } catch { prefs = {}; }
const savePrefs = () => { try { localStorage.setItem("wsm-remote", JSON.stringify(prefs)); } catch { /* private mode */ } };

const PRESETS = {
  low:      { quality: 45, fps: 15, scale: 50,  lossless: false },
  balanced: { quality: 65, fps: 30, scale: 75,  lossless: false },
  high:     { quality: 80, fps: 0,  scale: 100, lossless: false },   // fps 0: the Mac display's rate
  max:      { quality: 90, fps: 0,  scale: 100, lossless: false },
  lossless: { quality: 90, fps: 30, scale: 100, lossless: true },
};
// Saved before "Match macOS" existed: 60 was the High preset's rate, now it follows the Mac.
if (prefs.stream && !prefs.fpsMatch && prefs.stream.fps === 60) prefs.stream.fps = 0;
prefs.fpsMatch = true;
const stream = Object.assign({ codec: "auto", bitrate_kbps: 0 }, PRESETS.high, prefs.stream || {});
let guestHz = 0;   // the Mac display's refresh rate (0: not known yet)
const streamFps = () => stream.fps || guestHz || 60;

const coarse = matchMedia("(pointer: coarse)").matches;
const isMac = /Mac|iPhone|iPad/.test(navigator.platform);

let ws = null;
let started = false;
let connected = false;
let everConnected = false;
let attempts = 0;
let reconnectTimer = 0;
let displayLive = false;
let vmState = "unknown";
let vmPending = "";            // "start" while a start we asked for is under way
let swapCtrl = prefs.swapCtrl ?? !isMac;
let viewOnly = false;
let lastStats = null;
let rtt = null;
let macClipboard = "";

const stage = $("stage");
const kbd = $("kbd");
const panel = $("panel");
const bar = $("bar");
const menu = $("menu");

// ------------------------------------------------------------------------------------ helpers

function toast(text, ms = 2600) {
  const t = $("toast");
  t.textContent = text;
  t.hidden = false;
  clearTimeout(toast.timer);
  toast.timer = setTimeout(() => (t.hidden = true), ms);
}

async function api(path, options = {}) {
  const init = { credentials: "same-origin", ...options };
  if (options.json !== undefined) {
    init.method = init.method || "POST";
    init.headers = { "Content-Type": "application/json" };
    init.body = JSON.stringify(options.json);
  }
  const r = await fetch(path, init);
  if (r.status === 401) { showLogin("Your session ended. Sign in again."); throw new Error("Signed out"); }
  let body = null;
  try { body = await r.json(); } catch { body = null; }
  if (!r.ok) throw new Error((body && body.error) || `${r.status} ${r.statusText}`);
  return body;
}

const fmtBytes = (n) => {
  if (!isFinite(n)) return "";
  const u = ["B", "KB", "MB", "GB", "TB"];
  let i = 0;
  while (n >= 1024 && i < u.length - 1) { n /= 1024; i++; }
  return `${n < 10 && i ? n.toFixed(1) : Math.round(n)} ${u[i]}`;
};

const fmtUptime = (s) => {
  s = Math.floor(s);
  const d = Math.floor(s / 86400), h = Math.floor((s % 86400) / 3600), m = Math.floor((s % 3600) / 60);
  return d ? `${d}d ${h}h` : h ? `${h}h ${m}m` : `${m}m ${s % 60}s`;
};

const fmtRate = (kbps) => (kbps >= 1000 ? `${(kbps / 1000).toFixed(1)} Mb/s` : `${Math.round(kbps)} kb/s`);

const fmtDate = (epoch) => {
  if (!epoch) return "";
  const d = new Date(epoch * 1000), now = new Date();
  return d.toDateString() === now.toDateString()
    ? d.toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" })
    : d.toLocaleDateString([], { year: d.getFullYear() === now.getFullYear() ? undefined : "numeric", month: "short", day: "numeric" });
};

const clamp = (v, lo, hi) => Math.max(lo, Math.min(hi, v));

function icon(name) {
  const svg = document.createElementNS("http://www.w3.org/2000/svg", "svg");
  svg.setAttribute("class", "i");
  const use = document.createElementNS("http://www.w3.org/2000/svg", "use");
  use.setAttribute("href", `#i-${name}`);
  svg.append(use);
  return svg;
}

function el(tag, props = {}, ...children) {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(props)) {
    if (k === "class") e.className = v;
    else if (k === "text") e.textContent = v;
    else if (k.startsWith("on")) e.addEventListener(k.slice(2), v);
    else if (v !== undefined && v !== null && v !== false) e.setAttribute(k, v === true ? "" : v);
  }
  e.append(...children.filter((c) => c != null));
  return e;
}

async function copyText(text, fallbackNode) {
  try { await navigator.clipboard.writeText(text); return true; }
  catch {
    // Plain http on a LAN: no async clipboard. Select and copy the old way.
    const ta = fallbackNode || el("textarea", { class: "kbd-sink" });
    if (!fallbackNode) { ta.value = text; document.body.append(ta); }
    if (ta.select) ta.select();
    else { const r = document.createRange(); r.selectNodeContents(ta); getSelection().removeAllRanges(); getSelection().addRange(r); }
    let ok = false;
    try { ok = document.execCommand("copy"); } catch { ok = false; }
    if (!fallbackNode) ta.remove();
    return ok;
  }
}

// A small modal instead of confirm()/prompt(), which leave full screen and look foreign.
function ask({ title, text = "", input = false, value = "", ok = "OK", danger = false }) {
  const d = $("dialog");
  if (!d.showModal) {
    if (input) return Promise.resolve(prompt(title, value));
    return Promise.resolve(confirm(`${title}\n${text}`));
  }
  $("dialog-title").textContent = title;
  $("dialog-text").textContent = text;
  $("dialog-text").hidden = !text;
  const field = $("dialog-input");
  field.hidden = !input;
  field.value = value;
  const okBtn = $("dialog-ok");
  okBtn.textContent = ok;
  okBtn.className = danger ? "danger solid" : "primary";
  return new Promise((resolve) => {
    d.returnValue = "cancel";
    d.addEventListener("close", () => {
      const yes = d.returnValue === "ok";
      focusDesktop();
      resolve(input ? (yes ? field.value.trim() : null) : yes);
    }, { once: true });
    d.showModal();
    (input ? field : okBtn).focus();
  });
}

// Segmented controls: <div class="seg"><button data-value>…</button></div>
function seg(id, onPick) {
  const box = $(id);
  box.addEventListener("click", (e) => {
    const b = e.target.closest("button[data-value]");
    if (b) onPick(b.dataset.value);
  });
  return (value) => { for (const b of box.querySelectorAll("button")) b.classList.toggle("on", b.dataset.value === String(value)); };
}

// ------------------------------------------------------------------------------------ theme

function applyTheme() {
  const pref = prefs.theme || "dark";
  const dark = pref === "auto" ? !matchMedia("(prefers-color-scheme: light)").matches : pref === "dark";
  root.dataset.theme = dark ? "dark" : "light";
  document.querySelector('meta[name="theme-color"]').content = dark ? "#0b0c0f" : "#eef0f4";
  setTheme(pref);
}
const setTheme = seg("theme", (v) => { prefs.theme = v; savePrefs(); applyTheme(); });
matchMedia("(prefers-color-scheme: light)").addEventListener("change", applyTheme);
applyTheme();

// ------------------------------------------------------------------------------------ sign in

function showLogin(message) {
  started = false;
  clearTimeout(reconnectTimer);
  if (ws) { ws.onclose = null; ws.close(); ws = null; }
  connected = false;
  $("app").hidden = true;
  $("login").hidden = false;
  $("login-error").hidden = !message;
  if (message) $("login-error").textContent = message;
  $("login-host").textContent = location.host;
  $("login-submit").disabled = false;
  $("login-submit").textContent = "Sign in";
  if (!coarse) $("login-token").focus();
}

async function login(token) {
  const r = await fetch("/api/login", {
    method: "POST", credentials: "same-origin",
    headers: { "Content-Type": "application/json" }, body: JSON.stringify({ token }),
  });
  return r.ok;
}

$("login-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  // People paste the whole link as often as the token.
  const raw = $("login-token").value.trim();
  const token = (raw.match(/token=([0-9a-zA-Z]+)/) || [null, raw])[1];
  if (!token) return;
  $("login-submit").disabled = true;
  $("login-submit").textContent = "Signing in…";
  let ok = false;
  try { ok = await login(token); }
  catch { showLogin("Can't reach the PC. Check the network or VPN."); return; }
  if (ok) { $("login-token").value = ""; start(); }
  else showLogin("That token isn't right.");
});

$("login-show").onclick = () => {
  const f = $("login-token");
  f.type = f.type === "password" ? "text" : "password";
  $("login-show").classList.toggle("on", f.type === "text");
  f.focus();
};

async function boot() {
  // A link with #token=... signs in once; the token then lives in an HttpOnly cookie.
  const m = location.hash.match(/token=([0-9a-zA-Z]+)/);
  if (m) {
    history.replaceState(null, "", location.pathname + location.search);
    let ok = false;
    try { ok = await login(m[1]); } catch { ok = false; }
    if (!ok) { showLogin("That link's token isn't valid anymore."); return; }
  }
  let r = null;
  try { r = await fetch("/api/session", { credentials: "same-origin" }); } catch { r = null; }
  if (r && r.ok) start();
  else showLogin(r ? "" : "Can't reach the PC. Check the network or VPN.");
}

let infoTimer = 0;
function start() {
  if (started) return;
  started = true;
  $("login").hidden = true;
  $("app").hidden = false;
  applyStreamControls();
  layout();
  connect();
  refreshInfo();
  clearInterval(infoTimer);
  infoTimer = setInterval(refreshInfo, 5000);
  showBar(4000);
  if (prefs.panelOpen && innerWidth >= DOCK_WIDTH) openPanel(prefs.panel || "clipboard", false);
  focusDesktop();
}

// ------------------------------------------------------------------------------------ the view

// The renderer owns the element that shows the desktop; here it is only positioned. Everything
// below works from "an element + the remote size", so it holds for a <canvas> or a <video>.
const renderer = createRenderer(stage, {
  onSize: () => { layout(); renderOverlay(); },
  onStats: (s) => { lastStats = s; renderStats(); },
  onView: () => requestAnimationFrame(layout),
  send: (o) => send(o),
  onCodecReady: () => sendConfig(),
});
const remote = renderer.remote;   // { w, h }: the Mac's framebuffer, the space pointer events use

const view = { mode: prefs.viewMode || "fit", zoom: 1, cx: 0.5, cy: 0.5, scale: 1 };
const MAX_ZOOM = 8;

function baseScale() {
  const sw = stage.clientWidth, sh = stage.clientHeight;
  if (!remote.w || !sw || !sh) return 1;
  if (view.mode === "actual") return 1 / (window.devicePixelRatio || 1);
  if (view.mode === "fill") return Math.max(sw / remote.w, sh / remote.h);
  return Math.min(sw / remote.w, sh / remote.h);
}

// Place the view element: scaled by mode × zoom, centred on (cx, cy) of the remote screen,
// never showing a gap on a side where the picture is larger than the stage.
function layout() {
  const v = renderer.el;
  if (!v || !remote.w) return;
  const sw = stage.clientWidth, sh = stage.clientHeight;
  const s = baseScale() * view.zoom;
  const dw = remote.w * s, dh = remote.h * s;
  const left = dw <= sw ? (sw - dw) / 2 : clamp(sw / 2 - view.cx * dw, sw - dw, 0);
  const top = dh <= sh ? (sh - dh) / 2 : clamp(sh / 2 - view.cy * dh, sh - dh, 0);
  if (dw > sw) view.cx = (sw / 2 - left) / dw;
  if (dh > sh) view.cy = (sh / 2 - top) / dh;
  view.scale = s;
  view.overflowX = dw > sw + 1;
  view.overflowY = dh > sh + 1;
  v.style.width = `${dw}px`;
  v.style.height = `${dh}px`;
  v.style.transform = `translate(${Math.round(left)}px, ${Math.round(top)}px)`;
  // Smooth when scaled down or zoomed between pixels; crisp at whole multiples.
  const ratio = s * (window.devicePixelRatio || 1);
  v.classList.toggle("crisp", ratio >= 1 && Math.abs(ratio - Math.round(ratio)) < 0.01);
}

function setViewMode(mode) {
  view.mode = mode;
  view.zoom = 1;
  view.cx = view.cy = 0.5;
  prefs.viewMode = mode;
  savePrefs();
  setViewSeg(mode);
  layout();
}
const setViewSeg = seg("viewmode", setViewMode);
setViewSeg(view.mode);

// Client coordinates -> remote pixels (unclamped floats).
function toRemoteF(clientX, clientY) {
  const r = renderer.el.getBoundingClientRect();
  return [((clientX - r.left) / r.width) * remote.w, ((clientY - r.top) / r.height) * remote.h];
}
function toRemote(clientX, clientY) {
  const [x, y] = toRemoteF(clientX, clientY);
  return [clamp(Math.round(x), 0, remote.w - 1), clamp(Math.round(y), 0, remote.h - 1)];
}

// Zoom so the remote point (rx, ry) sits under the client point.
function zoomTo(zoom, rx, ry, clientX, clientY) {
  view.zoom = clamp(zoom, 1, MAX_ZOOM);
  const s = baseScale() * view.zoom;
  const sr = stage.getBoundingClientRect();
  const dw = remote.w * s, dh = remote.h * s;
  view.cx = (sr.width / 2 - (clientX - sr.left - rx * s)) / dw;
  view.cy = (sr.height / 2 - (clientY - sr.top - ry * s)) / dh;
  layout();
}

new ResizeObserver(layout).observe(stage);
window.addEventListener("resize", layout);

// The on-screen keyboard covers the bottom of the page without resizing it: keep the stage and
// the modifier bar inside what is still visible.
function onViewport() {
  const vv = window.visualViewport;
  const kb = vv ? Math.max(0, window.innerHeight - vv.height - vv.offsetTop) : 0;
  root.style.setProperty("--kb", `${Math.round(kb)}px`);
}
if (window.visualViewport) {
  visualViewport.addEventListener("resize", onViewport);
  visualViewport.addEventListener("scroll", onViewport);
}

// The Mac draws its own pointer into the picture, so this device's can be hidden over it.
function applyCursor() {
  const local = prefs.localCursor ?? LOCAL_CURSOR_DEFAULT;
  stage.classList.toggle("no-cursor", !local && !viewOnly);
  $("local-cursor").checked = !!local;
}
// QEMU's VNC server only sends the pointer shape to clients that ask for the cursor encoding,
// and `wsm remote` doesn't: with macOS's hardware cursor nothing is drawn into the framebuffer.
// So the local pointer stays visible unless the user turns it off.
const LOCAL_CURSOR_DEFAULT = true;
$("local-cursor").onchange = (e) => { prefs.localCursor = e.target.checked; savePrefs(); applyCursor(); };

// ------------------------------------------------------------------------------------ connection

function connect() {
  clearTimeout(reconnectTimer);
  if (!started) return;
  renderStatus();
  renderOverlay();
  const proto = location.protocol === "https:" ? "wss" : "ws";
  const sock = new WebSocket(`${proto}://${location.host}/ws`);
  ws = sock;
  sock.binaryType = "arraybuffer";
  sock.onopen = () => {
    connected = true;
    everConnected = true;
    attempts = 0;
    rtt = null;
    renderer.reset();
    sendConfig();
    send({ t: "cfg", view_only: viewOnly });
    ping();
    renderStatus();
    renderOverlay();
  };
  sock.onclose = () => {
    if (ws !== sock) return;
    connected = false;
    displayLive = false;
    lastStats = null;
    rtt = null;
    attempts++;
    renderStatus();
    renderOverlay();
    reconnectTimer = setTimeout(retry, Math.min(5000, 800 + attempts * 400));
  };
  sock.onmessage = (e) => {
    if (typeof e.data !== "string") { renderer.handleBinary(e.data); return; }
    let m;
    try { m = JSON.parse(e.data); } catch { return; }
    if (!renderer.handleText(m)) onText(m);
    else if (m.t === "size" && m.w > 0) { displayLive = true; renderOverlay(); }
  };
}

async function retry() {
  clearTimeout(reconnectTimer);
  if (!started || connected) return;
  const r = await fetch("/api/session", { credentials: "same-origin" }).catch(() => null);
  if (r && r.status === 401) showLogin("Your session ended. Sign in again.");
  else connect();
}
// Coming back to the tab or the network: don't wait out the backoff.
window.addEventListener("online", () => { if (started && !connected) retry(); });
document.addEventListener("visibilitychange", () => { if (!document.hidden && started && !connected && ws && ws.readyState === 3) retry(); });

function send(obj) { if (ws && ws.readyState === 1) ws.send(JSON.stringify(obj)); }

function sendConfig() {
  send({
    t: "cfg", quality: stream.quality, fps: stream.fps, scale: stream.scale, lossless: stream.lossless,
    codec: renderer.wireCodec(stream.codec, streamFps()), bitrate_kbps: stream.bitrate_kbps,
  });
}

function onText(m) {
  switch (m.t) {
    case "hello":
      setVm(m.vm);
      displayLive = !!m.display;
      renderOverlay();
      setGuestHz(m.hz || 0);
      break;
    case "rate":
      setGuestHz(m.hz || 0);
      break;
    case "display":
      displayLive = !!m.live;
      renderOverlay();
      break;
    case "clip":
      macClipboard = m.text || "";
      if (document.activeElement !== $("clip-text")) $("clip-text").value = macClipboard;
      if ($("clip-auto").checked && navigator.clipboard && window.isSecureContext && document.hasFocus())
        navigator.clipboard.writeText(macClipboard).catch(() => {});
      break;
    case "pong":
      rtt = performance.now() - m.ts;
      renderStatus();
      break;
  }
}

// The Mac's refresh rate changed (Displays > Refresh Rate): the "Match macOS" option shows it, and
// the player paces at it when that option is picked.
function setGuestHz(hz) {
  guestHz = hz;
  $("fps-match").textContent = hz ? `Match macOS (${hz} Hz)` : "Match macOS";
  renderer.wireCodec(stream.codec, streamFps());
}

function ping() { send({ t: "ping", ts: performance.now() }); }
setInterval(ping, 2000);

// ------------------------------------------------------------------------------------ status

function renderStatus() {
  let cls = "", text = "Connecting…";
  if (connected) {
    if (!displayLive) { cls = "warn"; text = vmLabel(); }
    else if (rtt == null) { cls = "ok"; text = "Connected"; }
    else { cls = rtt > 250 ? "warn" : "ok"; text = `${Math.round(rtt)} ms`; }
  } else if (everConnected) { cls = "bad"; text = "Reconnecting…"; }
  for (const d of document.querySelectorAll("#bar .dot")) d.className = `dot ${cls}`;
  $("status-text").textContent = text;
  $("status").title = connected ? "Round trip to the PC. Click for details." : "Not connected";
  renderStats();
}

function renderStats() {
  const live = connected && displayLive && lastStats;
  const st = lastStats || {};
  const n0 = (v) => (v == null ? "—" : (+v).toFixed(0));
  // The frame rate people see: frames this browser drew (the server's count until it is known).
  const shown = st.shown_fps != null ? st.shown_fps : st.fps;
  $("status-stats").textContent = live ? `${n0(shown)} fps · ${fmtRate(st.kbps)}` : "";
  $("st-rtt").textContent = connected && rtt != null ? `${Math.round(rtt)} ms` : "—";
  $("st-fps").textContent = live ? n0(shown) : "—";
  $("st-rate").textContent = live ? fmtRate(st.kbps) : "—";
  // Encode: converting the changed pixels + the encoder itself.
  $("st-enc").textContent = live && st.enc_ms != null ? `${((+st.enc_ms) + (+st.grab_ms || 0)).toFixed(1)} ms` : "—";
  $("st-pipe").textContent = !live ? "—"
    : `${n0(st.cap_fps)} captured · ${n0(st.fps)} sent · ${n0(st.rx_fps)} received · ${n0(st.shown_fps)} shown`;
  $("st-lat").textContent = !live || st.lat_ms == null ? "—"
    : `${(+st.lat_ms).toFixed(0)} ms in the PC${st.buffer_ms != null ? ` · ${st.buffer_ms} ms buffered` : ""}${st.dec_queue ? ` · ${st.dec_queue} queued` : ""}`;
  $("st-stall").textContent = !live ? "—" : `${st.stalls || 0} stalls · ${st.resets || 0} restarts`;
  $("st-stall").title = st.last_reset ? `Last restart: ${st.last_reset}` : "";
  const ci = renderer.codecInfo;
  $("st-codec").textContent = !live ? "—" : ci.codec === "h264"
    ? `H.264 · ${ci.hw ? "GPU" : "CPU"} encode · ${ci.decoder === "webcodecs" ? "WebCodecs" : "MSE"}${lastStats.bitrate ? ` · ${(lastStats.bitrate / 1000).toFixed(1)} Mb/s target` : ""}`
    : "JPEG tiles";
}

const VM_OFF = ["stopped", "sleeping", "paused", "exited", "unknown"];
const VM_BUSY = ["starting", "waiting_for_guest", "stopping", "resuming"];

function vmLabel() {
  return {
    ready: "Mac running", stopped: "Mac is off", exited: "Mac is off", sleeping: "Mac asleep", paused: "Mac asleep",
    starting: "Mac starting…", waiting_for_guest: "macOS starting…", unknown: "Mac unavailable",
  }[vmState] || `Mac ${vmState.replace(/_/g, " ")}`;
}

// One place decides what covers the desktop, from the connection, display and runtime state.
function renderOverlay() {
  const o = $("overlay");
  let title = "", text = "", mode = "spin", startable = false;
  if (!connected) {
    if (everConnected) {
      title = "Reconnecting…";
      text = attempts > 2 ? "Still trying. Check that this device is on the same network or VPN as the PC." : "The connection to the PC dropped.";
    } else {
      title = "Connecting…";
      text = attempts > 2 ? "The PC isn't answering yet. Still trying." : "";
    }
  } else if (!displayLive) {
    const off = VM_OFF.includes(vmState);
    if (vmPending === "start" || VM_BUSY.includes(vmState)) {
      title = vmState === "waiting_for_guest" ? "macOS is starting…" : vmState === "stopping" ? "The Mac is shutting down…" : "The Mac is starting…";
      text = "The desktop appears here as soon as it's up.";
    } else if (off) {
      mode = vmState === "sleeping" || vmState === "paused" ? "moon" : vmState === "unknown" ? "warn" : "power";
      title = { sleeping: "The Mac is asleep", paused: "The Mac is asleep", unknown: "The Mac isn't available" }[vmState] || "The Mac is off";
      text = vmState === "unknown" ? "WSM on the PC isn't reporting a runtime. Starting it usually fixes that." : "Start it to use the desktop from here.";
      startable = true;
    } else {
      title = "Waiting for the Mac's screen…";
    }
  }
  const show = !!title;
  // While something covers the desktop the toolbar stays out; it tucks away again afterwards.
  if (show) showBar();
  else if (!o.classList.contains("hidden")) showBar(2500);
  o.classList.toggle("hidden", !show);
  stage.classList.toggle("covered", show);
  if (!show) return;
  $("overlay-title").textContent = title;
  $("overlay-text").textContent = text;
  $("overlay-text").hidden = !text;
  $("overlay-start").hidden = !startable;
  const ic = $("overlay-icon");
  if (ic.dataset.mode !== mode) {
    ic.dataset.mode = mode;
    ic.replaceChildren(mode === "spin" ? el("div", { class: "spinner" }) : icon(mode));
  }
  renderStatus();
}

// ------------------------------------------------------------------------------------ VM state

function setVm(s) {
  const next = s || "unknown";
  if (next !== vmState && vmPending && !VM_OFF.includes(next)) vmPending = "";
  vmState = next;
  $("mac-state").textContent = vmLabel().replace(/^Mac(OS)? (is )?/i, "").replace(/^./, (c) => c.toUpperCase());
  $("mac-icon").className = `mac-icon ${vmState === "ready" ? "ok" : VM_OFF.includes(vmState) ? "off" : "busy"}`;
  const off = VM_OFF.includes(vmState);
  $("vm-start").disabled = !off;
  $("vm-sleep").disabled = vmState !== "ready";
  $("vm-stop").disabled = off && vmState !== "sleeping" && vmState !== "paused";
}

async function vmAction(action) {
  try {
    toast(action === "start" ? "Starting the Mac…" : action === "sleep" ? "Putting the Mac to sleep…" : "Shutting the Mac down…", 4000);
    if (action === "start") { vmPending = "start"; renderOverlay(); setTimeout(() => { if (vmPending) { vmPending = ""; renderOverlay(); } }, 60000); }
    await api(`/api/vm/${action}`, { json: {} });
    refreshInfo();
  } catch (e) {
    vmPending = "";
    renderOverlay();
    toast(`Couldn't ${action} the Mac: ${e.message}`, 5000);
  }
}
$("vm-start").onclick = $("overlay-start").onclick = () => vmAction("start");
$("vm-sleep").onclick = () => vmAction("sleep");
$("vm-stop").onclick = async () => {
  if (await ask({ title: "Shut the Mac down?", text: "Unsaved work in Mac apps may be lost.", ok: "Shut down", danger: true })) vmAction("stop");
};

async function refreshInfo() {
  if (!started) return;
  let info;
  try { info = await api("/api/info"); } catch { return; }
  const vm = info.vm || {};
  setVm(vm.state);
  if (connected) {
    if (info.display.live && !displayLive && remote.w) displayLive = true;
    renderOverlay();
  }
  if (panel.classList.contains("open") && currentTab === "info") {
    const rows = [
      ["Resources", vm.vcpus ? `${vm.vcpus} vCPUs · ${fmtBytes((vm.ram_mb || 0) * 1048576)}` : "—"],
      ["Host memory", vm.working_set_mb ? fmtBytes(vm.working_set_mb * 1048576) : "—"],
      ["GPU", vm.reims_vgpu ? `reims-vgpu on ${vm.compositor_gpu || "host GPU"}` : vm.compositor_gpu || "—"],
      ["Guest agent", vm.guest_connected ? "Connected" : "Not connected"],
      ["Screen", info.display.width ? `${info.display.width} × ${info.display.height}${info.display.live ? "" : " (not streaming)"}` : "—"],
      ["Viewers", String(info.viewers)],
      ["Server", `WSM ${info.version} · up ${fmtUptime(info.uptime_s)}`],
      ["Addresses", (info.urls || []).join("\n")],
    ];
    $("info-list").replaceChildren(...rows.flatMap(([k, v]) => [el("dt", { text: k }), el("dd", { text: v })]));
  }
}

// ------------------------------------------------------------------------------------ stream settings

const setPresetSeg = seg("preset", (v) => updateStream({ ...PRESETS[v] }));
const setScaleSeg = seg("scale", (v) => updateStream({ scale: +v }));

function applyStreamControls() {
  $("q").value = stream.quality;
  $("q-val").textContent = `${stream.quality}`;
  $("fps").value = String(stream.fps);
  $("codec").value = stream.codec;
  setScaleSeg(stream.scale);
  $("lossless").checked = stream.lossless;
  const auto = !stream.bitrate_kbps;
  $("bitrate-auto").checked = auto;
  $("bitrate").disabled = auto;
  $("bitrate").value = auto ? prefs.lastBitrate || 8 : Math.round(stream.bitrate_kbps / 1000);
  $("bitrate-val").textContent = auto ? "Auto" : `${Math.round(stream.bitrate_kbps / 1000)} Mb/s`;
  const match = Object.entries(PRESETS).find(([, p]) =>
    p.quality === stream.quality && p.fps === stream.fps && p.scale === stream.scale && p.lossless === stream.lossless);
  setPresetSeg(match ? match[0] : "");
  $("swap").checked = swapCtrl;
  $("viewonly").checked = viewOnly;
  $("pin").checked = !!prefs.pinBar;
  applyCursor();
}

function updateStream(changes) {
  Object.assign(stream, changes);
  prefs.stream = stream;
  savePrefs();
  applyStreamControls();
  sendConfig();
}

$("q").oninput = (e) => { $("q-val").textContent = e.target.value; };
$("q").onchange = (e) => updateStream({ quality: +e.target.value });
$("fps").onchange = (e) => updateStream({ fps: +e.target.value });
$("codec").onchange = (e) => updateStream({ codec: e.target.value });
$("lossless").onchange = (e) => updateStream({ lossless: e.target.checked });
$("bitrate").oninput = (e) => { $("bitrate-val").textContent = `${e.target.value} Mb/s`; };
$("bitrate").onchange = (e) => { prefs.lastBitrate = +e.target.value; updateStream({ bitrate_kbps: +e.target.value * 1000 }); };
$("bitrate-auto").onchange = (e) => updateStream({ bitrate_kbps: e.target.checked ? 0 : (+$("bitrate").value || 8) * 1000 });
$("refresh").onclick = () => { renderer.redraw(); toast("Redrawing…", 1000); };

$("swap").onchange = (e) => { releaseAll(); swapCtrl = e.target.checked; prefs.swapCtrl = swapCtrl; savePrefs(); };
$("viewonly").onchange = (e) => {
  releaseAll();
  viewOnly = e.target.checked;
  send({ t: "cfg", view_only: viewOnly });
  applyCursor();
  toast(viewOnly ? "View only: nothing you do here reaches the Mac." : "Control is back on.");
};

$("dock").onchange = async (e) => {
  try { await api("/api/desktop", { json: { dock: e.target.checked } }); toast(e.target.checked ? "The Dock shows at the bottom edge." : "Dock hidden."); }
  catch (err) { e.target.checked = !e.target.checked; toast(err.message); }
};

$("logout").onclick = async () => {
  await fetch("/api/logout", { method: "POST", credentials: "same-origin" }).catch(() => {});
  closePanel();
  showLogin();
};

// ------------------------------------------------------------------------------------ fullscreen

async function toggleFullscreen() {
  if (document.fullscreenElement) { document.exitFullscreen(); return; }
  if (!root.requestFullscreen) { toast("This browser has no full screen. Add the page to the Home Screen instead."); return; }
  await root.requestFullscreen({ navigationUI: "hide" }).catch(() => {});
  // Chromium: with the keyboard locked, ⌘/Win, Esc, Alt+Tab reach the Mac (hold Esc to leave).
  if (navigator.keyboard && navigator.keyboard.lock) navigator.keyboard.lock().catch(() => {});
  focusDesktop();
}
$("btn-fs").onclick = toggleFullscreen;
document.addEventListener("fullscreenchange", () => {
  const fs = !!document.fullscreenElement;
  document.body.classList.toggle("fs", fs);
  $("fs-icon").setAttribute("href", fs ? "#i-fullscreen-exit" : "#i-fullscreen");
  $("btn-fs").classList.toggle("on", fs);
  if (!fs && navigator.keyboard && navigator.keyboard.unlock) navigator.keyboard.unlock();
});

// ------------------------------------------------------------------------------------ pointer: shared

// RFB button mask: 1 left, 2 middle, 4 right; 8/16 wheel up/down; 32/64 wheel left/right.
let buttons = 0;
let pendingMove = null;

function sendPointer(x, y, b) { if (!viewOnly) send({ t: "m", x, y, b }); }

// Moves are coalesced to one per animation frame; presses and releases go at once.
function queueMove(x, y) {
  if (!pendingMove) requestAnimationFrame(() => { if (pendingMove) { sendPointer(pendingMove[0], pendingMove[1], buttons); pendingMove = null; } });
  pendingMove = [x, y];
}
function flushMove() { if (pendingMove) { sendPointer(pendingMove[0], pendingMove[1], buttons); pendingMove = null; } }

let wheelX = 0, wheelY = 0;
function sendWheel(x, y, dx, dy, step) {
  if (viewOnly) return;
  wheelX += dx; wheelY += dy;
  let guard = 40;
  while (Math.abs(wheelY) >= step && guard--) {
    const bit = wheelY < 0 ? 8 : 16;
    sendPointer(x, y, buttons | bit); sendPointer(x, y, buttons);
    wheelY -= Math.sign(wheelY) * step;
  }
  while (Math.abs(wheelX) >= step && guard--) {
    const bit = wheelX < 0 ? 32 : 64;
    sendPointer(x, y, buttons | bit); sendPointer(x, y, buttons);
    wheelX -= Math.sign(wheelX) * step;
  }
  if (guard <= 0) wheelX = wheelY = 0;
}

// Things inside the stage that are page UI, not the Mac's screen.
const isUi = (e) => !!(e.target.closest && e.target.closest(".overlay"));
const ready = () => remote.w > 0 && connected;

// The browser's own menu never opens over the desktop, its margins or anything floating on it.
// Text fields in the panel and dialogs keep theirs (paste, spell check).
document.addEventListener("contextmenu", (e) => {
  const t = e.target;
  const editable = t.closest && t.closest("input, textarea, [contenteditable], .copyline code, .result");
  if (editable && !t.closest("#stage")) return;
  e.preventDefault();
}, { capture: true });

// Clicking the desktop must not take focus from the key sink: modifiers held for a ⌘-click
// would be released by its blur.
stage.addEventListener("mousedown", (e) => { if (!isUi(e)) e.preventDefault(); });
stage.addEventListener("touchstart", (e) => { if (!isUi(e)) e.preventDefault(); }, { passive: false });
stage.addEventListener("touchmove", (e) => { if (!isUi(e)) e.preventDefault(); }, { passive: false });
stage.addEventListener("dblclick", (e) => e.preventDefault());
stage.addEventListener("auxclick", (e) => e.preventDefault());
for (const type of ["gesturestart", "gesturechange", "gestureend"]) document.addEventListener(type, (e) => e.preventDefault());

stage.addEventListener("pointerdown", (e) => {
  if (isUi(e)) return;
  closeMenu();
  hideBar();
  if (e.pointerType === "touch") { touchDown(e); return; }
  e.preventDefault();
  try { stage.setPointerCapture(e.pointerId); } catch { /* gone already */ }
  focusDesktop();
  if (!ready()) return;
  flushMove();
  buttons = maskOf(e);
  sendPointer(...toRemote(e.clientX, e.clientY), buttons);
});
stage.addEventListener("pointermove", (e) => {
  if (e.pointerType === "touch") { touchMove(e); return; }
  if (!ready() || (isUi(e) && !e.buttons)) return;
  buttons = maskOf(e);
  mouse.x = e.clientX; mouse.y = e.clientY; mouse.inside = true;
  queueMove(...toRemote(e.clientX, e.clientY));
  edgePan();
});
stage.addEventListener("pointerup", (e) => {
  if (e.pointerType === "touch") { touchUp(e, false); return; }
  if (!ready()) return;
  flushMove();
  buttons = maskOf(e);
  sendPointer(...toRemote(e.clientX, e.clientY), buttons);
});
stage.addEventListener("pointercancel", (e) => {
  if (e.pointerType === "touch") { touchUp(e, true); return; }
  if (buttons && ready()) { buttons = 0; sendPointer(...toRemote(e.clientX, e.clientY), 0); }
});
stage.addEventListener("pointerleave", (e) => { if (e.pointerType !== "touch") mouse.inside = false; });

// ------------------------------------------------------------------------------------ pointer: mouse and pen

function maskOf(e) { return (e.buttons & 1 ? 1 : 0) | (e.buttons & 4 ? 2 : 0) | (e.buttons & 2 ? 4 : 0); }

// When the picture is larger than the window (1:1, fill, zoomed), pushing the pointer against
// an edge scrolls the view that way.
const mouse = { x: 0, y: 0, inside: false, raf: 0 };
function edgePan() {
  if (mouse.raf || !(view.overflowX || view.overflowY)) return;
  const tick = () => {
    mouse.raf = 0;
    if (!mouse.inside || !remote.w) return;
    const r = stage.getBoundingClientRect();
    const zone = 28, speed = 18;
    const push = (pos, lo, hi) => (pos < lo + zone ? -(1 - (pos - lo) / zone) : pos > hi - zone ? 1 - (hi - pos) / zone : 0);
    const dx = view.overflowX ? push(mouse.x, r.left, r.right) : 0;
    const dy = view.overflowY ? push(mouse.y, r.top, r.bottom) : 0;
    if (!dx && !dy) return;
    const beforeX = view.cx, beforeY = view.cy;
    view.cx += (dx * speed) / (remote.w * view.scale);
    view.cy += (dy * speed) / (remote.h * view.scale);
    layout();
    if (view.cx === beforeX && view.cy === beforeY) return;   // at the end
    queueMove(...toRemote(mouse.x, mouse.y));
    mouse.raf = requestAnimationFrame(tick);
  };
  mouse.raf = requestAnimationFrame(tick);
}

stage.addEventListener("wheel", (e) => {
  if (isUi(e)) return;
  e.preventDefault();
  if (!ready()) return;
  const unit = e.deltaMode === 1 ? 40 : e.deltaMode === 2 ? 400 : 1;
  if (e.ctrlKey) {
    // Trackpad pinch (and Ctrl+wheel) zooms the view on this side.
    const [rx, ry] = toRemoteF(e.clientX, e.clientY);
    zoomTo(view.zoom * Math.exp(-e.deltaY * unit * 0.01), rx, ry, e.clientX, e.clientY);
    return;
  }
  const [x, y] = toRemote(e.clientX, e.clientY);
  sendWheel(x, y, e.deltaX * unit, e.deltaY * unit, 50);
}, { passive: false });

// ------------------------------------------------------------------------------------ pointer: touch

// One finger: tap = click, drag = drag, hold = right click. Two fingers: tap = right click,
// drag = scroll, pinch = zoom and pan the view (client side only).
const TAP_SLOP = 10, LONG_PRESS_MS = 550, TWO_TAP_MS = 450, CLICK_HOLD_MS = 45;
const touches = new Map();   // pointerId -> { x, y }
let gesture = null;
let lastTap = { t: 0, x: 0, y: 0, cx: 0, cy: 0 };

function tapMark(clientX, clientY, kind) {
  const r = stage.getBoundingClientRect();
  const m = el("i", { class: `tap ${kind}` });
  m.style.left = `${clientX - r.left}px`;
  m.style.top = `${clientY - r.top}px`;
  $("taps").append(m);
  setTimeout(() => m.remove(), 500);
}

function click(x, y, mask) {
  sendPointer(x, y, 0);
  sendPointer(x, y, mask);
  setTimeout(() => sendPointer(x, y, 0), CLICK_HOLD_MS);
}

function twoFinger() {
  const [a, b] = [...touches.values()];
  return { d: Math.hypot(a.x - b.x, a.y - b.y), cx: (a.x + b.x) / 2, cy: (a.y + b.y) / 2 };
}

function touchDown(e) {
  touches.set(e.pointerId, { x: e.clientX, y: e.clientY });
  try { stage.setPointerCapture(e.pointerId); } catch { /* gone already */ }
  if (document.activeElement !== kbd) focusDesktop();
  if (!ready()) return;
  if (touches.size === 1) {
    const [x, y] = toRemote(e.clientX, e.clientY);
    gesture = { kind: "pending", id: e.pointerId, sx: e.clientX, sy: e.clientY, x, y, t: performance.now(), timer: 0 };
    sendPointer(x, y, 0);   // the Mac's pointer is under the finger before any press
    const g = gesture;
    g.timer = setTimeout(() => {
      if (gesture !== g || g.kind !== "pending") return;
      g.kind = "held";
      click(g.x, g.y, 4);
      tapMark(g.sx, g.sy, "right");
      if (navigator.vibrate) navigator.vibrate(12);
    }, LONG_PRESS_MS);
  } else if (touches.size === 2 && gesture && (gesture.kind === "pending" || gesture.kind === "held")) {
    clearTimeout(gesture.timer);
    if (gesture.kind === "held") { gesture = { kind: "done" }; return; }
    const f = twoFinger();
    const [rx, ry] = toRemoteF(f.cx, f.cy);
    gesture = { kind: "two", t: gesture.t, d0: f.d, cx0: f.cx, cy0: f.cy, lx: f.cx, ly: f.cy, rx, ry, zoom0: view.zoom };
  } else if (touches.size > 2 && gesture && gesture.kind === "two") {
    gesture = { kind: "done" };
  }
}

function touchMove(e) {
  const p = touches.get(e.pointerId);
  if (!p) return;
  p.x = e.clientX; p.y = e.clientY;
  const g = gesture;
  if (!g || !ready()) return;
  if (g.kind === "pending" && e.pointerId === g.id) {
    if (Math.hypot(e.clientX - g.sx, e.clientY - g.sy) < TAP_SLOP) return;
    clearTimeout(g.timer);
    g.kind = "drag";
    buttons = 1;
    sendPointer(g.x, g.y, 1);
    queueMove(...toRemote(e.clientX, e.clientY));
  } else if (g.kind === "drag" && e.pointerId === g.id) {
    queueMove(...toRemote(e.clientX, e.clientY));
  } else if ((g.kind === "two" || g.kind === "pinch" || g.kind === "scroll") && touches.size === 2) {
    const f = twoFinger();
    if (g.kind === "two") {
      if (Math.abs(f.d - g.d0) > 28) g.kind = "pinch";
      else if (Math.hypot(f.cx - g.cx0, f.cy - g.cy0) > TAP_SLOP) { g.kind = "scroll"; g.lx = f.cx; g.ly = f.cy; wheelX = wheelY = 0; }
    }
    if (g.kind === "pinch") {
      zoomTo(g.zoom0 * (f.d / g.d0), g.rx, g.ry, f.cx, f.cy);
    } else if (g.kind === "scroll") {
      // Content follows the fingers, as on a trackpad or a phone.
      const x = clamp(Math.round(g.rx), 0, remote.w - 1), y = clamp(Math.round(g.ry), 0, remote.h - 1);
      sendWheel(x, y, -(f.cx - g.lx), -(f.cy - g.ly), 22);
      g.lx = f.cx; g.ly = f.cy;
    }
  }
}

function touchUp(e, cancelled) {
  if (!touches.delete(e.pointerId)) return;
  const g = gesture;
  if (!g) return;
  if (g.kind === "pending" && e.pointerId === g.id) {
    clearTimeout(g.timer);
    gesture = null;
    if (cancelled || !ready()) return;
    // A second tap near the first lands on the same pixel, so double-clicks register.
    const now = performance.now();
    let { x, y } = g;
    if (now - lastTap.t < 400 && Math.hypot(g.sx - lastTap.cx, g.sy - lastTap.cy) < 28) { x = lastTap.x; y = lastTap.y; }
    lastTap = { t: now, x, y, cx: g.sx, cy: g.sy };
    click(x, y, 1);
    tapMark(g.sx, g.sy, "left");
  } else if (g.kind === "drag" && e.pointerId === g.id) {
    flushMove();
    buttons = 0;
    sendPointer(...toRemote(e.clientX, e.clientY), 0);
    gesture = null;
  } else if (touches.size === 0) {
    if (g.kind === "two" && !cancelled && ready() && performance.now() - g.t < TWO_TAP_MS) {
      click(clamp(Math.round(g.rx), 0, remote.w - 1), clamp(Math.round(g.ry), 0, remote.h - 1), 4);
      tapMark(g.cx0, g.cy0, "right");
    }
    gesture = null;
  } else if (g.kind === "pinch" || g.kind === "scroll") {
    // One finger left of two: the gesture is over; lifting the other does nothing more.
    gesture = { kind: "done" };
  }
}

// ------------------------------------------------------------------------------------ keyboard

// Keystrokes land in a hidden textarea, so paste events (with this device's clipboard) arrive too
// and phones can bring up their keyboard on it. inputmode="none" keeps that keyboard away until
// asked for, while a hardware keyboard still types.
const pressed = new Map();     // code -> true, for physical keys held down
const latched = new Set();     // modifier codes latched from the touch bar
const MODIFIERS = new Set(["MetaLeft", "MetaRight", "AltLeft", "AltRight", "ControlLeft", "ControlRight", "ShiftLeft", "ShiftRight"]);
const SENTINEL = "_".repeat(24);
let kbdLast = SENTINEL;
let composing = false;
let pendingPaste = null;

function resetKbd() {
  kbd.value = SENTINEL;
  kbdLast = SENTINEL;
  try { kbd.setSelectionRange(SENTINEL.length, SENTINEL.length); } catch { /* not focused */ }
}
resetKbd();

function focusDesktop() {
  if ($("app").hidden || document.activeElement === kbd) return;
  const d = $("dialog");
  if (d.open) return;
  kbd.focus({ preventScroll: true });
}

function mapCode(code) {
  if (!swapCtrl) return code;
  return { ControlLeft: "MetaLeft", ControlRight: "MetaRight", MetaLeft: "ControlLeft", MetaRight: "ControlRight" }[code] || code;
}

function sendKey(code, down, keysym = 0) {
  if (viewOnly) return;
  const kc = qemuKeycode(code);
  if (!kc && !keysym) return;
  send({ t: "k", kc, ks: keysym, d: down });
}

function releaseAll() {
  for (const [code] of pressed) sendKey(code, false);
  pressed.clear();
  pendingPaste = null;
}

// Latched modifiers apply to the next key, then let go (taps and clicks keep them, for ⌘-click).
function releaseLatched() {
  for (const code of latched) sendKey(code, false);
  latched.clear();
  renderMods();
}
function toggleMod(code) {
  if (latched.has(code)) { latched.delete(code); sendKey(code, false); }
  else { latched.add(code); sendKey(code, true); }
  renderMods();
}
function renderMods() {
  for (const b of document.querySelectorAll("#touchbar [data-mod]")) b.classList.toggle("on", latched.has(b.dataset.mod));
}

function tapKey(code, shift = false) {
  const addShift = shift && !latched.has("ShiftLeft") && !pressed.has("ShiftLeft") && !pressed.has("ShiftRight");
  if (addShift) sendKey("ShiftLeft", true);
  sendKey(code, true);
  sendKey(code, false);
  if (addShift) sendKey("ShiftLeft", false);
  if (latched.size) releaseLatched();
}

function sendShortcut(codes) {
  for (const c of codes) sendKey(c, true);
  for (const c of [...codes].reverse()) sendKey(c, false);
  if (latched.size) releaseLatched();
  focusDesktop();
}

// Page shortcuts. Everything else typed over the desktop goes to the Mac.
function pageShortcut(e) {
  if (!(e.ctrlKey && e.altKey && e.shiftKey) || e.repeat) return false;
  if (e.code === "KeyP") { togglePanel(); return true; }
  if (e.code === "KeyF") { toggleFullscreen(); return true; }
  return false;
}
document.addEventListener("keydown", (e) => {
  if ($("app").hidden) return;
  if (pageShortcut(e)) { e.preventDefault(); e.stopImmediatePropagation(); return; }
  if (e.key === "Escape" && document.activeElement !== kbd && !$("dialog").open) {
    if (!menu.hidden) closeMenu();
    else if (panel.classList.contains("open")) closePanel();
  }
}, { capture: true });

kbd.addEventListener("keydown", (e) => {
  if (viewOnly) { e.preventDefault(); return; }
  // On-screen keyboards report no code: named keys are mapped, text arrives as input events.
  const raw = e.code && e.code !== "Unidentified" ? e.code : KEY_TO_CODE[e.key] || "";
  if (!raw) return;
  const code = mapCode(raw);
  // ⌘V / Ctrl+V: let the browser fire "paste" first; the key goes after the clipboard is sent.
  const pasteCombo = raw === "KeyV" && (e.ctrlKey || e.metaKey) && !e.altKey;
  if (pasteCombo) { pendingPaste = code; return; }
  e.preventDefault();
  pressed.set(code, true);
  sendKey(code, true, keysymOf(e));
  if (latched.size && !MODIFIERS.has(code)) releaseLatched();
});
kbd.addEventListener("keyup", (e) => {
  if (viewOnly) return;
  const raw = e.code && e.code !== "Unidentified" ? e.code : KEY_TO_CODE[e.key] || "";
  if (!raw) return;
  e.preventDefault();
  const code = mapCode(raw);
  if (pendingPaste === code) return;
  if (!pressed.delete(code)) return;   // its press never went to the Mac (a page shortcut, a paste)
  sendKey(code, false, keysymOf(e));
});
kbd.addEventListener("blur", releaseAll);
window.addEventListener("blur", () => { releaseAll(); if (latched.size) releaseLatched(); });

// Text from on-screen keyboards and input methods: the textarea holds a run of filler, and
// each change is replayed on the Mac as backspaces plus the new characters.
let typeChain = Promise.resolve();
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
function queueTyping(fn) { typeChain = typeChain.then(fn).catch(() => {}); }

async function typeText(text) {
  const keys = [...text].map(charToKey);
  if (keys.every(Boolean)) { for (const k of keys) tapKey(k.code, k.shift); return; }
  // Characters a US keyboard can't make (accents, CJK, emoji) go through the clipboard.
  macClipboard = text;
  send({ t: "clip", text });
  await sleep(350);   // pbcopy runs over SSH first
  sendShortcut(["MetaLeft", "KeyV"]);
  await sleep(120);
}

kbd.addEventListener("compositionstart", () => { composing = true; });
kbd.addEventListener("compositionend", () => { composing = false; if (kbd.value.length > 160) resetKbd(); });
kbd.addEventListener("input", (e) => {
  const now = kbd.value;
  let p = 0;
  const n = Math.min(now.length, kbdLast.length);
  while (p < n && now[p] === kbdLast[p]) p++;
  const removed = [...kbdLast.slice(p)].length;
  const added = now.slice(p);
  kbdLast = now;
  if (!viewOnly) {
    if (removed) queueTyping(() => { for (let i = 0; i < removed; i++) tapKey("Backspace"); });
    if (added) queueTyping(() => typeText(added));
  }
  if (!composing && !e.isComposing && (now.length > 160 || now.length < 8)) resetKbd();
});

kbd.addEventListener("paste", (e) => {
  e.preventDefault();
  if (viewOnly) return;
  const text = e.clipboardData ? e.clipboardData.getData("text/plain") : "";
  const code = pendingPaste || "KeyV";
  const viaMenu = !pendingPaste;   // pasted from the browser's menu or a phone's paste bubble
  pendingPaste = null;
  const press = () => {
    if (viaMenu) sendKey("MetaLeft", true);
    sendKey(code, true); sendKey(code, false);
    if (viaMenu) sendKey("MetaLeft", false);
  };
  if (text && text !== macClipboard) {
    macClipboard = text;
    $("clip-text").value = text;
    send({ t: "clip", text });
    setTimeout(press, 350);   // pbcopy runs over SSH first
  } else press();
});

// ------------------------------------------------------------------------------------ touch bar and on-screen keyboard

const touchbar = $("touchbar");
let oskOn = false;

function setOsk(on) {
  oskOn = on;
  kbd.inputMode = on ? "text" : "none";
  $("touchbar-osk").classList.toggle("on", on);
  // The keyboard follows inputmode only on a fresh focus.
  kbd.blur();
  kbd.focus({ preventScroll: true });
  resetKbd();
}

function setTouchbar(on, withOsk = on) {
  touchbar.hidden = !on;
  document.body.classList.toggle("has-touchbar", on);
  $("btn-kbd").classList.toggle("on", on);
  if (!on && latched.size) releaseLatched();
  setOsk(on && withOsk);
  requestAnimationFrame(layout);
}

$("btn-kbd").onclick = () => setTouchbar(touchbar.hidden, coarse);
$("touchbar-close").onclick = () => setTouchbar(false);

function oskVisible() {
  const vv = window.visualViewport;
  return oskOn && (!vv || window.innerHeight - vv.height > 120);
}

// Keys act on press and never take focus (which would drop the on-screen keyboard).
let repeatTimer = 0;
function stopRepeat() { clearTimeout(repeatTimer); clearInterval(repeatTimer); repeatTimer = 0; }
touchbar.addEventListener("mousedown", (e) => e.preventDefault());
touchbar.addEventListener("touchstart", (e) => { if (e.target.closest("button")) e.preventDefault(); }, { passive: false });
touchbar.addEventListener("pointerdown", (e) => {
  const b = e.target.closest("button");
  if (!b) return;
  e.preventDefault();
  if (b.id === "touchbar-close") { setTouchbar(false); return; }
  if (b.id === "touchbar-osk") { setOsk(!oskVisible()); return; }
  if (navigator.vibrate) navigator.vibrate(5);
  if (b.dataset.mod) toggleMod(b.dataset.mod);
  else if (b.dataset.shortcut) sendShortcut(b.dataset.shortcut.split(","));
  else if (b.dataset.key) {
    const code = b.dataset.key;
    // Arrows keep their modifiers while held (⇧ + arrows selects); other keys use them up.
    const tap = () => { sendKey(code, true); sendKey(code, false); };
    if (b.hasAttribute("data-repeat")) {
      tap();
      stopRepeat();
      repeatTimer = setTimeout(() => { repeatTimer = setInterval(tap, 70); }, 380);
    } else tapKey(code);
  }
});
for (const type of ["pointerup", "pointercancel", "pointerleave"]) touchbar.addEventListener(type, stopRepeat);

// ------------------------------------------------------------------------------------ toolbar and menus

let barTimer = 0;
function showBar(ms = 0) {
  bar.classList.add("open");
  clearTimeout(barTimer);
  if (ms && !prefs.pinBar) barTimer = setTimeout(hideBar, ms);
}
function hideBar() {
  clearTimeout(barTimer);
  if (prefs.pinBar || !menu.hidden) return;
  bar.classList.remove("open");
}
function applyPin() {
  bar.classList.toggle("pinned", !!prefs.pinBar);
  $("btn-pin").classList.toggle("on", !!prefs.pinBar);
  $("pin").checked = !!prefs.pinBar;
  if (prefs.pinBar) showBar();
}
function setPin(on) { prefs.pinBar = on; savePrefs(); applyPin(); if (!on) showBar(1500); }
$("btn-pin").onclick = () => setPin(!prefs.pinBar);
$("pin").onchange = (e) => setPin(e.target.checked);
applyPin();

$("bar-handle").addEventListener("pointerenter", (e) => { if (e.pointerType === "mouse") showBar(); });
$("bar-handle").onclick = () => showBar(coarse ? 6000 : 0);
bar.addEventListener("pointerenter", () => clearTimeout(barTimer));
bar.addEventListener("pointerleave", (e) => { if (e.pointerType === "mouse") { clearTimeout(barTimer); barTimer = setTimeout(hideBar, 700); } });
// Toolbar buttons never keep focus: typing goes on reaching the Mac.
bar.addEventListener("mousedown", (e) => e.preventDefault());

function closeMenu() {
  if (menu.hidden) return;
  menu.hidden = true;
  if (menu.anchor) menu.anchor.classList.remove("open");
  menu.anchor = null;
  if (!bar.matches(":hover")) { clearTimeout(barTimer); barTimer = setTimeout(hideBar, 700); }
}

function openMenu(anchor, items, cls = "") {
  if (menu.anchor === anchor) { closeMenu(); return; }
  closeMenu();
  menu.className = `menu ${cls}`;
  menu.replaceChildren(...items);
  menu.hidden = false;
  menu.anchor = anchor;
  anchor.classList.add("open");
  const r = anchor.getBoundingClientRect();
  const w = menu.offsetWidth;
  menu.style.left = `${clamp(r.left + r.width / 2 - w / 2, 8, innerWidth - w - 8)}px`;
  menu.style.top = `${r.bottom + 10}px`;
  menu.style.maxHeight = `${innerHeight - r.bottom - 24}px`;
}
menu.addEventListener("mousedown", (e) => e.preventDefault());
document.addEventListener("pointerdown", (e) => {
  if (!menu.hidden && !menu.contains(e.target) && !(menu.anchor && menu.anchor.contains(e.target))) closeMenu();
}, { capture: true });

function menuItem(label, hint, onPick, on = false) {
  return el("button", { class: on ? "on" : "", onclick: () => { closeMenu(); onPick(); } },
    el("span", { class: "keys", text: label }), hint ? el("span", { class: "hint", text: hint }) : null);
}

$("btn-keys").onclick = (e) => openMenu(e.currentTarget, SHORTCUTS.map((s) => {
  const [keys, what] = s.label.split(" — ");
  return menuItem(keys, what, () => sendShortcut(s.codes));
}), "shortcuts");

$("btn-view").onclick = (e) => openMenu(e.currentTarget, [
  menuItem("Fit", "whole screen", () => setViewMode("fit"), view.mode === "fit"),
  menuItem("1:1", "actual pixels", () => setViewMode("actual"), view.mode === "actual"),
  menuItem("Fill", "no borders", () => setViewMode("fill"), view.mode === "fill"),
  view.zoom > 1.01 ? menuItem("Reset zoom", `${Math.round(view.zoom * 100)}%`, () => { view.zoom = 1; layout(); }) : null,
].filter(Boolean));

$("status").onclick = () => openPanel(displayLive || !connected ? "stream" : "info");
$("btn-panel").onclick = () => togglePanel();
if (!document.fullscreenEnabled && !root.requestFullscreen) $("btn-fs").hidden = true;

// ------------------------------------------------------------------------------------ panel

const DOCK_WIDTH = 900;    // from here up the panel sits beside the desktop instead of over it
const TABS = ["clipboard", "files", "stream", "agent", "jobs", "info"];
let currentTab = TABS.includes(prefs.panel) ? prefs.panel : "clipboard";

// Jobs tab: background jobs agents started over MCP, with their live output (jobs.js).
async function jobsRequest(method, path, body) {
  const init = { method, credentials: "same-origin" };
  if (method === "POST") { init.headers = { "Content-Type": "application/json" }; init.body = JSON.stringify(body ?? {}); }
  let r;
  try { r = await fetch(path, init); } catch { return { status: 0, ok: false, body: {} }; }
  // 401: the page's own session checks show the sign-in (this also runs in the background).
  if (r.status === 401) return { status: 401, ok: false, body: { error: "Signed out" } };
  let b = null;
  try { b = await r.json(); } catch { b = null; }
  return { status: r.status, ok: r.ok, body: b || {} };
}
const jobsView = window.WsmJobs?.mount($("jobs-root"), {
  request: jobsRequest,
  compact: true,
  buttonClass: "ghost icon",
  dangerClass: "danger",
  confirm: ({ title, body, action, danger }) => ask({ title, text: body, ok: action, danger }),
  toast: (msg) => toast(msg),
  onSummary: ({ running }) => {
    const badge = $("jobs-badge");
    badge.hidden = !running;
    badge.title = `${running} running`;
  },
});

function showTab(name) {
  currentTab = name;
  prefs.panel = name;
  savePrefs();
  document.body.classList.toggle("panel-wide", name === "jobs");
  if (name === "jobs") jobsView?.show(); else jobsView?.hide();
  for (const s of panel.querySelectorAll("[data-section]")) s.hidden = s.dataset.section !== name;
  for (const t of panel.querySelectorAll("[data-tab]")) {
    const on = t.dataset.tab === name;
    t.classList.toggle("on", on);
    t.setAttribute("aria-selected", on);
  }
  panel.querySelector(".panel-body").scrollTop = 0;
  if (name === "files") listFiles(filesPath);
  if (name === "agent") fillAgent();
  if (name === "info") refreshInfo();
  if (name === "clipboard" && document.activeElement !== $("clip-text")) $("clip-text").value = macClipboard;
}

function openPanel(name = currentTab, remember = true) {
  panel.classList.add("open");
  panel.inert = false;
  panel.setAttribute("aria-hidden", "false");
  document.body.classList.add("panel-open");
  $("scrim").hidden = false;
  $("btn-panel").classList.add("on");
  if (remember) { prefs.panelOpen = true; savePrefs(); }
  showTab(name);
  hideBar();
}
function closePanel() {
  if (!panel.classList.contains("open")) return;
  panel.classList.remove("open");
  panel.inert = true;
  panel.setAttribute("aria-hidden", "true");
  document.body.classList.remove("panel-open");
  $("scrim").hidden = true;
  $("btn-panel").classList.remove("on");
  prefs.panelOpen = false;
  savePrefs();
  jobsView?.hide();
  focusDesktop();
}
function togglePanel() { if (panel.classList.contains("open")) closePanel(); else openPanel(); }

for (const t of panel.querySelectorAll("[data-tab]")) t.onclick = () => showTab(t.dataset.tab);
$("panel-close").onclick = closePanel;
$("scrim").addEventListener("pointerdown", closePanel);

// clipboard
$("clip-auto").checked = !!prefs.clipAuto;
$("clip-auto-note").hidden = window.isSecureContext;
$("clip-auto").onchange = (e) => { prefs.clipAuto = e.target.checked; savePrefs(); };
$("clip-send").onclick = async () => {
  const text = $("clip-text").value;
  try { await api("/api/clipboard", { json: { text } }); macClipboard = text; toast("Copied to the Mac's clipboard."); }
  catch (e) { toast(e.message); }
};
$("clip-copy").onclick = async () => {
  toast((await copyText($("clip-text").value, $("clip-text"))) ? "Copied to this device." : "This browser didn't allow copying.");
};
$("clip-pull").onclick = async () => {
  try { const r = await api("/api/clipboard"); macClipboard = r.text; $("clip-text").value = r.text; toast("Clipboard refreshed.", 1200); }
  catch (e) { toast(e.message); }
};

// files
let filesPath = prefs.filesPath || "~";
let filesSeq = 0;

function renderCrumbs(path) {
  const parts = path.split("/").filter(Boolean);
  const nodes = [el("button", { text: "/", title: "/", onclick: () => listFiles("/") })];
  let acc = "";
  parts.forEach((p, i) => {
    acc += `/${p}`;
    const target = acc;
    nodes.push(el("span", { class: "sep", text: "›" }));
    nodes.push(el("button", { text: p, title: target, class: i === parts.length - 1 ? "here" : "", onclick: () => listFiles(target) }));
  });
  $("crumbs").replaceChildren(...nodes);
  $("crumbs").scrollLeft = 1e6;
}

function filesMessage(text) { $("files-list").replaceChildren(el("li", { class: "empty", text })); }

async function listFiles(path) {
  const seq = ++filesSeq;
  const list = $("files-list");
  list.classList.add("loading");
  try {
    const r = await api(`/api/files?path=${encodeURIComponent(path)}`);
    if (seq !== filesSeq) return;
    filesPath = r.path;
    prefs.filesPath = r.path;
    savePrefs();
    $("files-path").value = r.path;
    renderCrumbs(r.path);
    const entries = r.entries
      .filter((f) => prefs.showHidden || !f.name.startsWith("."))
      .sort((a, b) => (a.type === "dir") !== (b.type === "dir") ? (a.type === "dir" ? -1 : 1) : a.name.localeCompare(b.name, undefined, { numeric: true }));
    if (!entries.length) { filesMessage(r.entries.length ? "Only hidden files here" : "Empty folder"); return; }
    const base = r.path.replace(/\/$/, "");
    list.replaceChildren(...entries.map((f) => {
      const full = `${base}/${f.name}`;
      const dir = f.type === "dir";
      const meta = [dir ? "" : fmtBytes(f.size), fmtDate(f.mtime)].filter(Boolean).join(" · ");
      const main = el("button", { class: "file-main", title: full, onclick: () => (dir ? listFiles(full) : null) },
        el("span", { class: `file-icon ${f.type}` }, icon(dir ? "folder" : f.type === "link" ? "link" : "file")),
        el("span", { class: "file-text" }, el("span", { class: "name", text: f.name }), meta ? el("span", { class: "meta", text: meta }) : null));
      const acts = el("span", { class: "acts" });
      if (!dir) acts.append(el("a", { class: "act", href: `/api/files/download?path=${encodeURIComponent(full)}`, download: f.name, title: "Download to this device", "aria-label": "Download" }, icon("download")));
      acts.append(
        el("button", { class: "act", title: "Open on the Mac", "aria-label": "Open on the Mac",
          onclick: () => api("/api/files/open", { json: { path: full } }).then(() => toast(`Opened ${f.name} on the Mac.`)).catch((e) => toast(e.message)) }, icon("open")),
        el("button", { class: "act danger", title: "Move to the Trash", "aria-label": "Move to the Trash",
          onclick: async () => {
            if (!(await ask({ title: `Move “${f.name}” to the Trash?`, text: "You can put it back from the Trash on the Mac.", ok: "Move to Trash", danger: true }))) return;
            try { await api("/api/files/trash", { json: { path: full } }); listFiles(filesPath); } catch (e) { toast(e.message); }
          } }, icon("trash")));
      return el("li", { class: f.type }, main, acts);
    }));
  } catch (e) {
    if (seq === filesSeq) filesMessage(e.message);
  } finally {
    if (seq === filesSeq) list.classList.remove("loading");
  }
}

function editPath(on) {
  $("files-path").hidden = !on;
  $("crumbs").hidden = on;
  if (on) { $("files-path").value = filesPath; $("files-path").focus(); $("files-path").select(); }
}
$("files-edit").onclick = () => editPath($("files-path").hidden);
$("files-path").onkeydown = (e) => {
  if (e.key === "Enter") { const v = e.target.value.trim() || "~"; editPath(false); listFiles(v); }
  else if (e.key === "Escape") { e.stopPropagation(); editPath(false); }
};
$("files-path").onblur = () => editPath(false);
$("files-up").onclick = () => listFiles(filesPath.replace(/\/[^/]+\/?$/, "") || "/");
$("files-refresh").onclick = () => listFiles(filesPath);
for (const b of panel.querySelectorAll("[data-place]")) b.onclick = () => listFiles(b.dataset.place);
$("files-hidden").checked = !!prefs.showHidden;
$("files-hidden").onchange = (e) => { prefs.showHidden = e.target.checked; savePrefs(); listFiles(filesPath); };
$("files-mkdir").onclick = async () => {
  const name = await ask({ title: "New folder", input: true, value: "untitled folder", ok: "Create" });
  if (!name) return;
  try { await api("/api/files/mkdir", { json: { path: `${filesPath.replace(/\/$/, "")}/${name}` } }); listFiles(filesPath); } catch (e) { toast(e.message); }
};
$("files-upload").onchange = (e) => { uploadFiles([...e.target.files], filesPath); e.target.value = ""; };

function uploadOne(file, dir, onProgress) {
  return new Promise((resolve, reject) => {
    const x = new XMLHttpRequest();
    x.open("POST", `/api/files/upload?dir=${encodeURIComponent(dir)}&name=${encodeURIComponent(file.name)}`);
    x.upload.onprogress = (ev) => ev.lengthComputable && onProgress(ev.loaded / ev.total);
    x.onload = () => (x.status === 200 ? resolve() : reject(new Error((() => { try { return JSON.parse(x.responseText).error; } catch { return x.statusText; } })())));
    x.onerror = () => reject(new Error("Network error"));
    x.send(file);
  });
}

let uploading = false;
async function uploadFiles(files, dir) {
  if (!files.length) return;
  if (uploading) { toast("Another upload is still running."); return; }
  uploading = true;
  const box = $("upload"), fill = box.querySelector(".upload-bar > div"), text = $("upload-text");
  box.hidden = false;
  let done = 0;
  for (let i = 0; i < files.length; i++) {
    const f = files[i];
    const label = `${files.length > 1 ? `${i + 1}/${files.length} · ` : ""}${f.name}`;
    const show = (p) => { fill.style.width = `${p * 100}%`; text.textContent = `${label} · ${Math.round(p * 100)}%`; };
    show(0);
    try { await uploadOne(f, dir, show); done++; }
    catch (e) { toast(`${f.name}: ${e.message}`, 5000); }
  }
  box.hidden = true;
  uploading = false;
  if (done) toast(`Uploaded ${done} file${done > 1 ? "s" : ""} to ${dir}`);
  if (panel.classList.contains("open") && currentTab === "files") listFiles(filesPath);
}

// Drop files anywhere: into the open folder when Files is showing, else onto the Mac's Desktop.
let dragDepth = 0;
const dropDir = () => (panel.classList.contains("open") && currentTab === "files" ? filesPath : "~/Desktop");
const hasFiles = (e) => e.dataTransfer && [...e.dataTransfer.types].includes("Files");
window.addEventListener("dragenter", (e) => {
  if (!hasFiles(e) || $("app").hidden) return;
  e.preventDefault();
  dragDepth++;
  $("drop-dir").textContent = dropDir();
  $("drop").hidden = false;
});
window.addEventListener("dragleave", () => { if (--dragDepth <= 0) { dragDepth = 0; $("drop").hidden = true; } });
window.addEventListener("dragover", (e) => { if (hasFiles(e)) { e.preventDefault(); e.dataTransfer.dropEffect = $("app").hidden ? "none" : "copy"; } });
window.addEventListener("drop", (e) => {
  if (!hasFiles(e)) return;
  e.preventDefault();
  dragDepth = 0;
  $("drop").hidden = true;
  if (!$("app").hidden) uploadFiles([...e.dataTransfer.files], dropDir());
});

// agent (MCP)
let token = null;
async function fillAgent() {
  if (!token) { try { token = (await api("/api/token")).token; } catch { return; } }
  const url = `${location.origin}/mcp`;
  $("mcp-url").textContent = url;
  $("mcp-claude").textContent = `claude mcp add --transport http wsm ${url} --header "Authorization: Bearer ${token}"`;
  $("mcp-json").textContent = JSON.stringify({ mcpServers: { wsm: { type: "http", url, headers: { Authorization: `Bearer ${token}` } } } }, null, 2);
  if (!$("tool-select").options.length) loadTools();
}
for (const b of document.querySelectorAll("[data-copy]")) {
  b.onclick = async () => {
    const node = $(b.dataset.copy);
    toast((await copyText(node.textContent, node)) ? "Copied." : "This browser didn't allow copying.");
  };
}

let rpcId = 0, mcpReady = false, tools = [];
async function rpc(method, params) {
  const r = await fetch("/mcp", {
    method: "POST", credentials: "same-origin",
    headers: { "Content-Type": "application/json", Accept: "application/json, text/event-stream" },
    body: JSON.stringify({ jsonrpc: "2.0", id: ++rpcId, method, params }),
  });
  const body = await r.json();
  if (body.error) throw new Error(body.error.message);
  return body.result;
}
async function loadTools() {
  try {
    if (!mcpReady) {
      await rpc("initialize", { protocolVersion: "2025-06-18", capabilities: {}, clientInfo: { name: "wsm-remote-console", version: "1" } });
      mcpReady = true;
    }
    tools = (await rpc("tools/list", {})).tools;
    $("tool-select").replaceChildren(...tools.map((t) => el("option", { value: t.name, text: t.title ? `${t.name} — ${t.title}` : t.name })));
    showTool();
  } catch (e) { $("tool-desc").textContent = `Couldn't load tools: ${e.message}`; }
}
function showTool() {
  const t = tools.find((x) => x.name === $("tool-select").value);
  if (!t) return;
  $("tool-desc").textContent = t.description;
  const example = {};
  for (const k of (t.inputSchema && t.inputSchema.required) || []) example[k] = "";
  $("tool-args").value = JSON.stringify(example, null, 2);
}
$("tool-select").onchange = showTool;
$("tool-reload").onclick = loadTools;
$("tool-run").onclick = async () => {
  let args;
  try { args = JSON.parse($("tool-args").value || "{}"); } catch { toast("The arguments aren't valid JSON."); return; }
  const out = $("tool-result");
  out.replaceChildren();
  $("tool-status").textContent = "Running…";
  $("tool-run").disabled = true;
  const t0 = performance.now();
  try {
    const r = await rpc("tools/call", { name: $("tool-select").value, arguments: args });
    $("tool-status").textContent = `${r.isError ? "Error" : "Done"} in ${((performance.now() - t0) / 1000).toFixed(1)} s`;
    for (const c of r.content || []) {
      if (c.type === "image") out.append(el("img", { src: `data:${c.mimeType};base64,${c.data}`, alt: "Tool result" }));
      else out.append(el("pre", { text: c.text ?? JSON.stringify(c, null, 2) }));
    }
  } catch (e) { $("tool-status").textContent = e.message; }
  $("tool-run").disabled = false;
};

// Leaving a panel field by clicking the desktop is handled by the stage; closing the panel or a
// dialog hands the keyboard back.
window.addEventListener("focus", () => { if (document.activeElement === document.body) focusDesktop(); });

// ------------------------------------------------------------------------------------ HTTPS tip

// Browsers decode the H.264 stream with WebCodecs (no buffering) only on a secure page: https://,
// or http:// on this PC itself. On http:// from another device, when the PC serves https:// on
// the same port, offer it, and the certificate that makes this device trust it.
async function httpsTip() {
  if (window.isSecureContext || location.protocol !== "http:" || prefs.httpsTipOff) return;
  let info = null;
  try { info = await (await fetch("/api/tls", { credentials: "same-origin" })).json(); } catch { return; }
  if (!info || !info.enabled) return;
  const ua = navigator.userAgent;
  const ios = /iPhone|iPad|iPod/.test(ua) || (/Macintosh/.test(ua) && navigator.maxTouchPoints > 1);
  const os = ios ? "ios" : /Android/.test(ua) ? "android" : /Mac OS X/.test(ua) ? "mac" : /Windows/.test(ua) ? "windows" : "other";
  const HINTS = {
    windows: "Install the certificate first: open it, Install Certificate, Current User, Trusted Root Certification Authorities.",
    mac: "Install the certificate first: open it, add it to your keychain, then set it to Always Trust in Keychain Access.",
    ios: "Install the profile first: Settings, Profile Downloaded, Install. Then turn it on in General, About, Certificate Trust Settings.",
    android: "Install the certificate first: Settings, Security, Encryption & credentials, Install a certificate, CA certificate.",
    other: "Install the certificate as a trusted root first.",
  };
  $("tip-text").textContent = HINTS[os];
  if (ios) { $("tip-cert").href = "/wsm-ca.mobileconfig"; $("tip-cert").textContent = "Install profile"; }
  const target = `https://${location.host}${location.pathname}`;
  $("tip-go").href = target;
  $("tip-go").onclick = async (e) => {
    e.preventDefault();
    // The token travels in the link (the https page has its own cookie jar entry to fill).
    let token = "";
    if (started) { try { token = (await api("/api/token")).token || ""; } catch { token = ""; } }
    location.href = token ? `${target}#token=${token}` : target;
  };
  $("tip-close").onclick = () => { $("tip").hidden = true; prefs.httpsTipOff = true; savePrefs(); };
  $("tip").hidden = false;
}

boot();
httpsTip();
