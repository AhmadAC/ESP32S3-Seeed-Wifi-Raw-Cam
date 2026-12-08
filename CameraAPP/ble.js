"use strict";
// ble.js - BLE transport for the pyCAM control channel (Capacitor BluetoothLe on iOS, Web Bluetooth elsewhere).
//
// Wire format (all on the control TX characteristic, notifications):
//   text lines  "TAG:payload\n"   possibly split over several notifications
//   file data   0x01 | u32 LE offset | bytes
//   video       "CV" 0x02 ...     (only when live view is on; arrives on the video characteristic)

const CAM_SERVICE_UUID    = "7d1c0001-3a0e-4f5b-9c11-5e57a7c4c0de";
const CAM_VIDEO_CHAR_UUID = "7d1c0002-3a0e-4f5b-9c11-5e57a7c4c0de";
const CAM_CTL_RX_UUID     = "7d1c0003-3a0e-4f5b-9c11-5e57a7c4c0de";
const CAM_CTL_TX_UUID     = "7d1c0004-3a0e-4f5b-9c11-5e57a7c4c0de";
const WRITE_CHUNK_BYTES   = 100;      // safe for any negotiated MTU on iOS

let isConnected = false;            // true while a session is open, over either transport
let isConnecting = false;           // Bluetooth connect in progress (Wi-Fi has wifiConnecting in wifi.js)
let transport = null;               // "ble" | "wifi" | null: which link the current session runs over
let bleBackend = null;
let nativeDeviceId = null;
let activeNativeListeners = [];
let webDevice = null, webServer = null, webRxChar = null, webTxChar = null, webVideoChar = null;
let currentDeviceName = "";
let lastNotifResultRef = null, lastNotifTimestamp = 0;
let rxCount = 0, txCount = 0;
let rawLogLines = [];
let rxLineBuffer = "";
let cmdQueue = [];
let isProcessingQueue = false;
let toastTimeout = null;
let expectReboot = false;
let reconnecting = false;
let videoNotifyOn = false;
const waiters = [];

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// ---------------------------------------------------------------- UI helpers
function updateCounterDisplay() {
  const el = document.getElementById("ble-counters");
  if (el) el.innerText = `RX: ${rxCount} | TX: ${txCount}`;
}

function showToast(msg, type = "info") {
  const toast = document.getElementById("toast-notification");
  const text = document.getElementById("toast-message");
  if (!toast || !text) return;
  text.innerText = msg;
  const colors = { success: "#10b981", error: "#ef4444", warn: "#f59e0b", info: "#38bdf8" };
  toast.style.borderColor = colors[type] || colors.info;
  toast.classList.add("show");
  if (toastTimeout) clearTimeout(toastTimeout);
  toastTimeout = setTimeout(() => toast.classList.remove("show"), type === "error" ? 4200 : 2600);
}

function escapeHtml(str) {
  return String(str).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
}

function appendLog(sender, text) {
  const time = new Date().toLocaleTimeString().split(" ")[0];
  rawLogLines.push(`[${time}] ${sender}: ${text}`);
  if (rawLogLines.length > 300) rawLogLines.shift();
  const term = document.getElementById("terminal");
  if (!term) return;
  let color = "#38bdf8";
  if (sender === "CAM") color = "#34d399";
  if (sender === "TX") color = "#fbbf24";
  if (/Error|Warn/.test(sender)) color = "#f87171";
  const div = document.createElement("div");
  div.innerHTML = `<span style="color:rgba(255,255,255,0.3)">[${time}]</span> <span style="color:${color};font-weight:700">${sender}:</span> <span>${escapeHtml(text)}</span>`;
  term.appendChild(div);
  while (term.childElementCount > 300) term.removeChild(term.firstChild);
  term.scrollTop = term.scrollHeight;
}

