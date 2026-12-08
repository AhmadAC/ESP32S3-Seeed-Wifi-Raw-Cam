#include "cam_wifi.h"
#include "cam_config.h"
#include "cam_storage.h"
#include "cam_ble.h"
#include "cam_camera.h"
#include "cam_cmd.h"
#include "cam_stream.h"
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include "esp_camera.h"
#include <esp_wifi.h>
#include <esp_sntp.h>

enum WifiState { WS_IDLE, WS_CONNECTING, WS_CONNECTED, WS_FAILED };

static WifiState g_state = WS_IDLE;
static uint32_t  g_t0 = 0;
static bool      g_scanning = false;
static WebServer *g_http = nullptr;
static uint32_t  g_ntpDeadline = 0;
static bool      g_inHttp = false;        // true while WebServer::handleClient() is running
static bool      g_stopPending = false;   // stopHttp() requested from inside a handler
static bool      g_mdnsUp = false;

static void restoreControllerChannel() {
    esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);
}

static void toHex(const char *in, char *out, size_t outLen) {
    static const char *h = "0123456789abcdef";
    size_t n = strlen(in), j = 0;
    for (size_t i = 0; i < n && j + 2 < outLen; i++) {
        out[j++] = h[(uint8_t)in[i] >> 4];
        out[j++] = h[(uint8_t)in[i] & 15];
    }
    out[j] = 0;
}

// mDNS / DNS-SD host name derived from the BLE name: "pyCAM-XIAO" -> "pycam-xiao" (reachable as pycam-xiao.local)
static void makeHost(char *out, size_t n) {
    size_t j = 0;
    for (const char *p = cfg.bleName; *p && j + 1 < n; p++) {
        char c = (char)tolower((unsigned char)*p);
        out[j++] = (isalnum((unsigned char)c) ? c : '-');
    }
    out[j] = 0;
    if (!out[0]) strlcpy(out, "pycam", n);
}

static void startMdns() {
    if (g_mdnsUp) return;
    char host[40];
    makeHost(host, sizeof(host));
    if (MDNS.begin(host)) {
        MDNS.addService("http", "tcp", 80);
        g_mdnsUp = true;
    }
}

static void stopMdns() {
    if (!g_mdnsUp) return;
    MDNS.end();
    g_mdnsUp = false;
}

// ----------------------------------------------------
// HTTP server (only runs while joined to a router):
//   /status  /files  /dl   - as before
//   /snap                  - one JPEG from the live sensor (fallback live view for older apps; see cam_stream.cpp for port 81)
//   /cmd?c=<command>       - runs any control command and returns the reply lines (the BLE protocol, over HTTP)
// ----------------------------------------------------
static void sendCors() {
    g_http->sendHeader("Access-Control-Allow-Origin", "*");
    g_http->sendHeader("Access-Control-Allow-Headers", "*");
    g_http->sendHeader("Access-Control-Allow-Private-Network", "true");
    g_http->sendHeader("Cache-Control", "no-store");
}

static bool httpAuthorised() {
    if (g_http->hasArg("t") && g_http->arg("t") == cfg.httpToken) return true;
    sendCors();
    g_http->send(403, "text/plain", "forbidden");
    return false;
}

static void httpStatus() {
    if (!httpAuthorised()) return;
    String s = "{\"name\":\"";
    s += cfg.bleName;
    char host[40];
    makeHost(host, sizeof(host));
    s += "\",\"fw\":\"" FW_VERSION "\",\"host\":\"";
    s += host;
    s += ".local\",\"ip\":\"";
    s += WiFi.localIP().toString();
    s += "\",\"ch\":";
    s += (int)WiFi.channel();
    s += ",\"time\":";
    s += (unsigned long)time(nullptr);
    s += "}";
    sendCors();
    g_http->send(200, "application/json", s);
}

struct JsonCtx { String *s; bool first; };
static void jsonFile(const char *name, size_t size, time_t mt, void *ctx) {
    JsonCtx *c = (JsonCtx *)ctx;
    if (!c->first) *c->s += ",";
    c->first = false;
    *c->s += "{\"n\":\"";
    *c->s += name;
    *c->s += "\",\"s\":";
    *c->s += (unsigned long)size;
    *c->s += ",\"t\":";
    *c->s += (unsigned long)mt;
    *c->s += "}";
}

static void httpFiles() {
    if (!httpAuthorised()) return;
    String s = "[";
    JsonCtx ctx = { &s, true };
    uint32_t total = 0;
    storageList(0, 1000, jsonFile, &ctx, total);
    s += "]";
    sendCors();
    g_http->send(200, "application/json", s);
}

static void httpDownload() {
    if (!httpAuthorised()) return;
    String name = g_http->arg("name");
    char path[96];
    if (!storageReady() || !storagePath(name.c_str(), path, sizeof(path))) {
        sendCors();
        g_http->send(400, "text/plain", "bad name");
        return;
    }
    File f = storageFS().open(path, FILE_READ);
    if (!f) {
        sendCors();
        g_http->send(404, "text/plain", "not found");
        return;
    }
    const char *mime = "application/octet-stream";
    if (name.endsWith(".jpg")) mime = "image/jpeg";
    else if (name.endsWith(".avi")) mime = "video/x-msvideo";
    sendCors();
    g_http->streamFile(f, mime);
    f.close();
}

