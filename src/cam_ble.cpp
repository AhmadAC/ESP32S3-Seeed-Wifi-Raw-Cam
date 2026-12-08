#include "cam_ble.h"
#include "cam_config.h"
#include "cam_storage.h"
#include "cam_link.h"
#include "cam_cmd.h"
#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#define BLE_SERVICE_UUID    "7d1c0001-3a0e-4f5b-9c11-5e57a7c4c0de"
#define BLE_VIDEO_CHR_UUID  "7d1c0002-3a0e-4f5b-9c11-5e57a7c4c0de"
#define BLE_CTL_RX_UUID     "7d1c0003-3a0e-4f5b-9c11-5e57a7c4c0de"
#define BLE_CTL_TX_UUID     "7d1c0004-3a0e-4f5b-9c11-5e57a7c4c0de"
#define BLE_TX_POWER_DBM    9

// Experimental: require an encrypted (bonded) link before accepting control writes.
// Leave at 0 unless you have tested the iOS pairing prompt with your launcher app.
#define CAM_BLE_REQUIRE_ENCRYPTION  0

#define BLE_MAX_PAYLOAD     232     // ATT MTU 247 - 3 - 12
#define BLE_MIN_PAYLOAD     16      // below this the MTU exchange has not finished yet
#define CV_HEADER_LEN       12
#define MAX_CONN            3
#define CMD_MAX             320
#define CMD_QUEUE_LEN       8
#define XFER_BUF            2048
#define XFER_HDR            5       // 0x01 + u32 offset

// True when the Arduino core's sdkconfig turned on BLE 5 extended advertising.
#if defined(CONFIG_BT_NIMBLE_EXT_ADV) && CONFIG_BT_NIMBLE_EXT_ADV
#define CAM_BLE_EXT_ADV     1
#else
#define CAM_BLE_EXT_ADV     0
#endif

struct Conn {
    volatile bool used;
    volatile uint16_t handle;
    volatile bool subVideo;
    volatile bool subCtl;
    char     rx[CMD_MAX];
    uint16_t rxLen;
    bool     rxOverflow;
};

struct CmdItem {
    uint16_t conn;
    char     text[CMD_MAX];
};

static Conn g_conn[MAX_CONN];
static NimBLEServer *g_server = nullptr;
static NimBLECharacteristic *g_videoChr = nullptr;
static NimBLECharacteristic *g_ctlTx = nullptr;
static QueueHandle_t g_cmdQueue = nullptr;

// ----------------------------------------------------
// Connection table
// ----------------------------------------------------
static Conn *findConn(uint16_t handle) {
    for (auto &c : g_conn) if (c.used && c.handle == handle) return &c;
    return nullptr;
}

static Conn *addConn(uint16_t handle) {
    Conn *c = findConn(handle);
    if (c) return c;
    for (auto &slot : g_conn) {
        if (!slot.used) {
            slot.handle = handle;
            slot.subVideo = false;
            slot.subCtl = false;
            slot.rxLen = 0;
            slot.rxOverflow = false;
            slot.used = true;
            return &slot;
        }
    }
    return nullptr;
}

static void removeConn(uint16_t handle) {
    Conn *c = findConn(handle);
    if (c) { c->used = false; c->subVideo = false; c->subCtl = false; }
}

int bleConnectionCount() {
    int n = 0;
    for (auto &c : g_conn) if (c.used) n++;
    return n;
}

int bleVideoSubscribers() {
    int n = 0;
    for (auto &c : g_conn) if (c.used && c.subVideo) n++;
    return n;
}

static int payloadFor(uint16_t handle, int overhead, int maxPayload) {
    int mtu = g_server ? (int)g_server->getPeerMTU(handle) : 23;
    int p = mtu - 3 - overhead;
    return p > maxPayload ? maxPayload : p;
}

// ----------------------------------------------------
// Advertising
// ----------------------------------------------------
static void startBleAdvertising() {
    if (g_server && (int)g_server->getConnectedCount() >= MAX_CONN) return;
#if CAM_BLE_EXT_ADV
    NimBLEDevice::startAdvertising(0);   // extended advertising instance 0
#else
    NimBLEDevice::startAdvertising();
#endif
}

