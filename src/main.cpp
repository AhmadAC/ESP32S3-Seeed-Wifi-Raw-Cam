// ESP32S3-Seeed-Wifi-Raw-Cam\src\main.cpp
//
// Streams QVGA JPEG frames to the smartwatch over any combination of:
//   * raw 802.11 injection   ("CAM" legacy chunks, 1300 B)      - needs the ESP-NOW handshake
//   * ESP-NOW                ("CV" v2 chunks, 238 B payload)     - selected by the watch
//   * BLE notifications      ("CV" v2 chunks, MTU sized)         - streams while the watch is subscribed
//
// The watch announces which of raw / ESP-NOW it wants with "pyCAM_XP_<mask>"
// (1 = raw, 2 = ESP-NOW, 4 = BLE). A watch that never sends it gets raw only,
// which is exactly the previous behaviour.
//
// Build notes:
//   * Targets the ESP-IDF 5.x based Arduino core (platform espressif32 9.0.0) and
//     NimBLE-Arduino 2.x. The ESP-NOW receive callback and the ESP-NOW rate API
//     differ between IDF 4.x and 5.x, so both variants are selected by version checks.
//   * The Arduino core's prebuilt sdkconfig may enable BLE 5 extended advertising, in
//     which case NimBLEDevice::getAdvertising() returns NimBLEExtAdvertising. Both
//     advertising styles are handled below (legacy PDUs are used either way so every
//     phone and watch can see the device).
#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_idf_version.h>
#include <NimBLEDevice.h>
#include "esp_camera.h"

// ----------------------------------------------------
// Seeed Studio XIAO ESP32S3 Sense OV2640 Pinout
// ----------------------------------------------------
#define PWDN_GPIO_NUM     -1
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM     10
#define SIOD_GPIO_NUM     40
#define SIOC_GPIO_NUM     39
#define Y9_GPIO_NUM       48
#define Y8_GPIO_NUM       11
#define Y7_GPIO_NUM       12
#define Y6_GPIO_NUM       14
#define Y5_GPIO_NUM       16
#define Y4_GPIO_NUM       18
#define Y3_GPIO_NUM       17
#define Y2_GPIO_NUM       15
#define VSYNC_GPIO_NUM    38
#define HREF_GPIO_NUM     47
#define PCLK_GPIO_NUM     13

// ----------------------------------------------------
// Streaming configuration
// ----------------------------------------------------
#define WIFI_CHANNEL        1
#define XPORT_RAW           0x01
#define XPORT_ESPNOW        0x02
#define XPORT_BLE           0x04

#define RAW_HEADER_LEN      24      // 802.11 MAC header
#define RAW_CHUNK           1300    // payload per raw frame (watch expects exactly this)
#define NOW_CHUNK           238     // ESP-NOW max 250 minus the 12 byte CV header
#define BLE_MAX_PAYLOAD     232     // ATT MTU 247 - 3 - 12
#define BLE_MIN_PAYLOAD     16      // below this the MTU exchange has not finished yet
#define CV_HEADER_LEN       12
#define MAX_JPEG_BYTES      (96 * 1024)

#define BLE_DEVICE_NAME     "pyCAM-XIAO"          // watch matches the "pyCAM" prefix
#define BLE_SERVICE_UUID    "7d1c0001-3a0e-4f5b-9c11-5e57a7c4c0de"
#define BLE_VIDEO_CHR_UUID  "7d1c0002-3a0e-4f5b-9c11-5e57a7c4c0de"
#define BLE_TX_POWER_DBM    9

// True when the Arduino core's sdkconfig turned on BLE 5 extended advertising.
#if defined(CONFIG_BT_NIMBLE_EXT_ADV) && CONFIG_BT_NIMBLE_EXT_ADV
#define CAM_BLE_EXT_ADV     1
#else
#define CAM_BLE_EXT_ADV     0
#endif

