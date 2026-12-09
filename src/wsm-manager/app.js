"use strict";
// WSM manager: shared plumbing (service calls, polling, navigation, dialogs) and the Apps view.
// Talks to wsmd on 127.0.0.1:17421. settings.js, monitor.js and remote.js build on the globals here.
const API = location.origin.startsWith("http") ? location.origin : "http://127.0.0.1:17421";
const $ = (id) => document.getElementById(id);
const reduceMotion = matchMedia("(prefers-reduced-motion: reduce)").matches;
const host = window.chrome?.webview || null;       // WsmManager.exe's window; null in a plain browser
const NO_SERVICE = "WSM's background service isn't responding. Close and reopen WSM.";

const state = {
  apps: [], appsLoaded: false, runtime: "unknown", vm: null, setup: null, wins: [],
  busy: new Set(), running: new Set(), menuFor: null, install: null, lastJobSeen: 0,
  justInstalled: new Set(), query: "", view: "apps",
};

// ---------- service calls ----------
// apiRaw never throws on HTTP errors: { status, ok, body }. status 0 means the service is unreachable.
async function apiRaw(path, opts = {}) {
  let r;
  try { r = await fetch(API + path, opts); } catch { return { status: 0, ok: false, body: {} }; }
  const text = await r.text();
  let body; try { body = JSON.parse(text); } catch { body = { raw: text }; }
  return { status: r.status, ok: r.ok, body };
}
// api throws when the service is unreachable and returns the JSON body otherwise.
async function api(path, opts = {}) {
  const r = await fetch(API + path, opts);
  const text = await r.text();
  let body; try { body = JSON.parse(text); } catch { body = { raw: text }; }
  if (!r.ok && body && !Array.isArray(body) && body.ok === undefined) body.ok = false;
  return body;
}

// ---------- polling: one scheduler, silent while the window is hidden ----------
const tasks = [];
// fn runs every ms (number or function) while when() is true and the page is visible.
function every(fn, ms, when = () => true) {
  const t = { fn, ms, when, timer: null, running: false };
  tasks.push(t);
  return t;
}
async function runTask(t) {
  clearTimeout(t.timer); t.timer = null;
  if (document.hidden || t.running) return;
  if (t.when()) {
    t.running = true;
    try { await t.fn(); } catch { /* the next round tries again */ }
    t.running = false;
  }
  if (!document.hidden) t.timer = setTimeout(() => runTask(t), typeof t.ms === "function" ? t.ms() : t.ms);
}
// Run every due task now (after becoming visible, or after switching views).
function kick() { for (const t of tasks) runTask(t); }
document.addEventListener("visibilitychange", () => {
  if (document.hidden) for (const t of tasks) { clearTimeout(t.timer); t.timer = null; }
  else kick();
});

// ---------- formatting ----------
function fmtGB(mb, digits) {
  const gb = mb / 1024;
  return `${gb.toFixed(digits ?? (gb >= 100 ? 0 : 1))} GB`;
}
function fmtDuration(seconds) {
  const s = Math.max(0, Math.floor(seconds));
  const d = Math.floor(s / 86400), h = Math.floor((s % 86400) / 3600), m = Math.floor((s % 3600) / 60);
  if (d) return `${d}d ${h}h`;
  if (h) return `${h}h ${m}m`;
  if (m) return `${m}m ${s % 60}s`;
  return `${s}s`;
}
function fmtRate(bps) {
  if (bps == null) return "—";
  if (bps < 1024) return "0 KB/s";
  if (bps < 1024 * 1024) return `${(bps / 1024).toFixed(0)} KB/s`;
  return `${(bps / 1048576).toFixed(bps < 10 * 1048576 ? 1 : 0)} MB/s`;
}
function setText(el, text) { if (el.textContent !== text) el.textContent = text; }

// ---------- toast, confirm, clipboard ----------
let toastTimer;
function toast(msg, tone = "") {
  const t = $("toast");
  t.hidden = true; void t.offsetWidth;          // restart the entrance animation
  t.textContent = msg; t.dataset.tone = tone; t.hidden = false;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => (t.hidden = true), tone === "bad" ? 7000 : 4200);
}

// A confirmation in WSM's own style. Resolves true when confirmed.
function ask({ title, body = "", confirm = "OK", cancel = "Cancel", danger = false }) {
  const d = $("ask");
  $("ask-title").textContent = title;
  $("ask-body").textContent = body;
  const ok = $("ask-ok");
  ok.textContent = confirm; ok.className = danger ? "btn danger" : "btn primary";
  $("ask-cancel").textContent = cancel;
  return new Promise((resolve) => {
    const done = (v) => { ok.onclick = $("ask-cancel").onclick = d.onclose = null; if (d.open) d.close(); resolve(v); };
    ok.onclick = () => done(true);
    $("ask-cancel").onclick = () => done(false);
    d.onclose = () => done(false);                // Esc
    d.showModal();
    $("ask-cancel").focus();
  });
}

