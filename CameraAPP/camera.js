"use strict";
// camera.js - device state, protocol replies and the Camera / Network / Radio / Device tabs.

const FRAME_SIZES = [
  "160 × 120", "320 × 240 (QVGA, watch default)", "400 × 296", "640 × 480 (VGA)",
  "800 × 600", "1024 × 768", "1280 × 1024", "1600 × 1200 (UXGA)",
];
const XPORT = { RAW: 1, ESPNOW: 2, BLE: 4 };

const cam = { sys: {}, link: {}, wifi: {}, sto: {}, cfg: {}, clockEpoch: 0, clockAt: 0, scan: [], lastStatusAt: 0 };
const prefs = {
  autoTime: true,
  preferHttp: true,
  autoWifi: true,
  load() {
    try { Object.assign(this, JSON.parse(localStorage.getItem("pycam_prefs") || "{}")); } catch (e) {}
  },
  save() {
    try { localStorage.setItem("pycam_prefs", JSON.stringify({ autoTime: this.autoTime, preferHttp: this.preferHttp, autoWifi: this.autoWifi })); } catch (e) {}
  },
};

const $ = (id) => document.getElementById(id);
const num = (v, d = 0) => { const n = Number(v); return Number.isFinite(n) ? n : d; };

function parseKV(s) {
  const o = {};
  for (const part of s.split("|")) {
    const i = part.indexOf("=");
    if (i > 0) o[part.slice(0, i)] = part.slice(i + 1);
  }
  return o;
}
function hexToText(hex) {
  if (!hex) return "";
  try { return new TextDecoder().decode(hexToBytes(hex)); } catch (e) { return ""; }
}
function textToHex(text) { return bytesToHexCompact(new TextEncoder().encode(text)); }
function fmtBytes(n) {
  n = Number(n) || 0;
  if (n >= 1073741824) return (n / 1073741824).toFixed(2) + " GB";
  if (n >= 1048576) return (n / 1048576).toFixed(1) + " MB";
  if (n >= 1024) return (n / 1024).toFixed(0) + " KB";
  return n + " B";
}
function fmtDuration(ms) {
  const s = Math.floor(ms / 1000);
  return `${String(Math.floor(s / 60)).padStart(2, "0")}:${String(s % 60).padStart(2, "0")}`;
}
function setText(id, text) { const el = $(id); if (el && el.textContent !== text) el.textContent = text; }
function setChecked(id, v) { const el = $(id); if (el) el.checked = !!v; }
function setValue(id, v) {
  const el = $(id);
  if (el && document.activeElement !== el && String(el.value) !== String(v)) el.value = v;
}