function clearLogs() {
  rawLogLines = [];
  rxCount = 0;
  txCount = 0;
  updateCounterDisplay();
  const term = document.getElementById("terminal");
  if (term) term.innerHTML = '<div class="muted">Logs cleared.</div>';
}

function setUiState(statusText, dotColor, btnText) {
  const st = document.getElementById("status-text");
  if (st) st.innerText = statusText;
  const dot = document.getElementById("status-dot");
  if (dot) { dot.style.background = dotColor; dot.style.boxShadow = `0 0 6px ${dotColor}`; }
  document.body.classList.toggle("is-connected", statusText === "Connected");
  if (typeof updateTransportUi === "function") updateTransportUi();   // button labels + "Connected · Bluetooth/Wi-Fi"
}

// ---------------------------------------------------------------- backend selection
function getBleBackend() {
  if (window.BluetoothLe) return { type: "capacitor", ble: window.BluetoothLe, owner: window };
  if (window.parent?.BluetoothLe) return { type: "capacitor", ble: window.parent.BluetoothLe, owner: window.parent };
  if (window.Capacitor?.Plugins?.BluetoothLe) return { type: "capacitor", ble: window.Capacitor.Plugins.BluetoothLe, owner: window };
  if (window.parent?.Capacitor?.Plugins?.BluetoothLe) return { type: "capacitor", ble: window.parent.Capacitor.Plugins.BluetoothLe, owner: window.parent };
  if (navigator.bluetooth) return { type: "web-bluetooth", owner: window };
  return null;
}

function initBackendUI() {
  const backend = getBleBackend();
  const badge = document.getElementById("backend-badge");
  if (!backend) { if (badge) badge.innerText = "No BLE"; return; }
  if (backend.type === "capacitor") {
    bleBackend = "capacitor";
    if (badge) { badge.innerText = "iOS CoreBLE"; badge.style.color = "#6ee7b7"; }
  } else {
    bleBackend = "web-bluetooth";
    if (badge) { badge.innerText = "Web BLE"; badge.style.color = "#7dd3fc"; }
  }
}

async function clearNativeListeners() {
  for (const l of activeNativeListeners) {
    try { if (l && typeof l.remove === "function") await l.remove(); } catch (e) {}
  }
  activeNativeListeners = [];
}

// ---------------------------------------------------------------- payload decoding
function hexToBytes(hex) {
  const clean = hex.replace(/\s+/g, "");
  const out = new Uint8Array(clean.length / 2);
  for (let i = 0; i < out.length; i++) out[i] = parseInt(clean.substr(i * 2, 2), 16);
  return out;
}

// Accepts whatever the plugin hands over (DataView, ArrayBuffer, typed array, number array,
// "aa bb cc" hex string, compact hex) and returns a Uint8Array.
function rawToBytes(raw) {
  if (raw === null || raw === undefined) return null;
  let val = raw;
  if (typeof val === "object" && val !== null && val.value !== undefined) val = val.value;
  if (val === null || val === undefined) return null;

  const tag = Object.prototype.toString.call(val);
  if (val instanceof ArrayBuffer || tag === "[object ArrayBuffer]") return new Uint8Array(val);
  if (ArrayBuffer.isView(val)) return new Uint8Array(val.buffer, val.byteOffset, val.byteLength);
  if (Array.isArray(val)) return Uint8Array.from(val);
  if (typeof val === "object") {
    if (Array.isArray(val.data)) return Uint8Array.from(val.data);
    const keys = Object.keys(val);
    if (keys.length && keys.every((k) => /^\d+$/.test(k))) {
      const b = new Uint8Array(keys.length);
      for (let i = 0; i < keys.length; i++) b[i] = Number(val[i]) & 0xff;
      return b;
    }
    return null;
  }
  if (typeof val === "string") {
    const t = val.trim();
    if (!t) return new Uint8Array(0);
    if (/^[0-9a-fA-F]{2}(\s+[0-9a-fA-F]{2})*$/.test(t)) return hexToBytes(t);
    if (t.length >= 6 && t.length % 2 === 0 && /^[0-9a-fA-F]+$/.test(t)) return hexToBytes(t);
    return new TextEncoder().encode(val);
  }
  return null;
}