async function copyText(text, what = "Copied") {
  let ok = false;
  try { await navigator.clipboard.writeText(text); ok = true; } catch {
    const ta = document.createElement("textarea");
    ta.value = text; ta.style.cssText = "position:fixed;opacity:0;user-select:text";
    document.body.appendChild(ta); ta.select();
    try { ok = document.execCommand("copy"); } catch {}
    ta.remove();
  }
  toast(ok ? `${what} to the clipboard.` : "Couldn't copy. Select the text and press Ctrl+C.", ok ? "ok" : "bad");
  return ok;
}

// Opens a link in the default browser (through WSM's window), or a new tab outside it.
function openExternal(url) {
  if (host) host.postMessage("open-url:" + url);
  else window.open(url, "_blank", "noopener");
}

// ---------- runtime state ----------
const AWAKE = ["ready", "waiting_for_guest", "setup_attention", "booting", "starting"];
const RUNTIME_COPY = {
  ready:             { tone: "ready", label: "Running",      short: "Ready",        sub: "Mac apps open right away." },
  waiting_for_guest: { tone: "busy",  label: "Starting",     short: "Waking up…",   sub: "macOS is starting. Apps open as soon as it's ready." },
  booting:           { tone: "busy",  label: "Starting",     short: "Waking up…",   sub: "macOS is starting. Apps open as soon as it's ready." },
  starting:          { tone: "busy",  label: "Starting",     short: "Waking up…",   sub: "macOS is starting. Apps open as soon as it's ready." },
  setup_attention:   { tone: "warn",  label: "Setup needs attention", short: "Needs attention", sub: "macOS setup is waiting. Save a diagnostic report in Settings." },
  stopping:          { tone: "busy",  label: "Shutting down", short: "Shutting down…", sub: "macOS is closing." },
  paused:            { tone: "idle",  label: "Sleeping",     short: "Sleeping",     sub: "Resting. Apps open in a few seconds." },
  stopped:           { tone: "idle",  label: "Shut down",    short: "Shut down",    sub: "Opening an app starts macOS." },
  crashed:           { tone: "bad",   label: "Stopped unexpectedly", short: "Stopped unexpectedly", sub: "The runtime closed by itself. Restart it to keep going." },
  not_installed:     { tone: "warn",  label: "Not installed", short: "Not installed", sub: "The macOS runtime isn't installed yet." },
  offline:           { tone: "bad",   label: "Service not responding", short: "No service", sub: NO_SERVICE },
  unknown:           { tone: "idle",  label: "Checking…",    short: "Checking…",    sub: "Looking for the macOS runtime." },
};
function runtimeInfo() {
  let s = RUNTIME_COPY[state.runtime] || RUNTIME_COPY.unknown;
  if (state.setup && state.setup.running) {
    const text = state.setup.state === "downloading" ? "Downloading macOS…" : `Installing the runtime · ${Math.round(state.setup.percent || 0)}%`;
    s = { tone: "busy", label: "Installing", short: "Installing…", sub: text };
  }
  return s;
}
const isAwake = () => AWAKE.includes(state.runtime);
const runtimeListeners = [];
function onRuntime(fn) { runtimeListeners.push(fn); }

async function refreshRuntime() {
  try {
    const [vm, setup, wins] = await Promise.all([api("/api/vm/status"), api("/api/provision/status"), api("/api/windows")]);
    state.runtime = setup && setup.vm_exists === false ? "not_installed" : (vm.state || "unknown");
    state.vm = vm; state.setup = setup;
    state.wins = Array.isArray(wins) ? wins : [];
    state.running = new Set(state.wins.map((w) => w.title));
    state.statusAt = Date.now();
  } catch { state.runtime = "offline"; state.vm = null; state.wins = []; state.running = new Set(); }
  renderStatus();
  renderApps();
  for (const fn of runtimeListeners) { try { fn(); } catch {} }
}

