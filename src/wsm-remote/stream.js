// WSM Remote: the video path. Everything that turns the viewer WebSocket's binary messages into
// pixels lives here; app.js only positions `renderer.el` and maps input onto `renderer.remote`.
//
//   const r = createRenderer(container, { onSize, onStats, onView });
//   r.el                 the element showing the desktop (a <canvas> today; may become a <video>)
//   r.remote             { w, h } of the Mac's framebuffer: the coordinate space of pointer events
//   r.handleBinary(buf)  a binary WebSocket message
//   r.handleText(msg)    a parsed text message; returns true when it was a stream message
//   r.resize(w, h)       set the decoded picture's pixel size
//   r.reset()            a new connection: forget queued work
//   r.destroy()          remove the element
//   r.wireCodec(pref, fps)  what to ask the server for: "h264" when pref is "auto"/"h264" and this
//                        browser can decode it (WebCodecs, or MSE on plain http), else "jpeg"
//   r.codecInfo          { codec, encoder, hw, decoder } of the running stream
//   r.redraw()           start the picture again: a new decoder and an IDR frame, the whole screen
//
// Callbacks: onSize({ w, h, sw, sh }) when the remote or stream size changes, onStats({ fps, kbps,
// enc_ms, ... }) once a second from the server with this browser's own numbers added (rx_fps,
// shown_fps, stalls, resets, dec_queue: see clientStats), onView(el) if the element is ever replaced,
// send(obj) to send a viewer message (H.264 asks for IDR frames), onCodecReady() once the
// browser's H.264 support is known (send the config again: wireCodec may answer differently).
//
// Wire format (JPEG/PNG tiles):
//   binary  [1][x u16le][y u16le][w u16le][h u16le][fmt u8: 0 jpeg, 1 png] image bytes
//           [2]                                                            end of frame
//           [3][flags: bit0 IDR][w u16le][h u16le][ts u32le] H.264 access unit (h264.js)
//   text    { t: "size", w, h, sw, sh }   framebuffer size and the (scaled) stream size
//           { t: "stats", fps, kbps, enc_ms, codec, bitrate, and for H.264: cap_fps (screen
//             updates from the Mac), new_fps (frames that had a change), grab_ms, send_ms,
//             lat_ms (update arriving -> frame sent), target_fps }
//           { t: "codec", codec, encoder, hw, w, h, error }   the server's stream format