class CamServerCallbacks : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer *server, NimBLEConnInfo &connInfo) override {
        uint16_t handle = connInfo.getConnHandle();
        addConn(handle);
        server->updateConnParams(handle, 12, 12, 0, 400);   // 15 ms interval for throughput
        Serial.printf("BLE: central connected (%d total)\n", bleConnectionCount());
        startBleAdvertising();   // stay discoverable so the watch and the phone can both connect
    }
    void onDisconnect(NimBLEServer *server, NimBLEConnInfo &connInfo, int reason) override {
        uint16_t handle = connInfo.getConnHandle();
        removeConn(handle);
        bleXferAbort(handle);
        Serial.printf("BLE: central disconnected (reason %d), advertising again\n", reason);
        startBleAdvertising();
    }
};

class VideoChrCallbacks : public NimBLECharacteristicCallbacks {
    void onSubscribe(NimBLECharacteristic *chr, NimBLEConnInfo &connInfo, uint16_t subValue) override {
        Conn *c = addConn(connInfo.getConnHandle());
        bool on = (subValue & 0x0001) != 0;
        if (c) c->subVideo = on;
        Serial.printf("BLE: video notifications %s\n", on ? "enabled" : "disabled");
    }
};

class CtlTxCallbacks : public NimBLECharacteristicCallbacks {
    void onSubscribe(NimBLECharacteristic *chr, NimBLEConnInfo &connInfo, uint16_t subValue) override {
        Conn *c = addConn(connInfo.getConnHandle());
        bool on = (subValue & 0x0001) != 0;
        if (c) c->subCtl = on;
        Serial.printf("BLE: control notifications %s\n", on ? "enabled" : "disabled");
    }
};

class CtlRxCallbacks : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic *chr, NimBLEConnInfo &connInfo) override {
        uint16_t handle = connInfo.getConnHandle();
        Conn *c = addConn(handle);
        if (!c) return;
        NimBLEAttValue v = chr->getValue();
        const uint8_t *d = v.data();
        size_t n = v.size();
        for (size_t i = 0; i < n; i++) {
            char ch = (char)d[i];
            if (ch == '\r') continue;
            if (ch == '\n') {
                if (!c->rxOverflow && c->rxLen > 0) {
                    CmdItem item;
                    item.conn = handle;
                    memcpy(item.text, c->rx, c->rxLen);
                    item.text[c->rxLen] = 0;
                    xQueueSend(g_cmdQueue, &item, 0);   // drops the command if the queue is full
                }
                c->rxLen = 0;
                c->rxOverflow = false;
            } else if (c->rxLen < CMD_MAX - 1) {
                c->rx[c->rxLen++] = ch;
            } else {
                c->rxOverflow = true;
            }
        }
    }
};

static CamServerCallbacks serverCallbacks;
static VideoChrCallbacks  videoCallbacks;
static CtlTxCallbacks     ctlTxCallbacks;
static CtlRxCallbacks     ctlRxCallbacks;

void bleBegin() {
    g_cmdQueue = xQueueCreate(CMD_QUEUE_LEN, sizeof(CmdItem));

    NimBLEDevice::init(cfg.bleName);
    NimBLEDevice::setMTU(247);
    NimBLEDevice::setPower(BLE_TX_POWER_DBM);   // NimBLE 2.x takes dBm
#if CAM_BLE_REQUIRE_ENCRYPTION
    NimBLEDevice::setSecurityAuth(true, false, true);
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
#endif

    g_server = NimBLEDevice::createServer();
    g_server->setCallbacks(&serverCallbacks, false);   // statically allocated, never delete

    NimBLEService *service = g_server->createService(BLE_SERVICE_UUID);

    g_videoChr = service->createCharacteristic(BLE_VIDEO_CHR_UUID, NIMBLE_PROPERTY::NOTIFY);
    g_videoChr->setCallbacks(&videoCallbacks);

#if CAM_BLE_REQUIRE_ENCRYPTION
    uint32_t rxProps = NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::WRITE_ENC;
#else
    uint32_t rxProps = NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR;
#endif
    NimBLECharacteristic *ctlRx = service->createCharacteristic(BLE_CTL_RX_UUID, rxProps);
    ctlRx->setCallbacks(&ctlRxCallbacks);
    g_ctlTx = service->createCharacteristic(BLE_CTL_TX_UUID, NIMBLE_PROPERTY::NOTIFY);
    g_ctlTx->setCallbacks(&ctlTxCallbacks);
    service->start();

#if CAM_BLE_EXT_ADV
    // Extended-advertising build: legacy, connectable, scannable advertisement. Advertising data
    // carries the flags and service UUID; the name goes in the scan response (a 128-bit UUID plus
    // the name would not fit the 31 byte legacy limit together).
    NimBLEExtAdvertising *advertising = NimBLEDevice::getAdvertising();

    NimBLEExtAdvertisement advData;
    advData.setLegacyAdvertising(true);
    advData.setConnectable(true);
    advData.setScannable(true);
    advData.setFlags(0x06);   // LE general discoverable, BR/EDR not supported
    advData.addServiceUUID(BLE_SERVICE_UUID);

    NimBLEExtAdvertisement scanData;
    scanData.setName(std::string(cfg.bleName));

    if (!advertising->setInstanceData(0, advData)) Serial.println("BLE: failed to set advertising data");
    if (!advertising->setScanResponseData(0, scanData)) Serial.println("BLE: failed to set scan response data");
    if (!advertising->start(0)) Serial.println("BLE: failed to start advertising");
#else
    NimBLEAdvertising *advertising = NimBLEDevice::getAdvertising();
    advertising->addServiceUUID(BLE_SERVICE_UUID);
    advertising->setName(std::string(cfg.bleName));
    advertising->enableScanResponse(true);
    if (!advertising->start()) Serial.println("BLE: failed to start advertising");
#endif
    Serial.printf("BLE: advertising as %s\n", cfg.bleName);
}