async function wakeRuntime() {
  try { await api("/api/vm/start", { method: "POST" }); } catch { toast(NO_SERVICE, "bad"); }
  refreshRuntime();
}
async function toggleRuntime() {
  try { await api(isAwake() ? "/api/vm/sleep" : "/api/vm/start", { method: "POST" }); } catch { toast(NO_SERVICE, "bad"); }
  refreshRuntime();
}
async function shutDownRuntime() {
  const open = state.wins.length;
  if (!await ask({ title: "Shut down macOS?", body: open ? `${open} Mac app window${open > 1 ? "s are" : " is"} open and will close. Save your work first.` : "Open Mac apps will close.", confirm: "Shut down", danger: true })) return;
  try {
    const r = await api("/api/vm/stop", { method: "POST" });
    if (!r.ok) toast(r.error || "Couldn't shut down the runtime.", "bad");
  } catch { toast(NO_SERVICE, "bad"); }
  refreshRuntime();
}

function renderStatus() {
  const s = runtimeInfo();
  const side = $("side-status");
  side.dataset.tone = s.tone;
  let short = s.short;
  if (state.runtime === "ready" && state.wins.length) short = `Ready · ${state.wins.length} open`;
  setText($("side-status-text"), short);
  setText($("side-status-sub"), s.sub);
  const toggle = $("side-toggle");
  const canToggle = ["ready", "paused", "stopped", "crashed"].includes(state.runtime) && !(state.setup && state.setup.running);
  toggle.hidden = !canToggle;
  setText(toggle, state.runtime === "crashed" ? "Restart" : isAwake() ? "Sleep" : "Wake");

  // Apps view: one banner for whatever stops apps from opening.
  const banner = $("apps-banner"), action = $("apps-banner-action");
  let b = null;
  if (state.setup && state.setup.running) b = { tone: "busy", text: s.sub };
  else if (state.runtime === "not_installed") b = { tone: "warn", text: "The macOS runtime isn't installed yet.", action: ["Set up now", () => (location.href = "/setup")] };
  else if (state.runtime === "crashed") b = { tone: "bad", text: "The runtime stopped unexpectedly.", action: ["Restart", wakeRuntime] };
  else if (state.runtime === "setup_attention") b = { tone: "warn", text: "macOS setup needs attention. Save a diagnostic report in Settings.", action: ["Open Settings", () => setView("settings")] };
  else if (state.runtime === "offline") b = { tone: "bad", text: NO_SERVICE };
  banner.hidden = !b;
  if (b) {
    banner.dataset.tone = b.tone;
    setText($("apps-banner-text"), b.text);
    action.hidden = !b.action;
    if (b.action) { setText(action, b.action[0]); action.onclick = b.action[1]; }
  }
  const n = state.apps.filter((a) => !SYSTEM_APP_IDS.has(a.id)).length;
  setText($("nav-apps-count"), n ? String(n) : "");
  const meta = $("nav-monitor-meta");
  meta.dataset.tone = s.tone === "ready" ? "ok" : s.tone === "busy" ? "accent" : s.tone;
  setText(meta, ["ready", "busy", "bad", "warn"].includes(s.tone) ? "●" : "");
  meta.title = s.label;
}
$("side-toggle").onclick = toggleRuntime;

// ---------- navigation ----------
const VIEWS = ["apps", "monitor", "jobs", "remote", "settings"];
const views = {};                                   // name -> { show(), hide() }, filled by the other scripts
function setView(name, { replace = true } = {}) {
  if (!VIEWS.includes(name)) name = "apps";
  const before = state.view;
  state.view = name;
  for (const v of VIEWS) $("view-" + v).hidden = v !== name;
  document.querySelectorAll(".nav-item").forEach((b) => b.setAttribute("aria-selected", String(b.dataset.view === name)));
  if (replace && location.hash !== "#" + name) history.replaceState(null, "", name === "apps" ? location.pathname : "#" + name);
  if (before !== name) views[before]?.hide?.();
  views[name]?.show?.();
  kick();
}
document.querySelectorAll(".nav-item").forEach((b) => (b.onclick = () => setView(b.dataset.view)));
window.addEventListener("hashchange", () => setView(location.hash.slice(1), { replace: false }));

// The title bar follows the page's theme.
const darkQuery = matchMedia("(prefers-color-scheme: dark)");
const tellTheme = () => host?.postMessage(darkQuery.matches ? "theme:dark" : "theme:light");
darkQuery.addEventListener("change", tellTheme);
tellTheme();

