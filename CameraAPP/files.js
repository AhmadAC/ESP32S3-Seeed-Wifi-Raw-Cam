"use strict";
// files.js - gallery, BLE / Wi-Fi downloads, photo + video viewer (AVI parser), live view.

let fileList = [];
let listing = null;                 // { items: Map, resolve }
const blobCache = new Map();        // name -> Blob (small LRU)
const CACHE_LIMIT = 48 * 1024 * 1024;
let httpBroken = false;
let xfer = null;

// ---------------------------------------------------------------- CRC32 (matches firmware)
const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let i = 0; i < 256; i++) {
    let c = i;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    t[i] = c >>> 0;
  }
  return t;
})();
function crc32(u8) {
  let c = 0xffffffff;
  for (let i = 0; i < u8.length; i++) c = CRC_TABLE[(c ^ u8[i]) & 0xff] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
}

function xferBusy() { return !!xfer; }
function filesOnConnected() { httpBroken = false; live.wifiBroken = false; live.noStream = false; refreshFiles(); }
function filesOnDisconnected() {
  fileList = [];
  renderFiles();
  if (xfer) failXfer(new Error("Disconnected"));
  stopLive(true);
}

// ---------------------------------------------------------------- storage card
function renderStorage() {
  const s = cam.sto;
  if (s.kind === undefined) { setText("sto-info", "—"); return; }
  if (s.ok !== "1") { setText("sto-info", "No storage available"); $("sto-bar").style.width = "0%"; return; }
  const total = num(s.total), used = num(s.used);
  const kind = s.kind === "sd" ? "microSD card" : "Internal flash (no SD card found)";
  setText("sto-info", `${kind} · ${fmtBytes(used)} used of ${fmtBytes(total)}`);
  $("sto-bar").style.width = total ? Math.min(100, (used / total) * 100) + "%" : "0%";
  const w = cam.wifi;
  setText("http-info", transport === "wifi" ? `Connected over Wi-Fi (${wifiCam ? wifiCam.ip : w.ip}) – fast downloads`
    : w.st === "connected" && !httpBroken ? `Wi-Fi fast download available (${w.ip})`
    : httpBroken ? "Wi-Fi download failed earlier – using Bluetooth" : "Join Wi-Fi (Network tab) for much faster downloads");
}

// ---------------------------------------------------------------- listing
async function refreshFiles() {
  if (!isConnected) return;
  setText("files-status", "Loading…");
  const items = new Map();
  listing = { items };
  try {
    let start = 0;
    for (let guard = 0; guard < 60; guard++) {
      const done = await request(`ls ${start}`, lineStarts("FILES:"), 8000);
      const [total, , n] = done.slice(6).split("|").map(Number);
      start += n;
      if (n === 0 || start >= total) break;
    }
  } catch (e) {
    setText("files-status", `Could not load list: ${e.message}`);
  }
  listing = null;
  fileList = [...items.values()].sort((a, b) => (b.mtime - a.mtime) || b.name.localeCompare(a.name));
  setText("files-status", fileList.length ? `${fileList.length} file(s)` : "No photos or videos yet");
  renderFiles();
}

function filesHandleLine(line) {
  if (line.startsWith("FILE:") && listing) {
    const [name, size, mtime] = line.slice(5).split("|");
    listing.items.set(name, { name, size: num(size), mtime: num(mtime) });
    return;
  }
  if (xfer) xferHandleLine(line);
  if (line.startsWith("PHOTO:") || line.startsWith("REC:stop")) {
    if ($("tab-files")?.classList.contains("active")) setTimeout(refreshFiles, 400);
  }
}

function fmtFileDate(sec) {
  if (!sec || sec < 1700000000) return "no date";
  const tz = num(cam.sys.tz, -new Date().getTimezoneOffset());
  return new Date(sec * 1000 + tz * 60000).toISOString().replace("T", " ").slice(0, 16);
}

function renderFiles() {
  const box = $("file-list");
  if (!box) return;
  box.innerHTML = "";
  for (const f of fileList) {
    const isVid = /\.avi$/i.test(f.name);
    const row = document.createElement("div");
    row.className = "file-row";
    row.innerHTML = `<div class="file-icon">${isVid ? "🎞" : "🖼"}</div>
      <div class="file-meta"><div class="file-name">${escapeHtml(f.name)}</div>
      <div class="muted">${fmtBytes(f.size)} · ${fmtFileDate(f.mtime)}${blobCache.has(f.name) ? " · cached" : ""}</div></div>
      <div class="file-actions"></div>`;
    const actions = row.querySelector(".file-actions");
    const mk = (label, cls, fn) => { const b = document.createElement("button"); b.type = "button"; b.className = "trim-btn " + cls; b.textContent = label; b.onclick = fn; actions.appendChild(b); };
    mk("View", "", () => viewFile(f));
    mk("Save", "", () => saveFile(f));
    mk("✕", "danger", () => deleteFile(f));
    box.appendChild(row);
  }
}