// ---------------------------------------------------------------- protocol replies
function camHandleLine(line) {
  const i = line.indexOf(":");
  const tag = i > 0 ? line.slice(0, i) : line;
  const rest = i > 0 ? line.slice(i + 1) : "";

  switch (tag) {
    case "SYS":
      cam.sys = parseKV(rest);
      cam.clockEpoch = num(cam.sys.time);
      cam.clockAt = Date.now();
      cam.lastStatusAt = Date.now();
      break;
    case "LINK": cam.link = parseKV(rest); break;
    case "WIFI":
      cam.wifi = parseKV(rest);
      cam.wifi.ssidText = hexToText(cam.wifi.ssid);
      // The camera is on a router: remember where, so Wi-Fi can be used later without Bluetooth.
      if (cam.wifi.st === "connected" && cam.wifi.ip && cam.wifi.token) {
        rememberCamera({ ip: cam.wifi.ip, token: cam.wifi.token, host: cam.wifi.host, name: cam.sys.name || currentDeviceName });
      }
      break;
    case "STO": cam.sto = parseKV(rest); break;
    case "CFG": cam.cfg = parseKV(rest); break;
    case "STEND": renderAll(); break;
    case "NAME":
      currentDeviceName = rest;
      setText("device-name", rest);
      break;
    case "REBOOT":
      expectReboot = true;
      showToast("Camera is restarting…", "info");
      // Over Wi-Fi nothing tells us the link is gone: end the session now so the reconnect loop takes over.
      if (transport === "wifi") setTimeout(() => { if (transport === "wifi") cleanupSession(); }, 1200);
      break;
    case "PHOTO": {
      const [name, bytes, dims] = rest.split("|");
      showToast(`Photo saved: ${name}`, "success");
      setText("last-capture", `📷 ${name} · ${dims} · ${fmtBytes(bytes)}`);
      break;
    }
    case "REC": {
      const p = rest.split("|");
      if (p[0] === "start") {
        cam.sys.rec = "1";
        cam.sys.recms = "0";
        cam.clockAt = Date.now();
        cam.recStartedAt = Date.now();
        setText("last-capture", `⏺ Recording ${p[1]} (${p[2]}×${p[3]})`);
        showToast("Recording started", "success");
      } else if (p[0] === "stop") {
        cam.sys.rec = "0";
        setText("last-capture", `🎞 ${p[1]} · ${p[2]} frames · ${fmtDuration(num(p[3]))} · ${fmtBytes(p[4])} (${p[5] || "stopped"})`);
        showToast(`Video saved: ${p[1]}`, "success");
      }
      renderCapture();
      break;
    }
    case "WIFIEV": {
      const p = rest.split("|");
      const msg = { connecting: "Wi-Fi: connecting…", connected: `Wi-Fi connected (${p[1] || ""})`,
                    failed: "Wi-Fi: could not connect", lost: "Wi-Fi link lost, retrying…", disconnected: "Wi-Fi disconnected" }[p[0]];
      if (msg) showToast(msg, p[0] === "failed" ? "error" : p[0] === "connected" ? "success" : "info");
      if (isConnected) requestStatus();
      break;
    }
    case "WSCAN": {
      const [hex, rssi, ch, enc] = rest.split("|");
      cam.scan.push({ ssid: hexToText(hex), rssi: num(rssi), ch: num(ch), secure: enc === "1" });
      break;
    }
    case "WSCANEND":
      cam.scan.sort((a, b) => b.rssi - a.rssi);
      renderScan();
      setText("wifi-scan-btn-label", "Scan");
      break;
    case "TIME": {
      const kv = parseKV(rest);
      showToast(`Camera clock set (${kv.src || "?"})`, "success");
      requestStatus();
      break;
    }
    case "ERR": {
      const [cmd, ...msg] = rest.split("|");
      if (!["get", "ls"].includes(cmd)) showToast(`${cmd}: ${msg.join("|")}`, "error");
      break;
    }
    default: break;
  }
}

function requestStatus() { return sendCommand("status").catch(() => {}); }

async function camOnConnected() {
  try {
    await request("hello", lineStarts("STEND"), 6000);
  } catch (e) {
    appendLog("Warn", "No hello reply - is this a pyCAM with the new firmware?");
    showToast("Camera did not answer - firmware update needed?", "warn");
    return;
  }
  if (prefs.autoTime) syncTimeNow(true);
  if (typeof filesOnConnected === "function") filesOnConnected();
  startStatusPolling();
}

function camOnDisconnected() {
  stopStatusPolling();
  cam.sys = {}; cam.link = {}; cam.wifi = {}; cam.sto = {}; cam.cfg = {};
  renderAll();
  if (typeof filesOnDisconnected === "function") filesOnDisconnected();
}

let statusTimer = null;
function startStatusPolling() {
  stopStatusPolling();
  statusTimer = setInterval(() => {
    if (!isConnected || document.hidden) return;
    if (typeof xferBusy === "function" && xferBusy()) return;
    requestStatus();
  }, 5000);
}
function stopStatusPolling() { if (statusTimer) clearInterval(statusTimer); statusTimer = null; }

// ---------------------------------------------------------------- settings
const pending = {};
function setCfg(key, value, debounceMs = 0) {
  const send = () => sendCommand(`set ${key} ${value}`).catch(() => {});
  if (!debounceMs) { send(); return; }
  clearTimeout(pending[key]);
  pending[key] = setTimeout(send, debounceMs);
}

function setAllowBit(bit, on) {
  let mask = num(cam.link.allow, 7);
  mask = on ? mask | bit : mask & ~bit;
  cam.link.allow = String(mask);
  setCfg("allow", mask);
}

function onSlider(id, key, labelId, fmt) {
  const el = $(id);
  const v = Number(el.value);
  setText(labelId, fmt ? fmt(v) : String(v));
  setCfg(key, v, 250);
}

