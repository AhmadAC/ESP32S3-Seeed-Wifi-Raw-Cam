// cam_wifi.h - optional station connection to a router: credentials, NTP, mDNS and a token protected HTTP server
// (/status /files /dl, plus /snap for live view and /cmd to run control commands, so the phone app works without Bluetooth).
//
// NOTE: ESP-NOW and the raw injection transport only work while the radio sits on WIFI_CHANNEL.
// While the camera is joined to a router on a different channel those two transports are paused
// (BLE streaming keeps working). Disconnecting from Wi-Fi returns the radio to WIFI_CHANNEL.
#pragma once
#include <Arduino.h>

void        wifiBegin();                        // honours the "auto-connect" setting
void        wifiLoop();                         // state machine + HTTP server pump
bool        wifiConnectNow();                   // uses the saved credentials
void        wifiDisconnectNow();
bool        wifiConnected();
bool        wifiRadioBusy();                    // connecting or scanning
bool        wifiOnControllerChannel();          // false while joined to a router on another channel
const char *wifiStateName();
void        wifiStartNtp();
void        wifiScanAndReport(uint16_t conn);   // WSCAN:<hex ssid>|<rssi>|<channel>|<secure> lines
void        wifiStatusLine(char *out, size_t n);
void        wifiPollNtp();                      // reports TIME: once the clock has been set