function bytesToHexSpaced(u8) {
  let s = "";
  for (let i = 0; i < u8.length; i++) s += (u8[i] < 16 ? "0" : "") + u8[i].toString(16) + (i < u8.length - 1 ? " " : "");
  return s;
}
function bytesToHexCompact(u8) { return bytesToHexSpaced(u8).replace(/ /g, ""); }
function bytesToBase64(u8) {
  let bin = "";
  for (let i = 0; i < u8.length; i++) bin += String.fromCharCode(u8[i]);
  return btoa(bin);
}
function buildOwnerDataView(ownerWin, u8) {
  const Buf = ownerWin && ownerWin.ArrayBuffer ? ownerWin.ArrayBuffer : ArrayBuffer;
  const U8 = ownerWin && ownerWin.Uint8Array ? ownerWin.Uint8Array : Uint8Array;
  const DV = ownerWin && ownerWin.DataView ? ownerWin.DataView : DataView;
  const buf = new Buf(u8.byteLength);
  new U8(buf).set(u8);
  return new DV(buf);
}

// ---------------------------------------------------------------- notification dispatch
function onNotificationEvent(result) {
  if (!result) return;
  const now = Date.now();
  if (result === lastNotifResultRef && now - lastNotifTimestamp < 5) return;   // same event delivered twice
  lastNotifResultRef = result;
  lastNotifTimestamp = now;
  const bytes = rawToBytes(result);
  if (bytes && bytes.length) dispatchBytes(bytes);
}

function dispatchBytes(b) {
  rxCount++;
  if (rxCount % 8 === 0 || b[0] !== 1) updateCounterDisplay();

  if (b[0] === 0x01 && b.length > 5) {                       // file chunk
    const off = (b[1] | (b[2] << 8) | (b[3] << 16) | (b[4] << 24)) >>> 0;
    if (typeof filesOnChunk === "function") filesOnChunk(off, b.subarray(5));
    return;
  }
  if (b[0] === 0x43 && b[1] === 0x56 && b[2] === 2 && b.length > 12) {   // "CV" v2 video chunk
    if (typeof liveOnChunk === "function") liveOnChunk(b);
    return;
  }
  handleIncomingText(new TextDecoder().decode(b));
}

function handleIncomingText(text) {
  rxLineBuffer += text.replace(/\r/g, "");
  if (rxLineBuffer.length > 4096) rxLineBuffer = rxLineBuffer.slice(-1024);
  const parts = rxLineBuffer.split("\n");
  rxLineBuffer = parts.pop() || "";
  for (const raw of parts) {
    const line = raw.trim();
    if (line) handleLine(line);
  }
}

const QUIET_TAGS = new Set(["SYS", "LINK", "WIFI", "STO", "CFG", "STEND", "FILE", "FILES", "WSCAN", "WSCANEND", "PONG"]);

function handleLine(line) {
  const tag = line.split(":")[0];
  if (!QUIET_TAGS.has(tag)) appendLog("CAM", line);

  for (const w of waiters.slice()) {
    if (line.startsWith(`ERR:${w.name}|`)) {
      removeWaiter(w);
      w.reject(new Error(line.slice(5 + w.name.length)));
    } else if (w.match(line)) {
      removeWaiter(w);
      w.resolve(line);
    }
  }
  if (typeof camHandleLine === "function") camHandleLine(line);
  if (typeof filesHandleLine === "function") filesHandleLine(line);
}

function removeWaiter(w) {
  clearTimeout(w.timer);
  const i = waiters.indexOf(w);
  if (i >= 0) waiters.splice(i, 1);
}

