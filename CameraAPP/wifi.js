"use strict";
// wifi.js - Wi-Fi transport for the pyCAM control channel.
//
// Bluetooth stays the way to set the camera up (and the only way to give it Wi-Fi credentials), but once the
// camera is on the router the phone can talk to it over plain HTTP instead:
//   GET /status?t=<token>              identity probe (also tells us the camera's current IP)
//   GET /cmd?t=<token>&c=<command>     the same text protocol as the BLE control channel; reply lines = response body
//   GET /snap?t=<token>                one JPEG, polled for live view
//   GET /dl?t=<token>&name=<file>      file download (used by files.js)
//
// Whenever the camera reports its Wi-Fi address over Bluetooth (WIFI:...|ip=..|token=..) it is saved in
// localStorage, so the phone can reconnect over Wi-Fi later without Bluetooth: from the Wi-Fi button, automatically
// when the app opens, or when the Bluetooth link drops.

const CAM_STORE_KEY = "pycam_camera";
let wifiCam = null;                 // { ip, token, host, name, seen }
let wifiConnecting = false;
let wifiFails = 0;
let wifiRetrying = false;
let userDisconnect = false;         // the user asked for this disconnect: do not auto-fall back to the other transport

// ---------------------------------------------------------------- saved camera address
function loadSavedCamera() {
  try {
    const o = JSON.parse(localStorage.getItem(CAM_STORE_KEY) || "null");
    if (o && o.ip && o.token) return o;
  } catch (e) {}
  return null;
}

function rememberCamera(info) {
  if (!info || !info.ip || !info.token) return;
  const next = { ...(wifiCam || {}), ...info };
  const changed = !wifiCam || ["ip", "token", "host", "name"].some((k) => info[k] !== undefined && wifiCam[k] !== info[k]);
  wifiCam = next;
  wifiCam.seen = Date.now();
  if (changed) {
    try { localStorage.setItem(CAM_STORE_KEY, JSON.stringify(wifiCam)); } catch (e) {}
    appendLog("Wi-Fi", `Saved camera address ${wifiCam.ip}${wifiCam.host ? " (" + wifiCam.host + ")" : ""}`);
  }
  renderSavedCamera();
}

function forgetSavedCamera() {
  if (transport === "wifi" && !confirm("Forget the saved address? This also ends the current Wi-Fi connection.")) return;
  if (transport === "wifi") { userDisconnect = true; cleanupSession(); }
  wifiCam = null;
  try { localStorage.removeItem(CAM_STORE_KEY); } catch (e) {}
  renderSavedCamera();
  showToast("Saved Wi-Fi address removed", "info");
}

function renderSavedCamera() {
  const main = $("saved-cam"), sub = $("saved-cam-sub");
  if (!main || !sub) return;
  if (!wifiCam) {
    main.textContent = "No camera address saved yet";
    sub.textContent = "Connect over Bluetooth once while the camera is on your Wi-Fi. The address is then saved here automatically.";
    return;
  }
  main.textContent = `${wifiCam.name || "pyCAM"} · ${wifiCam.ip}`;
  const age = wifiCam.seen ? Math.round((Date.now() - wifiCam.seen) / 60000) : null;
  sub.textContent = `${transport === "wifi" ? "Connected over Wi-Fi" : "Saved"}${wifiCam.host ? " · " + wifiCam.host : ""}${age !== null && transport !== "wifi" ? " · last seen " + (age < 1 ? "just now" : age + " min ago") : ""}`;
}

// Address to use for HTTP requests right now (live view, downloads), or null when the camera is not on Wi-Fi.
function wifiTarget() {
  if (transport === "wifi" && wifiCam) return { ip: wifiCam.ip, token: wifiCam.token };
  const w = cam.wifi;
  if (w && w.st === "connected" && w.ip && w.token) return { ip: w.ip, token: w.token };
  return null;
}

// ---------------------------------------------------------------- HTTP helpers
async function fetchWithTimeout(url, ms) {
  const ctrl = new AbortController();
  const timer = setTimeout(() => ctrl.abort(), ms);
  try { return await fetch(url, { signal: ctrl.signal, cache: "no-store" }); }
  finally { clearTimeout(timer); }
}

// Returns the camera's /status JSON when <host> answers with our token, otherwise null.
async function probeCamera(host, token, ms = 2500) {
  try {
    const res = await fetchWithTimeout(`http://${host}/status?t=${encodeURIComponent(token)}`, ms);
    if (!res.ok) return null;
    const j = await res.json();
    return j && j.name ? j : null;
  } catch (e) { return null; }
}

