"use strict";
// Settings view. Uses the globals from app.js.

function setSwitch(el, on) { el.setAttribute("aria-checked", String(!!on)); }
const switchOn = (el) => el.getAttribute("aria-checked") === "true";

// A switch backed by a GET (read) and a POST with body "on" / "off".
function bindSwitch(id, path, failText, after) {
  const el = $(id);
  el.onclick = async () => {
    const on = !switchOn(el);
    el.disabled = true;
    setSwitch(el, on);                              // answer the click at once; corrected below if it fails
    try {
      const r = await api(path, { method: "POST", body: on ? "on" : "off" });
      if (!r.ok) { toast(r.error || failText, "bad"); setSwitch(el, !on); }
    } catch { toast(NO_SERVICE, "bad"); setSwitch(el, !on); }
    el.disabled = false;
    if (after) after();
  };
}

// ---------- runtime ----------
onRuntime(() => {
  const s = runtimeInfo();
  setText($("rt-state"), `${s.label} · ${s.sub}`);
  const toggle = $("rt-toggle"), stop = $("rt-stop");
  const installed = !["not_installed", "offline", "unknown"].includes(state.runtime);
  toggle.disabled = !installed || state.runtime === "stopping";
  stop.disabled = !installed || ["stopped", "stopping", "crashed"].includes(state.runtime);
  setText(toggle, state.runtime === "crashed" ? "Restart" : isAwake() ? "Sleep" : "Wake");
  const vm = state.vm;
  if (vm && vm.ram_mb) {
    const used = vm.working_set_mb || 0;
    setText($("rt-mem"), used
      ? `${fmtGB(used, 1)} of this PC's memory in use, of up to ${fmtGB(vm.ram_mb, 0)}`
      : `Up to ${fmtGB(vm.ram_mb, 0)} while Mac apps are open`);
    $("rt-meter").style.width = `${Math.min(100, (used / vm.ram_mb) * 100).toFixed(0)}%`;
  }
});
$("rt-toggle").onclick = toggleRuntime;
$("rt-stop").onclick = shutDownRuntime;

async function refreshAutoStart() {
  try { setSwitch($("auto-start-toggle"), (await api("/api/settings/auto-start")).enabled); } catch {}
}
bindSwitch("auto-start-toggle", "/api/settings/auto-start", "Couldn't change startup settings.", refreshAutoStart);

async function refreshIdleShutdown() {
  let r;
  try { r = await api("/api/settings/idle-shutdown"); } catch { return; }
  setSwitch($("idle-shutdown-toggle"), r.enabled);
  if (r.host_mib && r.host_mib <= 8 * 1024 && !r.enabled)
    $("idle-shutdown-note").textContent = "Recommended on this PC: shut macOS down 10 minutes after the last Mac app closes, instead of pausing it. Gives its memory back to Windows; the next app takes longer to open.";
}
bindSwitch("idle-shutdown-toggle", "/api/settings/idle-shutdown", "Couldn't change the setting.", refreshIdleShutdown);

async function refreshDesktopWindows() {
  try { setSwitch($("desktop-windows-toggle"), (await api("/api/settings/desktop-windows")).enabled); } catch {}
}
bindSwitch("desktop-windows-toggle", "/api/settings/desktop-windows", "Couldn't change the setting.", refreshDesktopWindows);