// One JPEG straight from the sensor. Works whatever the "allowed transports" mask says: that mask only
// governs what the watch / BLE push. Runs in loop() context, so it never races the main frame loop.
static void httpSnap() {
    if (!httpAuthorised()) return;
    if (!cameraReady()) {
        sendCors();
        g_http->send(503, "text/plain", "camera not ready");
        return;
    }
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb || fb->len == 0) {
        if (fb) esp_camera_fb_return(fb);
        sendCors();
        g_http->send(503, "text/plain", "no frame");
        return;
    }
    sendCors();
    g_http->setContentLength(fb->len);
    g_http->send(200, "image/jpeg", "");
    g_http->sendContent((const char *)fb->buf, fb->len);
    esp_camera_fb_return(fb);
}

// Control commands over HTTP. Same text protocol as the BLE control channel; the reply lines come back as
// the response body. "get" / "abort" are BLE file streaming, over Wi-Fi use /dl instead.
static void httpCmd() {
    if (!httpAuthorised()) return;
    String c = g_http->arg("c");
    c.trim();
    sendCors();
    if (!c.length() || c.length() > 240) {
        g_http->send(400, "text/plain", "ERR:cmd|bad command\n");
        return;
    }
    String lc = c;
    lc.toLowerCase();
    if (lc == "get" || lc.startsWith("get ") || lc == "abort") {
        g_http->send(200, "text/plain", "ERR:get|not available over Wi-Fi, use /dl\n");
        return;
    }
    char buf[256];
    strlcpy(buf, c.c_str(), sizeof(buf));
    String out;
    out.reserve(1536);
    bleSetCapture(&out);
    cmdExecute(BLE_CONN_HTTP, buf);
    bleSetCapture(nullptr);
    g_http->send(200, "text/plain", out);
}

static void httpNotFound() {
    sendCors();
    if (g_http->method() == HTTP_OPTIONS) g_http->send(204);
    else g_http->send(404, "text/plain", "not found");
}

static void startHttp() {
    if (g_http) return;
    g_http = new WebServer(80);
    g_http->on("/status", HTTP_GET, httpStatus);
    g_http->on("/files", HTTP_GET, httpFiles);
    g_http->on("/dl", HTTP_GET, httpDownload);
    g_http->on("/snap", HTTP_GET, httpSnap);
    g_http->on("/cmd", HTTP_GET, httpCmd);
    g_http->onNotFound(httpNotFound);
    g_http->begin();
    Serial.println("HTTP download server started");
    streamStart();      // MJPEG live view on port 81 (own task, one persistent connection)
}

static void stopHttp() {
    if (!g_http) return;
    if (g_inHttp) { g_stopPending = true; return; }     // called from a handler (e.g. wifi_disconnect via /cmd)
    streamStop();
    g_http->stop();
    delete g_http;
    g_http = nullptr;
}

// ----------------------------------------------------
// Station state machine
// ----------------------------------------------------
bool wifiConnectNow() {
    if (!cfg.wifiSsid[0]) return false;
    g_state = WS_CONNECTING;
    g_t0 = millis();
    WiFi.setAutoReconnect(true);
    WiFi.begin(cfg.wifiSsid, cfg.wifiPass[0] ? cfg.wifiPass : nullptr);
    bleReplyf(BLE_CONN_ALL, "WIFIEV:connecting");
    return true;
}

void wifiDisconnectNow() {
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false, false);
    stopHttp();
    stopMdns();
    g_state = WS_IDLE;
    restoreControllerChannel();
    bleReplyf(BLE_CONN_ALL, "WIFIEV:disconnected");
}

// Serial diagnostics: WHY the station link drops is the key to the slow / disconnecting live view.
// Common reasons: 200 beacon timeout / 201 no AP found (radio or range), 2 auth expired, 8 left by the AP,
// 15 / 204 handshake timeout (AP side), 6 / 7 class-2/3 frame from a non-associated station (AP lost our state).
static void onWifiEvent(WiFiEvent_t ev, WiFiEventInfo_t info) {
    if (ev == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
        Serial.printf("WIFI: disconnected, reason %d\n", (int)info.wifi_sta_disconnected.reason);
    } else if (ev == ARDUINO_EVENT_WIFI_STA_CONNECTED) {
        Serial.printf("WIFI: associated, channel %d\n", (int)info.wifi_sta_connected.channel);
    }
}

static void wifiDiagTick() {
    static uint32_t last = 0;
    if (millis() - last < 5000) return;
    last = millis();
    wifi_ps_type_t ps = WIFI_PS_NONE;
    esp_wifi_get_ps(&ps);
    Serial.printf("WIFI: rssi %d dBm, ch %d, ps %d, heap %u, psram %u, stream %d\n",
                  (int)WiFi.RSSI(), (int)WiFi.channel(), (int)ps,
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram(), streamRunning() ? 1 : 0);
}

