"use strict";
// The Jobs view: background jobs that AI agents start with the MCP `job` tool (also xcode/simulator/
// logs with background=true), each with its details and its output streamed while it is written.
// Shared by the manager (Jobs view, served as /ui/jobs.js) and wsm remote (the panel's Jobs tab).
//
//   WsmJobs.mount(element, { request, compact, buttonClass, dangerClass, confirm, toast, onSummary })
//     confirm({ title, body, action, danger }) -> Promise<boolean>;  onSummary({ running, total, live })
//     request(method, path, body?) -> Promise<{ status, ok, body }>  (never throws; status 0 = no answer)
//   -> { show(), hide() }
//
// Service (wsmd; wsm remote forwards it):
//   GET  /api/mcp/jobs                         -> { ok, live, loaded, runtime, mac_now, running, jobs: [
//            { id, name, state: running|exited|lost, exit_code?, started, ended?, output_size,
//              command, cwd, shell, sudo } ], error? }
//   GET  /api/mcp/jobs/output?id=&offset=&max= -> { ok, state, exit_code?, output_size, offset, next_offset, output }
//        offset -1: the last `max` bytes. 503 { asleep: true } while macOS isn't running.
//   POST /api/mcp/jobs/stop    { id, signal?, force? } -> { ok, result: stopped|already }
//   POST /api/mcp/jobs/remove  { id | "finished" }      -> { ok, removed }
(() => {
  if (window.WsmJobs) return;

  const TAIL = 256 * 1024;            // output shown when a job is opened
  const CHUNK = 512 * 1024;           // the most the service returns at once
  const KEEP_CHARS = 3000000;         // older output leaves the view (Download has it all)
  const DOWNLOAD_MAX = 64 * 1024 * 1024;

  const ICONS = {
    stop: '<rect x="6.5" y="6.5" width="11" height="11" rx="1.5"/>',
    trash: '<path d="M4.5 7h15M9.5 7V5a1 1 0 0 1 1-1h3a1 1 0 0 1 1 1v2M6.5 7l.8 11a2 2 0 0 0 2 1.9h5.4a2 2 0 0 0 2-1.9L17.5 7"/>',
    copy: '<rect x="8.5" y="8.5" width="11" height="11" rx="2"/><path d="M15.5 8.5v-2a2 2 0 0 0-2-2h-7a2 2 0 0 0-2 2v7a2 2 0 0 0 2 2h2"/>',
    download: '<path d="M12 4v11M7.5 11l4.5 4.5 4.5-4.5M5 19.5h14"/>',
    refresh: '<path d="M19.5 12a7.5 7.5 0 1 1-2.2-5.3M19.5 4.5v4h-4"/>',
    back: '<path d="M14.5 5.5L8 12l6.5 6.5"/>',
    jobs: '<rect x="3.5" y="4.5" width="17" height="15" rx="2.5"/><path d="M7 9l3 3-3 3M12.5 15H17"/>',
  };
  const icon = (n) => `<svg class="wj-i" viewBox="0 0 24 24" aria-hidden="true">${ICONS[n]}</svg>`;
  const esc = (s) => String(s ?? "").replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));

  const fmtBytes = (n) => {
    n = Number(n) || 0;
    const u = ["B", "KB", "MB", "GB"];
    let i = 0;
    while (n >= 1024 && i < u.length - 1) { n /= 1024; i++; }
    return `${n < 10 && i ? n.toFixed(1) : Math.round(n)} ${u[i]}`;
  };
  const fmtDuration = (s) => {
    s = Math.max(0, Math.floor(s));
    if (s < 60) return `${s}s`;
    const m = Math.floor(s / 60), h = Math.floor(m / 60), d = Math.floor(h / 24);
    if (h < 1) return `${m}m ${String(s % 60).padStart(2, "0")}s`;
    if (d < 1) return `${h}h ${String(m % 60).padStart(2, "0")}m`;
    return `${d}d ${h % 24}h`;
  };
  const fmtAgo = (s) => {
    if (s < 45) return "just now";
    if (s < 3600) return `${Math.round(s / 60)} min ago`;
    if (s < 86400) return `${Math.round(s / 3600)} h ago`;
    return `${Math.round(s / 86400)} d ago`;
  };
  const fmtTime = (unix) => (unix ? new Date(unix * 1000).toLocaleString([], { dateStyle: "medium", timeStyle: "medium" }) : "—");
  const firstLine = (s) => {
    const line = String(s || "").split("\n").map((l) => l.trim()).find(Boolean) || "";
    return line.length > 200 ? line.slice(0, 199) + "…" : line;
  };

  const SIGNALS = { 1: "SIGHUP", 2: "SIGINT", 3: "SIGQUIT", 6: "SIGABRT", 9: "SIGKILL", 15: "SIGTERM" };
  // tone: run | ok | bad | stop | warn
  function outcome(j) {
    if (j.state === "running") return { tone: "run", label: "Running" };
    if (j.state === "lost") return { tone: "warn", label: "Lost", hint: "Its process ended without an exit code (macOS restarted?)." };
    const c = j.exit_code;
    if (c === 0) return { tone: "ok", label: "Succeeded" };
    if (c > 128 && SIGNALS[c - 128]) return { tone: "stop", label: `Stopped (${SIGNALS[c - 128]})` };
    return { tone: "bad", label: c === undefined ? "Finished" : `Failed (exit code ${c})` };
  }

  // ------------------------------------------------------------------ terminal output
  // Colors and styles (SGR) become spans; other escape sequences and control characters are
  // dropped. A carriage return rewrites its line, so progress bars show their latest state.
  const FG = { 30: "k", 31: "r", 32: "g", 33: "y", 34: "b", 35: "m", 36: "c", 37: "w",
               90: "K", 91: "R", 92: "G", 93: "Y", 94: "B", 95: "M", 96: "C", 97: "W" };
  const newSgr = () => ({ fg: null, b: false, d: false, i: false, u: false });
  function applySgr(st, params) {
    const ps = params === "" ? [0] : params.split(/[;:]/).map((n) => parseInt(n, 10) || 0);
    for (let k = 0; k < ps.length; k++) {
      const p = ps[k];
      if (p === 0) Object.assign(st, newSgr());
      else if (p === 1) st.b = true;
      else if (p === 2) st.d = true;
      else if (p === 3) st.i = true;
      else if (p === 4) st.u = true;
      else if (p === 22) st.b = st.d = false;
      else if (p === 23) st.i = false;
      else if (p === 24) st.u = false;
      else if (FG[p]) st.fg = FG[p];
      else if (p === 39) st.fg = null;
      else if (p === 38 || p === 48 || p === 58) k += ps[k + 1] === 5 ? 2 : ps[k + 1] === 2 ? 4 : 0;
    }
  }
  const sgrClass = (st) => [st.fg && "wj-" + st.fg, st.b && "wj-bold", st.d && "wj-dim", st.i && "wj-it", st.u && "wj-ul"].filter(Boolean).join(" ");
  const CONTROLS = /[\x00-\x08\x0b-\x1f\x7f]/g;

  // Appends `text` to `into` (null: only follow the style changes).
  function render(into, text, st) {
    let i = 0;
    const put = (s) => {
      if (!into || !s) return;
      s = s.replace(CONTROLS, "");
      if (!s) return;
      const c = sgrClass(st);
      if (c) { const span = document.createElement("span"); span.className = c; span.textContent = s; into.appendChild(span); }
      else into.appendChild(document.createTextNode(s));
    };
    while (i < text.length) {
      const e = text.indexOf("\x1b", i);
      if (e < 0) { put(text.slice(i)); break; }
      put(text.slice(i, e));
      const n = text[e + 1];
      if (n === "[") {                                       // CSI ... final byte
        let j = e + 2;
        while (j < text.length && !(text.charCodeAt(j) >= 0x40 && text.charCodeAt(j) <= 0x7e)) j++;
        if (j >= text.length) break;                         // cut off: the rest comes later
        if (text[j] === "m") applySgr(st, text.slice(e + 2, j));
        i = j + 1;
      } else if (n === "]") {                                // OSC ... BEL or ESC \
        let j = e + 2;
        while (j < text.length && text.charCodeAt(j) !== 7 && !(text[j] === "\x1b" && text[j + 1] === "\\")) j++;
        if (j >= text.length) break;
        i = text.charCodeAt(j) === 7 ? j + 1 : j + 2;
      } else {
        i = e + (n === undefined ? 1 : 2);
      }
    }
  }
  // "a\rb\r" -> rewritten part "a", shown "b"
  function splitCR(line) {
    let end = line.length;
    while (end && line[end - 1] === "\r") end--;
    line = line.slice(0, end);
    const cr = line.lastIndexOf("\r");
    return cr < 0 ? ["", line] : [line.slice(0, cr), line.slice(cr + 1)];
  }

  class Log {
    constructor(pre) { this.pre = pre; this.reset(); }
    reset() {
      this.pre.textContent = "";
      this.st = newSgr();
      this.pending = "";
      this.chars = 0;
      this.trimmed = false;
      this.live = document.createElement("span");
      this.pre.appendChild(this.live);
    }
    append(chunk) {
      if (!chunk) return;
      const s = this.pending + chunk;
      const nl = s.lastIndexOf("\n");
      if (nl >= 0) {
        const frag = document.createDocumentFragment();
        for (const line of s.slice(0, nl).split("\n")) {
          const [before, shown] = splitCR(line);
          if (before) render(null, before, this.st);
          render(frag, shown, this.st);
          frag.appendChild(document.createTextNode("\n"));
        }
        this.chars += frag.textContent.length;
        this.pre.insertBefore(frag, this.live);
        this.pending = s.slice(nl + 1);
      } else {
        this.pending = s;
      }
      // The unfinished last line, drawn with a copy of the style so far.
      this.live.textContent = "";
      const st = { ...this.st };
      const [before, shown] = splitCR(this.pending);
      if (before) render(null, before, st);
      render(this.live, shown, st);
      while (this.chars > KEEP_CHARS && this.pre.firstChild && this.pre.firstChild !== this.live) {
        this.chars -= this.pre.firstChild.textContent.length;
        this.pre.firstChild.remove();
        this.trimmed = true;
      }
    }
    get empty() { return this.chars === 0 && !this.live.textContent; }
  }

  async function copyText(text) {
    try { await navigator.clipboard.writeText(text); return true; } catch { /* http:// from another device */ }
    const ta = document.createElement("textarea");
    ta.value = text;
    ta.style.cssText = "position:fixed;opacity:0;top:0;left:0";
    document.body.appendChild(ta);
    ta.select();
    let ok = false;
    try { ok = document.execCommand("copy"); } catch { ok = false; }
    ta.remove();
    return ok;
  }

  // ------------------------------------------------------------------ styles
  // Colors come from the page: each UI maps --wj-* to its own theme.
  const CSS = `
.wj { --wj-gap: 12px; display: flex; flex-direction: column; gap: var(--wj-gap); min-height: 0; color: var(--wj-text); }
.wj .wj-i { width: 15px; height: 15px; flex: none; fill: none; stroke: currentColor; stroke-width: 1.8; stroke-linecap: round; stroke-linejoin: round; }
.wj-bar { display: flex; align-items: center; gap: 8px; flex-wrap: wrap; }
.wj-spacer { flex: 1; }
.wj-seg { display: inline-flex; padding: 2px; gap: 2px; border-radius: 9px; background: var(--wj-sunken); border: 1px solid var(--wj-line); }
.wj-seg button { all: unset; cursor: pointer; padding: 4px 10px; border-radius: 7px; font-size: 12.5px; font-weight: 600; color: var(--wj-muted); display: inline-flex; gap: 6px; align-items: center; }
.wj-seg button:hover { color: var(--wj-text); }
.wj-seg button.on { background: var(--wj-card); color: var(--wj-text); box-shadow: 0 1px 2px rgba(0,0,0,.12); }
.wj-seg button:focus-visible, .wj-item:focus-visible { outline: 2px solid var(--wj-accent); outline-offset: 1px; }
.wj-seg b { font-weight: 600; color: var(--wj-muted); font-variant-numeric: tabular-nums; }
.wj-note { font-size: 12px; color: var(--wj-muted); display: inline-flex; align-items: center; gap: 6px; }
.wj-note[data-tone="warn"] { color: var(--wj-warn); }
.wj-note[data-tone="bad"] { color: var(--wj-bad); }
.wj-iconbtn span { display: none; }
.wj-main { display: grid; grid-template-columns: minmax(260px, 340px) minmax(0, 1fr); gap: var(--wj-gap); min-height: 0; flex: 1; }
.wj-compact .wj-main { grid-template-columns: minmax(0, 1fr); }
.wj-compact.wj-open .wj-listwrap, .wj-compact:not(.wj-open) .wj-detail { display: none; }
.wj:not(.wj-compact) .wj-back { display: none; }
.wj-listwrap { min-width: 0; min-height: 0; overflow: auto; }
.wj:not(.wj-compact) .wj-listwrap { max-height: var(--wj-height, 70vh); }
.wj-list { list-style: none; margin: 0; padding: 0; display: flex; flex-direction: column; gap: 4px; }
.wj-item { all: unset; box-sizing: border-box; cursor: pointer; width: 100%; display: grid; grid-template-columns: 18px minmax(0, 1fr) auto; gap: 2px 10px; align-items: center; padding: 9px 10px; border-radius: 10px; border: 1px solid transparent; }
.wj-item:hover { background: var(--wj-hover); }
.wj-item[aria-selected="true"] { background: var(--wj-accent-soft); border-color: color-mix(in srgb, var(--wj-accent) 35%, transparent); }
.wj-item .wj-dot { grid-row: span 2; justify-self: center; }
.wj-item-title { font-size: 13.5px; font-weight: 600; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
.wj-item-side { font-size: 12px; color: var(--wj-muted); font-variant-numeric: tabular-nums; white-space: nowrap; text-align: right; }
.wj-item-sub { grid-column: 2 / 4; font-size: 12px; color: var(--wj-muted); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
.wj-item-sub code { font-family: var(--wj-mono); font-size: 11.5px; }
.wj-dot { width: 9px; height: 9px; border-radius: 50%; background: var(--wj-muted); position: relative; }
.wj-dot[data-tone="run"] { background: var(--wj-accent); }
.wj-dot[data-tone="run"]::after { content: ""; position: absolute; inset: -4px; border-radius: 50%; border: 2px solid var(--wj-accent); opacity: .5; animation: wj-pulse 1.6s ease-out infinite; }
.wj-dot[data-tone="ok"] { background: var(--wj-ok); }
.wj-dot[data-tone="bad"] { background: var(--wj-bad); }
.wj-dot[data-tone="warn"], .wj-dot[data-tone="stop"] { background: var(--wj-warn); }
@keyframes wj-pulse { from { transform: scale(.6); opacity: .7; } to { transform: scale(1.4); opacity: 0; } }
@media (prefers-reduced-motion: reduce) { .wj-dot[data-tone="run"]::after { animation: none; } }
.wj-badge { display: inline-flex; align-items: center; gap: 6px; height: 22px; padding: 0 9px; border-radius: 11px; font-size: 12px; font-weight: 650; white-space: nowrap; background: var(--wj-hover); color: var(--wj-muted); }
.wj-badge[data-tone="run"] { background: var(--wj-accent-soft); color: var(--wj-accent-text, var(--wj-accent)); }
.wj-badge[data-tone="ok"] { background: color-mix(in srgb, var(--wj-ok) 15%, transparent); color: var(--wj-ok); }
.wj-badge[data-tone="bad"] { background: color-mix(in srgb, var(--wj-bad) 14%, transparent); color: var(--wj-bad); }
.wj-badge[data-tone="warn"], .wj-badge[data-tone="stop"] { background: color-mix(in srgb, var(--wj-warn) 16%, transparent); color: var(--wj-warn); }
.wj-empty { display: flex; flex-direction: column; align-items: center; text-align: center; gap: 8px; padding: 36px 18px; border: 1px dashed var(--wj-line-strong, var(--wj-line)); border-radius: 12px; color: var(--wj-muted); font-size: 13px; }
.wj-empty .wj-i { width: 28px; height: 28px; stroke-width: 1.3; }
.wj-empty b { color: var(--wj-text); font-size: 14.5px; }
.wj-empty p { margin: 0; max-width: 380px; line-height: 1.45; }
.wj-detail { min-width: 0; display: flex; flex-direction: column; gap: 10px; }
.wj-dhead { display: flex; align-items: center; gap: 8px; flex-wrap: wrap; }
.wj-title { margin: 0; font-size: 15px; font-weight: 650; color: var(--wj-text); text-transform: none; letter-spacing: normal; min-width: 0; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; flex: 1 1 160px; }
.wj-actions { display: flex; gap: 6px; }
.wj-meta { display: grid; grid-template-columns: repeat(auto-fill, minmax(150px, 1fr)); gap: 8px 14px; margin: 0; padding: 12px 14px; border-radius: 12px; background: var(--wj-card); border: 1px solid var(--wj-line); }
.wj-meta div { min-width: 0; }
.wj-meta dt { font-size: 11.5px; color: var(--wj-muted); margin-bottom: 2px; }
.wj-meta dd { margin: 0; font-size: 13px; font-variant-numeric: tabular-nums; overflow-wrap: anywhere; }
.wj-meta dd code { font-family: var(--wj-mono); font-size: 12px; }
.wj-meta .wj-wide { grid-column: 1 / -1; }
.wj-cmd { border-radius: 12px; border: 1px solid var(--wj-line); background: var(--wj-sunken); overflow: hidden; }
.wj-cmdhead { display: flex; align-items: center; gap: 8px; padding: 6px 8px 6px 12px; font-size: 11.5px; color: var(--wj-muted); border-bottom: 1px solid var(--wj-line); }
.wj-cmdtext { margin: 0; padding: 10px 12px; max-height: 140px; overflow: auto; font: 12px/1.5 var(--wj-mono); white-space: pre-wrap; overflow-wrap: anywhere; user-select: text; }
.wj-logbar { display: flex; align-items: center; gap: 8px; flex-wrap: wrap; font-size: 12px; color: var(--wj-muted); }
.wj-check { display: inline-flex; align-items: center; gap: 5px; margin: 0; cursor: pointer; user-select: none; font-size: 12.5px; color: var(--wj-text); }
.wj-check input { accent-color: var(--wj-accent); margin: 0; }
.wj-earlier { font-size: 12px; color: var(--wj-muted); padding: 7px 10px; border-radius: 9px; background: var(--wj-hover); display: flex; align-items: center; gap: 8px; flex-wrap: wrap; }
.wj-earlier button { all: unset; cursor: pointer; color: var(--wj-accent); font-weight: 600; }
.wj-log { margin: 0; min-height: 200px; height: var(--wj-log-height, 52vh); overflow: auto; padding: 12px 14px; border-radius: 12px; border: 1px solid var(--wj-line); background: var(--wj-log-bg, var(--wj-sunken)); color: var(--wj-log-text, var(--wj-text)); font: 12px/1.55 var(--wj-mono); white-space: pre; tab-size: 8; user-select: text; overscroll-behavior: contain; }
.wj-log.wrap { white-space: pre-wrap; overflow-wrap: anywhere; }
.wj-log:focus-visible { outline: 2px solid var(--wj-accent); outline-offset: 1px; }
.wj-log .wj-placeholder { color: var(--wj-muted); font-family: inherit; }
.wj-bold { font-weight: 700; } .wj-dim { opacity: .65; } .wj-it { font-style: italic; } .wj-ul { text-decoration: underline; }
.wj-k { color: var(--wj-ansi-k, #6b7280); } .wj-K { color: var(--wj-ansi-K, #8b93a3); }
.wj-r { color: var(--wj-ansi-r, #e5484d); } .wj-R { color: var(--wj-ansi-R, #ff6369); }
.wj-g { color: var(--wj-ansi-g, #2f9e5b); } .wj-G { color: var(--wj-ansi-G, #3dd68c); }
.wj-y { color: var(--wj-ansi-y, #b58407); } .wj-Y { color: var(--wj-ansi-Y, #e5b311); }
.wj-b { color: var(--wj-ansi-b, #3b7bea); } .wj-B { color: var(--wj-ansi-B, #6aa1ff); }
.wj-m { color: var(--wj-ansi-m, #b04fd8); } .wj-M { color: var(--wj-ansi-M, #d07cf0); }
.wj-c { color: var(--wj-ansi-c, #0f9bb0); } .wj-C { color: var(--wj-ansi-C, #3cc9dc); }
.wj-w { color: var(--wj-ansi-w, inherit); } .wj-W { color: var(--wj-ansi-W, inherit); }
.wj-compact .wj-logbar button span, .wj-compact .wj-actions button span { display: none; }
.wj-compact .wj-bar .wj-clear span { display: none; }
`;
  function injectStyle() {
    if (document.getElementById("wj-style")) return;
    const s = document.createElement("style");
    s.id = "wj-style";
    s.textContent = CSS;
    document.head.appendChild(s);
  }

  // ------------------------------------------------------------------ the view
  function mount(root, options) {
    const o = Object.assign({
      compact: false, buttonClass: "", dangerClass: "danger",
      // ({ title, body, action, danger }) -> Promise<boolean>
      confirm: (d) => Promise.resolve(window.confirm(`${d.title}

${d.body}`)),
      toast: () => {}, onSummary: null,
    }, options);
    injectStyle();
    const B = (extra = "") => `class="${esc([o.buttonClass, extra].filter(Boolean).join(" "))}"`;
    root.classList.add("wj");
    if (o.compact) root.classList.add("wj-compact");
    root.innerHTML = `
      <div class="wj-bar">
        <div class="wj-seg" role="tablist" aria-label="Show">
          <button role="tab" data-f="all" class="on">All <b data-count="all"></b></button>
          <button role="tab" data-f="running">Running <b data-count="running"></b></button>
          <button role="tab" data-f="finished">Finished <b data-count="finished"></b></button>
        </div>
        <span class="wj-note" aria-live="polite"></span>
        <span class="wj-spacer"></span>
        <button ${B("wj-clear")} title="Remove every job that isn't running">${icon("trash")}<span>Clear finished</span></button>
        <button ${B("wj-refresh wj-iconbtn")} title="Refresh" aria-label="Refresh">${icon("refresh")}<span>Refresh</span></button>
      </div>
      <div class="wj-main">
        <div class="wj-listwrap">
          <ul class="wj-list" role="listbox" aria-label="Jobs"></ul>
          <div class="wj-empty" hidden></div>
        </div>
        <section class="wj-detail" aria-label="Job">
          <header class="wj-dhead">
            <button ${B("wj-back wj-iconbtn")} title="All jobs" aria-label="Back to all jobs">${icon("back")}<span>Back</span></button>
            <span class="wj-badge"></span>
            <h3 class="wj-title"></h3>
            <div class="wj-actions">
              <button ${B("wj-stop " + o.dangerClass)} title="Stop the job's command">${icon("stop")}<span>Stop</span></button>
              <button ${B("wj-remove")} title="Delete the job and its output from the Mac">${icon("trash")}<span>Remove</span></button>
            </div>
          </header>
          <dl class="wj-meta"></dl>
          <div class="wj-cmd">
            <div class="wj-cmdhead"><span>Command</span><span class="wj-spacer"></span>
              <button ${B("wj-copycmd wj-iconbtn")} title="Copy the command" aria-label="Copy the command">${icon("copy")}<span>Copy</span></button></div>
            <pre class="wj-cmdtext"></pre>
          </div>
          <div class="wj-logbar">
            <span class="wj-loginfo"></span>
            <span class="wj-spacer"></span>
            <label class="wj-check" title="Keep the newest output in view"><input type="checkbox" class="wj-follow" checked> Follow</label>
            <label class="wj-check" title="Wrap long lines"><input type="checkbox" class="wj-wrap" checked> Wrap</label>
            <button ${B("wj-copylog")} title="Copy the output shown here">${icon("copy")}<span>Copy</span></button>
            <button ${B("wj-download")} title="Download the whole output">${icon("download")}<span>Download</span></button>
          </div>
          <div class="wj-earlier" hidden></div>
          <pre class="wj-log wrap" tabindex="0" aria-label="Output"></pre>
        </section>
      </div>`;
    const q = (sel) => root.querySelector(sel);
    const list = q(".wj-list"), empty = q(".wj-empty"), note = q(".wj-note");
    const pre = q(".wj-log");
    const log = new Log(pre);

    const S = {
      visible: false, jobs: [], loaded: false, live: false, runtime: "", error: "",
      macNow: 0, fetchedAt: 0, filter: "all",
      sel: null,            // selected job id
      offset: -1, size: 0, outState: "", reading: false, outSeq: 0, outTimer: 0, outNote: "",
      listTimer: 0, listBusy: false, tick: 0, autoPicked: false,
    };
    const macNow = () => (S.macNow ? S.macNow + (Date.now() - S.fetchedAt) / 1000 : Date.now() / 1000);
    const jobById = (id) => S.jobs.find((j) => j.id === id);

    // ---- list
    async function pollList() {
      clearTimeout(S.listTimer);
      if (S.listBusy) return;
      if (!S.visible && !o.onSummary) return;
      if (!document.hidden) {
        S.listBusy = true;
        const r = await o.request("GET", "/api/mcp/jobs");
        S.listBusy = false;
        if (r.ok && r.body && Array.isArray(r.body.jobs)) {
          const b = r.body;
          S.jobs = b.jobs;
          S.loaded = b.loaded;
          S.live = b.live;
          S.runtime = b.runtime || "";
          S.error = b.error || "";
          if (b.mac_now) { S.macNow = b.mac_now; S.fetchedAt = Date.now(); }
        } else {
          S.live = false;
          S.error = r.status === 0 ? "No answer from WSM." : (r.body && r.body.error) || `Error ${r.status}`;
        }
        o.onSummary?.({ running: S.jobs.filter((j) => j.state === "running").length, total: S.jobs.length, live: S.live });
        if (S.visible) renderList();
      }
      const running = S.jobs.some((j) => j.state === "running");
      S.listTimer = setTimeout(pollList, document.hidden ? 30000 : !S.visible ? 15000 : running ? 2000 : 5000);
    }

    function counts() {
      const c = { all: S.jobs.length, running: 0, finished: 0 };
      for (const j of S.jobs) c[j.state === "running" ? "running" : "finished"]++;
      return c;
    }
    const shown = () => S.jobs.filter((j) => S.filter === "all" || (S.filter === "running") === (j.state === "running"));

    function renderNote() {
      let text = "", tone = "";
      if (S.error && S.jobs.length) { text = S.error; tone = "bad"; }
      else if (!S.live && S.loaded) { text = `macOS is ${S.runtime === "paused" ? "asleep" : S.runtime || "not running"}; showing the last known state.`; tone = "warn"; }
      note.textContent = text;
      note.dataset.tone = tone;
    }

    function renderList() {
      const c = counts();
      for (const k of ["all", "running", "finished"]) q(`[data-count="${k}"]`).textContent = c[k] || "";
      q(".wj-clear").disabled = !c.finished || !S.live;
      renderNote();
      const items = shown();
      if (!items.length) {
        list.innerHTML = "";
        empty.hidden = false;
        if (!S.loaded && S.error) empty.innerHTML = `${icon("jobs")}<b>Can't read the jobs</b><p>${esc(S.error)}</p>`;
        else if (!S.loaded && !S.live && S.runtime && S.runtime !== "running")
          empty.innerHTML = `${icon("jobs")}<b>macOS isn't running</b><p>Background jobs live in macOS. They show up here once it runs.</p>`;
        else if (!S.loaded) empty.innerHTML = `${icon("jobs")}<b>Loading…</b>`;
        else if (S.jobs.length) empty.innerHTML = `${icon("jobs")}<b>No ${S.filter} jobs</b>`;
        else empty.innerHTML = `${icon("jobs")}<b>No background jobs</b><p>AI agents start long builds, tests and app consoles with the MCP <code>job</code> tool (and <code>xcode</code>, <code>simulator</code> or <code>logs</code> with <code>background=true</code>). They show up here with their live output.</p>`;
      } else {
        empty.hidden = true;
        // Keyed: an item is rebuilt only when what it shows changed (times tick separately).
        const keep = new Map([...list.children].map((li) => [li.dataset.id, li]));
        let prev = null;
        for (const j of items) {
          const oc = outcome(j);
          const title = j.name || firstLine(j.command) || j.id;
          const sub = j.name ? firstLine(j.command) : "";
          const html = `<button class="wj-item" role="option" aria-selected="${j.id === S.sel}">
              <span class="wj-dot" data-tone="${oc.tone}" title="${esc(oc.label)}"></span>
              <span class="wj-item-title" title="${esc(title)}">${esc(title)}</span>
              <span class="wj-item-side" data-dur="${esc(j.id)}"></span>
              <span class="wj-item-sub">${esc(oc.label)} · <span data-ago="${j.started || 0}"></span>${sub ? ` · <code>${esc(sub)}</code>` : ""}</span>
            </button>`;
          let li = keep.get(j.id);
          keep.delete(j.id);
          if (!li) { li = document.createElement("li"); li.dataset.id = j.id; }
          if (li._html !== html) {
            li._html = html;
            li.innerHTML = html;
            li.firstElementChild.onclick = () => select(j.id);
          }
          if ((prev ? prev.nextSibling : list.firstChild) !== li) list.insertBefore(li, prev ? prev.nextSibling : list.firstChild);
          prev = li;
        }
        for (const li of keep.values()) li.remove();
      }
      // Wide layout: open the newest running job (else the newest) the first time.
      if (!o.compact && !S.sel && !S.autoPicked && S.jobs.length) {
        S.autoPicked = true;
        select((S.jobs.find((j) => j.state === "running") || S.jobs[0]).id);
        return;
      }
      if (S.sel) {
        const j = jobById(S.sel);
        if (!j && S.loaded && S.live) closeDetail("The job was removed.");
        else if (j) renderDetail(j);
      } else if (!o.compact) {
        renderDetail(null);
      }
      tick();
    }

    function tick() {
      const now = macNow();
      for (const el of root.querySelectorAll("[data-dur]")) {
        const j = jobById(el.dataset.dur);
        if (!j) continue;
        el.textContent = j.state === "running" ? fmtDuration(now - j.started)
          : j.ended && j.started ? fmtDuration(j.ended - j.started) : "";
      }
      for (const el of root.querySelectorAll("[data-ago]")) {
        const t = Number(el.dataset.ago);
        el.textContent = t ? fmtAgo(now - t) : "";
      }
    }

    // ---- detail
    function renderDetail(j) {
      const detail = q(".wj-detail");
      root.classList.toggle("wj-open", !!j);
      if (!j) {
        detail.hidden = true;
        return;
      }
      detail.hidden = false;
      const oc = outcome(j);
      const badge = q(".wj-badge");
      badge.textContent = oc.label;
      badge.dataset.tone = oc.tone;
      const title = j.name || firstLine(j.command) || j.id;
      q(".wj-title").textContent = title;
      q(".wj-title").title = title;
      q(".wj-stop").hidden = j.state !== "running";
      q(".wj-remove").hidden = j.state === "running";
      q(".wj-stop").disabled = q(".wj-remove").disabled = !S.live;
      const rows = [
        ["Started", fmtTime(j.started)],
        [j.state === "running" ? "Running for" : "Took", `<span data-dur="${esc(j.id)}"></span>`, true],
        ["Ended", j.state === "running" ? "—" : fmtTime(j.ended)],
        ["Output", fmtBytes(j.output_size)],
        ["Shell", `${esc(j.shell || "zsh")}${j.sudo ? " as root (sudo)" : ""}`, true],
        ["Job ID", `<code>${esc(j.id)}</code>`, true],
        ["Working directory", j.cwd ? `<code>${esc(j.cwd)}</code>` : "<code>~</code>", true, true],
      ];
      if (oc.hint) rows.push(["Note", esc(oc.hint), true, true]);
      const meta = rows.map(([k, v, html, wide]) => `<div${wide ? ' class="wj-wide"' : ""}><dt>${k}</dt><dd>${html ? v : esc(v)}</dd></div>`).join("");
      const dl = q(".wj-meta");
      if (dl._html !== meta) { dl._html = meta; dl.innerHTML = meta; }
      const cmd = q(".wj-cmdtext");
      if (cmd.textContent !== (j.command || "")) cmd.textContent = j.command || "";
      // The list saw more output than we have: read on (a finished job's reads had stopped).
      if (!S.reading && !S.outTimer && S.offset >= 0 && j.output_size > S.offset) readOutput();
      renderLogInfo();
      tick();
    }

    function renderLogInfo() {
      const j = jobById(S.sel);
      const parts = [];
      if (S.size) parts.push(fmtBytes(S.size));
      if (S.outNote) parts.push(S.outNote);
      else if (j && j.state === "running") parts.push("streaming…");
      if (log.trimmed) parts.push("older output left the view");
      q(".wj-loginfo").textContent = parts.join(" · ");
    }

    function select(id) {
      if (S.sel === id) { if (o.compact) renderDetail(jobById(id)); return; }
      S.sel = id;
      for (const li of list.children) li.firstElementChild?.setAttribute("aria-selected", String(li.dataset.id === id));
      for (const li of list.children) li._html = li.firstElementChild?.outerHTML;   // keep the keyed cache in step
      S.offset = -1;
      S.size = 0;
      S.outNote = "";
      S.outSeq++;
      clearTimeout(S.outTimer);
      S.outTimer = 0;
      S.reading = false;
      log.reset();
      q(".wj-earlier").hidden = true;
      pre.insertAdjacentHTML("afterbegin", '<span class="wj-placeholder">Loading output…</span>');
      q(".wj-follow").checked = true;
      renderDetail(jobById(id));
      readOutput();
    }

    function closeDetail(message) {
      S.sel = null;
      S.outSeq++;
      clearTimeout(S.outTimer);
      S.outTimer = 0;
      S.reading = false;
      for (const li of list.children) li.firstElementChild?.setAttribute("aria-selected", "false");
      renderDetail(null);
      if (message) o.toast(message);
    }

    // ---- output: read from where we are; again soon while the job runs
    async function readOutput() {
      clearTimeout(S.outTimer);
      S.outTimer = 0;
      if (!S.sel || !S.visible || S.reading) return;
      const seq = S.outSeq, id = S.sel;
      const first = S.offset < 0;
      S.reading = true;
      const r = await o.request("GET", `/api/mcp/jobs/output?id=${encodeURIComponent(id)}&offset=${S.offset}&max=${first ? TAIL : CHUNK}`);
      S.reading = false;
      if (seq !== S.outSeq) return;                  // another job was opened meanwhile
      let wait = 1000;
      const ph = pre.querySelector(".wj-placeholder");
      if (r.ok && r.body && r.body.ok) {
        const b = r.body;
        if (ph) ph.remove();
        if (first && b.offset > 0) {
          const box = q(".wj-earlier");
          box.hidden = false;
          box.innerHTML = `<span>The first ${fmtBytes(b.offset)} of output aren't shown.</span>`;
          const more = document.createElement("button");
          more.textContent = b.output_size <= KEEP_CHARS ? "Show all" : "Download it all";
          more.onclick = () => (b.output_size <= KEEP_CHARS ? showAll() : download());
          box.appendChild(more);
        }
        const atBottom = pre.scrollHeight - pre.scrollTop - pre.clientHeight < 40;
        log.append(b.output);
        S.offset = b.next_offset;
        S.size = b.output_size;
        S.outState = b.state;
        S.outNote = "";
        if (log.empty && b.next_offset >= b.output_size)
          pre.insertAdjacentHTML("afterbegin", `<span class="wj-placeholder">${b.state === "running" ? "No output yet…" : "This job printed nothing."}</span>`);
        else pre.querySelector(".wj-placeholder")?.remove();
        if (q(".wj-follow").checked && (atBottom || first)) pre.scrollTop = pre.scrollHeight;
        if (b.next_offset < b.output_size) wait = 0;            // more is waiting: read on now
        else if (b.state !== "running") wait = -1;              // finished and read to the end
        // The list catches up with what the output read saw.
        const j = jobById(id);
        if (j && (j.state !== b.state || j.output_size !== b.output_size)) {
          Object.assign(j, { state: b.state, output_size: b.output_size });
          if (b.exit_code !== undefined) j.exit_code = b.exit_code;
          if (j.state !== "running") pollList();
          renderDetail(j);
        }
      } else if (r.status === 404) {
        if (ph) ph.remove();
        S.outNote = "the job no longer exists";
        wait = -1;
      } else if (r.status === 503) {
        if (ph) ph.textContent = "macOS isn't running, so the output can't be read now.";
        S.outNote = "macOS is asleep";
        wait = 5000;
      } else {
        S.outNote = r.status === 0 ? "no answer from WSM" : (r.body && r.body.error) || `error ${r.status}`;
        wait = r.status === 429 ? 800 : 3000;
      }
      renderLogInfo();
      if (wait >= 0 && S.visible) S.outTimer = setTimeout(readOutput, wait);
    }

    function showAll() {
      S.outSeq++;
      clearTimeout(S.outTimer);
      S.outTimer = 0;
      S.reading = false;
      S.offset = 0;
      log.reset();
      q(".wj-earlier").hidden = true;
      readOutput();
    }

    async function fetchAll(id, onProgress) {
      let off = 0, text = "", size = 1;
      while (off < size && off < DOWNLOAD_MAX) {
        const r = await o.request("GET", `/api/mcp/jobs/output?id=${encodeURIComponent(id)}&offset=${off}&max=${CHUNK}`);
        if (r.status === 429) { await new Promise((res) => setTimeout(res, 500)); continue; }
        if (!r.ok || !r.body || !r.body.ok) throw new Error((r.body && r.body.error) || (r.status ? `Error ${r.status}` : "No answer from WSM"));
        text += r.body.output;
        size = r.body.output_size;
        if (r.body.next_offset <= off) break;
        off = r.body.next_offset;
        onProgress?.(off, size);
      }
      return { text, cut: off < size };
    }

    async function download() {
      const id = S.sel;
      if (!id) return;
      const btn = q(".wj-download");
      btn.disabled = true;
      try {
        const { text, cut } = await fetchAll(id, (got, size) => (btn.title = `Downloading… ${Math.round((got / size) * 100)}%`));
        const url = URL.createObjectURL(new Blob([text], { type: "text/plain;charset=utf-8" }));
        const a = document.createElement("a");
        a.href = url;
        a.download = `${id}.log`;
        document.body.appendChild(a);
        a.click();
        a.remove();
        setTimeout(() => URL.revokeObjectURL(url), 60000);
        if (cut) o.toast(`Downloaded the first ${fmtBytes(DOWNLOAD_MAX)}.`);
      } catch (e) {
        o.toast(`Couldn't download the output: ${e.message}`);
      } finally {
        btn.disabled = false;
        btn.title = "Download the whole output";
      }
    }

    // ---- actions
    q(".wj-seg").onclick = (e) => {
      const b = e.target.closest("[data-f]");
      if (!b) return;
      S.filter = b.dataset.f;
      for (const x of q(".wj-seg").children) x.classList.toggle("on", x === b);
      renderList();
    };
    q(".wj-refresh").onclick = () => { pollList(); if (S.sel) readOutput(); };
    q(".wj-back").onclick = () => closeDetail();
    q(".wj-wrap").onchange = (e) => pre.classList.toggle("wrap", e.target.checked);
    q(".wj-follow").onchange = (e) => { if (e.target.checked) pre.scrollTop = pre.scrollHeight; };
    pre.addEventListener("scroll", () => {
      const atBottom = pre.scrollHeight - pre.scrollTop - pre.clientHeight < 40;
      const f = q(".wj-follow");
      if (f.checked !== atBottom) f.checked = atBottom;
    }, { passive: true });
    q(".wj-copycmd").onclick = async () => {
      const j = jobById(S.sel);
      if (j) o.toast((await copyText(j.command || "")) ? "Command copied." : "Couldn't copy.");
    };
    q(".wj-copylog").onclick = async () => {
      const text = log.empty ? "" : pre.textContent;
      o.toast((await copyText(text)) ? `Copied ${fmtBytes(new Blob([text]).size)} of output.` : "Couldn't copy.");
    };
    q(".wj-download").onclick = download;
    q(".wj-stop").onclick = async () => {
      const j = jobById(S.sel);
      if (!j || !(await o.confirm({ title: `Stop “${j.name || firstLine(j.command)}”?`, action: "Stop", danger: true,
        body: "Its command gets SIGTERM, then SIGKILL if it's still running 5 seconds later. The agent that started it sees the job end." }))) return;
      const btn = q(".wj-stop");
      btn.disabled = true;
      const r = await o.request("POST", "/api/mcp/jobs/stop", { id: j.id });
      btn.disabled = false;
      o.toast(r.ok ? (r.body.result === "already" ? "The job had already finished." : "Job stopped.") : `Couldn't stop it: ${(r.body && r.body.error) || r.status}`);
      pollList();
      readOutput();
    };
    q(".wj-remove").onclick = async () => {
      const j = jobById(S.sel);
      if (!j || !(await o.confirm({ title: `Remove “${j.name || firstLine(j.command)}”?`, action: "Remove", danger: true,
        body: "The job and its output are deleted from the Mac." }))) return;
      const r = await o.request("POST", "/api/mcp/jobs/remove", { id: j.id });
      if (r.ok) { S.jobs = S.jobs.filter((x) => x.id !== j.id); closeDetail("Job removed."); renderList(); }
      else o.toast(`Couldn't remove it: ${(r.body && r.body.error) || r.status}`);
      pollList();
    };
    q(".wj-clear").onclick = async () => {
      const n = counts().finished;
      if (!n || !(await o.confirm({ title: `Remove ${n} finished job${n === 1 ? "" : "s"}?`, action: "Remove", danger: true,
        body: "They and their output are deleted from the Mac. Running jobs stay." }))) return;
      const r = await o.request("POST", "/api/mcp/jobs/remove", { id: "finished" });
      o.toast(r.ok ? `Removed ${r.body.removed} job${r.body.removed === 1 ? "" : "s"}.` : `Couldn't remove them: ${(r.body && r.body.error) || r.status}`);
      if (r.ok && S.sel && jobById(S.sel)?.state !== "running") closeDetail();
      pollList();
    };
    document.addEventListener("visibilitychange", () => {
      if (document.hidden || !S.visible) return;
      pollList();
      if (S.sel) readOutput();
    });

    renderList();
    if (o.onSummary) pollList();

    return {
      show() {
        if (S.visible) return;
        S.visible = true;
        renderList();
        pollList();
        if (S.sel) readOutput();
        S.tick = setInterval(tick, 1000);
      },
      hide() {
        S.visible = false;
        clearInterval(S.tick);
        clearTimeout(S.outTimer);
        S.outTimer = 0;
        if (o.onSummary) { clearTimeout(S.listTimer); S.listTimer = setTimeout(pollList, 15000); }
      },
    };
  }

  window.WsmJobs = { mount };
})();