// Send a command and wait for a reply line accepted by match(). Rejects on "ERR:<cmd>|reason" or timeout.
function request(cmd, match, timeout = 5000) {
  return new Promise((resolve, reject) => {
    if (!isConnected) { reject(new Error("Not connected")); return; }
    const w = { name: cmd.split(" ")[0], match, resolve, reject, timer: null };
    w.timer = setTimeout(() => { removeWaiter(w); reject(new Error(`No reply to '${w.name}'`)); }, timeout);
    waiters.push(w);
    sendCommand(cmd).catch((e) => { removeWaiter(w); reject(e); });
  });
}
const lineStarts = (prefix) => (l) => l.startsWith(prefix);

// ---------------------------------------------------------------- connect / disconnect
// Bluetooth button: connect / disconnect, or (while on Wi-Fi) switch back to Bluetooth.
async function toggleConnection() {
  if (isConnecting || wifiConnecting) return;
  if (transport === "ble") await disconnectDevice();
  else if (transport === "wifi") await switchToBle();
  else await connectDevice();
}

function readLastDevice() {
  try { const o = JSON.parse(localStorage.getItem("pycam_last_device") || "null"); if (o && o.id) return o; } catch (e) {}
  return null;
}

async function connectDevice(opts = {}) {
  if (isConnecting || isConnected) return;
  isConnecting = true;
  const backend = getBleBackend();
  if (!backend) {
    showToast("Bluetooth is unavailable in this environment.", "error");
    appendLog("Error", "No BluetoothLe plugin found in window or parent.");
    isConnecting = false;
    return;
  }
  setUiState("Connecting...", "#f59e0b", "Connecting");
  try {
    if (backend.type === "capacitor") {
      const Ble = backend.ble;
      await Ble.initialize();
      const last = opts.preferSaved ? readLastDevice() : null;
      if (last) {                                   // switching back from Wi-Fi: reuse the camera we already know
        try {
          appendLog("BLE", `Reconnecting to ${last.name || last.id}...`);
          await connectNative(Ble, last.id, last.name, 7000);
          return;
        } catch (e) {
          appendLog("BLE", "Saved camera not reachable, opening the picker...");
          try { await Ble.disconnect({ deviceId: last.id }); } catch (e2) {}
          await clearNativeListeners();
        }
      }
      appendLog("BLE", "Opening BLE device picker...");
      const device = await Ble.requestDevice({ services: [CAM_SERVICE_UUID] });
      if (!device || !device.deviceId) throw new Error("No device selected.");
      await connectNative(Ble, device.deviceId, device.name);
    } else {
      appendLog("BLE", "Opening BLE device picker...");
      webDevice = await navigator.bluetooth.requestDevice({
        filters: [{ services: [CAM_SERVICE_UUID] }, { namePrefix: "pyCAM" }],
        optionalServices: [CAM_SERVICE_UUID],
      });
      await connectWeb();
    }
  } catch (err) {
    if (!isConnected) {
      appendLog("Error", `Connection failed: ${err.message || err}`);
      showToast("Bluetooth failed to connect", "error");
      onDisconnectedCleanup();
    }
  } finally {
    isConnecting = false;
  }
}