void wifiBegin() {
    WiFi.onEvent(onWifiEvent);
    if (cfg.wifiAuto && cfg.wifiSsid[0]) wifiConnectNow();
}

bool wifiConnected()  { return g_state == WS_CONNECTED && WiFi.status() == WL_CONNECTED; }
bool wifiRadioBusy()  { return g_state == WS_CONNECTING || g_scanning; }

bool wifiOnControllerChannel() {
    if (!wifiConnected()) return true;
    uint8_t ch = 0;
    wifi_second_chan_t sc;
    esp_wifi_get_channel(&ch, &sc);
    return ch == WIFI_CHANNEL;
}

const char *wifiStateName() {
    switch (g_state) {
        case WS_CONNECTING: return "connecting";
        case WS_CONNECTED:  return "connected";
        case WS_FAILED:     return "failed";
        default:            return "idle";
    }
}

void wifiLoop() {
    if (g_state == WS_CONNECTING) {
        if (WiFi.status() == WL_CONNECTED) {
            g_state = WS_CONNECTED;
            WiFi.setSleep(false);       // modem sleep adds up to one beacon interval (~100 ms) to every packet exchange
            startHttp();
            startMdns();
            bleReplyf(BLE_CONN_ALL, "WIFIEV:connected|%s|%d", WiFi.localIP().toString().c_str(), (int)WiFi.channel());
            if (cfg.ntpAuto) wifiStartNtp();
        } else if (millis() - g_t0 > 20000) {
            WiFi.setAutoReconnect(false);
            WiFi.disconnect(false, false);
            g_state = WS_FAILED;
            restoreControllerChannel();
            bleReplyf(BLE_CONN_ALL, "WIFIEV:failed|timeout");
        }
    } else if (g_state == WS_CONNECTED) {
        if (WiFi.status() != WL_CONNECTED) {
            stopHttp();
            stopMdns();
            g_state = WS_CONNECTING;      // auto-reconnect is on; give it 20 s before giving up
            g_t0 = millis();
            bleReplyf(BLE_CONN_ALL, "WIFIEV:lost");
        } else if (g_http) {
            wifiDiagTick();
            g_inHttp = true;
            g_http->handleClient();
            g_inHttp = false;
            if (g_stopPending) { g_stopPending = false; stopHttp(); }
        }
    }
    wifiPollNtp();
}

// ----------------------------------------------------
// NTP
// ----------------------------------------------------
void wifiStartNtp() {
    if (!wifiConnected()) return;
    sntp_set_sync_status(SNTP_SYNC_STATUS_RESET);
    configTime(0, 0, "pool.ntp.org", "time.google.com", "time.cloudflare.com");
    g_ntpDeadline = millis() + 15000;
    if (g_ntpDeadline == 0) g_ntpDeadline = 1;
}

void wifiPollNtp() {
    if (!g_ntpDeadline) return;
    if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
        g_ntpDeadline = 0;
        bleReplyf(BLE_CONN_ALL, "TIME:epoch=%lu|tz=%d|valid=1|src=ntp", (unsigned long)time(nullptr), (int)cfg.tzMin);
    } else if ((int32_t)(millis() - g_ntpDeadline) > 0) {
        g_ntpDeadline = 0;
        bleReplyf(BLE_CONN_ALL, "ERR:ntp|timeout");
    }
}

// ----------------------------------------------------
// Scan / status
// ----------------------------------------------------
void wifiScanAndReport(uint16_t conn) {
    g_scanning = true;
    int n = WiFi.scanNetworks(false, false);   // blocking; pauses ESP-NOW/raw for a couple of seconds
    int sent = 0;
    for (int i = 0; i < n && sent < 16; i++) {
        String ssid = WiFi.SSID(i);
        if (ssid.length() == 0 || ssid.length() > 32) continue;
        char hex[72];
        toHex(ssid.c_str(), hex, sizeof(hex));
        bleReplyf(conn, "WSCAN:%s|%d|%d|%d", hex, (int)WiFi.RSSI(i), (int)WiFi.channel(i),
                  WiFi.encryptionType(i) != WIFI_AUTH_OPEN ? 1 : 0);
        sent++;
    }
    WiFi.scanDelete();
    if (!wifiConnected()) restoreControllerChannel();
    g_scanning = false;
    bleReplyf(conn, "WSCANEND:%d", sent);
}

void wifiStatusLine(char *out, size_t n) {
    char hex[72], host[40];
    toHex(cfg.wifiSsid, hex, sizeof(hex));
    makeHost(host, sizeof(host));
    bool up = wifiConnected();
    snprintf(out, n, "WIFI:st=%s|ssid=%s|saved=%d|auto=%d|ntp=%d|ip=%s|rssi=%d|ch=%d|http=%d|token=%s|host=%s.local",
             wifiStateName(), hex, cfg.wifiSsid[0] ? 1 : 0, cfg.wifiAuto ? 1 : 0, cfg.ntpAuto ? 1 : 0,
             up ? WiFi.localIP().toString().c_str() : "", up ? (int)WiFi.RSSI() : 0,
             up ? (int)WiFi.channel() : 0, g_http ? 1 : 0, cfg.httpToken, host);
}
