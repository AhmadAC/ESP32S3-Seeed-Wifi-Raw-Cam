"use strict";
function switchTab(name) {
  document.querySelectorAll(".tab-panel").forEach((p) => p.classList.toggle("active", p.id === `tab-${name}`));
  document.querySelectorAll(".tab-btn").forEach((b) => b.classList.toggle("active", b.dataset.tab === name));
  try { localStorage.setItem("pycam_tab", name); } catch (e) {}
  if (name === "files" && isConnected && !xferBusy()) refreshFiles();
  if (name !== "camera" && typeof live !== "undefined" && live.on) stopLive();
}

window.addEventListener("DOMContentLoaded", () => {
  initBackendUI();
  initCameraUi();
  wifiInit();                       // saved camera address + automatic Wi-Fi connect
  let tab = "camera";
  try { tab = localStorage.getItem("pycam_tab") || tab; } catch (e) {}
  switchTab(document.getElementById(`tab-${tab}`) ? tab : "camera");
  document.addEventListener("visibilitychange", () => { if (document.hidden && live.on) stopLive(); });
});
