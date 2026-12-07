// cam_config.h - firmware-wide constants and the persisted settings block.
#pragma once
#include <Arduino.h>

#define FW_VERSION          "2.0.0"
#define CTL_PROTO_VERSION   1

// Radio / transports (bit values are shared with the watch protocol "pyCAM_XP_<mask>")
#define WIFI_CHANNEL        1       // channel used for ESP-NOW + raw injection when not joined to a router
#define XPORT_RAW           0x01
#define XPORT_ESPNOW        0x02
#define XPORT_BLE           0x04
#define XPORT_ALL           0x07

// BLE identity. The watch matches the "pyCAM" prefix, so the default keeps it.
#define BLE_NAME_DEFAULT    "pyCAM-XIAO"
#define BLE_NAME_PREFIX     "pyCAM"
#define BLE_NAME_MAX        24

// Camera frame-size table indices (see cam_camera.cpp)
#define FRAME_SIZE_COUNT    8

struct CamConfig {
    // identity
    char     bleName[BLE_NAME_MAX + 1];
    // radios
    uint8_t  allowMask;        // transports the camera may use at all (XPORT_*)
    bool     espnowEnabled;    // ESP-NOW stack running
    bool     pycarAuto;        // answer pyCAR_DISCOVER / CV_HELLO automatically
    // network
    char     wifiSsid[33];
    char     wifiPass[64];
    bool     wifiAuto;         // join the saved network at boot
    bool     ntpAuto;          // run NTP after joining
    int16_t  tzMin;            // minutes east of UTC, used for file names only
    char     httpToken[17];    // required by the Wi-Fi download server
    // camera
    uint8_t  sizeStream;       // index into the frame-size table
    uint8_t  sizePhoto;
    uint8_t  sizeVideo;
    uint8_t  qStream;          // JPEG quality 4..63 (lower = better)
    uint8_t  qPhoto;
    bool     vflip;
    bool     hmirror;
    int8_t   bright;           // -2..2
    int8_t   contrast;
    int8_t   sat;
    uint8_t  fpsCap;           // 0 = unlimited
    uint16_t maxRecSec;        // recording length limit
    // file naming
    uint32_t fileCounter;
};

extern CamConfig cfg;

void cfgLoad();
void cfgSave();
void cfgSaveCounter();
void cfgFactoryReset();