// ---------- apps ----------
const SYSTEM_APPS = [
  { id: "com.apple.finder", name: "Finder", path: "/System/Library/CoreServices/Finder.app" },
  { id: "com.apple.systempreferences", name: "System Settings", path: "/System/Applications/System Settings.app" },
  { id: "com.apple.Console", name: "Console", path: "/System/Applications/Utilities/Console.app" },
  { id: "com.apple.DiskUtility", name: "Disk Utility", path: "/System/Applications/Utilities/Disk Utility.app" },
  { id: "com.apple.MobileSMS", name: "Messages", path: "/System/Applications/Messages.app" },
  { id: "com.apple.FaceTime", name: "FaceTime", path: "/System/Applications/FaceTime.app" },
  { id: "com.apple.Terminal", name: "Terminal", path: "/System/Applications/Utilities/Terminal.app" },
  { id: "com.apple.ActivityMonitor", name: "Activity Monitor", path: "/System/Applications/Utilities/Activity Monitor.app" },
  { id: "com.apple.calculator", name: "Calculator", path: "/System/Applications/Calculator.app" },
  { id: "com.apple.iCal", name: "Calendar", path: "/System/Applications/Calendar.app" },
  { id: "com.apple.Notes", name: "Notes", path: "/System/Applications/Notes.app" },
  { id: "com.apple.reminders", name: "Reminders", path: "/System/Applications/Reminders.app" },
  { id: "com.apple.Preview", name: "Preview", path: "/System/Applications/Preview.app" },
  { id: "com.apple.Photos", name: "Photos", path: "/System/Applications/Photos.app" },
  { id: "com.apple.Music", name: "Music", path: "/System/Applications/Music.app" },
  { id: "com.apple.mail", name: "Mail", path: "/System/Applications/Mail.app" },
  { id: "com.apple.Maps", name: "Maps", path: "/System/Applications/Maps.app" },
  { id: "com.apple.weather", name: "Weather", path: "/System/Applications/Weather.app" },
  { id: "com.apple.clock", name: "Clock", path: "/System/Applications/Clock.app" },
  { id: "com.apple.AddressBook", name: "Contacts", path: "/System/Applications/Contacts.app" },
  { id: "com.apple.QuickTimePlayerX", name: "QuickTime Player", path: "/System/Applications/QuickTime Player.app" },
  { id: "com.apple.shortcuts", name: "Shortcuts", path: "/System/Applications/Shortcuts.app" },
  { id: "com.apple.freeform", name: "Freeform", path: "/System/Applications/Freeform.app" },
  { id: "com.apple.Stickies", name: "Stickies", path: "/System/Applications/Stickies.app" },
  { id: "com.apple.FontBook", name: "Font Book", path: "/System/Applications/Font Book.app" },
  { id: "com.apple.ScriptEditor2", name: "Script Editor", path: "/System/Applications/Utilities/Script Editor.app" },
  { id: "com.apple.SystemProfiler", name: "System Information", path: "/System/Applications/Utilities/System Information.app" },
  { id: "com.apple.screenshot.launcher", name: "Screenshot", path: "/System/Applications/Utilities/Screenshot.app" },
  { id: "com.apple.Automator", name: "Automator", path: "/System/Applications/Automator.app" },
  { id: "com.apple.podcasts", name: "Podcasts", path: "/System/Applications/Podcasts.app" },
  { id: "com.apple.TV", name: "TV", path: "/System/Applications/TV.app" },
  { id: "com.apple.iBooksX", name: "Books", path: "/System/Applications/Books.app" },
  { id: "com.apple.Passwords", name: "Passwords", path: "/System/Applications/Passwords.app" },
  { id: "com.apple.PhotoBooth", name: "Photo Booth", path: "/System/Applications/Photo Booth.app" },
  { id: "com.apple.VoiceMemos", name: "Voice Memos", path: "/System/Applications/VoiceMemos.app" },
  { id: "com.apple.stocks", name: "Stocks", path: "/System/Applications/Stocks.app" },
  { id: "com.apple.Chess", name: "Chess", path: "/System/Applications/Chess.app" },
  { id: "com.apple.Dictionary", name: "Dictionary", path: "/System/Applications/Dictionary.app" },
];
const SYSTEM_APP_IDS = new Set(SYSTEM_APPS.map((app) => app.id));

