#include "cam_cmd.h"
#include "cam_config.h"
#include "cam_storage.h"
#include "cam_camera.h"
#include "cam_recorder.h"
#include "cam_link.h"
#include "cam_ble.h"
#include "cam_wifi.h"
#include <WiFi.h>
#include <sys/time.h>

static uint32_t g_rebootAt = 0;

// ----------------------------------------------------
// helpers
// ----------------------------------------------------
static int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool hexDecode(const char *hex, char *out, size_t outLen) {
    size_t n = strlen(hex);
    if (n % 2 || n / 2 + 1 > outLen) return false;
    for (size_t i = 0; i < n; i += 2) {
        int a = hexVal(hex[i]), b = hexVal(hex[i + 1]);
        if (a < 0 || b < 0) return false;
        out[i / 2] = (char)((a << 4) | b);
    }
    out[n / 2] = 0;
    return true;
}

static void scheduleReboot(uint32_t ms) { g_rebootAt = millis() + ms; if (!g_rebootAt) g_rebootAt = 1; }

static bool validBleName(const char *s) {
    size_t n = strlen(s);
    if (n < 1 || n > BLE_NAME_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c < 0x20 || c > 0x7E || c == '|') return false;
    }
    return true;
}

static void trim(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

// ----------------------------------------------------
// status
// ----------------------------------------------------
static void sendStatus(uint16_t conn) {
    uint64_t total, used;
    storageStats(total, used, false);
    char mac[20];
    linkControllerMac(mac, sizeof(mac));

    bleReplyf(conn, "SYS:name=%s|fw=%s|proto=%d|up=%lu|heap=%lu|psram=%lu|time=%lu|tz=%d|valid=%d|cam=%d|rec=%d|recms=%lu|recfr=%lu",
              cfg.bleName, FW_VERSION, CTL_PROTO_VERSION, (unsigned long)(millis() / 1000),
              (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getFreePsram(),
              (unsigned long)time(nullptr), (int)cfg.tzMin, timeValid() ? 1 : 0,
              cameraReady() ? 1 : 0, recActive() ? 1 : 0,
              (unsigned long)recElapsedMs(), (unsigned long)recFrames());

    bleReplyf(conn, "LINK:ctlr=%s|xpreq=%u|allow=%u|espnow=%d|espnowrun=%d|pycar=%d|blevid=%d|bleconn=%d|chok=%d",
              mac, (unsigned)linkRequestedMask(), (unsigned)cfg.allowMask, cfg.espnowEnabled ? 1 : 0,
              linkEspNowRunning() ? 1 : 0, cfg.pycarAuto ? 1 : 0, bleVideoSubscribers(),
              bleConnectionCount(), wifiOnControllerChannel() ? 1 : 0);

    char w[260];
    wifiStatusLine(w, sizeof(w));
    bleReplyLine(conn, w);

    bleReplyf(conn, "STO:kind=%s|ok=%d|total=%llu|used=%llu",
              storageKind(), storageReady() ? 1 : 0, (unsigned long long)total, (unsigned long long)used);

    bleReplyf(conn, "CFG:fss=%u|fsp=%u|fsv=%u|qs=%u|qp=%u|vf=%d|hm=%d|br=%d|ct=%d|sa=%d|fps=%u|maxrec=%u",
              cfg.sizeStream, cfg.sizePhoto, cfg.sizeVideo, cfg.qStream, cfg.qPhoto,
              cfg.vflip ? 1 : 0, cfg.hmirror ? 1 : 0, cfg.bright, cfg.contrast, cfg.sat,
              cfg.fpsCap, cfg.maxRecSec);
    bleReplyLine(conn, "STEND");
}

// ----------------------------------------------------
// settings
// ----------------------------------------------------
static bool applySetting(const char *key, long v, const char **err) {
    if (!strcmp(key, "allow"))        { cfg.allowMask = (uint8_t)v & XPORT_ALL; }
    else if (!strcmp(key, "espnow"))  { cfg.espnowEnabled = v != 0; if (!linkSetEspNow(cfg.espnowEnabled) && cfg.espnowEnabled) { *err = "espnow init failed"; return false; } }
    else if (!strcmp(key, "pycar"))   { cfg.pycarAuto = v != 0; }
    else if (!strcmp(key, "wauto"))   { cfg.wifiAuto = v != 0; }
    else if (!strcmp(key, "ntpauto")) { cfg.ntpAuto = v != 0; }
    else if (!strcmp(key, "tz"))      { if (v < -720 || v > 840) { *err = "range"; return false; } cfg.tzMin = (int16_t)v; }
    else if (!strcmp(key, "fss"))     { if (v < 0 || v >= FRAME_SIZE_COUNT) { *err = "range"; return false; } cfg.sizeStream = (uint8_t)v; if (!recActive()) cameraSetSize(cfg.sizeStream); }
    else if (!strcmp(key, "fsp"))     { if (v < 0 || v >= FRAME_SIZE_COUNT) { *err = "range"; return false; } cfg.sizePhoto = (uint8_t)v; }
    else if (!strcmp(key, "fsv"))     { if (v < 0 || v >= FRAME_SIZE_COUNT) { *err = "range"; return false; } cfg.sizeVideo = (uint8_t)v; }
    else if (!strcmp(key, "qs"))      { if (v < 4 || v > 63) { *err = "range"; return false; } cfg.qStream = (uint8_t)v; cameraSetQuality(cfg.qStream); }
    else if (!strcmp(key, "qp"))      { if (v < 4 || v > 63) { *err = "range"; return false; } cfg.qPhoto = (uint8_t)v; }
    else if (!strcmp(key, "vf"))      { cfg.vflip = v != 0;   cameraApplyImageSettings(); }
    else if (!strcmp(key, "hm"))      { cfg.hmirror = v != 0; cameraApplyImageSettings(); }
    else if (!strcmp(key, "br"))      { if (v < -2 || v > 2) { *err = "range"; return false; } cfg.bright = (int8_t)v;   cameraApplyImageSettings(); }
    else if (!strcmp(key, "ct"))      { if (v < -2 || v > 2) { *err = "range"; return false; } cfg.contrast = (int8_t)v; cameraApplyImageSettings(); }
    else if (!strcmp(key, "sa"))      { if (v < -2 || v > 2) { *err = "range"; return false; } cfg.sat = (int8_t)v;      cameraApplyImageSettings(); }
    else if (!strcmp(key, "fps"))     { if (v < 0 || v > 30) { *err = "range"; return false; } cfg.fpsCap = (uint8_t)v; }
    else if (!strcmp(key, "maxrec"))  { if (v < 5 || v > 3600) { *err = "range"; return false; } cfg.maxRecSec = (uint16_t)v; }
    else { *err = "unknown key"; return false; }
    return true;
}

// ----------------------------------------------------
// recording
// ----------------------------------------------------
void cmdFinishRecording(const char *reason) {
    RecInfo info;
    bool ok = recStop(info);
    cameraSetSize(cfg.sizeStream);            // back to the size the watch expects
    if (info.name[0]) {
        bleReplyf(BLE_CONN_ALL, "REC:stop|%s|%lu|%lu|%lu|%s%s", info.name, (unsigned long)info.frames,
                  (unsigned long)info.ms, (unsigned long)info.bytes, reason, ok ? "" : " (index error)");
    }
}

static void doRecStart(uint16_t conn) {
    if (!cameraReady()) { bleReplyf(conn, "ERR:rec_start|camera not ready"); return; }
    if (recActive())    { bleReplyf(conn, "ERR:rec_start|already recording"); return; }
    const char *err = "";
    char name[48];
    cameraSetSize(cfg.sizeVideo);
    const FrameSizeInfo &fi = cameraSizeInfo(cameraCurrentSize());
    if (!recStart(fi.w, fi.h, name, sizeof(name), &err)) {
        cameraSetSize(cfg.sizeStream);
        bleReplyf(conn, "ERR:rec_start|%s", err);
        return;
    }
    bleReplyf(BLE_CONN_ALL, "REC:start|%s|%u|%u", name, fi.w, fi.h);
}

// ----------------------------------------------------
// file listing
// ----------------------------------------------------
struct ListCtx { uint16_t conn; };
static void listCb(const char *name, size_t size, time_t mt, void *ctx) {
    bleReplyf(((ListCtx *)ctx)->conn, "FILE:%s|%lu|%lu", name, (unsigned long)size, (unsigned long)mt);
}

// ----------------------------------------------------
// dispatcher
// ----------------------------------------------------
void cmdExecute(uint16_t conn, char *line) {
    trim(line);
    if (!line[0]) return;

    char *arg = strchr(line, ' ');
    if (arg) { *arg++ = 0; trim(arg); } else { arg = line + strlen(line); }
    for (char *p = line; *p; p++) *p = tolower(*p);

    if (!strcmp(line, "ping")) {
        bleReplyLine(conn, "PONG");
    }
    else if (!strcmp(line, "hello")) {
        bleReplyf(conn, "HELLO:fw=%s|proto=%d|name=%s|chip=ESP32-S3", FW_VERSION, CTL_PROTO_VERSION, cfg.bleName);
        sendStatus(conn);
    }
    else if (!strcmp(line, "status")) {
        sendStatus(conn);
    }
    // ---------- identity ----------
    else if (!strcmp(line, "getname")) {
        bleReplyf(conn, "NAME:%s", cfg.bleName);
    }
    else if (!strcmp(line, "setname")) {
        if (!validBleName(arg)) { bleReplyf(conn, "ERR:setname|1-%d printable ASCII chars, no '|'", BLE_NAME_MAX); return; }
        strlcpy(cfg.bleName, arg, sizeof(cfg.bleName));
        cfgSave();
        bleReplyf(conn, "NAME:%s", cfg.bleName);
        bleReplyf(conn, "REBOOT:rename");
        scheduleReboot(900);      // the advertised name is applied at the next boot
    }
    else if (!strcmp(line, "reboot")) {
        bleReplyf(conn, "REBOOT:requested");
        scheduleReboot(600);
    }
    else if (!strcmp(line, "factory")) {
        if (strcmp(arg, "confirm") != 0) { bleReplyf(conn, "ERR:factory|send 'factory confirm'"); return; }
        cfgFactoryReset();
        bleReplyf(conn, "REBOOT:factory");
        scheduleReboot(900);
    }
    // ---------- clock ----------
    else if (!strcmp(line, "time")) {
        // time <epoch seconds> [tz minutes east of UTC]
        char *tzs = strchr(arg, ' ');
        if (tzs) { *tzs++ = 0; }
        unsigned long long epoch = strtoull(arg, nullptr, 10);
        if (epoch < 1700000000ULL || epoch > 4102444800ULL) { bleReplyf(conn, "ERR:time|bad epoch"); return; }
        struct timeval tv = { (time_t)epoch, 0 };
        settimeofday(&tv, nullptr);
        if (tzs && *tzs) {
            long tz = strtol(tzs, nullptr, 10);
            if (tz >= -720 && tz <= 840) { cfg.tzMin = (int16_t)tz; cfgSave(); }
        }
        bleReplyf(conn, "TIME:epoch=%lu|tz=%d|valid=1|src=phone", (unsigned long)time(nullptr), (int)cfg.tzMin);
    }
    else if (!strcmp(line, "ntp")) {
        if (!wifiConnected()) { bleReplyf(conn, "ERR:ntp|join Wi-Fi first"); return; }
        wifiStartNtp();
        bleReplyf(conn, "OK:ntp|started");
    }
    // ---------- Wi-Fi ----------
    else if (!strcmp(line, "wifi_set")) {
        // wifi_set <hex ssid> <hex password or -> <connect 0|1>
        char *p1 = arg, *p2 = nullptr, *p3 = nullptr;
        p2 = strchr(p1, ' '); if (p2) *p2++ = 0;
        if (p2) { p3 = strchr(p2, ' '); if (p3) *p3++ = 0; }
        char ssid[34], pass[66];
        if (!p1[0] || !hexDecode(p1, ssid, sizeof(ssid)) || !ssid[0]) { bleReplyf(conn, "ERR:wifi_set|bad ssid"); return; }
        if (!p2 || !strcmp(p2, "-")) pass[0] = 0;
        else if (!hexDecode(p2, pass, sizeof(pass)) || strlen(pass) > 63) { bleReplyf(conn, "ERR:wifi_set|bad password"); return; }
        if (pass[0] && strlen(pass) < 8) { bleReplyf(conn, "ERR:wifi_set|password must be 8-63 chars"); return; }
        strlcpy(cfg.wifiSsid, ssid, sizeof(cfg.wifiSsid));
        strlcpy(cfg.wifiPass, pass, sizeof(cfg.wifiPass));
        cfgSave();
        bleReplyf(conn, "OK:wifi_set|saved");
        if (p3 && *p3 == '1') wifiConnectNow();
        sendStatus(conn);
    }
    else if (!strcmp(line, "wifi_connect")) {
        if (!wifiConnectNow()) bleReplyf(conn, "ERR:wifi_connect|no saved network");
        else bleReplyf(conn, "OK:wifi_connect|started");
    }
    else if (!strcmp(line, "wifi_disconnect")) {
        wifiDisconnectNow();
        sendStatus(conn);
    }
    else if (!strcmp(line, "wifi_forget")) {
        wifiDisconnectNow();
        cfg.wifiSsid[0] = 0;
        cfg.wifiPass[0] = 0;
        cfg.wifiAuto = false;
        cfgSave();
        bleReplyf(conn, "OK:wifi_forget");
        sendStatus(conn);
    }
    else if (!strcmp(line, "wifi_scan")) {
        wifiScanAndReport(conn);
    }
    // ---------- settings ----------
    else if (!strcmp(line, "set")) {
        // set <key> <integer>
        char *val = strchr(arg, ' ');
        if (!val) { bleReplyf(conn, "ERR:set|usage: set <key> <value>"); return; }
        *val++ = 0;
        trim(val);
        const char *err = "";
        long v = strtol(val, nullptr, 10);
        if (!applySetting(arg, v, &err)) { bleReplyf(conn, "ERR:set|%s|%s", arg, err); return; }
        cfgSave();
        bleReplyf(conn, "OK:set|%s|%ld", arg, v);
        sendStatus(conn);
    }
    else if (!strcmp(line, "forget_ctlr")) {
        linkForgetController();
        bleReplyf(conn, "OK:forget_ctlr");
        sendStatus(conn);
    }
    // ---------- capture ----------
    else if (!strcmp(line, "photo")) {
        char name[48];
        size_t bytes = 0;
        uint8_t sz = 0;
        const char *err = "";
        if (!cameraCapturePhoto(name, sizeof(name), bytes, sz, &err)) { bleReplyf(conn, "ERR:photo|%s", err); return; }
        const FrameSizeInfo &fi = cameraSizeInfo(sz);
        bleReplyf(BLE_CONN_ALL, "PHOTO:%s|%lu|%ux%u", name, (unsigned long)bytes, fi.w, fi.h);
    }
    else if (!strcmp(line, "rec_start")) {
        doRecStart(conn);
    }
    else if (!strcmp(line, "rec_stop")) {
        if (!recActive()) { bleReplyf(conn, "ERR:rec_stop|not recording"); return; }
        cmdFinishRecording("stopped");
    }
    // ---------- files ----------
    else if (!strcmp(line, "ls")) {
        if (!storageReady()) { bleReplyf(conn, "ERR:ls|no storage"); return; }
        uint32_t start = (uint32_t)strtoul(arg, nullptr, 10);
        uint32_t total = 0;
        ListCtx ctx = { conn };
        uint32_t n = storageList(start, 40, listCb, &ctx, total);
        bleReplyf(conn, "FILES:%lu|%lu|%lu", (unsigned long)total, (unsigned long)start, (unsigned long)n);
        uint64_t t, u;
        storageStats(t, u, true);
        bleReplyf(conn, "STO:kind=%s|ok=1|total=%llu|used=%llu", storageKind(), (unsigned long long)t, (unsigned long long)u);
    }
    else if (!strcmp(line, "get")) {
        char *off = strchr(arg, ' ');
        uint32_t offset = 0;
        if (off) { *off++ = 0; offset = (uint32_t)strtoul(off, nullptr, 10); }
        bleXferStart(conn, arg, offset);
    }
    else if (!strcmp(line, "abort")) {
        bleXferAbort(BLE_CONN_ALL);
        bleReplyf(conn, "OK:abort");
    }
    else if (!strcmp(line, "del")) {
        if (!storageDelete(arg)) bleReplyf(conn, "ERR:del|%s", arg);
        else bleReplyf(conn, "OK:del|%s", arg);
    }
    else if (!strcmp(line, "remount")) {
        if (recActive()) { bleReplyf(conn, "ERR:remount|recording"); return; }
        storageBegin();
        bleReplyf(conn, "OK:remount|%s", storageKind());
        sendStatus(conn);
    }
    else {
        bleReplyf(conn, "ERR:unknown|%s", line);
    }
}

void cmdLoop() {
    if (g_rebootAt && (int32_t)(millis() - g_rebootAt) > 0) {
        if (recActive()) cmdFinishRecording("reboot");
        Serial.println("Rebooting...");
        delay(100);
        ESP.restart();
    }
}