uint8_t pyControllerMac[6];
uint8_t cam_mac[6];
volatile bool isConnected = false;
volatile bool captureRequested = false;
volatile bool is_streaming = false;
volatile uint8_t xportMask = XPORT_RAW;   // transports the watch asked for (raw/ESP-NOW)

volatile bool bleSubscribed = false;
volatile uint16_t bleConnHandle = 0xFFFF;
NimBLEServer *bleServer = nullptr;
NimBLECharacteristic *bleVideoChr = nullptr;

uint16_t frameCounter = 0;
uint16_t rawSeq = 0;

uint32_t statFrames = 0;
uint32_t statDropped = 0;
uint32_t statLastLog = 0;
uint32_t statBadJpeg = 0;          // frames skipped because they were not a complete JPEG
uint32_t lastFrameLen = 0;
uint8_t  lastHead[4] = {0};
uint8_t  lastTail[2] = {0};

// A good frame starts with FF D8 and ends with FF D9 (the camera driver trims to the EOI).
// Sending a truncated frame only wastes airtime and the watch cannot decode it anyway.
static bool jpegLooksComplete(const camera_fb_t *fb) {
    if (fb->len < 4 || fb->buf[0] != 0xFF || fb->buf[1] != 0xD8) return false;
    for (size_t i = fb->len; i >= 2 && i + 16 >= fb->len; i--) {      // EOI within the last 16 bytes
        if (fb->buf[i - 2] == 0xFF && fb->buf[i - 1] == 0xD9) return true;
    }
    return false;
}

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
        // 24 Mbps OFDM is much faster than the 1 Mbps default and still robust.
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
        Serial.println("Received 'pyCAR_DISCOVER' via ESP-NOW!");
        registerController(mac);
    }
    else if (len >= 8 && strncmp((const char *)incomingData, "CV_HELLO", 8) == 0) {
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
        uint8_t mask = (uint8_t)(incomingData[9] - '0') & (XPORT_RAW | XPORT_ESPNOW | XPORT_BLE);
        xportMask = (mask & (XPORT_RAW | XPORT_ESPNOW)) ? (mask & (XPORT_RAW | XPORT_ESPNOW)) : XPORT_RAW;
        Serial.printf("Watch requested transports: mask %u\n", (unsigned)mask);
    }
}

// ESP-NOW receive callback. IDF 5.x passes a receive-info struct (source MAC inside it)
// instead of the bare MAC pointer used by IDF 4.x.
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
void onDataRecv(const esp_now_recv_info_t *info, const uint8_t *incomingData, int len) {
    handleEspNowPacket(info->src_addr, incomingData, len);
}
#else
void onDataRecv(const uint8_t *mac, const uint8_t *incomingData, int len) {
    handleEspNowPacket(mac, incomingData, len);
}
#endif

// ----------------------------------------------------
// BLE (NimBLE-Arduino 2.x peripheral): the watch is the central
// ----------------------------------------------------
static void startBleAdvertising() {
#if CAM_BLE_EXT_ADV
    NimBLEDevice::startAdvertising(0);   // extended advertising instance 0
#else
    NimBLEDevice::startAdvertising();
#endif
}

class CamServerCallbacks : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer *server, NimBLEConnInfo &connInfo) override {
        uint16_t handle = connInfo.getConnHandle();
        bleConnHandle = handle;
        server->updateConnParams(handle, 12, 12, 0, 400);   // 15 ms interval for throughput
        Serial.println("BLE: watch connected");
    }
    void onDisconnect(NimBLEServer *server, NimBLEConnInfo &connInfo, int reason) override {
        bleSubscribed = false;
        bleConnHandle = 0xFFFF;
        Serial.printf("BLE: watch disconnected (reason %d), advertising again\n", reason);
        startBleAdvertising();
    }
};