// Apps that come with macOS, offered until they're in the library.
const BUILTIN_APPS = [
  {
    id: "com.apple.Safari", name: "Safari", path: "/Applications/Safari.app",
    icon: `<svg class="builtin-icon" viewBox="0 0 64 64" aria-hidden="true">
      <defs><linearGradient id="sf-g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#1ec8ff"/><stop offset="1" stop-color="#1a6dff"/></linearGradient></defs>
      <rect x="4" y="4" width="56" height="56" rx="14" fill="#fff"/>
      <circle cx="32" cy="32" r="22" fill="url(#sf-g)"/>
      <path d="M44 20 L35 35 L29 29 Z" fill="#ff3b30"/><path d="M20 44 L29 29 L35 35 Z" fill="#fff"/>
    </svg>`,
  },
  {
    // Sign in with an Apple ID there; apps downloaded from it join this library by themselves.
    id: "com.apple.AppStore", name: "App Store", path: "/System/Applications/App Store.app",
    icon: `<svg class="builtin-icon" viewBox="0 0 64 64" aria-hidden="true">
      <defs><linearGradient id="as-g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#1dc0fb"/><stop offset="1" stop-color="#1a74f0"/></linearGradient></defs>
      <rect x="4" y="4" width="56" height="56" rx="14" fill="url(#as-g)"/>
      <g stroke="#fff" stroke-width="4.5" stroke-linecap="round" fill="none">
        <path d="M27 17 L42 43"/><path d="M37 17 L22 43"/><path d="M17 38 H47"/>
      </g>
    </svg>`,
  },
];

const iconUrl = (id, extra = "") => `${API}/api/apps/icon?id=${encodeURIComponent(id)}${extra}`;
function initials(name) { return (name || "?").trim().charAt(0).toUpperCase(); }

function makeTile(app, i, animate) {
  const node = $("tile-tpl").content.firstElementChild.cloneNode(true);
  node.dataset.id = app.id;
  if (animate) node.style.setProperty("--i", i); else node.style.animation = "none";
  node.querySelector(".tile-name").textContent = app.name;
  node.title = `${app.name} ${app.version || ""}`.trim();
  const img = node.querySelector("img");
  img.onload = () => {
    img.hidden = false;
    node.querySelector(".fallback-icon")?.remove();
    delete node.dataset.iconRetry;
  };
  img.onerror = () => {
    if (node.querySelector(".fallback-icon")) return;
    const f = document.createElement("span");
    f.className = "fallback-icon"; f.textContent = initials(app.name);
    img.hidden = true; img.after(f);
    node.dataset.iconRetry = String(Date.now() + 30000);
  };
  img.src = iconUrl(app.id);
  if (state.justInstalled.has(app.id)) { node.style.animation = ""; node.classList.add("pop"); state.justInstalled.delete(app.id); }
  node.addEventListener("click", () => (app.builtin ? addBuiltin(app) : openApp(app)));
  node.addEventListener("contextmenu", (e) => { e.preventDefault(); if (!app.builtin) showMenu(e.clientX, e.clientY, app); });
  return node;
}

function syncTileState(node, app) {
  if (node.dataset.iconRetry && Date.now() >= Number(node.dataset.iconRetry)) {
    node.dataset.iconRetry = String(Date.now() + 30000);
    node.querySelector("img").src = iconUrl(app.id, `&t=${Date.now()}`);
  }
  const busy = state.busy.has(app.id);
  const running = state.running.has(app.name);
  node.toggleAttribute("data-busy", busy);
  node.toggleAttribute("data-running", running && !busy);
  const note = busy ? "Opening…" : running ? "Open" : app.builtin ? "Add" : app.requires_arm64_translation ? "Apple silicon only" : "";
  setText(node.querySelector(".tile-note"), note);
}

// Puts exactly these nodes in parent, in this order, moving only what is out of place
// (re-inserting a node would restart its animation and reload nothing, but it flickers).
function arrange(parent, nodes) {
  let ref = parent.firstElementChild;
  for (const n of nodes) {
    if (n === ref) ref = ref.nextElementSibling;
    else parent.insertBefore(n, ref);
  }
  while (ref) { const next = ref.nextElementSibling; ref.remove(); ref = next; }
}

const tileCache = new Map();        // "lib:<id>" / "sys:<id>:<registered>" -> tile
const fixedTiles = {};              // the install, folder, suggestion and add tiles
function cachedTile(key, make) {
  let n = tileCache.get(key);
  if (!n) { n = make(); tileCache.set(key, n); }
  return n;
}

function installTile(job) {
  let node = fixedTiles.install;
  if (!node) {
    node = fixedTiles.install = document.createElement("div");
    node.className = "tile installing";
    node.style.animation = "none";
    node.innerHTML = `<span class="tile-icon"><span class="ring-box"><span class="ring"></span></span></span>
                      <span class="tile-name"></span><span class="tile-note"></span>`;
  }
  node.style.setProperty("--p", job.percent || 0);
  setText(node.querySelector(".tile-name"), (job.file || "App").replace(/\.(dmg|pkg|mpkg|zip|tgz|tar|gz|app)$/i, ""));
  setText(node.querySelector(".tile-note"), job.stage || "Installing…");
  return node;
}