async function deleteFile(f) {
  if (!confirm(`Delete ${f.name} from the camera?`)) return;
  try {
    await request(`del ${f.name}`, lineStarts("OK:del"), 5000);
    blobCache.delete(f.name);
    fileList = fileList.filter((x) => x.name !== f.name);
    renderFiles();
    requestStatus();
  } catch (e) { showToast(`Delete failed: ${e.message}`, "error"); }
}

// ---------------------------------------------------------------- downloads
function cacheBlob(name, blob) {
  blobCache.set(name, blob);
  let total = 0;
  for (const b of blobCache.values()) total += b.size;
  for (const key of blobCache.keys()) {
    if (total <= CACHE_LIMIT) break;
    total -= blobCache.get(key).size;
    blobCache.delete(key);
  }
}

function mimeFor(name) { return /\.avi$/i.test(name) ? "video/x-msvideo" : "image/jpeg"; }

async function getFileBlob(f) {
  if (blobCache.has(f.name)) return blobCache.get(f.name);
  if (xfer) throw new Error("Another transfer is running");
  showProgress(f.name, 0, f.size, "");
  try {
    let blob = null;
    const target = wifiTarget();
    const onWifi = transport === "wifi";                         // no Bluetooth to fall back to
    if (target && (onWifi || (prefs.preferHttp && !httpBroken))) {
      try { blob = await downloadHttp(f, target); }
      catch (e) {
        if (onWifi) throw e;
        httpBroken = true; appendLog("Warn", `Wi-Fi download failed (${e.message}); using Bluetooth`); showToast("Wi-Fi download blocked – using Bluetooth", "warn"); renderStorage();
      }
    }
    if (!blob) blob = await downloadBle(f);
    cacheBlob(f.name, blob);
    renderFiles();
    return blob;
  } finally {
    hideProgress();
  }
}

async function downloadHttp(f, target) {
  const url = `http://${target.ip}/dl?t=${encodeURIComponent(target.token)}&name=${encodeURIComponent(f.name)}`;
  const ctrl = new AbortController();
  const connectTimer = setTimeout(() => ctrl.abort(), 4000);
  let res;
  try { res = await fetch(url, { signal: ctrl.signal }); }
  finally { clearTimeout(connectTimer); }
  if (!res.ok) throw new Error(`HTTP ${res.status}`);
  const parts = [];
  let got = 0;
  const t0 = Date.now();
  if (res.body && res.body.getReader) {
    const reader = res.body.getReader();
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      parts.push(value);
      got += value.length;
      showProgress(f.name, got, f.size, `${fmtBytes(got / ((Date.now() - t0) / 1000 + 0.001))}/s · Wi-Fi`);
    }
  } else {
    parts.push(new Uint8Array(await res.arrayBuffer()));
    got = parts[0].length;
  }
  if (got !== f.size) throw new Error("size mismatch");
  return new Blob(parts, { type: mimeFor(f.name) });
}

function downloadBle(f) {
  return new Promise((resolve, reject) => {
    xfer = {
      name: f.name, size: f.size, buf: new Uint8Array(f.size), next: 0, startOffset: 0, accepting: false,
      retries: 0, t0: Date.now(), lastData: Date.now(), resolve, reject, watchdog: null, bytesAtStart: 0,
    };
    xfer.watchdog = setInterval(() => {
      if (!xfer) return;
      if (Date.now() - xfer.lastData > 6000) resumeXfer("stalled");
    }, 1500);
    requestChunkFrom(0);
  });
}

function requestChunkFrom(offset) {
  xfer.accepting = false;
  xfer.lastData = Date.now();
  sendCommand(`get ${xfer.name} ${offset}`).catch((e) => failXfer(e));
}