// ----------------------------------------------------
// Control channel replies (text lines)
// ----------------------------------------------------
static bool notifyRetry(const uint8_t *data, size_t len, uint16_t handle) {
    for (int attempt = 0; attempt < 30; attempt++) {
        if (g_ctlTx->notify(data, len, handle)) return true;
        delay(3);   // controller buffers full: let them drain
    }
    return false;
}

static void sendLineTo(Conn &c, const char *line) {
    if (!g_ctlTx || !c.used || !c.subCtl) return;
    int chunk = payloadFor(c.handle, 0, 180);
    if (chunk < 20) chunk = 20;
    size_t n = strlen(line);
    // Send "line\n" in MTU sized pieces. The app reassembles on '\n'.
    size_t total = n + 1;
    uint8_t buf[200];
    size_t pos = 0;
    while (pos < total) {
        size_t take = total - pos;
        if (take > (size_t)chunk) take = chunk;
        for (size_t i = 0; i < take; i++) {
            size_t idx = pos + i;
            buf[i] = idx < n ? (uint8_t)line[idx] : '\n';
        }
        if (!notifyRetry(buf, take, c.handle)) return;
        pos += take;
    }
}

static String *g_capture = nullptr;

void bleSetCapture(String *out) { g_capture = out; }

void bleReplyLine(uint16_t conn, const char *line) {
    if (g_capture && (conn == BLE_CONN_HTTP || conn == BLE_CONN_ALL)) {
        *g_capture += line;
        *g_capture += '\n';
    }
    if (conn == BLE_CONN_HTTP) return;          // HTTP only: nothing to notify over BLE
    for (auto &c : g_conn) {
        if (!c.used) continue;
        if (conn != BLE_CONN_ALL && c.handle != conn) continue;
        sendLineTo(c, line);
    }
}

void bleReplyf(uint16_t conn, const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    bleReplyLine(conn, buf);
}

// ----------------------------------------------------
// Video chunks ("CV" v2) - every subscribed central gets the frame
// ----------------------------------------------------
void bleSendVideoFrame(const camera_fb_t *fb, uint16_t frameId) {
    if (!g_videoChr || !g_server) return;
    uint8_t packet[CV_HEADER_LEN + BLE_MAX_PAYLOAD];

    for (auto &c : g_conn) {
        if (!c.used || !c.subVideo) continue;
        int payload = payloadFor(c.handle, CV_HEADER_LEN, BLE_MAX_PAYLOAD);
        if (payload < BLE_MIN_PAYLOAD) continue;   // MTU exchange still in progress

        uint16_t total_chunks = (fb->len + payload - 1) / payload;
        for (uint16_t i = 0; i < total_chunks; i++) {
            if (!c.subVideo || !c.used) break;
            int offset = i * payload;
            uint16_t len = fb->len - offset;
            if (len > payload) len = payload;

            linkWriteCvHeader(packet, frameId, i, total_chunks, (uint16_t)payload);
            memcpy(&packet[CV_HEADER_LEN], fb->buf + offset, len);

            bool sent = false;
            for (int attempt = 0; attempt < 20; attempt++) {
                if (g_videoChr->notify(packet, CV_HEADER_LEN + len, c.handle)) { sent = true; break; }
                delay(2);
            }
            if (!sent) break;   // abandon this frame for this central
        }
    }
}

