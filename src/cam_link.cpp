#include "cam_link.h"
#include "cam_config.h"
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_idf_version.h>

#define RAW_HEADER_LEN      24      // 802.11 MAC header
#define RAW_CHUNK           1300    // payload per raw frame (watch expects exactly this)
#define NOW_CHUNK           238     // ESP-NOW max 250 minus the 12 byte CV header
#define CV_HEADER_LEN       12

static uint8_t pyControllerMac[6];
static uint8_t cam_mac[6];
static volatile bool isConnected = false;
static volatile bool captureRequested = false;
static volatile bool is_streaming = false;
static volatile uint8_t xportMask = XPORT_RAW;
static bool espnowRunning = false;
static uint16_t rawSeq = 0;

// ----------------------------------------------------
// Controller registration (shared by both hello messages)
// ----------------------------------------------------
static void registerController(const uint8_t *mac) {
    bool changed = !isConnected || memcmp(pyControllerMac, mac, 6) != 0;
    if (changed) {
        memcpy(pyControllerMac, mac, 6);

        esp_now_peer_info_t peerInfo = {};
        memcpy(peerInfo.peer_addr, pyControllerMac, 6);
        peerInfo.channel = WIFI_CHANNEL;
        peerInfo.encrypt = false;

        if (!esp_now_is_peer_exist(pyControllerMac)) {
            esp_now_add_peer(&peerInfo);
        }

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
        // IDF 5.x replaced the global ESP-NOW rate call with a per-peer rate config.
        esp_now_rate_config_t rateConfig = {};
        rateConfig.phymode = WIFI_PHY_MODE_11G;
        rateConfig.rate = WIFI_PHY_RATE_24M;
        esp_now_set_peer_rate_config(pyControllerMac, &rateConfig);
#endif

        isConnected = true;
        xportMask = XPORT_RAW;   // until the watch announces its own choice
    }

    const char *ackMsg = "pyCAM_ACK";
    esp_now_send(pyControllerMac, (const uint8_t *)ackMsg, strlen(ackMsg));
}

// ----------------------------------------------------
// ESP-NOW packet handling (Handshake / Controls)
// ----------------------------------------------------
static void handleEspNowPacket(const uint8_t *mac, const uint8_t *incomingData, int len) {
    if (len >= 14 && strncmp((const char *)incomingData, "pyCAR_DISCOVER", 14) == 0) {
        if (!cfg.pycarAuto) { Serial.println("Ignored 'pyCAR_DISCOVER' (auto-discovery is off)"); return; }
        Serial.println("Received 'pyCAR_DISCOVER' via ESP-NOW!");
        registerController(mac);
    }
    else if (len >= 8 && strncmp((const char *)incomingData, "CV_HELLO", 8) == 0) {
        if (!cfg.pycarAuto) { Serial.println("Ignored 'CV_HELLO' (auto-discovery is off)"); return; }
        Serial.println("Received 'CV_HELLO' via ESP-NOW!");
        registerController(mac);
    }
    else if (len >= 9 && strncmp((const char *)incomingData, "pyCAM_REQ", 9) == 0) {
        captureRequested = true;
    }
    else if (len >= 11 && strncmp((const char *)incomingData, "pyCAM_STR_1", 11) == 0) {
        is_streaming = true;
    }
    else if (len >= 11 && strncmp((const char *)incomingData, "pyCAM_STR_0", 11) == 0) {
        is_streaming = false;
    }
    else if (len >= 10 && strncmp((const char *)incomingData, "pyCAM_XP_", 9) == 0) {
        uint8_t mask = (uint8_t)(incomingData[9] - '0') & XPORT_ALL;
        xportMask = (mask & (XPORT_RAW | XPORT_ESPNOW)) ? (mask & (XPORT_RAW | XPORT_ESPNOW)) : XPORT_RAW;
        Serial.printf("Watch requested transports: mask %u\n", (unsigned)mask);
    }
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
static void onDataRecv(const esp_now_recv_info_t *info, const uint8_t *incomingData, int len) {
    handleEspNowPacket(info->src_addr, incomingData, len);
}
#else
static void onDataRecv(const uint8_t *mac, const uint8_t *incomingData, int len) {
    handleEspNowPacket(mac, incomingData, len);
}
#endif

// ----------------------------------------------------
// Start / stop
// ----------------------------------------------------
static bool startEspNow() {
    if (espnowRunning) return true;
    if (esp_now_init() != ESP_OK) {
        Serial.println("Error initializing ESP-NOW");
        return false;
    }
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(4, 4, 0) && ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(5, 1, 0)
    esp_wifi_config_espnow_rate(WIFI_IF_STA, WIFI_PHY_RATE_24M);
#endif
    esp_now_register_recv_cb(onDataRecv);
    espnowRunning = true;
    Serial.println("Waiting for PyController to broadcast 'pyCAR_DISCOVER'...");
    return true;
}

static void stopEspNow() {
    if (!espnowRunning) return;
    esp_now_deinit();
    espnowRunning = false;
    isConnected = false;
    captureRequested = false;
    is_streaming = false;
    Serial.println("ESP-NOW stopped");
}

bool linkSetEspNow(bool on) {
    if (on) return startEspNow();
    stopEspNow();
    return true;
}

bool linkEspNowRunning() { return espnowRunning; }

void linkBegin() {
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);   // no modem sleep: avoids queuing/latency for ESP-NOW and raw frames
    esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);
    esp_wifi_get_mac(WIFI_IF_STA, cam_mac);

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(4, 4, 0)
    // Default rate for injected frames is 1 Mbps; 24 Mbps OFDM is much faster and still robust.
    esp_wifi_config_80211_tx_rate(WIFI_IF_STA, WIFI_PHY_RATE_24M);