function resumeXfer(reason) {
  if (!xfer) return;
  if (++xfer.retries > 4) return failXfer(new Error("Too many retries"));
  xfer.accepting = false;                       // ignore in-flight chunks until the new GET: line arrives
  appendLog("Warn", `Transfer ${reason}, resuming at ${xfer.next}`);
  sendCommand("abort").catch(() => {});
  setTimeout(() => { if (xfer) requestChunkFrom(xfer.next); }, 400);
}

function xferHandleLine(line) {
  if (line.startsWith("GET:")) {
    const [name, off, size] = line.slice(4).split("|");
    if (name !== xfer.name) return;
    if (num(size) !== xfer.size) { xfer.size = num(size); xfer.buf = new Uint8Array(xfer.size); xfer.next = 0; }
    xfer.startOffset = num(off);
    xfer.accepting = true;
    xfer.lastData = Date.now();
    xfer.bytesAtStart = xfer.next;
  } else if (line.startsWith("GETEND:")) {
    const [name, off, size, crcHex] = line.slice(7).split("|");
    if (name !== xfer.name || !xfer.accepting) return;
    if (xfer.next < xfer.size) { resumeXfer("incomplete"); return; }
    const got = crc32(xfer.buf.subarray(num(off), num(size)));
    if (got !== parseInt(crcHex, 16)) {
      appendLog("Warn", "CRC mismatch, restarting download");
      xfer.next = 0;
      if (++xfer.retries > 2) return failXfer(new Error("Checksum failed"));
      sendCommand("abort").catch(() => {});
      setTimeout(() => { if (xfer) requestChunkFrom(0); }, 400);
      return;
    }
    finishXfer();
  } else if (line.startsWith("ERR:get|")) {
    failXfer(new Error(line.slice(8)));
  }
}

function filesOnChunk(offset, data) {
  if (!xfer || !xfer.accepting) return;
  if (offset > xfer.next) { resumeXfer("gap"); return; }     // lost data: re-request
  if (offset + data.length <= xfer.next) return;                                       // duplicate delivery
  const skip = xfer.next - offset;
  const part = data.subarray(skip);
  xfer.buf.set(part, xfer.next);
  xfer.next += part.length;
  xfer.lastData = Date.now();
  const secs = (Date.now() - xfer.t0) / 1000 + 0.001;
  const rate = (xfer.next - xfer.bytesAtStart) / secs;
  const eta = rate > 0 ? Math.ceil((xfer.size - xfer.next) / rate) : 0;
  showProgress(xfer.name, xfer.next, xfer.size, `${fmtBytes(rate)}/s · ${eta}s left · Bluetooth`);
  if (xfer.size === 0) finishXfer();
}

function finishXfer() {
  const x = xfer;
  xfer = null;
  clearInterval(x.watchdog);
  x.resolve(new Blob([x.buf], { type: mimeFor(x.name) }));
}
function failXfer(err) {
  const x = xfer;
  if (!x) return;
  xfer = null;
  clearInterval(x.watchdog);
  sendCommand("abort").catch(() => {});
  x.reject(err);
}
function cancelTransfer() { if (xfer) failXfer(new Error("Cancelled")); }

function showProgress(name, got, total, extra) {
  $("xfer-card").style.display = "block";
  setText("xfer-name", name);
  setText("xfer-extra", extra || "");
  $("xfer-bar").style.width = total ? Math.min(100, (got / total) * 100) + "%" : "0%";
  setText("xfer-count", `${fmtBytes(got)} / ${fmtBytes(total)}`);
}
function hideProgress() { $("xfer-card").style.display = "none"; }

// ---------------------------------------------------------------- save / view
async function saveFile(f) {
  try {
    const blob = await getFileBlob(f);
    await saveBlob(blob, f.name);
  } catch (e) { if (e.message !== "Cancelled") showToast(`Download failed: ${e.message}`, "error"); }
}

let viewerUrl = null;
let player = null;

async function viewFile(f) {
  try {
    const blob = await getFileBlob(f);
    openViewer(f, blob);
  } catch (e) { if (e.message !== "Cancelled") showToast(`Download failed: ${e.message}`, "error"); }
}