// ---------------------------------------------------------------- capture
function takePhoto() {
  if (!isConnected) return showToast("Connect first", "warn");
  setText("last-capture", "📷 Capturing…");
  sendCommand("photo").catch(() => {});
}
function toggleRecording() {
  if (!isConnected) return showToast("Connect first", "warn");
  sendCommand(cam.sys.rec === "1" ? "rec_stop" : "rec_start").catch(() => {});
}

// ---------------------------------------------------------------- time
function syncTimeNow(silent) {
  if (!isConnected) return showToast("Connect first", "warn");
  const epoch = Math.floor(Date.now() / 1000);
  const tz = -new Date().getTimezoneOffset();
  sendCommand(`time ${epoch} ${tz}`).catch(() => {});
  if (!silent) appendLog("Config", `Sending phone time (UTC${tz >= 0 ? "+" : ""}${tz / 60})`);
}
function ntpNow() {
  if (!isConnected) return showToast("Connect first", "warn");
  sendCommand("ntp").catch(() => {});
}

// ---------------------------------------------------------------- Wi-Fi
function scanWifi() {
  if (!isConnected) return showToast("Connect first", "warn");
  cam.scan = [];
  setText("wifi-scan-btn-label", "Scanning…");
  showToast("Scanning – camera video pauses for a moment", "info");
  sendCommand("wifi_scan").catch(() => {});
}
function renderScan() {
  const box = $("wifi-scan-list");
  if (!box) return;
  box.innerHTML = "";
  if (!cam.scan.length) { box.innerHTML = '<div class="muted">No networks found.</div>'; return; }
  for (const n of cam.scan) {
    const b = document.createElement("button");
    b.type = "button";
    b.className = "scan-item";
    b.innerHTML = `<span>${escapeHtml(n.ssid)}</span><span class="muted">${n.secure ? "🔒" : "open"} · ch ${n.ch} · ${n.rssi} dBm</span>`;
    b.onclick = () => { $("wifi-ssid").value = n.ssid; $("wifi-pass").focus(); };
    box.appendChild(b);
  }
}
function saveWifi(connect) {
  if (!isConnected) return showToast("Connect first", "warn");
  const ssid = $("wifi-ssid").value;
  const pass = $("wifi-pass").value;
  if (!ssid) return showToast("Enter the network name", "warn");
  if (new TextEncoder().encode(ssid).length > 32) return showToast("SSID is longer than 32 bytes", "warn");
  if (pass && (pass.length < 8 || pass.length > 63)) return showToast("Password must be 8-63 characters", "warn");
  sendCommand(`wifi_set ${textToHex(ssid)} ${pass ? textToHex(pass) : "-"} ${connect ? 1 : 0}`).catch(() => {});
  $("wifi-pass").value = "";
  showToast(connect ? "Saved – connecting…" : "Wi-Fi credentials saved", "success");
}
function wifiAction(cmd) {
  if (!isConnected) return showToast("Connect first", "warn");
  if (cmd === "wifi_forget" && !confirm("Forget the saved Wi-Fi network?")) return;
  if (transport === "wifi" && (cmd === "wifi_disconnect" || cmd === "wifi_forget") &&
      !confirm("This app is connected to the camera over Wi-Fi, so the connection will end. Continue?")) return;
  sendCommand(cmd).catch(() => {});
}
function togglePassVisibility() {
  const el = $("wifi-pass");
  el.type = el.type === "password" ? "text" : "password";
}