#endif
    if (cfg.espnowEnabled) startEspNow();
    else Serial.println("ESP-NOW disabled in settings");
}

bool linkControllerKnown() { return isConnected; }

void linkControllerMac(char *out, size_t n) {
    if (!isConnected) { strlcpy(out, "none", n); return; }
    snprintf(out, n, "%02x:%02x:%02x:%02x:%02x:%02x",
             pyControllerMac[0], pyControllerMac[1], pyControllerMac[2],
             pyControllerMac[3], pyControllerMac[4], pyControllerMac[5]);
}

void linkForgetController() {
    if (isConnected && espnowRunning && esp_now_is_peer_exist(pyControllerMac)) {
        esp_now_del_peer(pyControllerMac);
    }
    isConnected = false;
    captureRequested = false;
    is_streaming = false;
    xportMask = XPORT_RAW;
}

uint8_t linkRequestedMask() { return xportMask; }
bool linkFramesWanted() { return isConnected && (captureRequested || is_streaming); }
void linkClearCaptureRequest() { captureRequested = false; }

// ----------------------------------------------------
// "CV" v2 header: 'C' 'V' ver flags | frame_id | idx | total | chunk_size
// ----------------------------------------------------
void linkWriteCvHeader(uint8_t *p, uint16_t frameId, uint16_t idx, uint16_t total, uint16_t chunkSize) {
    p[0] = 'C';
    p[1] = 'V';
    p[2] = 2;
    p[3] = 0;
    memcpy(&p[4], &frameId, 2);
    memcpy(&p[6], &idx, 2);
    memcpy(&p[8], &total, 2);
    memcpy(&p[10], &chunkSize, 2);
}

// ----------------------------------------------------
// Transport 1: raw 802.11 injection ("CAM" legacy chunks)
// ----------------------------------------------------
void linkSendRaw(const camera_fb_t *fb) {
    uint8_t raw_packet[RAW_HEADER_LEN + 9 + RAW_CHUNK];

    memset(raw_packet, 0, RAW_HEADER_LEN);
    raw_packet[0] = 0x08; // Data frame
    raw_packet[1] = 0x00;
    memcpy(&raw_packet[4], pyControllerMac, 6);  // Addr1 (Dest)
    memcpy(&raw_packet[10], cam_mac, 6);         // Addr2 (Src)
    memcpy(&raw_packet[16], pyControllerMac, 6); // Addr3 (BSSID)

    raw_packet[24] = 'C';
    raw_packet[25] = 'A';
    raw_packet[26] = 'M';

    uint16_t total_chunks = (fb->len + RAW_CHUNK - 1) / RAW_CHUNK;

    for (uint16_t i = 0; i < total_chunks; i++) {
        uint16_t seq = rawSeq++ & 0x0FFF;
        raw_packet[22] = (uint8_t)((seq << 4) & 0xF0);
        raw_packet[23] = (uint8_t)(seq >> 4);

        memcpy(&raw_packet[27], &i, 2);
        memcpy(&raw_packet[29], &total_chunks, 2);

        int offset = i * RAW_CHUNK;
        uint16_t len = fb->len - offset;
        if (len > RAW_CHUNK) len = RAW_CHUNK;

        memcpy(&raw_packet[31], &len, 2);
        memcpy(&raw_packet[33], fb->buf + offset, len);

        for (int attempt = 0; attempt < 5; attempt++) {
            if (esp_wifi_80211_tx(WIFI_IF_STA, raw_packet, 33 + len, false) == ESP_OK) break;
            delayMicroseconds(500);
        }
        delayMicroseconds(1000);   // prevents Wi-Fi ring buffer overflow
    }
}

// ----------------------------------------------------
// Transport 2: ESP-NOW ("CV" v2 chunks)
// ----------------------------------------------------
void linkSendEspNow(const camera_fb_t *fb, uint16_t frameId) {
    uint8_t packet[CV_HEADER_LEN + NOW_CHUNK];
    uint16_t total_chunks = (fb->len + NOW_CHUNK - 1) / NOW_CHUNK;

    for (uint16_t i = 0; i < total_chunks; i++) {
        int offset = i * NOW_CHUNK;
        uint16_t len = fb->len - offset;
        if (len > NOW_CHUNK) len = NOW_CHUNK;

        linkWriteCvHeader(packet, frameId, i, total_chunks, NOW_CHUNK);
        memcpy(&packet[CV_HEADER_LEN], fb->buf + offset, len);

        bool sent = false;
        for (int attempt = 0; attempt < 20; attempt++) {
            if (esp_now_send(pyControllerMac, packet, CV_HEADER_LEN + len) == ESP_OK) {
                sent = true;
                break;
            }
            delay(1);   // send queue full: wait for it to drain
        }
        if (!sent) return;   // abandon this frame; the watch drops incomplete frames
        delayMicroseconds(800);
    }
}
