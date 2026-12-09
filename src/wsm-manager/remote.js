"use strict";
// Remote access view: the `wsm remote` web server (remote desktop in a browser + MCP over HTTP).
// Uses the globals from app.js. Service contract:
//   GET  /api/remote/status          -> { running, pid, bind, port, url, lan_urls[], clients, autostart,
//                                         tls, https_url, https_lan_urls[] }  (the last three: newer services)
//   POST /api/remote/start           <- { bind: "127.0.0.1" | "0.0.0.0", port }   -> { ok, error? }
//   POST /api/remote/stop            -> { ok }
//   GET  /api/remote/token           -> { token }
//   POST /api/remote/token/rotate    -> { ok, token }
//   POST /api/remote/autostart       <- { enabled }                               -> { ok }
// A service without these endpoints answers 404; the view then says remote access is unavailable.

const DEFAULT_REMOTE_PORT = 17430;
// Taken by WSM itself: the service (17421) and the Windows-drives share (17422).
const RESERVED_PORTS = { 17421: "the WSM service", 17422: "the Windows drives share" };
const MASK = "••••••••••••";
const remote = {
  available: null,        // null: not checked yet, false: the service has no remote server
  status: null,
  token: null, tokenShown: false, tokenLoading: false,
  lan: false, port: DEFAULT_REMOTE_PORT, edited: false,   // what the next start will use
  busy: false,
};
const postJson = (path, body) => apiRaw(path, { method: "POST", headers: { "Content-Type": "application/json" }, body: body === undefined ? undefined : JSON.stringify(body) });

async function pollRemote() {
  const r = await apiRaw("/api/remote/status");
  if (r.ok && r.body && typeof r.body.running === "boolean") {
    remote.available = true;
    remote.status = r.body;
    if (!remote.edited) {
      remote.lan = r.body.bind === "0.0.0.0";
      remote.port = Number(r.body.port) || DEFAULT_REMOTE_PORT;
    }
    if (state.view === "remote" && remote.token == null) loadToken();
  } else if (r.status !== 0 || remote.available == null) {
    // 404 (older service) or an error answer: unavailable. No answer at all keeps what we knew.
    remote.available = false;
    remote.status = null;
    remote.unreachable = r.status === 0;
  }
  renderRemote();
}

async function loadToken() {
  if (remote.tokenLoading) return;
  remote.tokenLoading = true;
  const r = await apiRaw("/api/remote/token");
  remote.tokenLoading = false;
  if (r.ok && typeof r.body.token === "string") remote.token = r.body.token;
  renderRemote();
}

const localUrl = () => {
  const s = remote.status;
  return (s && s.url) || `http://127.0.0.1:${(s && s.port) || remote.port}/`;
};
const withSlash = (u) => (u.endsWith("/") ? u : u + "/");
const linkWithToken = (url, token) => (token ? `${withSlash(url)}#token=${token}` : withSlash(url));
const mcpCommand = (token) => `claude mcp add --transport http wsm ${withSlash(localUrl())}mcp --header "Authorization: Bearer ${token}"`;

// fallback: the same address over http:// (offered next to an https:// link).
function linkRow(tag, url, canOpen, fallback) {
  const li = document.createElement("li");
  const t = document.createElement("span"); t.className = "tag"; t.textContent = tag;
  const code = document.createElement("code");
  code.textContent = linkWithToken(url, remote.token ? (remote.tokenShown ? remote.token : MASK) : "");
  const copy = document.createElement("button"); copy.className = "btn small"; copy.textContent = "Copy link";
  copy.onclick = () => copyText(linkWithToken(url, remote.token), "Link copied");
  li.append(t, code, copy);
  if (fallback) {
    const plain = document.createElement("button"); plain.className = "btn small"; plain.textContent = "HTTP";
    plain.title = "Copy the http:// link (not encrypted; for devices without the certificate)";
    plain.onclick = () => copyText(linkWithToken(fallback, remote.token), "HTTP link copied");
    li.appendChild(plain);
  }
  if (canOpen) {
    const open = document.createElement("button"); open.className = "btn small"; open.textContent = "Open";
    open.onclick = () => openExternal(linkWithToken(url, remote.token));
    li.appendChild(open);
  }
  return li;
}