function folderTile() {
  let folder = fixedTiles.folder;
  if (folder) return folder;
  folder = fixedTiles.folder = document.createElement("button");
  folder.className = "tile system-folder";
  folder.style.animation = "none";
  folder.setAttribute("aria-haspopup", "dialog");
  folder.innerHTML = `<span class="tile-icon"><span class="folder-preview"></span></span><span class="tile-name">System apps</span><span class="tile-note">${SYSTEM_APPS.length} apps</span>`;
  for (const app of SYSTEM_APPS.slice(0, 4)) {
    const mini = document.createElement("span");
    mini.className = "folder-mini";
    const img = document.createElement("img"), fallback = document.createElement("span");
    img.alt = ""; img.hidden = true; fallback.textContent = initials(app.name);
    img.onload = () => { img.hidden = false; fallback.hidden = true; };
    img.onerror = () => { img.hidden = true; fallback.hidden = false; };
    img.src = iconUrl(app.id);
    mini.dataset.id = app.id; mini.append(img, fallback);
    folder.querySelector(".folder-preview").appendChild(mini);
  }
  folder.onclick = () => $("system-apps").showModal();
  return folder;
}

function suggestTile(b) {
  const key = "suggest:" + b.id;
  if (fixedTiles[key]) return fixedTiles[key];
  const s = fixedTiles[key] = document.createElement("button");
  s.className = "tile suggest-tile";
  s.style.animation = "none";
  s.innerHTML = `<span class="tile-icon">${b.icon}</span><span class="tile-name"></span><span class="tile-note">Built into macOS · Add</span>`;
  s.querySelector(".tile-name").textContent = b.name;
  s.title = `Add ${b.name} to your apps`;
  s.onclick = () => addBuiltin(b);
  return s;
}

function addTile() {
  if (fixedTiles.add) return fixedTiles.add;
  const add = fixedTiles.add = document.createElement("button");
  add.className = "tile add-tile";
  add.style.animation = "none";
  add.innerHTML = `<span class="tile-icon"><span class="add-box"><svg viewBox="0 0 24 24"><path d="M12 5v14M5 12h14"/></svg></span></span>
                   <span class="tile-name">Add app</span><span class="tile-note">or drop a file</span>`;
  add.onclick = addApp;
  return add;
}

let shelfPainted = false;
function renderApps() {
  if (!state.appsLoaded) return;
  const shelf = $("shelf");
  $("shelf-loading").hidden = true;
  shelf.hidden = false;
  const q = state.query.trim().toLowerCase();
  const matches = (app) => !q || app.name.toLowerCase().includes(q);
  const installing = state.install && state.install.running;
  const animate = !shelfPainted; shelfPainted = true;

  const libraryApps = state.apps.filter((app) => !SYSTEM_APP_IDS.has(app.id));
  const order = [];
  const live = new Set();
  libraryApps.filter(matches).forEach((app, i) => {
    const key = "lib:" + app.id; live.add(key);
    const node = cachedTile(key, () => makeTile(app, i, animate));
    syncTileState(node, app);
    order.push(node);
  });
  for (const app of libraryApps) live.add("lib:" + app.id);

  // Searching also finds the apps that ship with macOS.
  if (q) for (const app of SYSTEM_APPS.filter(matches)) {
    const registered = state.apps.find((entry) => entry.id === app.id);
    const visible = registered || { ...app, builtin: true };
    const key = `sys:${app.id}:${!!registered}`; live.add(key);
    const node = cachedTile(key, () => makeTile(visible, 0, false));
    syncTileState(node, visible);
    order.push(node);
  }
  for (const key of [...tileCache.keys()]) if (!live.has(key)) tileCache.delete(key);

  if (installing) order.push(installTile(state.install));
  if (!q) {
    order.push(folderTile());
    for (const b of BUILTIN_APPS) {
      const show = !state.apps.some((a) => a.id === b.id) && !(installing && state.install.file === b.path.split("/").pop());
      if (show) order.push(suggestTile(b));
    }
    order.push(addTile());
  }
  arrange(shelf, order);
  renderSystemApps();

  const none = $("shelf-none");
  none.hidden = order.length > 0;
  if (!order.length) none.textContent = `No app matches “${state.query.trim()}”.`;
  const open = state.wins.length;
  setText($("apps-sub"), libraryApps.length
    ? `${libraryApps.length} app${libraryApps.length > 1 ? "s" : ""}` + (open ? ` · ${open} window${open > 1 ? "s" : ""} open` : " · each opens in its own window")
    : "Each app opens in its own window on your desktop.");
}