async function openViewer(f, blob) {
  closeViewer();
  $("viewer-modal").style.display = "flex";
  setText("viewer-title", f.name);
  $("viewer-save").onclick = () => saveBlob(blob, f.name);
  const isVid = /\.avi$/i.test(f.name);
  $("viewer-img").style.display = isVid ? "none" : "block";
  $("viewer-video").style.display = isVid ? "block" : "none";
  $("viewer-controls").style.display = isVid ? "flex" : "none";
  if (!isVid) {
    viewerUrl = URL.createObjectURL(blob);
    $("viewer-img").src = viewerUrl;
    return;
  }
  try {
    player = new AviPlayer($("viewer-video"), new Uint8Array(await blob.arrayBuffer()));
    player.onTick = (i, n) => { $("viewer-seek").max = n - 1; $("viewer-seek").value = i; setText("viewer-time", `${(i / player.fps).toFixed(1)} / ${(n / player.fps).toFixed(1)} s`); };
    player.onState = (playing) => { $("viewer-play").textContent = playing ? "⏸" : "▶"; };
    await player.showFrame(0);
    player.play();
  } catch (e) {
    showToast(`Cannot play video: ${e.message}`, "error");
  }
}

function closeViewer() {
  if (player) { player.destroy(); player = null; }
  if (viewerUrl) { URL.revokeObjectURL(viewerUrl); viewerUrl = null; }
  $("viewer-img").removeAttribute("src");
  $("viewer-modal").style.display = "none";
}
function viewerTogglePlay() { if (player) player.toggle(); }
function viewerSeek(v) { if (player) player.seek(Number(v)); }

// ---------------------------------------------------------------- MJPEG AVI player
function parseAvi(u8) {
  const dv = new DataView(u8.buffer, u8.byteOffset, u8.byteLength);
  const fourcc = (o) => String.fromCharCode(u8[o], u8[o + 1], u8[o + 2], u8[o + 3]);
  if (u8.length < 32 || fourcc(0) !== "RIFF" || fourcc(8) !== "AVI ") throw new Error("not an AVI file");
  let width = 0, height = 0, usPerFrame = 100000;
  const frames = [];

  const walk = (start, end) => {
    let p = start;
    while (p + 8 <= end) {
      const id = fourcc(p);
      const size = dv.getUint32(p + 4, true);
      const body = p + 8;
      if (id === "LIST") {
        const type = fourcc(body);
        if (type === "movi") walkMovi(body + 4, Math.min(body + size, u8.length));
        else walk(body + 4, Math.min(body + size, u8.length));
      } else if (id === "avih") {
        usPerFrame = dv.getUint32(body, true) || usPerFrame;
        width = dv.getUint32(body + 32, true);
        height = dv.getUint32(body + 36, true);
      }
      p = body + size + (size & 1);
    }
  };
  const walkMovi = (start, end) => {
    let p = start;
    while (p + 8 <= end) {
      const id = fourcc(p);
      const size = dv.getUint32(p + 4, true);
      if (/^\d\d(dc|db)$/.test(id) && p + 8 + size <= u8.length) frames.push({ off: p + 8, len: size });
      p += 8 + size + (size & 1);
    }
  };
  walk(12, u8.length);
  if (!frames.length) throw new Error("no video frames");
  return { width, height, frames, fps: 1e6 / usPerFrame };
}

class AviPlayer {
  constructor(canvas, u8) {
    const info = parseAvi(u8);
    this.u8 = u8;
    this.frames = info.frames;
    this.fps = info.fps;
    this.canvas = canvas;
    canvas.width = info.width || 320;
    canvas.height = info.height || 240;
    this.ctx = canvas.getContext("2d");
    this.index = 0;
    this.playing = false;
    this.timer = null;
    this.busy = false;
    this.onTick = null;
    this.onState = null;
  }
  async showFrame(i) {
    const fr = this.frames[i];
    const blob = new Blob([this.u8.subarray(fr.off, fr.off + fr.len)], { type: "image/jpeg" });
    const bmp = await createImageBitmap(blob);
    this.ctx.drawImage(bmp, 0, 0, this.canvas.width, this.canvas.height);
    if (bmp.close) bmp.close();
    this.index = i;
    if (this.onTick) this.onTick(i, this.frames.length);
  }
  play() {
    if (this.playing) return;
    if (this.index >= this.frames.length - 1) this.index = 0;
    this.playing = true;
    if (this.onState) this.onState(true);
    const t0 = performance.now() - (this.index / this.fps) * 1000;
    const step = async () => {
      if (!this.playing) return;
      const target = Math.floor(((performance.now() - t0) / 1000) * this.fps);
      if (target >= this.frames.length) { this.pause(); return; }
      if (!this.busy && target !== this.index) {
        this.busy = true;
        try { await this.showFrame(target); } catch (e) {}
        this.busy = false;
      }
      this.timer = requestAnimationFrame(step);
    };
    this.timer = requestAnimationFrame(step);
  }
  pause() {
    this.playing = false;
    if (this.timer) cancelAnimationFrame(this.timer);
    if (this.onState) this.onState(false);
  }
  toggle() { this.playing ? this.pause() : this.play(); }
  seek(i) { const was = this.playing; this.pause(); this.showFrame(i).then(() => { if (was) this.play(); }); }
  destroy() { this.pause(); this.onTick = this.onState = null; }
}

