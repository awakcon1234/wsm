"use strict";
// Monitor view: live state of the macOS runtime. Uses the globals from app.js.
// Sources: /api/vm/status + /api/windows (shared 2.5 s poll in app.js), and, only while this
// view is open, /api/vm/metrics + /api/stream/status + /api/stream/latency every 2 s and
// /api/vm/log every 5 s. Everything stops while the window is hidden.

const HISTORY_MS = 2 * 60 * 1000;      // what the small charts show
const GAP_MS = 9000;                   // a longer pause between samples breaks the line

// ---------- sparkline: one series over the last two minutes ----------
class Spark {
  // max: fixed top of the scale, or null to fit the data (never below floor). fmt: value -> text.
  constructor(el, { max = null, floor = 1, fmt }) {
    this.el = el; this.max = max; this.floor = floor; this.fmt = fmt;
    this.points = []; this.top = max ?? floor; this.note = "";
    const NS = "http://www.w3.org/2000/svg";
    const svg = document.createElementNS(NS, "svg");
    svg.setAttribute("viewBox", "0 0 100 100");
    svg.setAttribute("preserveAspectRatio", "none");
    svg.setAttribute("aria-hidden", "true");
    for (const y of [0.5, 50, 99.5]) {
      const g = document.createElementNS(NS, "line");
      g.setAttribute("class", "grid"); g.setAttribute("x1", 0); g.setAttribute("x2", 100); g.setAttribute("y1", y); g.setAttribute("y2", y);
      svg.appendChild(g);
    }
    this.area = document.createElementNS(NS, "path"); this.area.setAttribute("class", "area");
    this.line = document.createElementNS(NS, "path"); this.line.setAttribute("class", "line");
    svg.append(this.area, this.line);
    const div = (cls) => { const d = document.createElement("div"); d.className = cls; d.hidden = true; return d; };
    this.ymax = div("ymax"); this.end = div("end"); this.cursor = div("cursor"); this.tip = div("tip"); this.none = div("none");
    el.append(svg, this.ymax, this.end, this.cursor, this.tip, this.none);
    el.addEventListener("pointermove", (e) => this.hover(e));
    el.addEventListener("pointerleave", () => { this.cursor.hidden = this.tip.hidden = true; });
  }
  x(t, now) { return (1 - (now - t) / HISTORY_MS) * 100; }
  y(v) { return 100 - Math.max(0, Math.min(1, v / this.top)) * 100; }
  // points: [{ t, v }] oldest first. note: shown instead of the chart when there is nothing to draw.
  set(points, note = "") {
    const now = Date.now();
    this.points = points.filter((p) => now - p.t <= HISTORY_MS && p.v != null);
    this.note = note; this.now = now;
    const pts = this.points;
    this.none.hidden = pts.length > 0;
    if (!pts.length) {
      setText(this.none, note || "Waiting for data…");
      this.area.setAttribute("d", ""); this.line.setAttribute("d", "");
      this.ymax.hidden = this.end.hidden = this.cursor.hidden = this.tip.hidden = true;
      this.el.setAttribute("aria-label", `${this.el.dataset.label}: no data`);
      return;
    }
    if (this.max == null) {
      const peak = Math.max(...pts.map((p) => p.v), this.floor);
      const step = Math.pow(10, Math.floor(Math.log10(peak)));              // 1-2-5 ceiling
      this.top = [1, 2, 5, 10].map((m) => m * step).find((m) => m >= peak);
    }
    let line = "", area = "", start = null, prev = null;
    const close = () => { if (start) area += `L${this.x(prev.t, now).toFixed(2)} 100L${this.x(start.t, now).toFixed(2)} 100Z`; };
    for (const p of pts) {
      const X = this.x(p.t, now).toFixed(2), Y = this.y(p.v).toFixed(2);
      if (!prev || p.t - prev.t > GAP_MS) { close(); line += `M${X} ${Y}`; area += `M${X} ${Y}`; start = p; }
      else { line += `L${X} ${Y}`; area += `L${X} ${Y}`; }
      prev = p;
    }
    close();
    this.line.setAttribute("d", line); this.area.setAttribute("d", area);
    setText(this.ymax, this.fmt(this.top)); this.ymax.hidden = false;
    const last = pts[pts.length - 1], fresh = now - last.t < GAP_MS;
    this.end.hidden = !fresh;
    if (fresh) { this.end.style.left = this.x(last.t, now) + "%"; this.end.style.top = this.y(last.v) + "%"; }
    this.el.setAttribute("role", "img");
    this.el.setAttribute("aria-label", `${this.el.dataset.label} over the last 2 minutes, now ${this.fmt(last.v)}`);
  }
  hover(e) {
    if (!this.points.length) return;
    const r = this.el.getBoundingClientRect();
    const t = this.now - (1 - (e.clientX - r.left) / r.width) * HISTORY_MS;
    let best = null;
    for (const p of this.points) if (!best || Math.abs(p.t - t) < Math.abs(best.t - t)) best = p;
    if (!best || Math.abs(best.t - t) > GAP_MS * 2) { this.cursor.hidden = this.tip.hidden = true; return; }
    const X = this.x(best.t, this.now);
    this.cursor.hidden = this.tip.hidden = false;
    this.cursor.style.left = X + "%";
    this.cursor.style.setProperty("--y", this.y(best.v) + "%");
    this.tip.style.left = Math.max(12, Math.min(88, X)) + "%";
    const ago = Math.round((Date.now() - best.t) / 1000);
    this.tip.replaceChildren();
    const b = document.createElement("b"); b.textContent = this.fmt(best.v);
    const s = document.createElement("span"); s.textContent = ago < 3 ? "now" : `${fmtDuration(ago)} ago`;
    this.tip.append(b, s);
  }
}