class CamChrCallbacks : public NimBLECharacteristicCallbacks {
    void onSubscribe(NimBLECharacteristic *chr, NimBLEConnInfo &connInfo, uint16_t subValue) override {
        bleSubscribed = (subValue & 0x0001) != 0;
        Serial.printf("BLE: notifications %s\n", bleSubscribed ? "enabled" : "disabled");
    }
};

static CamServerCallbacks bleServerCallbacks;
static CamChrCallbacks bleChrCallbacks;

static void setupBle() {
    NimBLEDevice::init(BLE_DEVICE_NAME);
    NimBLEDevice::setMTU(247);
    NimBLEDevice::setPower(BLE_TX_POWER_DBM);   // NimBLE 2.x takes dBm, not an esp_power_level_t

    bleServer = NimBLEDevice::createServer();
    bleServer->setCallbacks(&bleServerCallbacks, false);   // statically allocated, never delete

    NimBLEService *service = bleServer->createService(BLE_SERVICE_UUID);
    bleVideoChr = service->createCharacteristic(BLE_VIDEO_CHR_UUID, NIMBLE_PROPERTY::NOTIFY);
    bleVideoChr->setCallbacks(&bleChrCallbacks);
    service->start();

#if CAM_BLE_EXT_ADV
    // Extended-advertising build: describe a legacy, connectable, scannable advertisement.
    // Advertising data carries the flags and service UUID; the name goes in the scan response
    // (a 128-bit UUID plus the name would not fit the 31 byte legacy limit together).
    NimBLEExtAdvertising *advertising = NimBLEDevice::getAdvertising();

    NimBLEExtAdvertisement advData;
    advData.setLegacyAdvertising(true);
    advData.setConnectable(true);
    advData.setScannable(true);
    advData.setFlags(0x06);   // LE general discoverable, BR/EDR not supported
    advData.addServiceUUID(BLE_SERVICE_UUID);

    NimBLEExtAdvertisement scanData;
    scanData.setName(BLE_DEVICE_NAME);

    if (!advertising->setInstanceData(0, advData)) {
        Serial.println("BLE: failed to set advertising data");
    }
    if (!advertising->setScanResponseData(0, scanData)) {
        Serial.println("BLE: failed to set scan response data");
    }
    if (!advertising->start(0)) {
        Serial.println("BLE: failed to start advertising");
    }
#else
    NimBLEAdvertising *advertising = NimBLEDevice::getAdvertising();
    advertising->addServiceUUID(BLE_SERVICE_UUID);
    advertising->setName(BLE_DEVICE_NAME);
    advertising->enableScanResponse(true);
    if (!advertising->start()) {
        Serial.println("BLE: failed to start advertising");
    }
#endif
    Serial.println("BLE: advertising as " BLE_DEVICE_NAME);
}

// ----------------------------------------------------
// "CV" v2 header: 'C' 'V' ver flags | frame_id | idx | total | chunk_size
// ----------------------------------------------------
static void writeCvHeader(uint8_t *p, uint16_t frameId, uint16_t idx, uint16_t total, uint16_t chunkSize) {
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
static void sendFrameRaw(const camera_fb_t *fb) {
    uint8_t raw_packet[RAW_HEADER_LEN + 9 + RAW_CHUNK];

    // 802.11 MAC Header (24 bytes)
    memset(raw_packet, 0, RAW_HEADER_LEN);
    raw_packet[0] = 0x08; // Data frame
    raw_packet[1] = 0x00;
    memcpy(&raw_packet[4], pyControllerMac, 6);  // Addr1 (Dest)
    memcpy(&raw_packet[10], cam_mac, 6);         // Addr2 (Src)
    memcpy(&raw_packet[16], pyControllerMac, 6); // Addr3 (BSSID)

    // Custom Payload Header (Match PyController expectation)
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

        // Inject raw 802.11 packet; retry briefly if the Wi-Fi TX queue is full
        for (int attempt = 0; attempt < 5; attempt++) {
            if (esp_wifi_80211_tx(WIFI_IF_STA, raw_packet, 33 + len, false) == ESP_OK) break;
            delayMicroseconds(500);
        }

        // Micro delay prevents Wi-Fi ring buffer overflow
        delayMicroseconds(1000);
    }
}