// ---------------------------------------------------------------- device actions
function openRenameModal() {
  if (!isConnected) return showToast("Connect to the camera first", "warn");
  const cur = currentDeviceName || cam.sys.name || "pyCAM-XIAO";
  $("rename-custom").checked = !/^pyCAM-/.test(cur);
  $("rename-input").value = /^pyCAM-/.test(cur) ? cur.slice(6) : cur;
  onRenameChange();
  $("rename-modal").style.display = "flex";
  setTimeout(() => { $("rename-input").focus(); $("rename-input").select(); }, 50);
}
function closeRenameModal() { $("rename-modal").style.display = "none"; }
function onRenameChange() {
  const custom = $("rename-custom").checked;
  $("rename-prefix").style.display = custom ? "none" : "inline-block";
  $("rename-warn").style.display = custom ? "block" : "none";
  const max = custom ? 24 : 18;
  $("rename-input").maxLength = max;
  setText("rename-count", `${$("rename-input").value.length} / ${max}`);
}
function submitRename(e) {
  if (e) e.preventDefault();
  const custom = $("rename-custom").checked;
  const body = $("rename-input").value.replace(/[^\x20-\x7E]/g, "").replace(/\|/g, "").trim();
  if (!body) return showToast("Enter a name (1-24 ASCII characters)", "warn");
  const full = custom ? body : `pyCAM-${body}`;
  if (full.length > 24) return showToast("Name is too long (max 24)", "warn");
  closeRenameModal();
  expectReboot = true;
  sendCommand(`setname ${full}`).catch(() => { expectReboot = false; });
}
function resetRenameDefault() {
  $("rename-custom").checked = false;
  $("rename-input").value = "XIAO";
  onRenameChange();
}
function rebootCamera() {
  if (!isConnected) return;
  if (!confirm("Restart the camera?")) return;
  expectReboot = true;
  sendCommand("reboot").catch(() => { expectReboot = false; });
}
function factoryReset() {
  if (!isConnected) return;
  if (!confirm("Erase all camera settings (name, Wi-Fi, options) and restart? Photos and videos are kept.")) return;
  expectReboot = true;
  sendCommand("factory confirm").catch(() => { expectReboot = false; });
}
function handleSendCustom(e) {
  e.preventDefault();
  const input = $("cmd-input");
  const val = input.value.trim();
  if (!val) return;
  sendCommand(val).catch(() => {});
  input.value = "";
}

// ---------------------------------------------------------------- rendering
function renderAll() {
  if (typeof refreshLivePlaceholder === "function") refreshLivePlaceholder();
  if (typeof renderSavedCamera === "function") renderSavedCamera();
  renderCapture();
  renderCameraSettings();
  renderNetwork();
  renderRadio();
  renderDevice();
  if (typeof renderStorage === "function") renderStorage();
}

function renderCapture() {
  const rec = cam.sys.rec === "1";
  const btn = $("rec-btn");
  if (btn) {
    btn.classList.toggle("recording", rec);
    btn.querySelector("span").textContent = rec ? "Stop recording" : "Record video";
  }
  const cap = $("photo-btn");
  if (cap) cap.disabled = !isConnected;
  if (btn) btn.disabled = !isConnected;
}

function renderCameraSettings() {
  const c = cam.cfg;
  if (c.fss === undefined) return;
  setValue("cfg-fss", c.fss);
  setValue("cfg-fsp", c.fsp);
  setValue("cfg-fsv", c.fsv);
  setValue("cfg-qs", c.qs); setText("lbl-qs", c.qs);
  setValue("cfg-qp", c.qp); setText("lbl-qp", c.qp);
  setValue("cfg-br", c.br); setText("lbl-br", signed(c.br));
  setValue("cfg-ct", c.ct); setText("lbl-ct", signed(c.ct));
  setValue("cfg-sa", c.sa); setText("lbl-sa", signed(c.sa));
  setChecked("cfg-vf", c.vf === "1");
  setChecked("cfg-hm", c.hm === "1");
  setValue("cfg-fps", c.fps);
  setValue("cfg-maxrec", c.maxrec);
}
const signed = (v) => (num(v) > 0 ? "+" + v : String(v));

function renderNetwork() {
  const w = cam.wifi;
  if (w.st === undefined) {
    setText("wifi-state", "Not connected to the camera");
    return;
  }
  const label = { idle: "Not connected to a router", connecting: "Connecting…", connected: "Connected", failed: "Last attempt failed" }[w.st] || w.st;
  setText("wifi-state", label);
  setText("wifi-saved", w.saved === "1" ? `Saved network: ${w.ssidText}` : "No saved network");
  setText("wifi-ip", w.st === "connected" ? `IP ${w.ip} · ch ${w.ch} · ${w.rssi} dBm` : "—");
  setChecked("wifi-auto", w.auto === "1");
  setChecked("ntp-auto", w.ntp === "1");
  const dot = $("wifi-dot");
  if (dot) dot.style.background = w.st === "connected" ? "#10b981" : w.st === "connecting" ? "#f59e0b" : "#64748b";
  const warn = $("wifi-channel-warn");
  if (warn) warn.style.display = w.st === "connected" && cam.link.chok === "0" ? "block" : "none";
  const ssidInput = $("wifi-ssid");
  if (ssidInput && !ssidInput.value && w.ssidText && document.activeElement !== ssidInput) ssidInput.placeholder = w.ssidText;
  if (typeof renderStorage === "function") renderStorage();
}

