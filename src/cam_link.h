// cam_link.h - ESP-NOW handshake with PyController/watch, ESP-NOW and raw 802.11 video transports.
#pragma once
#include <Arduino.h>
#include "esp_camera.h"

void     linkBegin();                        // Wi-Fi STA + channel + MAC, starts ESP-NOW if enabled in settings
bool     linkSetEspNow(bool on);             // runtime toggle (also saved by the caller)
bool     linkEspNowRunning();
bool     linkControllerKnown();
void     linkControllerMac(char *out, size_t n);
void     linkForgetController();
uint8_t  linkRequestedMask();                // XPORT_RAW / XPORT_ESPNOW bits requested by the watch
bool     linkFramesWanted();                 // controller linked and asked for a capture or a stream
void     linkClearCaptureRequest();
void     linkSendRaw(const camera_fb_t *fb);
void     linkSendEspNow(const camera_fb_t *fb, uint16_t frameId);
void     linkWriteCvHeader(uint8_t *p, uint16_t frameId, uint16_t idx, uint16_t total, uint16_t chunkSize);