const pct = (v) => `${Math.round(v)}%`;
const charts = {
  cpu: new Spark($("cpu-chart"), { max: 100, fmt: pct }),
  mem: new Spark($("mem-chart"), { max: 100, fmt: pct }),
  stream: new Spark($("stream-chart"), { max: null, floor: 100, fmt: (v) => `${Math.round(v)} ms` }),
};
const hist = { cpu: [], memGuest: [], memHost: [], latency: [] };
function record(series, v) {
  const now = Date.now();
  series.push({ t: now, v });
  while (series.length && now - series[0].t > HISTORY_MS + 10000) series.shift();
}

const mon = {
  metrics: null,          // last /api/vm/metrics body
  metricsMissing: false,  // the service has no such endpoint (older wsmd)
  metricsRetryAt: 0,
  stream: null, latency: null, share: null,
  fps: null, lastFrames: null, lastFramesAt: 0,
  winFps: new Map(),      // window id -> { frames, t, fps }
  logText: null,
};

// ---------- polling ----------
async function pollMetrics() {
  const wantMetrics = !mon.metricsMissing || Date.now() >= mon.metricsRetryAt;
  const [m, s, l] = await Promise.all([
    wantMetrics ? apiRaw("/api/vm/metrics") : Promise.resolve(null),
    apiRaw("/api/stream/status"),
    apiRaw("/api/stream/latency"),
  ]);
  if (m) {
    if (m.status === 404) { mon.metricsMissing = true; mon.metricsRetryAt = Date.now() + 60000; mon.metrics = null; }
    else if (m.ok && m.body && m.body.ok) { mon.metricsMissing = false; mon.metrics = m.body; }
    else mon.metrics = null;
  }
  mon.stream = s.ok ? s.body : null;
  mon.latency = l.ok ? l.body : null;

  const now = Date.now();
  const st = mon.stream;
  if (st && typeof st.frames === "number") {
    if (mon.lastFrames != null && st.frames >= mon.lastFrames && now - mon.lastFramesAt < GAP_MS)
      mon.fps = (st.frames - mon.lastFrames) / ((now - mon.lastFramesAt) / 1000);
    else mon.fps = null;
    mon.lastFrames = st.frames; mon.lastFramesAt = now;
  } else { mon.fps = null; mon.lastFrames = null; }

  const host = mon.metrics?.host, guest = mon.metrics?.guest;
  if (host && host.pid && host.cpu_percent != null) record(hist.cpu, host.cpu_percent);
  if (guest && guest.available && guest.mem_total_mb && guest.age_ms < 20000) record(hist.memGuest, guest.mem_used_mb / guest.mem_total_mb * 100);
  const ws = host?.pid ? host.working_set_mb : state.vm?.pid ? state.vm.working_set_mb : 0;
  const ram = host?.ram_mb || state.vm?.ram_mb;
  if (ws && ram) record(hist.memHost, Math.min(100, ws / ram * 100));
  if (st && st.watching && mon.latency && typeof mon.latency.input_to_frame_ms === "number") record(hist.latency, mon.latency.input_to_frame_ms);
  renderMonitor();
}

