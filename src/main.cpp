// ESP32S3-Seeed-Wifi-Raw-Cam\src\main.cpp
//
// Streams QVGA JPEG frames to the smartwatch over any combination of:
//   * raw 802.11 injection   ("CAM" legacy chunks, 1300 B)      - needs the ESP-NOW handshake
//   * ESP-NOW                ("CV" v2 chunks, 238 B payload)     - selected by the watch
//   * BLE notifications      ("CV" v2 chunks, MTU sized)         - streams while a central is subscribed
// and exposes a BLE control channel for the phone web app (see cam_ble.h / cam_cmd.cpp):
//   settings, BLE rename, Wi-Fi provisioning, clock sync, photos, MJPEG video, file download.
//
// Module map:
//   cam_config   persisted settings (NVS)        cam_storage  SD / LittleFS, file names, CRC32
//   cam_camera   sensor + photo capture          cam_recorder MJPEG .avi writer
//   cam_link     ESP-NOW + raw transports        cam_ble      GATT server, control channel, file transfer
//   cam_wifi     optional router link, NTP, HTTP cam_cmd       command interpreter
//
// Build notes:
//   * Targets the ESP-IDF 5.x based Arduino core (platform espressif32 9.0.0) and NimBLE-Arduino 2.x.
//   * The ESP-NOW and raw transports are paused while the camera is joined to a router that is not
//     on WIFI_CHANNEL (ESP-NOW cannot talk on two channels). BLE streaming is unaffected.
#include <Arduino.h>
#include "cam_config.h"
#include "cam_storage.h"
#include "cam_camera.h"
#include "cam_recorder.h"
#include "cam_link.h"
#include "cam_ble.h"
#include "cam_wifi.h"
#include "cam_cmd.h"

#define MAX_JPEG_BYTES  (96 * 1024)   // stream guard: larger frames are dropped, not sent to the watch

static uint16_t frameCounter = 0;
static uint32_t statFrames = 0;
static uint32_t statDropped = 0;
static uint32_t statResync = 0;
static uint32_t statLastLog = 0;
static uint32_t lastFrameMs = 0;

void setup() {
    Serial.begin(115200);
    delay(1000);

    cfgLoad();
    storageBegin();          // SD card if present, otherwise internal flash
    linkBegin();             // Wi-Fi STA + channel + ESP-NOW (if enabled in settings)
    cameraBegin();           // keep going on failure: BLE control must stay reachable for diagnostics
    bleBegin();
    wifiBegin();             // joins the saved router only if "auto-connect" is on
}

void loop() {
    bleLoop();
    wifiLoop();
    cmdLoop();

    if (recActive()) {
        const char *reason = recCheckLimits();
        if (reason) cmdFinishRecording(reason);
    }

    bool radioOk = !wifiRadioBusy() && wifiOnControllerChannel();
    bool wifiWanted = radioOk && linkFramesWanted();
    uint8_t mask = linkRequestedMask() & cfg.allowMask;
    bool wantRaw = wifiWanted && (mask & XPORT_RAW);
    bool wantNow = wifiWanted && (mask & XPORT_ESPNOW) && linkEspNowRunning();
    bool wantBle = (cfg.allowMask & XPORT_BLE) && bleVideoSubscribers() > 0 && !bleXferActive();
    bool wantRec = recActive();

    if (!cameraReady() || !(wantRaw || wantNow || wantBle || wantRec)) {
        delay(bleXferActive() ? 1 : 5);
        return;
    }

    if (cfg.fpsCap) {
        uint32_t now = millis();
        if (now - lastFrameMs < 1000UL / cfg.fpsCap) { delay(1); return; }
        lastFrameMs = now;
    }
    if (wifiWanted) linkClearCaptureRequest();

    camera_fb_t *fb = esp_camera_fb_get();
    if (fb) {
        // The sensor should deliver the size we think it has; otherwise frames are far too big for the radio
        // links (one lost chunk loses the whole frame) and the watch never completes one. Heal it, but at most
        // every 2 s and never block the stream on it (the MAX_JPEG_BYTES guard below still applies).
        static uint32_t lastResync = 0;
        const FrameSizeInfo &want = cameraSizeInfo(cameraCurrentSize());
        if (!recActive() && (fb->width != want.w || fb->height != want.h) && millis() - lastResync > 2000) {
            lastResync = millis();
            statResync++;
            Serial.printf("frame is %ux%u but %ux%u expected: re-applying size (#%u)\n",
                          (unsigned)fb->width, (unsigned)fb->height, (unsigned)want.w, (unsigned)want.h, (unsigned)statResync);
            cameraResync();      // takes effect from the next frame
        }
        bool okLen = fb->len > 0 && fb->len <= MAX_JPEG_BYTES;
        if (wantRec && fb->len > 0) {
            if (!recWriteFrame(fb)) cmdFinishRecording("write error");
        }
        if (okLen) {
            frameCounter++;
            if (wantRaw) linkSendRaw(fb);
            if (wantNow) linkSendEspNow(fb, frameCounter);
            if (wantBle) bleSendVideoFrame(fb, frameCounter);
            statFrames++;
        } else {
            statDropped++;
        }
        esp_camera_fb_return(fb);
    }

    uint32_t now = millis();
    if (now - statLastLog > 5000) {
        statLastLog = now;
        Serial.printf("frames sent %u, dropped %u, resync %u, raw=%d espnow=%d ble=%d rec=%d\n",
                      (unsigned)statFrames, (unsigned)statDropped, (unsigned)statResync, wantRaw, wantNow, wantBle, wantRec);
    }
    delay(5);
}