// The System apps dialog, and the four previews on its folder tile.
function renderSystemApps() {
  const grid = $("system-apps-grid");
  const folder = folderTile();
  for (const app of SYSTEM_APPS) {
    const registered = state.apps.find((entry) => entry.id === app.id);
    const visible = registered || { ...app, builtin: true };
    let tile = grid.querySelector(`.tile[data-id="${app.id}"]`);
    // Replace the initial shortcut once its real icon and launch entry arrive.
    if (tile && tile.dataset.registered !== String(!!registered)) {
      const fresh = makeTile(visible, 0, false);
      fresh.dataset.registered = String(!!registered);
      tile.replaceWith(fresh); tile = fresh;
    }
    if (!tile) {
      tile = makeTile(visible, 0, false);
      tile.dataset.registered = String(!!registered);
      grid.appendChild(tile);
    }
    syncTileState(tile, visible);
    const mini = folder.querySelector(`.folder-mini[data-id="${app.id}"]`);
    if (registered && mini && !mini.dataset.registered) {   // only the first four have a preview
      mini.dataset.registered = "1";
      mini.querySelector("img").src = iconUrl(app.id, "&ready=1");
    }
  }
}

$("app-search").addEventListener("input", (e) => { state.query = e.target.value; renderApps(); });
document.addEventListener("keydown", (e) => {
  if ((e.ctrlKey || e.metaKey) && e.key.toLowerCase() === "f" && state.view === "apps") { e.preventDefault(); $("app-search").focus(); $("app-search").select(); }
  if (e.key === "Escape") {
    hideMenu();
    if (document.activeElement === $("app-search") && state.query) { $("app-search").value = ""; state.query = ""; renderApps(); }
  }
});

async function openApp(app) {
  if (state.busy.has(app.id)) return;
  state.busy.add(app.id); renderApps();
  try {
    const r = await api("/api/apps/launch", { method: "POST", body: app.id });
    if (r.ok === false) toast(r.error || `${app.name} couldn't open.`, "bad");
    else if (r.hint) toast(r.hint);
  } catch { toast(NO_SERVICE, "bad"); }
  // Keep bouncing until its window shows up (or give up after a while).
  const t0 = Date.now();
  let checked = false;
  const wait = setInterval(async () => {
    if (state.running.has(app.name)) { clearInterval(wait); state.busy.delete(app.id); renderApps(); return; }
    // No window after a while: ask macOS why instead of bouncing in silence (#155).
    if (!checked && Date.now() - t0 > 20000) {
      checked = true;
      try {
        const c = await api("/api/apps/check", { method: "POST", body: app.id });
        if (state.running.has(app.name)) return;
        if (c.ok && c.reason && c.reason !== "running") {
          clearInterval(wait); state.busy.delete(app.id); renderApps();
          toast(c.message || `${app.name} didn't open.`, "bad");
          return;
        }
        if (c.ok && c.message) toast(c.message);
      } catch {}
    }
    if (Date.now() - t0 > 45000) { clearInterval(wait); state.busy.delete(app.id); renderApps(); }
  }, 400);
}

// ---------- installing ----------
async function addApp() {
  let pick;
  try { pick = await api("/api/dialog/pick-app", { method: "POST" }); } catch { toast(NO_SERVICE, "bad"); return; }
  if (!pick.ok) return;
  installFile(pick.path);
}

async function addBuiltin(b) {
  if (state.install && state.install.running) { toast("Another app is being added. One moment."); return; }
  let r;
  try { r = await api("/api/apps/add-builtin", { method: "POST", body: b.path }); }
  catch { toast(NO_SERVICE, "bad"); return; }
  if (!r.ok) { toast(r.error || `Couldn't add ${b.name}.`, "bad"); return; }
  state.install = { running: true, job: r.job, percent: 5, stage: "Getting ready", file: b.path.split("/").pop() };
  renderApps();
  runTask(installTask);
}

async function installFile(path) {
  const name = path.split(/[\\/]/).pop();
  let r;
  try { r = await api("/api/apps/install", { method: "POST", body: path }); }
  catch { toast(NO_SERVICE, "bad"); return; }
  if (!r.ok) { toast(r.error || `Couldn't install ${name}.`, "bad"); return; }
  state.install = { running: true, job: r.job, percent: 2, stage: "Getting ready", file: name };
  if (state.view !== "apps") setView("apps");
  renderApps();
  runTask(installTask);
}

