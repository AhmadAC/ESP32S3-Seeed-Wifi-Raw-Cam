// cam_ble.h - BLE GATT server: video notifications for the watch + a text control channel for the phone app.
//
// Service  7d1c0001-...   (unchanged, the watch already uses it)
//   7d1c0002  video   NOTIFY            "CV" v2 chunks (unchanged)
//   7d1c0003  ctl RX  WRITE/WRITE_NR    newline separated commands from the phone
//   7d1c0004  ctl TX  NOTIFY            replies, status lines and file data frames
#pragma once
#include <Arduino.h>
#include <stdarg.h>
#include "esp_camera.h"

#define BLE_CONN_ALL  0xFFFF

void   bleBegin();
void   bleLoop();                                   // runs queued commands + file transfers (call from loop())
void   bleReplyLine(uint16_t conn, const char *line);
void   bleReplyf(uint16_t conn, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int    bleVideoSubscribers();
void   bleSendVideoFrame(const camera_fb_t *fb, uint16_t frameId);
int    bleConnectionCount();

bool   bleXferActive();
bool   bleXferStart(uint16_t conn, const char *name, uint32_t offset);   // streams a stored file on ctl TX
void   bleXferAbort(uint16_t conn);