// ----------------------------------------------------
// Transport 2: ESP-NOW ("CV" v2 chunks)
// ----------------------------------------------------
static void sendFrameEspNow(const camera_fb_t *fb) {
    uint8_t packet[CV_HEADER_LEN + NOW_CHUNK];
    uint16_t total_chunks = (fb->len + NOW_CHUNK - 1) / NOW_CHUNK;

    for (uint16_t i = 0; i < total_chunks; i++) {
        int offset = i * NOW_CHUNK;
        uint16_t len = fb->len - offset;
        if (len > NOW_CHUNK) len = NOW_CHUNK;

        writeCvHeader(packet, frameCounter, i, total_chunks, NOW_CHUNK);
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

// ----------------------------------------------------
// Transport 3: BLE notifications ("CV" v2 chunks)
// ----------------------------------------------------
static void sendFrameBle(const camera_fb_t *fb) {
    if (bleVideoChr == nullptr || bleServer == nullptr || bleConnHandle == 0xFFFF) return;

    int payload = (int)bleServer->getPeerMTU(bleConnHandle) - 3 - CV_HEADER_LEN;
    if (payload > BLE_MAX_PAYLOAD) payload = BLE_MAX_PAYLOAD;
    if (payload < BLE_MIN_PAYLOAD) return;   // MTU exchange still in progress

    uint8_t packet[CV_HEADER_LEN + BLE_MAX_PAYLOAD];
    uint16_t total_chunks = (fb->len + payload - 1) / payload;

    for (uint16_t i = 0; i < total_chunks; i++) {
        if (!bleSubscribed) return;

        int offset = i * payload;
        uint16_t len = fb->len - offset;
        if (len > payload) len = payload;

        writeCvHeader(packet, frameCounter, i, total_chunks, (uint16_t)payload);
        memcpy(&packet[CV_HEADER_LEN], fb->buf + offset, len);

        bool sent = false;
        for (int attempt = 0; attempt < 20; attempt++) {
            // NimBLE 2.x returns false when the controller buffers are full
            if (bleVideoChr->notify(packet, CV_HEADER_LEN + len)) {
                sent = true;
                break;
            }
            delay(2);   // controller buffers full: let them drain
        }
        if (!sent) return;
    }
}

void setup() {
    Serial.begin(115200);
    delay(1000);

    // ---  1. Wi-Fi & ESP-NOW Init ---
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false); // Disable sleep mode to prevent WiFi queuing/latency

    // Use native ESP-IDF API to set the Wi-Fi channel securely
    esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);

    // Store camera MAC for raw packet injection
    esp_wifi_get_mac(WIFI_IF_STA, cam_mac);

    if (esp_now_init() != ESP_OK) {
        Serial.println("Error initializing ESP-NOW");
        return;
    }

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(4, 4, 0)
    // Default rate for injected frames is 1 Mbps, which caps throughput at a few frames
    // per second. 24 Mbps OFDM is much faster and still robust. (The ESP-NOW rate is set
    // per peer in registerController() on IDF 5.x.)
    esp_wifi_config_80211_tx_rate(WIFI_IF_STA, WIFI_PHY_RATE_24M);
#endif
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(4, 4, 0) && ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(5, 1, 0)
    esp_wifi_config_espnow_rate(WIFI_IF_STA, WIFI_PHY_RATE_24M);
#endif

    esp_now_register_recv_cb(onDataRecv);
    Serial.println("Waiting for PyController to broadcast 'pyCAR_DISCOVER'...");

    // --- 2. Camera Initialization ---
    camera_config_t config = {};   // zero-init: newer esp32-camera versions have extra fields
    config.ledc_channel = LEDC_CHANNEL_0;
    config.ledc_timer   = LEDC_TIMER_0;
    config.pin_d0       = Y2_GPIO_NUM;
    config.pin_d1       = Y3_GPIO_NUM;
    config.pin_d2       = Y4_GPIO_NUM;
    config.pin_d3       = Y5_GPIO_NUM;
    config.pin_d4       = Y6_GPIO_NUM;
    config.pin_d5       = Y7_GPIO_NUM;
    config.pin_d6       = Y8_GPIO_NUM;
    config.pin_d7       = Y9_GPIO_NUM;
    config.pin_xclk     = XCLK_GPIO_NUM;
    config.pin_pclk     = PCLK_GPIO_NUM;
    config.pin_vsync    = VSYNC_GPIO_NUM;
    config.pin_href     = HREF_GPIO_NUM;
    config.pin_sccb_sda = SIOD_GPIO_NUM;
    config.pin_sccb_scl = SIOC_GPIO_NUM;
    config.pin_pwdn     = PWDN_GPIO_NUM;
    config.pin_reset    = RESET_GPIO_NUM;

    config.xclk_freq_hz = 20000000;
    config.pixel_format = PIXFORMAT_JPEG;
    config.frame_size   = FRAMESIZE_QVGA;
    config.jpeg_quality = 12;
    config.fb_count     = 2;
    config.fb_location  = CAMERA_FB_IN_PSRAM;
    config.grab_mode    = CAMERA_GRAB_LATEST;

    if (esp_camera_init(&config) != ESP_OK) {
        Serial.println("Camera Init Failed");
        return;
    }
    Serial.println("Camera initialized!");

    // --- 3. Flip the Image Hardware-Side ---
    sensor_t *s = esp_camera_sensor_get();
    if (s != NULL) {
        s->set_vflip(s, 1);   // 1 = Flip vertically
        s->set_hmirror(s, 1); // 1 = Mirror horizontally
        // Together, these rotate the camera stream exactly 180 degrees natively.
    }

    // --- 4. BLE ---
    setupBle();
}