async function connectNative(Ble, deviceId, name, timeoutMs) {
  nativeDeviceId = deviceId;
  appendLog("BLE", `Connecting to ${name || deviceId}...`);
  try { if (Ble.stopLEScan) await Ble.stopLEScan(); } catch (e) {}
  await clearNativeListeners();
  await Ble.connect(timeoutMs ? { deviceId, timeout: timeoutMs } : { deviceId });
  await sleep(600);

  const onDisconnectEvent = (info) => {
    if (!info || !info.deviceId || info.deviceId === nativeDeviceId) {
      appendLog("BLE", "Device disconnected.");
      onDisconnectedCleanup();
    }
  };

  if (Ble.addListener) {
    for (const chr of [CAM_CTL_TX_UUID, CAM_VIDEO_CHAR_UUID]) {
      const keys = [
        `notification|${deviceId}|${CAM_SERVICE_UUID}|${chr}`,
        `notification|${deviceId}|${CAM_SERVICE_UUID.toUpperCase()}|${chr.toUpperCase()}`,
      ];
      for (const key of keys) {
        try { const h = await Ble.addListener(key, onNotificationEvent); if (h) activeNativeListeners.push(h); } catch (e) {}
      }
    }
    try { const h = await Ble.addListener("notification", onNotificationEvent); if (h) activeNativeListeners.push(h); } catch (e) {}
    for (const key of [`disconnected|${deviceId}`, "disconnected"]) {
      try { const h = await Ble.addListener(key, onDisconnectEvent); if (h) activeNativeListeners.push(h); } catch (e) {}
    }
  }

  await Ble.startNotifications({ deviceId, service: CAM_SERVICE_UUID, characteristic: CAM_CTL_TX_UUID });
  appendLog("BLE", "Control notifications registered.");
  try { localStorage.setItem("pycam_last_device", JSON.stringify({ id: deviceId, name: name || (readLastDevice() || {}).name || "" })); } catch (e) {}
  onConnectedSuccess(name || "pyCAM", "ble");
}

async function connectWeb() {
  webDevice.removeEventListener("gattserverdisconnected", onDisconnectedCleanup);
  webDevice.addEventListener("gattserverdisconnected", onDisconnectedCleanup);
  webServer = await webDevice.gatt.connect();
  const service = await webServer.getPrimaryService(CAM_SERVICE_UUID);
  webRxChar = await service.getCharacteristic(CAM_CTL_RX_UUID);
  webTxChar = await service.getCharacteristic(CAM_CTL_TX_UUID);
  webVideoChar = await service.getCharacteristic(CAM_VIDEO_CHAR_UUID);
  webTxChar.addEventListener("characteristicvaluechanged", (e) => onNotificationEvent({ value: e.target.value }));
  webVideoChar.addEventListener("characteristicvaluechanged", (e) => onNotificationEvent({ value: e.target.value }));
  await webTxChar.startNotifications();
  onConnectedSuccess(webDevice.name || "pyCAM", "ble");
}

async function disconnectDevice() {
  expectReboot = false;
  userDisconnect = true;                // the user asked for this: do not fall back to Wi-Fi on our own
  const backend = getBleBackend();
  try {
    if (videoNotifyOn) await setVideoNotifications(false);
    if (backend && backend.type === "capacitor" && nativeDeviceId) {
      try { await backend.ble.stopNotifications({ deviceId: nativeDeviceId, service: CAM_SERVICE_UUID, characteristic: CAM_CTL_TX_UUID }); } catch (e) {}
      await clearNativeListeners();
      await backend.ble.disconnect({ deviceId: nativeDeviceId });
    } else if (webDevice?.gatt?.connected) {
      await webDevice.gatt.disconnect();
    }
  } catch (e) {}
  onDisconnectedCleanup();
}

// Live view subscribes to the video characteristic on demand (it is also what the watch listens to).
async function setVideoNotifications(on) {
  if (!isConnected) return;
  const backend = getBleBackend();
  try {
    if (backend && backend.type === "capacitor" && nativeDeviceId) {
      const args = { deviceId: nativeDeviceId, service: CAM_SERVICE_UUID, characteristic: CAM_VIDEO_CHAR_UUID };
      if (on) await backend.ble.startNotifications(args);
      else await backend.ble.stopNotifications(args);
    } else if (webVideoChar) {
      if (on) await webVideoChar.startNotifications();
      else await webVideoChar.stopNotifications();
    }
    videoNotifyOn = on;
  } catch (e) {
    appendLog("BLE Warn", `Video notifications: ${e.message || e}`);
    throw e;
  }
}