export function createRenderer(container, callbacks = {}) {
  const { onSize, onStats, onView, send, onCodecReady } = callbacks;

  const canvas = document.createElement("canvas");
  canvas.className = "view";
  canvas.width = 16;
  canvas.height = 9;
  container.prepend(canvas);
  const ctx = canvas.getContext("2d", { alpha: false, desynchronized: true });

  const remote = { w: 0, h: 0 };
  let drawChain = Promise.resolve();
  let generation = 0;

  // ---- H.264 (h264.js, a plain script that defines window.WsmH264)
  let h264Mode = null;            // null: still checking; "": not available; "webcodecs" | "mse"
  let h264Failed = false;         // the server could not encode it: stay on JPEG
  let player = null;
  let fps = 60;
  const codecInfo = { codec: "jpeg", encoder: "", hw: false, decoder: "" };
  if (window.WsmH264) {
    window.WsmH264.support().then((m) => { h264Mode = m; if (onCodecReady) onCodecReady(); }, () => { h264Mode = ""; });
  } else h264Mode = "";
  function wireCodec(pref, wantFps) {
    if (wantFps) { fps = wantFps; if (player) player.setFps(fps); }
    if (pref === "jpeg" || h264Failed || !h264Mode) return "jpeg";
    return "h264";
  }
  function dropPlayer() {
    if (player) { const s = player.stats(); past.resets += s.resets; past.stalls += s.stalls; player.destroy(); player = null; }
    prev = null;
  }

  // What this browser did with the stream, per second (shown next to the server's numbers):
  // rx_fps frames received, shown_fps frames drawn, and since the page opened: stalls (frames
  // arriving, none shown for a second) and resets (the decoder started again).
  const past = { resets: 0, stalls: 0 };
  let prev = null, jpegFrames = 0;
  function clientStats() {
    const now = performance.now();
    const s = player ? player.stats() : { received: jpegFrames, shown: jpegFrames, dropped: 0, resets: 0, stalls: 0, queue: 0, lag: 0, lastReset: "" };
    const out = { resets: past.resets + s.resets, stalls: past.stalls + s.stalls, dec_queue: s.queue, last_reset: s.lastReset || "" };
    if (player && h264Mode === "mse") out.buffer_ms = Math.round(s.lag * 1000);
    if (prev && now > prev.at) {
      const k = 1000 / (now - prev.at);
      out.rx_fps = Math.max(0, (s.received - prev.received) * k);
      out.shown_fps = Math.max(0, (s.shown - prev.shown) * k);
    }
    prev = { at: now, received: s.received, shown: s.shown };
    return out;
  }

  // "Redraw screen": everything anew. A new decoder and an IDR frame (H.264), the whole screen
  // again (tiles).
  function redraw() {
    if (player) player.reset();
    else if (send && codecInfo.codec === "h264") send({ t: "key" });
    if (send) send({ t: "refresh" });
  }

  function resize(w, h) {
    if (!w || !h || (canvas.width === w && canvas.height === h)) return;
    canvas.width = w;
    canvas.height = h;
    ctx.fillStyle = "#000";
    ctx.fillRect(0, 0, w, h);
  }

  function handleText(m) {
    switch (m.t) {
      case "size":
        remote.w = m.w;
        remote.h = m.h;
        resize(m.sw, m.sh);
        if (onSize) onSize({ w: m.w, h: m.h, sw: m.sw, sh: m.sh });
        return true;
      case "stats":
        if (onStats) onStats(Object.assign({ decoder: codecInfo.decoder, encoder: codecInfo.encoder, hw: codecInfo.hw }, m, clientStats()));
        return true;
      case "codec":
        codecInfo.codec = m.codec;
        codecInfo.encoder = m.encoder || "";
        codecInfo.hw = !!m.hw;
        if (m.codec !== "h264") {
          dropPlayer();
          codecInfo.decoder = "";
          if (m.error) h264Failed = true;
        }
        return true;
    }
    return false;
  }

  function handleBinary(buf) {
    const d = new DataView(buf);
    if (d.byteLength >= 10 && d.getUint8(0) === 3) {
      if (!player && h264Mode) {
        player = window.WsmH264.create({
          canvas, mode: h264Mode,
          requestKey: () => { if (send) send({ t: "key" }); },
          onError: (msg) => console.warn("H.264:", msg),
          // Nothing could be shown, again and again: this browser can't play the stream after
          // all. JPEG tiles for the rest of the session.
          onGiveUp: (why) => {
            console.warn("H.264 gave up (" + why + "); using JPEG tiles");
            h264Failed = true;
            dropPlayer();
            codecInfo.decoder = "";
            if (onCodecReady) onCodecReady();
          },
        });
        player.setFps(fps);
        codecInfo.decoder = h264Mode;
      }
      if (player) player.push(buf);
      return;
    }
    if (d.byteLength >= 1 && d.getUint8(0) === 2) { jpegFrames++; return; }   // end of frame
    if (d.byteLength < 10 || d.getUint8(0) !== 1) return;
    const x = d.getUint16(1, true), y = d.getUint16(3, true);
    const type = d.getUint8(9) ? "image/png" : "image/jpeg";
    const gen = generation;
    // Decode at once (in parallel); draw strictly in arrival order.
    const bmp = createImageBitmap(new Blob([new Uint8Array(buf, 10)], { type }));
    drawChain = drawChain
      .then(() => bmp)
      .then((b) => { if (gen === generation) ctx.drawImage(b, x, y); b.close(); })
      .catch(() => {});
  }

  function reset() {
    generation++;
    drawChain = Promise.resolve();
    dropPlayer();   // a new connection starts with a new IDR frame
  }

  function destroy() {
    reset();
    canvas.remove();
  }

  const renderer = { el: canvas, remote, handleBinary, handleText, resize, reset, destroy, wireCodec, codecInfo, redraw };
  if (onView) onView(canvas);
  return renderer;
}
