"use strict";
// H.264 player for wsm remote. Plain script: defines window.WsmH264.
//
// Wire format (binary WebSocket message type 3, see remote_server.cpp h264_loop):
//   [3][flags: bit0 = IDR][w u16le][h u16le][ts u32le ms][Annex B access unit]
//
// Two decoders, both drawing into the page's <canvas>:
//   - WebCodecs (VideoDecoder): each frame is drawn the moment it is decoded. Browsers offer it
//     only in secure contexts (https://, or http://localhost / 127.0.0.1).
//   - Media Source Extensions: for plain http:// on a LAN/VPN address. The access units are
//     packed into fragmented MP4 here; a hidden <video> plays them and each new video frame is
//     copied to the canvas. Playback is kept at the live edge by playing a little faster; far
//     behind, the player starts again from a new IDR frame.
// Both recover from anything by starting again (see create): a picture can't stay frozen.
(function () {
  // ------------------------------------------------------------------ Annex B helpers
  function splitNals(u8) {
    const nals = [];
    let i = 0, start = -1;
    const n = u8.length;
    while (i + 2 < n) {
      if (u8[i] === 0 && u8[i + 1] === 0 && u8[i + 2] === 1) {
        if (start >= 0) {
          let end = i;
          if (end > start && u8[end - 1] === 0) end--;   // 4-byte start code
          nals.push(u8.subarray(start, end));
        }
        i += 3;
        start = i;
      } else i++;
    }
    if (start >= 0 && start < n) nals.push(u8.subarray(start, n));
    return nals;
  }
  const nalType = (nal) => nal[0] & 0x1f;
  const hex2 = (v) => v.toString(16).padStart(2, "0");
  function codecString(sps) { return "avc1." + hex2(sps[1]) + hex2(sps[2]) + hex2(sps[3]); }

  // ------------------------------------------------------------------ fragmented MP4
  function u32(v) { return [(v >>> 24) & 255, (v >>> 16) & 255, (v >>> 8) & 255, v & 255]; }
  function u16(v) { return [(v >>> 8) & 255, v & 255]; }
  function str(s) { return Array.from(s, (c) => c.charCodeAt(0)); }
  function box(type, ...parts) {
    let len = 8;
    const arrs = parts.map((p) => (p instanceof Uint8Array ? p : Uint8Array.from(p)));
    for (const a of arrs) len += a.length;
    const out = new Uint8Array(len);
    out.set(u32(len), 0);
    out.set(str(type), 4);
    let o = 8;
    for (const a of arrs) { out.set(a, o); o += a.length; }
    return out;
  }
  const MATRIX = [0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x40, 0, 0, 0];
  function initSegment(sps, pps, w, h) {
    const ftyp = box("ftyp", str("isom"), u32(0x200), str("isom"), str("iso6"), str("avc1"), str("mp41"));
    const mvhd = box("mvhd", u32(0), u32(0), u32(0), u32(1000), u32(0), u32(0x00010000), u16(0x0100), u16(0), u32(0), u32(0),
                     MATRIX, new Array(24).fill(0), u32(2));
    const tkhd = box("tkhd", u32(3), u32(0), u32(0), u32(1), u32(0), u32(0), u32(0), u32(0), u16(0), u16(0), u16(0), u16(0),
                     MATRIX, u32(w << 16), u32(h << 16));
    const mdhd = box("mdhd", u32(0), u32(0), u32(0), u32(1000), u32(0), u16(0x55c4), u16(0));
    const hdlr = box("hdlr", u32(0), u32(0), str("vide"), u32(0), u32(0), u32(0), str("VideoHandler"), [0]);
    const avcC = box("avcC", [1, sps[1], sps[2], sps[3], 0xff, 0xe1], u16(sps.length), sps, [1], u16(pps.length), pps);
    const avc1 = box("avc1", [0, 0, 0, 0, 0, 0], u16(1), new Array(16).fill(0), u16(w), u16(h), u32(0x00480000), u32(0x00480000),
                     u32(0), u16(1), new Array(32).fill(0), u16(0x18), u16(0xffff), avcC);
    const stbl = box("stbl", box("stsd", u32(0), u32(1), avc1), box("stts", u32(0), u32(0)), box("stsc", u32(0), u32(0)),
                     box("stsz", u32(0), u32(0), u32(0)), box("stco", u32(0), u32(0)));
    const minf = box("minf", box("vmhd", u32(1), u16(0), u16(0), u16(0), u16(0)),
                     box("dinf", box("dref", u32(0), u32(1), box("url ", u32(1)))), stbl);
    const moov = box("moov", mvhd, box("trak", tkhd, box("mdia", mdhd, hdlr, minf)),
                     box("mvex", box("trex", u32(0), u32(1), u32(1), u32(0), u32(0), u32(0))));
    const out = new Uint8Array(ftyp.length + moov.length);
    out.set(ftyp, 0); out.set(moov, ftyp.length);
    return out;
  }
  function mediaSegment(seq, dts, dur, key, nals) {
    let size = 0;
    for (const n of nals) size += 4 + n.length;
    const mdatBody = new Uint8Array(size);
    let o = 0;
    for (const n of nals) { mdatBody.set(u32(n.length), o); mdatBody.set(n, o + 4); o += 4 + n.length; }
    const flags = key ? 0x02000000 : 0x01010000;
    const make = (offset) => box("moof", box("mfhd", u32(0), u32(seq)),
      box("traf", box("tfhd", u32(0x020000), u32(1)),
        box("tfdt", u32(0x01000000), u32(Math.floor(dts / 0x100000000)), u32(dts >>> 0)),
        box("trun", u32(0x000701), u32(1), u32(offset), u32(dur), u32(size), u32(flags))));
    const moof = make(0);
    const moofFinal = make(moof.length + 8);
    const mdat = box("mdat", mdatBody);
    const out = new Uint8Array(moofFinal.length + mdat.length);
    out.set(moofFinal, 0); out.set(mdat, moofFinal.length);
    return out;
  }

  // ------------------------------------------------------------------ the player
  function hasWebCodecs() { return typeof window.VideoDecoder === "function" && window.isSecureContext; }
  function mseClass() { return window.ManagedMediaSource || window.MediaSource || null; }

  // Can this browser show the stream? Resolves "webcodecs", "mse" or "" (use JPEG tiles).
  async function support() {
    if (hasWebCodecs()) {
      try {
        const r = await VideoDecoder.isConfigSupported({ codec: "avc1.640028", optimizeForLatency: true });
        if (r && r.supported) return "webcodecs";
      } catch (e) { /* fall through */ }
    }
    const M = mseClass();
    if (M && M.isTypeSupported && M.isTypeSupported('video/mp4; codecs="avc1.640028"')) return "mse";
    return "";
  }

  // opts: { canvas, mode ("webcodecs"|"mse"), requestKey(), onFrame(w, h), onError(msg), onGiveUp(why) }
  //
  // Recovery. Whatever goes wrong (a decoder error, a SourceBuffer that refuses data, a hole in
  // the MSE timeline, a decoder that silently stops), the answer is the same and always works:
  // reset() throws the decoder / MediaSource away, a new one starts from a new IDR frame. A
  // watchdog calls it when frames keep arriving but none was shown for a second, so the picture
  // can't stay frozen. Each reset is counted (stats); several in a row without a single frame
  // shown end in onGiveUp (the page then asks the server for JPEG tiles).
  function create(opts) {
    const canvas = opts.canvas;
    const ctx = canvas.getContext("2d", { alpha: false, desynchronized: true });
    const mode = opts.mode;
    let destroyed = false, haveKey = false, width = 0, height = 0;
    let lastDecodeMs = 0, frameDur = 16;
    // Counters (stats): access units received, shown, thrown away (no IDR yet / decoder behind).
    let received = 0, shown = 0, dropped = 0, resets = 0, stalls = 0, lastReset = "";
    let lastShownAt = 0;          // performance.now() of the last frame drawn
    let waitingSince = 0;         // the first access unit taken since then (0: none)
    let waitingCount = 0;         // access units taken since the last frame drawn
    let resetAt = 0;              // the last reset
    let failedResets = 0;         // resets in a row with nothing shown after them
    let keyAskedAt = 0;

    const requestKey = () => { keyAskedAt = performance.now(); if (opts.requestKey) opts.requestKey(); };
    const sized = (w, h) => {
      if (canvas.width !== w || canvas.height !== h) { canvas.width = w; canvas.height = h; }
      if (w !== width || h !== height) { width = w; height = h; if (opts.onFrame) opts.onFrame(w, h); }
    };
    const presented = () => {
      shown++;
      lastShownAt = performance.now();
      waitingSince = 0; waitingCount = 0; failedResets = 0;
    };

    // ---- WebCodecs
    let dec = null, decCodec = "";
    function closeDecoder() {
      if (dec) { const d = dec; dec = null; try { d.close(); } catch (e) {} }
    }
    function newDecoder(codec) {
      closeDecoder();
      decCodec = codec;
      const mine = new VideoDecoder({
        output: (frame) => {
          if (destroyed || mine !== dec) { frame.close(); return; }   // a decoder already replaced
          sized(frame.displayWidth, frame.displayHeight);
          ctx.drawImage(frame, 0, 0);
          frame.close();
          presented();
        },
        error: (e) => { if (mine === dec) reset("decoder error: " + String(e && e.message || e)); },
      });
      dec = mine;
      dec.configure({ codec, optimizeForLatency: true, hardwareAcceleration: "no-preference" });
    }

    // ---- MSE
    let video = null, ms = null, sb = null, queue = [], seq = 1, dts = 0, initKey = "", url = "", chase = 0;
    let keyTimes = [];            // where the appended IDR frames are on the video's timeline (s)
    let overlayObs = null;        // keeps the <video> on top of the canvas
    function mseSetup() {
      const M = mseClass();
      const myVideo = video = document.createElement("video");
      video.muted = true; video.playsInline = true; video.autoplay = true; video.disableRemotePlayback = true;
      // The <video> itself is the picture, laid exactly over the canvas (same class, same
      // transform). A hidden or off-screen one gets throttled or paused by the browser (muted
      // autoplay power saving): ~33 of 60 frames shown. Drawing it into the canvas also cost a copy.
      const follow = () => {
        myVideo.className = canvas.className;
        myVideo.style.transform = canvas.style.transform;
        myVideo.style.width = canvas.style.width || canvas.width + "px";
        myVideo.style.height = canvas.style.height || canvas.height + "px";
      };
      video.style.objectFit = "fill";
      follow();
      canvas.after(video);
      overlayObs = new MutationObserver(follow);
      overlayObs.observe(canvas, { attributes: true, attributeFilter: ["style", "class", "width", "height"] });
      const mySource = ms = new M();
      ms.addEventListener("sourceopen", () => {
        if (mySource !== ms) return;
        try {
          // A live stream (no end): browsers then show frames as they come instead of buffering ahead.
          try { ms.duration = Infinity; } catch (e) {}
          sb = ms.addSourceBuffer('video/mp4; codecs="avc1.640028"');
          sb.mode = "segments";
          sb.addEventListener("updateend", pump);
          sb.addEventListener("error", () => { if (mySource === ms) reset("MSE buffer error"); });
        } catch (e) { reset("MSE: " + e.message); return; }
        pump();
      });
      video.addEventListener("error", () => { if (myVideo === video) reset("video error: " + (video.error ? video.error.message || video.error.code : "?")); });
      if (window.ManagedMediaSource && M === window.ManagedMediaSource) video.srcObject = ms;
      else { url = URL.createObjectURL(ms); video.src = url; }
      const draw = () => {
        if (destroyed || myVideo !== video) return;
        if (video.videoWidth) { sized(video.videoWidth, video.videoHeight); presented(); }
        if (video.requestVideoFrameCallback) video.requestVideoFrameCallback(draw);
        else requestAnimationFrame(draw);
      };
      if (video.requestVideoFrameCallback) video.requestVideoFrameCallback(draw); else requestAnimationFrame(draw);
      // Stay at the live edge: play faster when a little behind. Far behind (the page was busy
      // or hidden, a slow device): start again from a new IDR frame, which is at once.
      chase = setInterval(() => {
        if (destroyed || myVideo !== video || !video.buffered.length) return;
        const end = video.buffered.end(video.buffered.length - 1);
        const lag = end - video.currentTime;
        if (lag > 1 && !document.hidden) { reset("behind by " + lag.toFixed(1) + " s"); return; }
        video.playbackRate = lag > 0.5 ? 2 : lag > 0.15 ? 1.5 : lag > 0.06 ? 1.1 : 1;
        if (video.paused && !document.hidden) video.play().catch(() => {});
        // Keep the buffer small (memory). Old video can only go up to an IDR frame: removing
        // an IDR frame removes every frame after it too, and the stream has them only on request
        // (dropping "what is behind the playhead" emptied the whole buffer after 20 s of video
        // and froze the picture for good). So: ask for one every few seconds of video, and once
        // it plays, drop all that came before it.
        const lastKey = keyTimes.length ? keyTimes[keyTimes.length - 1] : 0;
        const now = performance.now();
        if (dts / 1000 - lastKey > 8 && now - keyAskedAt > 2000) requestKey();
        if (sb && !sb.updating && keyTimes.length > 1 && video.currentTime > lastKey + 0.25 && video.buffered.start(0) < lastKey - 0.05) {
          try { sb.remove(0, lastKey - 0.0005); keyTimes = [lastKey]; } catch (e) {}
        }
      }, 50);
    }
    function mseTeardown() {
      clearInterval(chase); chase = 0;
      const v = video, u = url;
      video = null; ms = null; sb = null; url = ""; queue = []; initKey = ""; seq = 1; dts = 0; keyTimes = [];
      if (overlayObs) { overlayObs.disconnect(); overlayObs = null; }
      // Leave the last picture on the canvas under it, so a reset or a switch to JPEG doesn't blink.
      if (v && v.videoWidth) { try { sized(v.videoWidth, v.videoHeight); ctx.drawImage(v, 0, 0); } catch (e) {} }
      if (v) { try { v.pause(); v.removeAttribute("src"); v.srcObject = null; v.load(); } catch (e) {} v.remove(); }
      if (u) URL.revokeObjectURL(u);
    }
    // One queued item at a time into the SourceBuffer. A frame gets its place on the timeline
    // only here, when it really is appended: frames that were thrown away leave no hole (the
    // player stops at a hole for good; that was the frozen picture after a busy moment).
    function pump() {
      if (!sb || sb.updating || !queue.length || !ms || ms.readyState !== "open") return;
      const item = queue.shift();
      try {
        if (item.init) sb.appendBuffer(item.init);
        else {
          sb.appendBuffer(mediaSegment(seq++, dts, item.dur, item.key, item.nals));
          if (item.key) keyTimes.push(dts / 1000);
          dts += item.dur;
        }
      } catch (e) { reset("MSE append: " + e.message); }
    }

    // Everything new: the decoder / MediaSource, and an IDR frame to start from.
    function reset(why) {
      if (destroyed) return;
      resets++; lastReset = why || "";
      if (why && why !== "redraw" && opts.onError) opts.onError(why);
      if (why !== "redraw") failedResets++;   // back to 0 with the next frame shown
      resetAt = performance.now();
      waitingSince = 0; waitingCount = 0;
      haveKey = false;
      if (mode === "webcodecs") closeDecoder(); else mseTeardown();
      if (failedResets >= 5 && opts.onGiveUp) { opts.onGiveUp(why || "no picture"); return; }
      requestKey();
    }

    // The canvas itself can lose its drawing context (GPU reset): what was decoded since is not
    // on screen. Start again once it is back.
    canvas.addEventListener("contextrestored", () => reset("canvas restored"));
    const onVisible = () => {
      if (destroyed || document.hidden) return;
      // MSE: the browser pauses a hidden video; what queued up meanwhile is old. Back to live.
      if (mode === "mse" && video) reset("tab shown");
    };
    document.addEventListener("visibilitychange", onVisible);

    // Frames keep arriving but none is shown: stuck. (A hidden tab shows nothing by design.)
    const watchdog = setInterval(() => {
      if (destroyed || document.hidden) { waitingSince = 0; waitingCount = 0; return; }
      const now = performance.now();
      if (!haveKey) {
        // Waiting for an IDR frame that doesn't come (the request was lost, the socket changed).
        if (received > 0 && now - keyAskedAt > 1500 && now - lastShownAt > 1500) requestKey();
        return;
      }
      if (waitingSince && waitingCount >= 2 && now - waitingSince > 1000 && now - resetAt > 1000) {
        stalls++;
        reset("stalled: " + waitingCount + " frames in, none shown for " + Math.round(now - Math.max(waitingSince, lastShownAt)) + " ms");
      }
    }, 250);

    function push(buf) {
      if (destroyed) return;
      const dv = new DataView(buf);
      const key = (dv.getUint8(1) & 1) === 1;
      const w = dv.getUint16(2, true), h = dv.getUint16(4, true);
      const ts = dv.getUint32(6, true);
      const data = new Uint8Array(buf, 10);
      received++;
      if (!haveKey && !key) { dropped++; if (!keyAskedAt) requestKey(); return; }   // wait for an IDR frame
      const t0 = performance.now();
      if (mode === "webcodecs") {
        if (key) {
          const sps = splitNals(data).find((n) => nalType(n) === 7);
          const codec = sps ? codecString(sps) : "avc1.640028";
          if (!dec || dec.state !== "configured" || codec !== decCodec) {
            try { newDecoder(codec); } catch (e) { reset("decoder: " + (e.message || e)); return; }
          }
        }
        if (!dec || dec.state !== "configured") { dropped++; reset("decoder closed"); return; }
        haveKey = true;
        // A decoder far behind (slow device, a burst after a busy moment): start again from a
        // new IDR frame instead of showing ever older frames. (Over half a second of frames: a
        // hardware decoder takes a quarter of a second to start, with frames queueing meanwhile.)
        if (dec.decodeQueueSize > Math.max(12, Math.round(600 / frameDur))) { dropped++; reset("decoder behind"); return; }
        try {
          dec.decode(new EncodedVideoChunk({ type: key ? "key" : "delta", timestamp: ts * 1000, data }));
        } catch (e) { dropped++; reset("decode: " + (e.message || e)); return; }
      } else {
        if (document.hidden) { dropped++; haveKey = false; keyAskedAt = 0; return; }   // paused by the browser: nothing to queue for
        const nals = splitNals(data);
        const sps = nals.find((n) => nalType(n) === 7), pps = nals.find((n) => nalType(n) === 8);
        if (!video) mseSetup();
        if (key && sps && pps) {
          const k = Array.from(sps).join(",") + "|" + Array.from(pps).join(",") + "|" + w + "x" + h;
          if (k !== initKey) { initKey = k; queue.push({ init: initSegment(sps, pps, w, h) }); }
        }
        if (!initKey) { dropped++; requestKey(); return; }   // an IDR frame without its SPS/PPS
        haveKey = true;
        const media = nals.filter((n) => { const t = nalType(n); return t !== 7 && t !== 8 && t !== 9; });
        queue.push({ key, nals: media, dur: frameDur });
        // The browser can't keep up (or the page was busy for a moment): start again, live.
        if (queue.length > Math.max(30, Math.round(500 / frameDur))) { dropped += queue.length; reset("append queue full"); return; }
        pump();
      }
      if (!waitingSince) waitingSince = t0;
      waitingCount++;
      lastDecodeMs = performance.now() - t0;
    }

    function setFps(fps) { frameDur = Math.max(1, Math.round(1000 / Math.max(1, Math.min(120, fps)))); }

    function destroy() {
      destroyed = true;
      clearInterval(watchdog);
      document.removeEventListener("visibilitychange", onVisible);
      closeDecoder();
      mseTeardown();
    }

    return {
      mode, push, destroy, setFps,
      reset: () => reset("redraw"),
      stats: () => ({
        received, shown, dropped, resets, stalls, lastReset, submitMs: lastDecodeMs,
        frames: shown, queue: dec ? dec.decodeQueueSize : queue.length,
        lag: video && video.buffered.length ? video.buffered.end(video.buffered.length - 1) - video.currentTime : 0,
      }),
    };
  }

  window.WsmH264 = { support, create };
})();