void loop() {
    bool wifiWanted = isConnected && (captureRequested || is_streaming);
    bool wantRaw = wifiWanted && (xportMask & XPORT_RAW);
    bool wantNow = wifiWanted && (xportMask & XPORT_ESPNOW);
    bool wantBle = bleSubscribed;

    if (!(wantRaw || wantNow || wantBle)) {
        delay(5);
        return;
    }
    captureRequested = false;

    camera_fb_t *fb = esp_camera_fb_get();
    if (fb) {
        if (fb->len > 0 && fb->len <= MAX_JPEG_BYTES && jpegLooksComplete(fb)) {
            lastFrameLen = fb->len;
            memcpy(lastHead, fb->buf, 4);
            memcpy(lastTail, fb->buf + fb->len - 2, 2);
            frameCounter++;
            if (wantRaw) sendFrameRaw(fb);
            if (wantNow) sendFrameEspNow(fb);
            if (wantBle) sendFrameBle(fb);
            statFrames++;
        } else {
            statDropped++;
            if (fb->len > 0) statBadJpeg++;
        }
        esp_camera_fb_return(fb);
    }

    uint32_t now = millis();
    if (now - statLastLog > 5000) {
        statLastLog = now;
        Serial.printf("frames sent %u, dropped %u (incomplete jpeg %u), raw=%d espnow=%d ble=%d\n",
                      (unsigned)statFrames, (unsigned)statDropped, (unsigned)statBadJpeg, wantRaw, wantNow, wantBle);
        // What the watch should be receiving: SOI = FF D8, EOI = FF D9
        Serial.printf("last frame: %u bytes, starts %02X %02X %02X %02X, ends %02X %02X\n",
                      (unsigned)lastFrameLen, lastHead[0], lastHead[1], lastHead[2], lastHead[3],
                      lastTail[0], lastTail[1]);
    }
    delay(5);
}