// Installs can also start from File Explorer, so the library always watches for them.
async function pollInstall() {
  let s;
  try { s = await api("/api/apps/install/status"); } catch { s = null; }
  if (s && s.job) {
    const wasRunning = state.install && state.install.running;
    if (s.running) { state.install = s; renderApps(); }
    else if (s.done && s.job !== state.lastJobSeen && (wasRunning || state.lastJobSeen)) {
      state.install = null;
      if (s.ok) {
        s.apps.forEach((a) => { state.justInstalled.add(a.id); });
        const names = s.apps.map((a) => a.name).join(", ");
        if (s.opens === false) {
          // Picked up by itself (an App Store download): it's in the library and Start menu now.
          toast(`${names} was added to your apps.`, "ok");
        } else {
          toast(`${names} is installed and opening.`, "ok");
          s.apps.forEach((a) => state.busy.add(a.id));
          setTimeout(() => s.apps.forEach((a) => { state.busy.delete(a.id); renderApps(); }), 8000);
        }
      } else toast(s.error || "Couldn't install the app.", "bad");
      await refreshApps();
    }
    if (s.done) state.lastJobSeen = s.job;
  } else if (s && !state.lastJobSeen) state.lastJobSeen = -1;
}

// Drop a Mac app anywhere on the window to install it. The page can't see file paths, so it
// hands the files to WSM's window, which posts the real path back.
host?.addEventListener("message", (e) => { if (e.data?.installPath) installFile(e.data.installPath); });
let dragDepth = 0;
const hasFiles = (e) => [...(e.dataTransfer?.types || [])].includes("Files");
document.addEventListener("dragenter", (e) => { if (!hasFiles(e)) return; e.preventDefault(); dragDepth++; document.body.classList.add("dropping"); });
document.addEventListener("dragover", (e) => e.preventDefault());
document.addEventListener("dragleave", () => { if (--dragDepth <= 0) { dragDepth = 0; document.body.classList.remove("dropping"); } });
document.addEventListener("drop", (e) => {
  e.preventDefault();
  dragDepth = 0;
  document.body.classList.remove("dropping");
  const files = e.dataTransfer?.files;
  if (files?.length && host?.postMessageWithAdditionalObjects) host.postMessageWithAdditionalObjects("install", files);
  else if (files?.length) toast("Drop files on the WSM window to install them.");
});

// ---------- context menu ----------
function showMenu(x, y, app) {
  const m = $("menu");
  state.menuFor = app;
  m.hidden = false;
  m.style.left = Math.min(x, innerWidth - m.offsetWidth - 8) + "px";
  m.style.top = Math.min(y, innerHeight - m.offsetHeight - 8) + "px";
  m.querySelector("button").focus();
}
function hideMenu() { $("menu").hidden = true; state.menuFor = null; }
$("menu").addEventListener("click", async (e) => {
  const act = e.target.closest("button")?.dataset.act, app = state.menuFor;
  hideMenu();
  if (!app) return;
  if (act === "open") openApp(app);
  if (act === "remove") {
    if (!await ask({ title: `Uninstall ${app.name}?`, body: "The app is removed from macOS, your Desktop and the Start menu.", confirm: "Uninstall", danger: true })) return;
    const tile = tileCache.get("lib:" + app.id);
    if (tile && !reduceMotion) {
      tile.animate([{ opacity: 1, transform: "scale(1)" }, { opacity: 0, transform: "scale(.6)" }],
                   { duration: 260, easing: "cubic-bezier(.2,.8,.2,1)", fill: "forwards" });
      await new Promise((r) => setTimeout(r, 240));
    }
    try { await api("/api/apps/remove", { method: "POST", body: app.id }); toast(`Uninstalled ${app.name}.`); }
    catch { toast(NO_SERVICE, "bad"); }
    tileCache.delete("lib:" + app.id);
    refreshApps();
  }
});
document.addEventListener("click", (e) => { if (!$("menu").contains(e.target)) hideMenu(); });
window.addEventListener("blur", hideMenu);
// Dialogs close when the backdrop is clicked.
for (const id of ["system-apps", "ask"]) $(id).addEventListener("click", (e) => { if (e.target === e.currentTarget) e.currentTarget.close(); });

$("add-app").onclick = addApp;

async function refreshApps() {
  try {
    const apps = await api("/api/apps");
    state.apps = Array.isArray(apps) ? apps : [];
  } catch { state.apps = []; }
  state.appsLoaded = true;
  renderApps();
}

// ---------- start ----------
every(refreshRuntime, 2500);
// Pick up App Store registrations even if an automatic job starts and finishes between polls.
every(refreshApps, 10000);
const installTask = every(pollInstall, () => (state.install && state.install.running ? 500 : 2000));

document.addEventListener("DOMContentLoaded", () => {
  // Deep links: WsmManager.exe --settings opens "#settings"; any view name works.
  setView(location.hash.slice(1) || "apps", { replace: false });
});