// ---------- resources (memory, CPU cores) ----------
let resourcesLoaded = null;
async function refreshResources() {
  let r;
  try { r = await api("/api/settings/resources"); } catch { return; }
  if (!r || !r.cpus) { $("resources-row").hidden = true; return; }
  resourcesLoaded = r;
  const mem = $("res-memory"), cpu = $("res-cpus");
  mem.replaceChildren(); cpu.replaceChildren();
  const memChoices = new Set([4096, 5120, 6144, 8192, 10240, 12288, 16384, 20480, 24576, 32768, 49152, 65536, r.memory_mib]);
  [...memChoices].filter((m) => m >= 4096 && (m <= r.max_mib || m === r.memory_mib)).sort((a, b) => a - b).forEach((m) => {
    const o = document.createElement("option"); o.value = m;
    o.textContent = `${(m / 1024).toFixed(m % 1024 ? 1 : 0)} GB` + (m === 5120 ? " (default)" : "");
    mem.appendChild(o);
  });
  const cpuChoices = new Set([2, 4, 6, 8, 10, 12, 14, 16, r.cpus]);
  [...cpuChoices].filter((c) => c >= 2 && (c <= r.max_cpus || c === r.cpus)).sort((a, b) => a - b).forEach((c) => {
    const o = document.createElement("option"); o.value = c;
    o.textContent = `${c}` + (c === 4 ? " (default)" : "");
    cpu.appendChild(o);
  });
  mem.value = String(r.memory_mib); cpu.value = String(r.cpus);
  $("res-apply").disabled = true;
  $("resources-note").textContent = `This PC has ${(r.host_mib / 1024).toFixed(0)} GB of memory and ${r.host_cpus} logical cores. ` +
    "More memory and cores help large apps such as Xcode; macOS uses them only while it runs.";
  $("resources-row").hidden = false;
}
const resourcesChanged = () => {
  if (!resourcesLoaded) return;
  $("res-apply").disabled = Number($("res-memory").value) === resourcesLoaded.memory_mib && Number($("res-cpus").value) === resourcesLoaded.cpus;
};
$("res-memory").onchange = resourcesChanged;
$("res-cpus").onchange = resourcesChanged;
$("res-apply").onclick = async () => {
  const b = $("res-apply"); b.disabled = true;
  let r;
  try { r = await api("/api/settings/resources", { method: "POST", body: `${$("res-cpus").value} ${$("res-memory").value}` }); }
  catch { r = { ok: false }; }
  if (!r.ok) { toast(r.error || "Couldn't change the runtime's resources.", "bad"); await refreshResources(); return; }
  await refreshResources();
  if (!r.restart_needed) { toast("Saved.", "ok"); return; }
  if (await ask({ title: "Restart macOS now?", body: "The new memory and processor settings apply after a restart. Open Mac apps will close.", confirm: "Restart now", cancel: "Later" })) {
    try {
      const s = await api("/api/vm/stop", { method: "POST" });
      if (s.ok) await api("/api/vm/start", { method: "POST" });
    } catch {}
    refreshRuntime();
    toast("macOS is restarting with the new resources.");
  } else toast("Saved. The new resources apply the next time macOS starts.");
};

// The runtime's disk speed matters more than anything else. Say so once if it's a hard disk.
async function checkStorage() {
  let s; try { s = await api("/api/system/storage"); } catch { return; }
  if (!s || !s.drive) return;
  $("storage-row").hidden = false;
  const drive = /^[A-Za-z]:$/.test(s.drive) ? s.drive : "a network or linked drive";
  $("storage-note").textContent = s.slow
    ? `The runtime is on a hard disk (${drive}). Mac apps start much faster from an SSD.`
    : `The runtime is on ${drive}${s.bus === "nvme" ? " (NVMe SSD)" : s.bus === "usb" ? " (USB drive)" : ""}.`;
  let seen = false; try { seen = sessionStorage.getItem("wsm-slow-disk") === "1"; } catch {}
  if (s.slow && !seen) {
    toast(`Mac apps are on a hard disk (${drive}), so they'll start slowly. An SSD makes them start in seconds.`);
    try { sessionStorage.setItem("wsm-slow-disk", "1"); } catch {}
  }
}
$("free-space").onclick = async () => {
  const r = await api("/api/vm/compact", { method: "POST" }).catch(() => null);
  toast(r && r.ok ? "WSM will free up space the next time no Mac app is open for a few minutes." : "Couldn't schedule that. Try again.", r && r.ok ? "ok" : "bad");
};

// ---------- display ----------
async function refreshUiScale() {
  let r;
  try { r = await api("/api/settings/ui-scale"); } catch { return; }
  if (!r || !r.setting) return;
  $("ui-scale-select").value = r.setting;
  $("ui-scale-note").textContent = "How big Mac apps and their text appear. Auto matches Windows' display scaling" +
    (r.setting === "auto" ? ` (${r.scale}% on this PC).` : ".");
}
$("ui-scale-select").onchange = async () => {
  const sel = $("ui-scale-select");
  sel.disabled = true;
  try {
    const r = await api("/api/settings/ui-scale", { method: "POST", body: sel.value });
    if (!r.ok) toast("Couldn't change the size.", "bad");
  } catch { toast("Couldn't change the size.", "bad"); }
  sel.disabled = false;
  refreshUiScale();
};