function onConnectedSuccess(name, via) {
  transport = via || "ble";
  isConnected = true;
  isConnecting = false;
  userDisconnect = false;
  expectReboot = false;
  currentDeviceName = name;
  lastNotifResultRef = null;
  rxLineBuffer = "";
  videoNotifyOn = false;
  const dn = document.getElementById("device-name");
  if (dn) dn.innerText = name;
  setUiState("Connected", "#10b981", "Disconnect");
  appendLog(transport === "wifi" ? "Wi-Fi" : "BLE", `Connected to ${name}.`);
  showToast(`Connected to ${name} (${transport === "wifi" ? "Wi-Fi" : "Bluetooth"})`, "success");
  if (typeof camOnConnected === "function") setTimeout(camOnConnected, 500);
}

// Bluetooth-originated disconnect events (plugin callbacks, failed connects, failed writes).
function onDisconnectedCleanup() {
  if (transport === "wifi") return;     // a stale Bluetooth event must not tear down a live Wi-Fi session
  cleanupSession();
}

// Ends the current session, whatever the transport, and decides what happens next (reboot reconnect / Wi-Fi fallback).
function cleanupSession() {
  const wasConnected = isConnected;
  const wasTransport = transport;
  const byUser = userDisconnect;
  userDisconnect = false;
  transport = null;
  isConnected = false;
  isConnecting = false;
  videoNotifyOn = false;
  webServer = null; webRxChar = null; webTxChar = null; webVideoChar = null;
  currentDeviceName = "";
  rxLineBuffer = "";
  cmdQueue = [];
  isProcessingQueue = false;
  for (const w of waiters.slice()) { removeWaiter(w); w.reject(new Error("Disconnected")); }
  clearNativeListeners();
  const dn = document.getElementById("device-name");
  if (dn) dn.innerText = "None Connected";
  setUiState("Disconnected", "#f43f5e", "");
  if (wasConnected && typeof camOnDisconnected === "function") camOnDisconnected();
  if (wasConnected && expectReboot) {
    if (wasTransport === "wifi") wifiRetryLoop(10, 4000);
    else autoReconnect();
  } else {
    nativeDeviceId = null;
    if (wasConnected && wasTransport === "ble" && !byUser) wifiFallbackAfterBleLoss();
  }
}

// After a rename / reboot the camera drops the link; try to find it again on its own.
async function autoReconnect() {
  if (reconnecting) return;
  reconnecting = true;
  setUiState("Rebooting...", "#f59e0b", "");
  const backend = getBleBackend();
  await sleep(3500);
  for (let attempt = 1; attempt <= 6 && !isConnected; attempt++) {
    try {
      isConnecting = true;
      if (backend && backend.type === "capacitor" && nativeDeviceId) {
        const Ble = backend.ble;
        try { if (Ble.requestLEScan) { await Ble.requestLEScan({ services: [CAM_SERVICE_UUID] }); await sleep(1500); } } catch (e) {}
        await connectNative(Ble, nativeDeviceId, "");
      } else if (webDevice) {
        await connectWeb();
      } else {
        break;
      }
    } catch (e) {
      appendLog("BLE", `Reconnect ${attempt}/6 failed`);
      await sleep(1500);
    } finally {
      isConnecting = false;
    }
  }
  reconnecting = false;
  expectReboot = false;
  if (!isConnected) {
    setUiState("Disconnected", "#f43f5e", "");
    if (wifiCam) connectWifi({ silent: true }).then((ok) => { if (!ok) showToast("Tap Bluetooth or Wi-Fi to find the camera again", "warn"); });
    else showToast("Tap Bluetooth to find the camera again", "warn");
  }
}

// ---------------------------------------------------------------- writing
async function sendCommand(commandText) {
  return new Promise((resolve, reject) => {
    cmdQueue.push({ text: commandText, resolve, reject });
    pumpQueue();
  });
}