// Saved IP first, then the mDNS name, and (deep) every other address in the same /24 in case DHCP moved the camera.
async function locateCamera(deep) {
  const saved = wifiCam;
  if (!saved) return null;
  for (const host of [saved.ip, saved.host]) {
    if (!host) continue;
    const info = await probeCamera(host, saved.token, host === saved.ip ? 2500 : 3000);
    if (info) return { ip: info.ip && info.ip !== "0.0.0.0" ? info.ip : host, info };
  }
  if (!deep) return null;
  const m = /^(\d+\.\d+\.\d+)\.(\d+)$/.exec(saved.ip);
  if (!m) return null;
  showToast("Searching your network for the camera…", "info");
  appendLog("Wi-Fi", `Camera not at ${saved.ip}, scanning ${m[1]}.x`);
  const hosts = [];
  for (let i = 1; i < 255; i++) if (`${m[1]}.${i}` !== saved.ip) hosts.push(`${m[1]}.${i}`);
  const BATCH = 32;
  for (let i = 0; i < hosts.length; i += BATCH) {
    const results = await Promise.all(hosts.slice(i, i + BATCH).map(async (h) => ({ h, info: await probeCamera(h, saved.token, 900) })));
    const hit = results.find((r) => r.info);
    if (hit) return { ip: hit.info.ip || hit.h, info: hit.info };
  }
  return null;
}

// ---------------------------------------------------------------- connect / disconnect
async function connectWifi(opts = {}) {
  if (transport === "wifi") return true;
  if (isConnecting || wifiConnecting) return false;
  if (!wifiCam) wifiCam = loadSavedCamera();
  if (!wifiCam) {
    if (!opts.silent) showToast("No Wi-Fi address saved yet. Connect over Bluetooth once while the camera is on your Wi-Fi.", "warn");
    return false;
  }
  wifiConnecting = true;
  if (!isConnected) setUiState("Connecting (Wi-Fi)…", "#f59e0b", "");
  else updateTransportUi();
  appendLog("Wi-Fi", `Looking for the camera at ${wifiCam.ip}…`);
  let ok = false;
  try {
    const found = await locateCamera(!!opts.deep);
    if (found) {
      if (transport === "ble") {                      // switching: let go of Bluetooth only now that Wi-Fi answers
        userDisconnect = true;
        await disconnectDevice();
      }
      startWifiSession(found.ip, found.info);
      ok = true;
    } else {
      appendLog("Wi-Fi", "Camera did not answer over Wi-Fi.");
      if (!opts.silent) showToast("Camera not reachable over Wi-Fi. Is this phone on the same network?", "warn");
    }
  } finally {
    wifiConnecting = false;
    if (!ok && !isConnected) setUiState("Disconnected", "#f43f5e", "");
    else updateTransportUi();
  }
  return ok;
}

function startWifiSession(ip, info) {
  wifiFails = 0;
  rememberCamera({ ip, host: info.host || (wifiCam && wifiCam.host), name: info.name || (wifiCam && wifiCam.name) });
  onConnectedSuccess(info.name || (wifiCam && wifiCam.name) || "pyCAM", "wifi");
}

async function disconnectWifi() {
  if (transport !== "wifi") return;
  userDisconnect = true;
  cleanupSession();
}

async function toggleWifiConnection() {
  if (isConnecting || wifiConnecting) return;
  if (transport === "wifi") { await disconnectWifi(); return; }
  if (transport === "ble") {
    if (cam.wifi.st !== "connected") {
      showToast("The camera is not on Wi-Fi yet. Add your network in the Network tab first.", "warn");
      return;
    }
    await connectWifi({ deep: false });
    return;
  }
  await connectWifi({ deep: true });
}

async function switchToBle() {
  userDisconnect = true;
  cleanupSession();                                // ends the Wi-Fi session
  await connectDevice({ preferSaved: true });
  if (!isConnected) connectWifi({ silent: true });  // picker cancelled / camera off: go back to what worked
}

// Called from cleanupSession() after a Bluetooth link dropped that the user did not ask for.
function wifiFallbackAfterBleLoss() {
  if (!wifiCam || !prefs.autoWifi) return;
  showToast("Bluetooth lost, trying Wi-Fi…", "info");
  connectWifi({ deep: false, silent: true }).then((ok) => {
    if (!ok) showToast("Camera not reachable. Tap Bluetooth or Wi-Fi to reconnect.", "warn");
  });
}