async function pollLog() {
  const r = await apiRaw("/api/vm/log");
  const pre = $("log-pre");
  let text;
  if (r.status === 0) text = "The WSM service isn't responding.";
  else if (!r.ok) text = "The log isn't available.";
  else text = (r.body.log || "").replace(/\r\n/g, "\n").trimEnd() || "The log is empty. Lines appear here when the runtime writes any.";
  if (text === mon.logText) return;
  mon.logText = text;
  const atBottom = pre.scrollHeight - pre.scrollTop - pre.clientHeight < 24;
  pre.textContent = text;
  if ($("log-follow").checked || atBottom) pre.scrollTop = pre.scrollHeight;
}

async function pollShare() {
  const r = await apiRaw("/api/share");
  mon.share = r.ok ? r.body : null;
}

// ---------- rendering ----------
function check(tone, what, value, detail) {
  const li = document.createElement("li"); li.dataset.tone = tone;
  const dot = document.createElement("span"); dot.className = "dot";
  const w = document.createElement("span"); w.className = "what"; w.textContent = what;
  if (detail) { const sm = document.createElement("small"); sm.textContent = detail; w.appendChild(sm); }
  const v = document.createElement("span"); v.className = "val"; v.textContent = value;
  li.title = { ok: "OK", warn: "Needs attention", bad: "Problem", off: "Off", idle: "" }[tone] || "";
  li.append(dot, w, v);
  return li;
}
// Rebuilds a list only when its content changed (keeps hover and scroll steady).
function setChecks(ul, items) {
  const sig = JSON.stringify(items);
  if (ul.dataset.sig === sig) return;
  ul.dataset.sig = sig;
  ul.replaceChildren(...items.map((i) => check(...i)));
}