// ---------- macOS account (needs WSM's own window) ----------
function resetPasswordFields() {
  $("runtime-password").value = ""; $("runtime-password").type = "password";
  $("show-runtime-password").textContent = "Show";
  $("new-runtime-password").value = ""; $("confirm-runtime-password").value = "";
  $("password-change-form").hidden = true; $("password-message").textContent = "";
}
host?.addEventListener("message", (e) => {
  if (e.data?.type !== "runtimePassword") return;
  const message = $("password-message");
  if (e.data.action === "capabilities") {
    $("macos-account-settings").hidden = !e.data.ok;
  } else if (e.data.action === "get") {
    if (state.view !== "settings") return;
    if (e.data.ok) {
      $("runtime-password").value = e.data.password;
      $("runtime-password").type = "text";
      $("show-runtime-password").textContent = "Hide";
      message.textContent = "";
    } else message.textContent = e.data.message || "Password is unavailable.";
  } else if (e.data.action === "set") {
    $("save-runtime-password").disabled = false;
    message.textContent = e.data.ok ? "Password updated." : (e.data.message || "Password could not be changed.");
    if (e.data.ok) {
      $("new-runtime-password").value = ""; $("confirm-runtime-password").value = "";
      $("password-change-form").hidden = true;
      $("runtime-password").value = ""; $("runtime-password").type = "password";
      $("show-runtime-password").textContent = "Show";
    }
  }
});
host?.postMessage("runtime-password:capabilities");
$("show-runtime-password").onclick = () => {
  const input = $("runtime-password");
  if (input.type === "text") { input.value = ""; input.type = "password"; $("show-runtime-password").textContent = "Show"; return; }
  if (!host) { $("password-message").textContent = "Open WSM Manager to view the runtime password."; return; }
  host.postMessage("runtime-password:get");
};
$("change-runtime-password").onclick = () => { $("password-change-form").hidden = !$("password-change-form").hidden; };
$("save-runtime-password").onclick = () => {
  const value = $("new-runtime-password").value;
  const message = $("password-message");
  if (value !== $("confirm-runtime-password").value) { message.textContent = "Passwords do not match."; return; }
  if (value.length < 8 || value.length > 128 || !/^[\x20-\x7e]+$/.test(value)) {
    message.textContent = "Use 8–128 standard printable characters."; return;
  }
  if (!host) { message.textContent = "Open WSM Manager to change the password."; return; }
  $("save-runtime-password").disabled = true; message.textContent = "Changing password…";
  host.postMessage("runtime-password:set:" + value);
};

// ---------- files ----------
async function refreshShare() {
  try {
    const r = await api("/api/share");
    if (typeof r.enabled === "boolean") setSwitch($("share-toggle"), r.enabled);
  } catch {}
}
bindSwitch("share-toggle", "/api/share", "Couldn't change file sharing.", refreshShare);
$("open-shared").onclick = async () => {
  try {
    const r = await api("/api/fs/open", { method: "POST" });
    if (r.ok === false) toast(r.error || "Couldn't open Finder.", "bad");
  } catch { toast(NO_SERVICE, "bad"); }
};