// ----------------------------------------------------
// File transfer on the control TX characteristic
//   data frame: 0x01 | u32 LE file offset | payload
//   start line: GET:<name>|<offset>|<size>      end line: GETEND:<name>|<offset>|<size>|<crc32 hex>
//   (crc covers the bytes from <offset> to <size>)
// ----------------------------------------------------
static struct {
    bool     active = false;
    uint16_t conn = 0;
    File     file;
    char     name[64];
    uint32_t size = 0, startOffset = 0, pos = 0;
    uint32_t crc = 0xFFFFFFFFu;
    uint8_t  buf[XFER_BUF];
    uint16_t bufLen = 0, bufPos = 0;
} X;

bool bleXferActive() { return X.active; }

void bleXferAbort(uint16_t conn) {
    if (!X.active) return;
    if (conn != BLE_CONN_ALL && conn != X.conn) return;
    X.file.close();
    X.active = false;
}

bool bleXferStart(uint16_t conn, const char *name, uint32_t offset) {
    if (X.active) { bleReplyf(conn, "ERR:get|busy"); return false; }
    char path[96];
    if (!storageReady() || !storagePath(name, path, sizeof(path))) { bleReplyf(conn, "ERR:get|bad name"); return false; }
    X.file = storageFS().open(path, FILE_READ);
    if (!X.file) { bleReplyf(conn, "ERR:get|not found"); return false; }
    X.size = (uint32_t)X.file.size();
    if (offset > X.size) offset = X.size;
    if (offset && !X.file.seek(offset)) { X.file.close(); bleReplyf(conn, "ERR:get|seek"); return false; }

    strlcpy(X.name, name, sizeof(X.name));
    X.conn = conn;
    X.startOffset = offset;
    X.pos = offset;
    X.crc = 0xFFFFFFFFu;
    X.bufLen = X.bufPos = 0;
    X.active = true;
    bleReplyf(conn, "GET:%s|%lu|%lu", name, (unsigned long)offset, (unsigned long)X.size);
    return true;
}

static void xferPump() {
    Conn *c = findConn(X.conn);
    if (!c || !c->subCtl) { bleXferAbort(BLE_CONN_ALL); return; }

    int payload = payloadFor(X.conn, XFER_HDR, 235);
    if (payload < 16) return;   // MTU exchange not finished

    uint8_t pkt[XFER_HDR + 235];
    for (int burst = 0; burst < 16; burst++) {
        if (X.bufPos >= X.bufLen) {
            if (X.pos >= X.size) {
                // all data sent: finish with the CRC line
                char line[160];
                snprintf(line, sizeof(line), "GETEND:%s|%lu|%lu|%08lx", X.name,
                         (unsigned long)X.startOffset, (unsigned long)X.size,
                         (unsigned long)(X.crc ^ 0xFFFFFFFFu));
                bleReplyLine(X.conn, line);
                X.file.close();
                X.active = false;
                return;
            }
            int n = X.file.read(X.buf, XFER_BUF);
            if (n <= 0) {
                bleReplyf(X.conn, "ERR:get|read error");
                X.file.close();
                X.active = false;
                return;
            }
            X.bufLen = (uint16_t)n;
            X.bufPos = 0;
        }
        size_t take = X.bufLen - X.bufPos;
        if (take > (size_t)payload) take = payload;

        pkt[0] = 0x01;
        pkt[1] = X.pos;  pkt[2] = X.pos >> 8;  pkt[3] = X.pos >> 16;  pkt[4] = X.pos >> 24;
        memcpy(pkt + XFER_HDR, X.buf + X.bufPos, take);

        if (!g_ctlTx->notify(pkt, XFER_HDR + take, X.conn)) return;   // buffers full: try again next loop

        X.crc = crc32Update(X.crc, X.buf + X.bufPos, take);
        X.bufPos += take;
        X.pos += take;
    }
}

// ----------------------------------------------------
// Main-loop hook
// ----------------------------------------------------
void bleLoop() {
    CmdItem item;
    for (int i = 0; i < 4 && g_cmdQueue && xQueueReceive(g_cmdQueue, &item, 0) == pdTRUE; i++) {
        cmdExecute(item.conn, item.text);
    }
    if (X.active) xferPump();
}
