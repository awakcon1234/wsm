"use strict";
// Agent jobs view: the MCP job tool's background jobs with their live output (jobs.js, shared with
// wsm remote; wsmd serves it from the remote page's folder). Uses the globals from app.js.

(() => {
  const request = (method, path, body) =>
    apiRaw(path, method === "POST"
      ? { method, headers: { "Content-Type": "application/json" }, body: JSON.stringify(body ?? {}) }
      : {});
  if (!window.WsmJobs) return;   // an older service that doesn't serve jobs.js
  const view = WsmJobs.mount($("jobs-root"), {
    request,
    buttonClass: "btn small",
    dangerClass: "danger",
    confirm: ({ title, body, action, danger }) => ask({ title, body, confirm: action, danger }),
    toast: (msg) => toast(msg),
    // The navigation shows how many are running, also while another view is open.
    onSummary: ({ running }) => {
      const m = $("nav-jobs-meta");
      m.textContent = running ? `${running} running` : "";
      m.dataset.tone = running ? "accent" : "";
    },
  });
  views.jobs = { show: () => view.show(), hide: () => view.hide() };
  if (state.view === "jobs") view.show();
})();