function renderRadio() {
  const l = cam.link;
  if (l.allow === undefined) return;
  const allow = num(l.allow, 7);
  setChecked("rad-espnow", l.espnow === "1");
  setChecked("rad-pycar", l.pycar === "1");
  setChecked("rad-raw", allow & XPORT.RAW);
  setChecked("rad-now", allow & XPORT.ESPNOW);
  setChecked("rad-ble", allow & XPORT.BLE);
  setText("rad-ctlr", l.ctlr === "none" ? "No controller linked" : l.ctlr);
  const req = num(l.xpreq, 1);
  const names = [];
  if (req & XPORT.RAW) names.push("raw 802.11");
  if (req & XPORT.ESPNOW) names.push("ESP-NOW");
  setText("rad-req", l.ctlr === "none" ? "—" : names.join(" + ") || "—");
  setText("rad-blevid", `${l.blevid || 0} video subscriber(s) · ${l.bleconn || 0} BLE connection(s)`);
  setText("rad-run", l.espnowrun === "1" ? "ESP-NOW is running" : "ESP-NOW is stopped");
}

function renderDevice() {
  const s = cam.sys;
  if (s.fw === undefined) { setText("dev-info", "—"); return; }
  const up = num(s.up);
  const upTxt = up > 3600 ? `${Math.floor(up / 3600)} h ${Math.floor((up % 3600) / 60)} min` : `${Math.floor(up / 60)} min ${up % 60} s`;
  setText("dev-info", `Firmware ${s.fw} · protocol ${s.proto} · camera ${s.cam === "1" ? "OK" : "NOT FOUND"}\nUptime ${upTxt}\nFree heap ${fmtBytes(s.heap)} · free PSRAM ${fmtBytes(s.psram)}`);
}

function renderClock() {
  const el = $("clock-info");
  if (!el) return;
  if (!isConnected || !cam.clockAt) { el.textContent = "—"; return; }
  const valid = cam.sys.valid === "1";
  const camNow = cam.clockEpoch + (Date.now() - cam.clockAt) / 1000;
  const phoneNow = Date.now() / 1000;
  const tz = num(cam.sys.tz);
  const fmt = (e) => new Date(e * 1000 + tz * 60000).toISOString().replace("T", " ").slice(0, 19);
  if (!valid) {
    el.textContent = "Camera clock is not set (no battery-backed clock).\nFiles will be numbered instead of time-stamped.";
    el.classList.add("warn-text");
  } else {
    el.classList.remove("warn-text");
    const drift = Math.round(camNow - phoneNow);
    el.textContent = `Camera: ${fmt(camNow)} (UTC${tz >= 0 ? "+" : "-"}${Math.abs(tz / 60)})\nDrift vs phone: ${drift > 0 ? "+" : ""}${drift} s`;
  }
  // recording timer
  if (cam.sys.rec === "1") {
    const ms = cam.recStartedAt ? Date.now() - cam.recStartedAt : num(cam.sys.recms);
    setText("rec-timer", `⏺ ${fmtDuration(ms)}`);
  } else {
    setText("rec-timer", "");
  }
}

// ---------------------------------------------------------------- init
function initCameraUi() {
  prefs.load();
  setChecked("pref-autotime", prefs.autoTime);
  setChecked("pref-http", prefs.preferHttp);
  setChecked("pref-autowifi", prefs.autoWifi);
  const sizeOpts = FRAME_SIZES.map((t, i) => `<option value="${i}">${t}</option>`).join("");
  for (const id of ["cfg-fss", "cfg-fsp", "cfg-fsv"]) $(id).innerHTML = sizeOpts;
  setInterval(renderClock, 1000);
  renderAll();
}