function renderMonitor() {
  if (state.view !== "monitor") return;
  const info = runtimeInfo();
  const vm = state.vm, m = mon.metrics, host = m?.host || null, guest = m?.guest?.available ? m.guest : null;
  const rt = state.runtime;
  const pid = host?.pid || vm?.pid || 0;
  const installed = !["not_installed", "offline", "unknown"].includes(rt);
  const paused = rt === "paused";

  // header + hero
  $("mon-hero").dataset.tone = info.tone;
  setText($("mon-state-text"), info.label);
  setText($("mon-state-sub"), info.sub);
  const toggle = $("mon-toggle"), stop = $("mon-stop");
  toggle.hidden = !installed || rt === "stopping";
  stop.hidden = !installed || ["stopped", "stopping", "crashed"].includes(rt);
  setText(toggle, rt === "crashed" ? "Restart" : isAwake() ? "Sleep" : "Wake");
  setText($("mon-updated"), rt === "offline" ? "The WSM service isn't responding." : pid ? "Live. Figures update every 2 seconds while this window is open." : "The runtime is off. Figures appear when macOS starts.");

  const vcpus = host?.vcpus || vm?.vcpus, ram = host?.ram_mb || vm?.ram_mb;
  const up = $("mon-uptime");
  setText(up, pid && host?.uptime_s ? fmtDuration(host.uptime_s) : "—");
  up.title = guest?.uptime_s ? `macOS itself has been up for ${fmtDuration(guest.uptime_s)}` : "";
  setText($("mon-vcpus"), vcpus ? `${vcpus} cores` : "—");
  setText($("mon-ram"), ram ? fmtGB(ram, ram % 1024 ? 1 : 0) : "—");
  setText($("mon-windows"), vm ? String(state.wins.length) : "—");
  setText($("mon-pid"), pid ? `PID ${pid}` : "Not running");

  const note = $("mon-note");
  note.hidden = !(mon.metricsMissing && rt !== "offline");
  if (!note.hidden) setText($("mon-note-text"), "This version of the WSM service doesn't report detailed figures yet (processor load, memory and disk inside macOS). They appear after WSM is updated.");
  const offText = rt === "offline" ? "No answer from the WSM service" : mon.metricsMissing ? "Needs a newer WSM service" : paused ? "macOS is sleeping" : !pid ? "The runtime is off" : "";

  // CPU: the runtime's processor time on this PC, as a share of the cores it was given.
  if (host && pid && host.cpu_percent != null) {
    setText($("cpu-value"), pct(host.cpu_percent));
    setText($("cpu-unit"), `of ${host.vcpus} cores`);
    setText($("cpu-tag"), `${pct(host.cpu_host_percent)} of this PC`);
    setText($("cpu-sub"), guest
      ? `In macOS: ${pct(guest.cpu_percent)} busy · load ${guest.load1.toFixed(2)}, ${guest.load5.toFixed(2)}, ${guest.load15.toFixed(2)} (1, 5, 15 min)`
      : paused ? "macOS is sleeping and uses no processor time." : "Figures from inside macOS appear once it's connected.");
  } else {
    setText($("cpu-value"), "—"); setText($("cpu-unit"), ""); setText($("cpu-tag"), "");
    setText($("cpu-sub"), host && pid ? "Measuring…" : " ");   // the chart area says why
  }
  charts.cpu.set(hist.cpu, offText || "Measuring…");

  // Memory: inside macOS when it answers, else what the runtime holds on this PC.
  const ws = host?.pid ? host.working_set_mb : vm?.pid ? vm.working_set_mb : 0;
  const pressure = $("mem-pressure"), bar = $("mem-bar"), legend = $("mem-legend");
  if (guest && guest.mem_total_mb) {
    setText($("mem-value"), fmtGB(guest.mem_used_mb, 1).replace(" GB", ""));
    setText($("mem-unit"), `GB used of ${fmtGB(guest.mem_total_mb, 0)} in macOS`);
    const p = guest.mem_pressure;
    pressure.hidden = p === "unknown";
    pressure.dataset.tone = p === "critical" ? "bad" : p === "warn" ? "warn" : "ok";
    setText(pressure, p === "critical" ? "Critical pressure" : p === "warn" ? "High pressure" : "Normal pressure");
    const free = Math.max(0, guest.mem_total_mb - guest.mem_app_mb - guest.mem_wired_mb - guest.mem_compressed_mb - guest.mem_cached_mb);
    const parts = [["Apps", guest.mem_app_mb, "var(--s1)"], ["System (wired)", guest.mem_wired_mb, "var(--s2)"], ["Compressed", guest.mem_compressed_mb, "var(--s3)"], ["Cached files", guest.mem_cached_mb, "var(--s4)"], ["Free", free, ""]];
    bar.hidden = legend.hidden = false;
    if (bar.children.length !== parts.length) {
      bar.replaceChildren(...parts.map(() => document.createElement("i")));
      legend.replaceChildren(...parts.map(() => { const li = document.createElement("li"); li.append(document.createElement("i"), document.createElement("span")); return li; }));
    }
    parts.forEach(([name, mb, color], i) => {
      const seg = bar.children[i], li = legend.children[i];
      seg.style.flexGrow = String(Math.max(0, mb)); seg.style.background = color || "transparent";
      seg.style.display = mb > 0 ? "" : "none";
      seg.title = `${name}: ${fmtGB(mb, 1)}`;
      li.firstChild.style.background = color || "var(--sunken)";
      li.firstChild.style.boxShadow = color ? "" : "inset 0 0 0 1px var(--line-strong)";
      setText(li.lastChild, `${name} ${fmtGB(mb, 1)}`);
    });
    const swap = guest.swap_used_mb ? ` · swap ${fmtGB(guest.swap_used_mb, 1)}` : "";
    setText($("mem-sub"), (ws ? `On this PC the runtime holds ${fmtGB(ws, 1)}` : "") + swap);
    charts.mem.set(hist.memGuest);
  } else {
    pressure.hidden = bar.hidden = legend.hidden = true;
    if (ws && ram) {
      setText($("mem-value"), fmtGB(ws, 1).replace(" GB", ""));
      setText($("mem-unit"), `GB held on this PC, of up to ${fmtGB(ram, 0)}`);
      setText($("mem-sub"), mon.metricsMissing ? "Memory use inside macOS needs a newer WSM service."
        : paused ? "macOS is sleeping. Its memory stays reserved until it shuts down." : "Figures from inside macOS appear once it's connected.");
    } else {
      setText($("mem-value"), "—"); setText($("mem-unit"), "");
      setText($("mem-sub"), ram ? `Up to ${fmtGB(ram, 0)} while macOS runs. Nothing is in use now.` : " ");
    }
    charts.mem.set(ws ? hist.memHost : [], rt === "offline" ? offText : !pid ? "The runtime is off" : "Measuring…");
  }

  // Disk
  const meter = $("disk-meter");
  if (guest && guest.disk_total_mb) {
    const usedPct = guest.disk_used_mb / guest.disk_total_mb * 100;
    setText($("disk-value"), fmtGB(guest.disk_used_mb).replace(" GB", ""));
    setText($("disk-unit"), `GB used of ${fmtGB(guest.disk_total_mb, 0)} in macOS`);
    setText($("disk-tag"), `${fmtGB(guest.disk_free_mb)} free`);
    meter.firstElementChild.style.width = usedPct.toFixed(1) + "%";
    meter.dataset.tone = usedPct > 95 ? "bad" : usedPct > 85 ? "warn" : "";
    meter.setAttribute("aria-label", `${pct(usedPct)} of the macOS disk is used`);
  } else {
    setText($("disk-value"), "—"); setText($("disk-tag"), "");
    setText($("disk-unit"), offText ? offText.charAt(0).toLowerCase() + offText.slice(1) : "");
    meter.firstElementChild.style.width = "0"; meter.dataset.tone = "";
  }
  setText($("disk-host"), host?.disk_image_mb ? fmtGB(host.disk_image_mb) + (host.disk_drive ? ` on ${host.disk_drive}` : "") : "—");
  setText($("disk-host-free"), host?.disk_host_free_mb ? fmtGB(host.disk_host_free_mb) : "—");
  setText($("disk-read"), host?.pid ? fmtRate(host.io_read_bps) : "—");
  setText($("disk-write"), host?.pid ? fmtRate(host.io_write_bps) : "—");

  // Display stream
  const st = mon.stream, watching = !!(st && st.watching);
  if (watching && mon.latency) {
    setText($("stream-value"), String(Math.round(mon.latency.input_to_frame_ms)));
    setText($("stream-unit"), "ms from input to picture");
  } else { setText($("stream-value"), "—"); setText($("stream-unit"), watching ? "" : "not connected"); }
  setText($("stream-tag"), st ? (st.transport === "vnc" ? "Live stream" : "Screen capture") : "");
  setText($("stream-fps"), watching && mon.fps != null ? mon.fps.toFixed(mon.fps < 10 ? 1 : 0) : "—");
  setText($("stream-frames"), st ? st.frames.toLocaleString() : "—");
  charts.stream.set(hist.latency, watching ? "Measuring…" : rt === "offline" ? offText : "Not connected to macOS");

  // Connections
  const conn = [];
  conn.push(pid ? ["ok", "Runtime process", `PID ${pid}`, "The virtual machine on this PC"] : ["off", "Runtime process", "Not running", "The virtual machine on this PC"]);
  const qmp = host ? host.qmp_reachable : vm?.qmp_reachable;
  conn.push([!pid ? "off" : qmp ? "ok" : "bad", "Control channel", !pid ? "Off" : qmp ? "Answering" : "Not answering", "How WSM starts, pauses and stops macOS"]);
  const agent = !!vm?.guest_connected;
  conn.push([agent ? "ok" : paused || !pid ? "off" : "warn", "macOS helper", agent ? "Connected" : paused ? "Paused" : !pid ? "Off" : "Waiting for macOS", "Lists windows and opens apps"]);
  if (st) conn.push(st.setup_active
    ? [st.setup_needs_attention ? "bad" : "warn", "Desktop", st.setup_needs_attention ? "Setup needs attention" : "Finishing setup", "macOS is signed in and ready for apps"]
    : [rt === "ready" ? "ok" : rt === "waiting_for_guest" ? "warn" : "off", "Desktop", rt === "ready" ? "Ready" : rt === "waiting_for_guest" ? "Starting" : "Off", "macOS is signed in and ready for apps"]);
  if (vm && vm.ssh_port) {
    const n = vm.ssh_sessions || 0;
    conn.push([agent ? "ok" : "off", "SSH", `${n ? `${n} session${n > 1 ? "s" : ""} open` : "No sessions"} · port ${vm.ssh_port}`, "Terminal access on 127.0.0.1"]);
  }
  if (mon.share) conn.push([mon.share.enabled ? "ok" : "off", "Windows drives", mon.share.enabled ? `Shared at ${mon.share.mac_path || "~/Windows"}` : "Off", "Your PC's files in Finder"]);
  if (typeof remote !== "undefined" && remote.status) {
    const r = remote.status;
    conn.push([r.running ? (r.bind === "0.0.0.0" ? "warn" : "ok") : "off", "Remote access",
      r.running ? `${r.bind === "0.0.0.0" ? "On for your network" : "On for this PC"} · ${r.clients || 0} connected` : "Off", "Browser desktop and MCP"]);
  }
  if (vm && vm.last_error) conn.push(["bad", "Last error", vm.last_error]);
  setChecks($("conn-list"), conn);

  // Graphics and sound
  const gfx = [];
  if (vm) {
    gfx.push([vm.reims_vgpu ? "ok" : "off", "Graphics acceleration", vm.reims_vgpu ? "On (reims-vgpu)" : "Off, drawn in software", "Mac apps draw with this PC's graphics card"]);
    gfx.push([vm.compositor_gpu ? "ok" : "warn", "Graphics card", vm.compositor_gpu || "Unknown", "Shows Mac windows on the Windows desktop"]);
    if (st) gfx.push([watching ? "ok" : "off", "Picture", st.transport === "vnc" ? "Live stream (VNC)" : "Screen capture", watching ? "How window contents reach Windows" : "Not connected"]);
    gfx.push(["idle", "Display mode", vm.headless ? "App windows only" : "With a console window"]);
    gfx.push([vm.audio_device ? "ok" : "warn", "Sound", vm.audio_device || "No output device", "Where Mac apps play audio"]);
  }
  setChecks($("gfx-list"), gfx.length ? gfx : [["idle", "Waiting for the WSM service", ""]]);

  // Open windows
  const now = Date.now();
  const rows = state.wins.map((w) => {
    const prev = mon.winFps.get(w.id);
    let fps = prev?.fps ?? null;
    if (prev && now - prev.t >= 1000) {
      fps = w.frames >= prev.frames ? (w.frames - prev.frames) / ((now - prev.t) / 1000) : null;
      mon.winFps.set(w.id, { frames: w.frames, t: now, fps });
    } else if (!prev) mon.winFps.set(w.id, { frames: w.frames, t: now, fps: null });
    return [w.title || "(untitled)", `${w.width} × ${w.height}`, fps == null ? "—" : fps.toFixed(fps < 10 ? 1 : 0), Number(w.frames).toLocaleString(), String(w.id)];
  });
  for (const id of [...mon.winFps.keys()]) if (!state.wins.some((w) => w.id === id)) mon.winFps.delete(id);
  $("win-table").hidden = !rows.length;
  $("win-empty").hidden = rows.length > 0;
  setText($("win-empty"), rt === "ready" ? "No Mac app windows are open." : "Windows appear here while Mac apps are open.");
  setText($("win-count"), rows.length ? `${rows.length} open` : "");
  const body = $("win-list");
  while (body.children.length > rows.length) body.lastChild.remove();
  rows.forEach((cells, i) => {
    let tr = body.children[i];
    if (!tr) {
      tr = document.createElement("tr");
      cells.forEach((_, c) => { const td = document.createElement("td"); if (c) td.className = "num"; tr.appendChild(td); });
      body.appendChild(tr);
    }
    cells.forEach((text, c) => setText(tr.children[c], text));
    tr.children[0].title = cells[0];
  });
}

$("mon-toggle").onclick = toggleRuntime;
$("mon-stop").onclick = shutDownRuntime;
$("log-refresh").onclick = () => { mon.logText = null; pollLog(); };
$("log-copy").onclick = () => copyText(mon.logText || "", "Log copied");
$("log-follow").onchange = () => { if ($("log-follow").checked) $("log-pre").scrollTop = $("log-pre").scrollHeight; };

const onMonitor = () => state.view === "monitor";
every(pollMetrics, 2000, onMonitor);
every(pollLog, 5000, onMonitor);
every(pollShare, 20000, onMonitor);
onRuntime(renderMonitor);
views.monitor = { show: renderMonitor };