// ---------------------------------------------------------------- live view
// Two sources: Wi-Fi (one persistent MJPEG stream from the camera's port 81, falling back to polling /snap on old
// firmware) or the BLE video characteristic. Wi-Fi is used whenever the phone can reach the camera's HTTP server.
const live = { on: false, src: "ble", run: 0, wifiBroken: false, noStream: false, abort: null, frames: new Map(), count: 0, t0: 0, decoding: false };

function liveSource() {
  if (transport === "wifi") return "wifi";
  if (prefs.preferHttp && !live.wifiBroken && wifiTarget()) return "wifi";
  return "ble";
}

function refreshLivePlaceholder() {
  if (live.on) return;
  const src = liveSource();
  setText("live-placeholder", src === "wifi" ? "Live view streams over Wi-Fi."
    : "Live view streams over Bluetooth (a few frames per second). Add the camera to your Wi-Fi in the Network tab for smooth video.");
}

function setLiveButton(on) {
  const btn = $("live-btn");
  if (btn) btn.querySelector("span").textContent = on ? "Stop live view" : "Start live view";
  const ph = $("live-placeholder");
  if (ph) ph.style.display = on ? "none" : "flex";
}

async function toggleLive() {
  if (live.on) { await stopLive(); return; }
  if (!isConnected) return showToast("Connect first", "warn");
  live.frames.clear();
  live.count = 0;
  live.t0 = Date.now();
  live.src = liveSource();
  const run = ++live.run;
  if (live.src === "wifi") {
    live.on = true;
    setLiveButton(true);
    wifiLiveLoop(run);
    return;
  }
  if (!(num(cam.link.allow, 7) & XPORT.BLE)) {
    showToast("Bluetooth video is switched off in the Radio tab", "warn");
    return;
  }
  try {
    await setVideoNotifications(true);
    live.on = true;
    setLiveButton(true);
  } catch (e) { showToast("Could not start live view", "error"); }
}

async function stopLive(silent) {
  if (!live.on && !videoNotifyOn) return;
  live.on = false;
  live.run++;                                       // ends a running Wi-Fi loop
  if (live.abort) { try { live.abort.abort(); } catch (e) {} live.abort = null; }   // closes the MJPEG connection at once
  if (!silent && videoNotifyOn) { try { await setVideoNotifications(false); } catch (e) {} }
  setLiveButton(false);
  refreshLivePlaceholder();
  setText("live-fps", "");
}

function findHeaderEnd(b) {
  for (let i = 0; i + 3 < b.length; i++) {
    if (b[i] === 13 && b[i + 1] === 10 && b[i + 2] === 13 && b[i + 3] === 10) return i;
  }
  return -1;
}

// One persistent MJPEG connection (camera port 81): no TCP handshake and no request round trip per frame.
// Returns how many frames were received so the caller can decide whether to fall back to polling /snap.
async function wifiStreamRun(run) {
  const t = wifiTarget();
  if (!t) return 0;
  const ctrl = new AbortController();
  live.abort = ctrl;
  let frames = 0;
  let buf = new Uint8Array(0);
  const dec = new TextDecoder("latin1");
  let watchdog = 0;
  const arm = () => { clearTimeout(watchdog); watchdog = setTimeout(() => ctrl.abort(), 5000); };   // no data for 5 s: reconnect
  try {
    arm();
    const res = await fetch(`http://${t.ip}:81/stream?t=${encodeURIComponent(t.token)}`, { signal: ctrl.signal, cache: "no-store" });
    if (!res.ok || !res.body) throw new Error(`HTTP ${res.status}`);
    const reader = res.body.getReader();
    while (live.on && live.run === run) {
      const { value, done } = await reader.read();
      if (done) break;
      arm();
      const merged = new Uint8Array(buf.length + value.length);
      merged.set(buf, 0);
      merged.set(value, buf.length);
      buf = merged;
      for (;;) {
        const he = findHeaderEnd(buf);
        if (he < 0) { if (buf.length > 4096) buf = new Uint8Array(0); break; }   // lost sync: start over
        const m = /content-length:\s*(\d+)/i.exec(dec.decode(buf.subarray(0, he)));
        if (!m) { buf = buf.subarray(he + 4); continue; }
        const len = parseInt(m[1], 10);
        if (!(len > 0) || len > 400000) { buf = new Uint8Array(0); break; }
        if (buf.length < he + 4 + len) break;                                   // wait for the rest of this JPEG
        const jpg = buf.slice(he + 4, he + 4 + len);
        buf = buf.subarray(he + 4 + len);
        frames++;
        drawLiveFrame(new Blob([jpg], { type: "image/jpeg" }));                 // not awaited: frames are dropped while the decoder is busy
      }
    }
  } catch (e) { /* aborted, refused or dropped: the caller decides what happens next */ }
  clearTimeout(watchdog);
  try { ctrl.abort(); } catch (e) {}
  if (live.abort === ctrl) live.abort = null;
  return frames;
}