function renderRemote() {
  const s = remote.status;
  const meta = $("nav-remote-meta");
  setText(meta, s && s.running ? "On" : "");
  meta.dataset.tone = s && s.running && s.bind === "0.0.0.0" ? "warn" : "ok";
  if (state.view !== "remote") return;

  $("remote-loading").hidden = remote.available != null;
  $("remote-unavailable").hidden = remote.available !== false;
  $("remote-panel").hidden = remote.available !== true;
  const toggle = $("remote-toggle"), open = $("remote-open");
  toggle.hidden = remote.available !== true;
  open.hidden = !(s && s.running);
  if (remote.available === false) {
    setText($("remote-unavailable-text"), remote.unreachable ? NO_SERVICE
      : "This version of the WSM service doesn't include the remote server yet. Update WSM, then open this page again.");
    return;
  }
  if (!s) return;

  const lanLive = s.running && s.bind === "0.0.0.0";
  $("remote-hero").dataset.tone = s.running ? (lanLive ? "warn" : "ready") : "idle";
  setText($("remote-state"), s.running ? (lanLive ? "On for your network" : "On for this PC") : "Off");
  setText($("remote-state-sub"), s.running
    ? (lanLive ? "Devices on your network can connect with the token." : "Only browsers and agents on this PC can connect.")
    : "Nobody can connect until you start it.");
  const n = s.clients || 0;
  setText($("remote-clients"), s.running ? `${n} device${n === 1 ? "" : "s"}` : "—");
  setText($("remote-listen"), s.running ? `${s.bind}:${s.port}` : "—");

  toggle.disabled = remote.busy || (!s.running && !!RESERVED_PORTS[remote.port]);
  setText(toggle, remote.busy ? (s.running ? "Stopping…" : "Starting…") : s.running ? "Stop" : "Start");
  toggle.className = s.running ? "btn" : "btn primary";

  $("remote-lan").setAttribute("aria-checked", String(remote.lan));
  $("remote-lan-warning").hidden = !remote.lan;
  const port = $("remote-port");
  if (document.activeElement !== port) port.value = String(remote.port);
  $("remote-autostart").setAttribute("aria-checked", String(!!s.autostart));
  const taken = RESERVED_PORTS[remote.port];
  const differs = s.running && ((s.bind === "0.0.0.0") !== remote.lan || Number(s.port) !== remote.port);
  $("remote-apply-row").hidden = !differs;
  $("remote-apply").disabled = !!taken || remote.busy;
  const note = $("remote-port-note");
  note.style.color = taken ? "var(--bad)" : "";
  setText(note, taken ? `Port ${remote.port} is used by ${taken}. Choose another one.`
    : s.running ? "Changing it needs a restart of the remote server." : "Used the next time the server starts.");
  port.setAttribute("aria-invalid", String(!!taken));

  // links
  const links = [];
  if (s.running) {
    // This PC: http://127.0.0.1 is already a secure page for browsers (no certificate needed).
    links.push(linkRow("This PC", localUrl(), true));
    if (lanLive) {
      // Other devices: https:// first (encrypted, and the browser's low-latency decoder), the
      // same address over http:// as the fallback.
      const secure = s.tls && Array.isArray(s.https_lan_urls) ? s.https_lan_urls : [];
      (s.lan_urls || []).forEach((u, i) => links.push(secure[i] ? linkRow("Network", secure[i], false, u) : linkRow("Network", u, false)));
    }
  } else {
    const li = document.createElement("li"); li.className = "off"; li.textContent = "Start the server to get a link.";
    links.push(li);
  }
  const sig = JSON.stringify([s.running, lanLive, localUrl(), s.lan_urls, s.https_lan_urls, remote.token, remote.tokenShown]);
  if ($("remote-links").dataset.sig !== sig) { $("remote-links").dataset.sig = sig; $("remote-links").replaceChildren(...links); }
  setText($("remote-links-note"), lanLive && !(s.lan_urls || []).length
    ? "No network address was found. Check that this PC is connected to a network."
    : lanLive && s.tls ? "Open a link in a browser. The token in it signs you in. https:// needs the certificate below on the device."
    : "Open a link in a browser. The token in it signs you in.");
  $("remote-cert-row").hidden = !(s.running && s.tls);

  // token + MCP
  const tok = $("remote-token");
  const hasToken = !!remote.token;
  tok.type = remote.tokenShown ? "text" : "password";
  tok.value = hasToken ? remote.token : "";
  tok.placeholder = remote.tokenLoading ? "Loading…" : "Not available";
  setText($("remote-token-show"), remote.tokenShown ? "Hide" : "Show");
  for (const id of ["remote-token-show", "remote-token-copy", "remote-mcp-copy"]) $(id).disabled = !hasToken;
  setText($("remote-mcp"), mcpCommand(hasToken ? (remote.tokenShown ? remote.token : MASK) : "<token>"));
}