async function pumpQueue() {
  if (isProcessingQueue) return;
  isProcessingQueue = true;
  while (cmdQueue.length > 0) {
    const item = cmdQueue.shift();
    try {
      await executeSendCommand(item.text);
      item.resolve();
    } catch (e) {
      item.reject(e);
    }
    if (cmdQueue.length > 0) await sleep(30);
  }
  isProcessingQueue = false;
}

async function writeChunk(backend, u8) {
  if (backend && backend.type === "capacitor" && nativeDeviceId) {
    const Ble = backend.ble;
    const base = { deviceId: nativeDeviceId, service: CAM_SERVICE_UUID, characteristic: CAM_CTL_RX_UUID };
    const attempts = [
      () => Ble.writeWithoutResponse({ ...base, value: buildOwnerDataView(backend.owner, u8) }),
      () => Ble.writeWithoutResponse({ ...base, value: bytesToHexSpaced(u8) }),
      () => Ble.writeWithoutResponse({ ...base, value: bytesToHexCompact(u8) }),
      () => Ble.write({ ...base, value: buildOwnerDataView(backend.owner, u8) }),
      () => Ble.write({ ...base, value: bytesToBase64(u8) }),
    ];
    let lastErr = null;
    for (const attempt of attempts) {
      try { await attempt(); return; } catch (e) { lastErr = e; }
    }
    throw lastErr;
  } else if (webRxChar) {
    if (webRxChar.writeValueWithoutResponse) await webRxChar.writeValueWithoutResponse(u8);
    else await webRxChar.writeValue(u8);
  } else {
    throw new Error("Not connected");
  }
}

function logTx(commandText) {
  if (commandText.startsWith("wifi_set")) appendLog("TX", "wifi_set <ssid> <password hidden>");
  else if (!/^(status|ls|ping|wifi_scan)/.test(commandText)) appendLog("TX", commandText);
}

async function executeSendCommand(commandText) {
  if (!isConnected) { appendLog("Offline", commandText); throw new Error("Not connected"); }
  if (transport === "wifi") { await wifiSend(commandText); return; }
  const backend = getBleBackend();
  const payload = new TextEncoder().encode(commandText.endsWith("\n") ? commandText : commandText + "\n");
  try {
    for (let i = 0; i < payload.length; i += WRITE_CHUNK_BYTES) {
      await writeChunk(backend, payload.subarray(i, i + WRITE_CHUNK_BYTES));
      if (i + WRITE_CHUNK_BYTES < payload.length) await sleep(12);
    }
    txCount++;
    updateCounterDisplay();
    logTx(commandText);
  } catch (err) {
    const msg = err.message || String(err);
    appendLog("Send Error", msg);
    if (/not connected|disconnected/i.test(msg)) onDisconnectedCleanup();
    throw err;
  }
}

// ---------------------------------------------------------------- saving / sharing files from the web view
async function saveBlob(blob, filename) {
  try {
    const file = new File([blob], filename, { type: blob.type || "application/octet-stream" });
    if (navigator.canShare && navigator.canShare({ files: [file] })) {
      await navigator.share({ files: [file], title: filename });
      return true;
    }
  } catch (e) {
    if (e && e.name === "AbortError") return false;     // user closed the share sheet
  }
  const url = URL.createObjectURL(blob);
  const a = document.createElement("a");
  a.href = url;
  a.download = filename;
  document.body.appendChild(a);
  a.click();
  document.body.removeChild(a);
  setTimeout(() => URL.revokeObjectURL(url), 4000);
  return true;
}

function exportTerminalLogs() {
  const header = `pyCAM DIAGNOSTIC LOG\nExported: ${new Date().toISOString()}\nBackend: ${bleBackend || "None"}\nRX: ${rxCount} | TX: ${txCount}\n\n`;
  saveBlob(new Blob([header + rawLogLines.join("\n")], { type: "text/plain;charset=utf-8" }),
           `pycam-log-${new Date().toISOString().replace(/[:.]/g, "-")}.txt`);
}