// ---------- USB ----------
function usbNote(text, busy) {
  const p = document.createElement("p");
  if (busy) { const s = document.createElement("span"); s.className = "spinner"; p.appendChild(s); }
  p.append(text);
  $("usb-devices").replaceChildren(p);
}
async function refreshUsbDevices() {
  const list = $("usb-devices");
  usbNote("Looking for Apple USB devices…", true);
  try {
    const r = await api("/api/usb/devices");
    if (!r.ok) { usbNote(r.error || "USB support is unavailable."); return; }
    if (!r.devices.length) { usbNote("No iPhone, iPad or USB Bluetooth adapter found."); return; }
    list.replaceChildren();
    for (const d of r.devices) {
      const row = document.createElement("div"); row.className = "row";
      const name = document.createElement("div");
      const hex = (n) => (n ?? 0x05ac).toString(16).padStart(4, "0");
      const title = document.createElement("div"); title.className = "row-title";
      title.textContent = d.kind === "bluetooth" ? "Bluetooth adapter" : "Apple device";
      const sub = document.createElement("div"); sub.className = "row-sub";
      sub.textContent = `${hex(d.vendor)}:${hex(d.product)} · bus ${d.bus}, address ${d.address}` + (d.attached ? " · connected to macOS" : "");
      name.append(title, sub);
      const button = document.createElement("button"); button.className = "btn";
      button.textContent = d.attached ? "Disconnect" : "Connect";
      button.onclick = async () => {
        button.disabled = true;
        try {
          const result = await api(d.attached ? "/api/usb/detach" : "/api/usb/attach", {
            method: "POST", body: `${d.bus} ${d.address} ${d.product} ${d.vendor ?? 1452}`
          });
          if (!result.ok) toast(result.error || "Couldn't change USB connection.", "bad");
        } catch { toast("Couldn't change USB connection.", "bad"); }
        await refreshUsbDevices();
      };
      row.append(name, button); list.appendChild(row);
    }
  } catch { usbNote("Couldn't list USB devices."); }
}
$("usb-refresh").onclick = refreshUsbDevices;

// ---------- updates ----------
let updateState = null, updatePoll = null;
async function refreshUpdate() {
  let u;
  try { u = await api("/api/update/status"); } catch { return; }
  updateState = u;
  $("update-current").textContent = u.current || "";
  if (u.current) $("about").textContent = `WSM ${u.current}`;
  const b = $("update-action"), note = $("update-note");
  setSwitch($("update-auto"), u.automatic);
  b.disabled = !!(u.checking || u.installing);
  b.classList.toggle("primary", !!u.available && !u.installing);
  if (u.installing) { note.textContent = `Installing WSM ${u.latest}… WSM closes and opens again.`; b.textContent = "Updating"; }
  else if (u.checking) { note.textContent = "Checking for updates…"; b.textContent = "Checking"; }
  else if (u.available) { note.textContent = `WSM ${u.latest} is available.` + (u.winget ? " It installs through winget." : ""); b.textContent = `Update to ${u.latest}`; }
  else if (u.error) { note.textContent = u.error; b.textContent = "Check now"; }
  else if (u.checked_at) { note.textContent = `Up to date. Last checked ${new Date(u.checked_at * 1000).toLocaleString()}.`; b.textContent = "Check now"; }
  else { note.textContent = "Checks for updates once a day."; b.textContent = "Check now"; }
  const meta = $("nav-settings-meta");
  meta.dataset.tone = "accent";
  setText(meta, u.available ? "Update" : "");
  clearTimeout(updatePoll);
  if (u.checking && state.view === "settings") updatePoll = setTimeout(refreshUpdate, 1500);
}
$("update-action").onclick = async () => {
  try {
    if (updateState?.available) {
      if (!await ask({ title: `Install WSM ${updateState.latest} now?`, body: "macOS shuts down and WSM closes during the update. Save your work in Mac apps first.", confirm: "Install update" })) return;
      $("update-action").disabled = true;
      const r = await api("/api/update/install", { method: "POST" });
      if (!r.ok) toast(r.error || "The update couldn't be started.", "bad");
      else toast("Installing the update. WSM opens again when it's done.");
    } else {
      await api("/api/update/check", { method: "POST" });
    }
  } catch { toast(NO_SERVICE, "bad"); }
  refreshUpdate();
};
bindSwitch("update-auto", "/api/update/auto", "Couldn't change the update setting.", refreshUpdate);

// ---------- troubleshooting ----------
$("export-report").onclick = async () => {
  const b = $("export-report"); b.disabled = true;
  try {
    const r = await api("/api/diagnostics/export", { method: "POST" });
    toast(r.ok ? `Report saved to ${r.path}` : "Couldn't save the report.", r.ok ? "ok" : "bad");
  } catch { toast(NO_SERVICE, "bad"); }
  b.disabled = false;
};

views.settings = {
  show() { refreshAutoStart(); refreshUsbDevices(); refreshResources(); refreshUpdate(); refreshIdleShutdown(); refreshDesktopWindows(); refreshUiScale(); refreshShare(); },
  hide() { resetPasswordFields(); },
};
checkStorage();
refreshUpdate();          // version in the sidebar, and the "Update" hint on Settings