async function startRemote() {
  const port = remote.port;
  if (!Number.isInteger(port) || port < 1024 || port > 65535) { toast("Choose a port between 1024 and 65535.", "bad"); return false; }
  if (RESERVED_PORTS[port]) { toast(`Port ${port} is used by ${RESERVED_PORTS[port]}. Choose another one.`, "bad"); return false; }
  const r = await postJson("/api/remote/start", { bind: remote.lan ? "0.0.0.0" : "127.0.0.1", port });
  if (!r.ok || r.body.ok === false) {
    toast(r.body.error || (r.status === 0 ? NO_SERVICE : "The remote server couldn't start."), "bad");
    return false;
  }
  remote.edited = false;
  return true;
}
async function stopRemote() {
  const r = await postJson("/api/remote/stop");
  if (!r.ok || r.body.ok === false) { toast(r.body.error || "The remote server couldn't stop.", "bad"); return false; }
  return true;
}
async function remoteAction(fn) {
  if (remote.busy) return;
  remote.busy = true; renderRemote();
  try { await fn(); } finally { remote.busy = false; }
  await pollRemote();
}

$("remote-toggle").onclick = () => remoteAction(async () => {
  if (remote.status?.running) {
    const n = remote.status.clients || 0;
    if (n && !await ask({ title: "Stop remote access?", body: `${n} device${n === 1 ? " is" : "s are"} connected and will be disconnected.`, confirm: "Stop", danger: true })) return;
    if (await stopRemote()) toast("Remote access is off.");
  } else if (await startRemote()) toast(remote.lan ? "Remote access is on for your network." : "Remote access is on for this PC.", "ok");
});
$("remote-apply").onclick = () => remoteAction(async () => {
  if (RESERVED_PORTS[remote.port]) { toast(`Port ${remote.port} is used by ${RESERVED_PORTS[remote.port]}. Choose another one.`, "bad"); return; }
  if (await stopRemote() && await startRemote()) toast("The remote server restarted with the new settings.", "ok");
});
$("remote-lan").onclick = async () => {
  if (!remote.lan && !await ask({
    title: "Allow access from other devices?",
    body: "Anyone on your network who has the token can see and control the Mac. Use the https:// links: they are encrypted. http:// links are not, so others on the network could read the traffic. Only turn this on for a network you trust.",
    confirm: "Allow", danger: true })) return;
  remote.lan = !remote.lan; remote.edited = true;
  renderRemote();
};
$("remote-port").addEventListener("input", () => {
  const v = Number($("remote-port").value);
  if (Number.isInteger(v) && v > 0) { remote.port = v; remote.edited = true; renderRemote(); }
});
$("remote-port").addEventListener("blur", renderRemote);
$("remote-autostart").onclick = async () => {
  const el = $("remote-autostart"), on = el.getAttribute("aria-checked") !== "true";
  el.disabled = true;
  const r = await postJson("/api/remote/autostart", { enabled: on });
  el.disabled = false;
  if (!r.ok || r.body.ok === false) toast(r.body.error || "Couldn't change the setting.", "bad");
  pollRemote();
};
$("remote-open").onclick = () => openExternal(linkWithToken(localUrl(), remote.token));
// The CA certificate is public (no token). For another device: a network address it can reach.
const certUrl = (anyDevice) => {
  const s = remote.status || {};
  const base = anyDevice && s.bind === "0.0.0.0" && (s.lan_urls || []).length ? s.lan_urls[0] : localUrl();
  return `${withSlash(base)}wsm-ca.crt`;
};
$("remote-cert").onclick = () => openExternal(certUrl(false));
$("remote-cert-copy").onclick = () => copyText(certUrl(true), "Certificate link copied");
$("remote-token-show").onclick = () => { remote.tokenShown = !remote.tokenShown; renderRemote(); };
$("remote-token-copy").onclick = () => remote.token && copyText(remote.token, "Token copied");
$("remote-mcp-copy").onclick = () => remote.token && copyText(mcpCommand(remote.token), "Command copied");
$("remote-token-rotate").onclick = async () => {
  if (!await ask({ title: "Rotate the access token?", body: "Every device and agent using the current token is signed out. Links and MCP commands you copied before stop working.", confirm: "Rotate token", danger: true })) return;
  const r = await postJson("/api/remote/token/rotate");
  if (r.ok && r.body.ok !== false && typeof r.body.token === "string") { remote.token = r.body.token; toast("The token was replaced.", "ok"); }
  else toast(r.body.error || "Couldn't rotate the token.", "bad");
  renderRemote();
};
$("remote-retry").onclick = () => { remote.available = null; renderRemote(); pollRemote(); };

// On this view: every 3 s (15 s while unavailable). Elsewhere: a slow check that keeps the
// sidebar's "On" hint honest, and nothing at all once the service said it has no remote server.
every(pollRemote,
  () => (state.view === "remote" ? (remote.available === false ? 15000 : 3000) : 30000),
  () => state.view === "remote" || remote.available !== false);
views.remote = {
  show: renderRemote,
  hide() { remote.tokenShown = false; },
};