async function wifiLiveLoop(run) {
  let fails = 0, streamFails = 0;
  while (live.on && live.run === run) {
    const t = wifiTarget();
    if (!t) break;

    if (!live.noStream) {                            // preferred: MJPEG stream on port 81
      const got = await wifiStreamRun(run);
      if (!(live.on && live.run === run)) return;
      if (got > 0) { streamFails = 0; fails = 0; await sleep(300); continue; }
      if (++streamFails >= 2) live.noStream = true;  // older firmware or port 81 unreachable: poll /snap instead
      await sleep(250);
      continue;
    }

    try {
      const res = await fetchWithTimeout(`http://${t.ip}/snap?t=${encodeURIComponent(t.token)}&_=${Date.now()}`, 4000);
      if (!res.ok) throw new Error(`HTTP ${res.status}`);
      await drawLiveFrame(await res.blob());
      fails = 0;
    } catch (e) {
      if (++fails >= 4) break;
      await sleep(250);
      continue;
    }
    const cap = num(cam.cfg.fps, 0);                 // honour the camera's frame-rate limit
    await sleep(cap ? Math.max(0, 1000 / cap - 30) : 0);
  }
  if (live.run !== run) return;                      // stopped by the user / tab change
  // Wi-Fi did not deliver frames
  const wasBle = transport === "ble";
  await stopLive(true);
  if (wasBle) {
    live.wifiBroken = true;                          // e.g. phone and camera are on different networks
    showToast("Wi-Fi live view unreachable, using Bluetooth", "warn");
    toggleLive();
  } else {
    showToast("Live view stopped: camera not answering over Wi-Fi", "error");
  }
}

function liveOnChunk(b) {
  if (!live.on || live.src !== "ble") return;
  const dv = new DataView(b.buffer, b.byteOffset, b.byteLength);
  const frameId = dv.getUint16(4, true), idx = dv.getUint16(6, true), total = dv.getUint16(8, true), chunk = dv.getUint16(10, true);
  const payload = b.subarray(12);
  let f = live.frames.get(frameId);
  if (!f) {
    if (live.frames.size > 3) live.frames.delete(live.frames.keys().next().value);     // drop stale partial frames
    f = { total, chunk, parts: new Array(total), got: 0, len: 0 };
    live.frames.set(frameId, f);
  }
  if (f.parts[idx]) return;
  f.parts[idx] = new Uint8Array(payload);          // copy: the notification buffer may be reused
  f.got++;
  f.len += payload.length;
  if (f.got === f.total) {
    live.frames.delete(frameId);
    drawLiveFrame(new Blob(f.parts, { type: "image/jpeg" }));
  }
}

async function drawLiveFrame(blob) {
  if (live.decoding) return;                        // skip frames while the previous one decodes
  live.decoding = true;
  try {
    const bmp = await createImageBitmap(blob);
    const cv = $("live-canvas");
    if (cv.width !== bmp.width) { cv.width = bmp.width; cv.height = bmp.height; }
    cv.getContext("2d").drawImage(bmp, 0, 0);
    if (bmp.close) bmp.close();
    live.count++;
    const s = (Date.now() - live.t0) / 1000;
    if (live.count % 5 === 0) setText("live-fps", `${(live.count / s).toFixed(1)} fps · ${live.src === "wifi" ? "Wi-Fi" : "Bluetooth"}`);
  } catch (e) {}
  live.decoding = false;
}