// After a reboot or a short Wi-Fi dropout: keep probing the saved address until the camera answers.
async function wifiRetryLoop(attempts, initialDelay) {
  if (wifiRetrying) return;
  wifiRetrying = true;
  setUiState(initialDelay ? "Rebooting…" : "Reconnecting (Wi-Fi)…", "#f59e0b", "");
  await sleep(initialDelay);
  for (let i = 1; i <= attempts && !isConnected; i++) {
    const found = wifiCam ? await locateCamera(false) : null;
    if (found) { startWifiSession(found.ip, found.info); wifiRetrying = false; return; }
    await sleep(1500);
  }
  wifiRetrying = false;
  if (!isConnected) {
    setUiState("Disconnected", "#f43f5e", "");
    showToast("Camera did not come back on Wi-Fi. Tap Bluetooth or Wi-Fi to reconnect.", "warn");
  }
}

// ---------------------------------------------------------------- command channel over HTTP
const WIFI_TIMEOUTS = { status: 4000, ping: 4000, ls: 5000, photo: 15000, wifi_scan: 20000 };

async function wifiSend(cmd) {
  const base = cmd.split(" ")[0].toLowerCase();
  logTx(cmd);
  if (base === "abort") return;                                  // BLE file streaming only
  if (base === "get") {
    handleIncomingText("ERR:get|not available over Wi-Fi\n");
    return;
  }
  if (!wifiCam) throw new Error("No Wi-Fi address");
  const leaves = base === "wifi_disconnect" || base === "wifi_forget";
  let text = "";
  try {
    const url = `http://${wifiCam.ip}/cmd?t=${encodeURIComponent(wifiCam.token)}&c=${encodeURIComponent(cmd)}`;
    const res = await fetchWithTimeout(url, WIFI_TIMEOUTS[base] || 8000);
    if (!res.ok) throw new Error(`HTTP ${res.status}`);
    text = await res.text();
    wifiFails = 0;
  } catch (e) {
    if (!leaves) {
      wifiFails++;
      appendLog("Send Error", `Wi-Fi: ${e.message || e}`);
      if (wifiFails >= 3) wifiLinkLost();
      throw e;
    }
  }
  txCount++;
  updateCounterDisplay();
  if (text) handleIncomingText(text);                            // same parser as BLE notifications
  if (leaves) {
    showToast("Camera left Wi-Fi, the Wi-Fi connection ended", "info");
    userDisconnect = true;
    cleanupSession();
  }
}

function wifiLinkLost() {
  if (transport !== "wifi") return;
  appendLog("Wi-Fi", "Link lost");
  showToast("Wi-Fi link lost", "warn");
  cleanupSession();                                              // not a user action: retry below
  wifiRetryLoop(5, 0);
}

// ---------------------------------------------------------------- UI
function updateTransportUi() {
  const bleBtn = $("connect-btn"), wifiBtn = $("wifi-btn");
  const busy = isConnecting || wifiConnecting;
  const label = (btn, text, on) => {
    if (!btn) return;
    const span = btn.querySelector("span");
    if (span && span.textContent !== text) span.textContent = text;
    btn.classList.toggle("on", !!on);
    btn.disabled = busy;
  };
  label(bleBtn, isConnecting ? "Connecting…" : transport === "ble" ? "Disconnect" : transport === "wifi" ? "Switch to BT" : "Bluetooth", transport === "ble");
  label(wifiBtn, wifiConnecting ? "Connecting…" : transport === "wifi" ? "Disconnect" : transport === "ble" ? "Switch to Wi-Fi" : "Wi-Fi", transport === "wifi");

  if (isConnected) setText("status-text", `Connected · ${transport === "wifi" ? "Wi-Fi" : "Bluetooth"}`);
  const badge = $("backend-badge");
  if (badge) {
    if (transport === "wifi") { badge.textContent = "Wi-Fi"; badge.style.color = "#6ee7b7"; }
    else if (typeof initBackendUI === "function") initBackendUI();
  }
  renderSavedCamera();
}

function wifiInit() {
  wifiCam = loadSavedCamera();
  renderSavedCamera();
  updateTransportUi();
  if (wifiCam && prefs.autoWifi) setTimeout(() => connectWifi({ silent: true }), 400);
  document.addEventListener("visibilitychange", () => {
    if (document.hidden) return;
    if (transport === "wifi") requestStatus();                   // detect a dead link right away after the phone woke up
    else if (!isConnected && !isConnecting && wifiCam && prefs.autoWifi) connectWifi({ silent: true });
  });
}
