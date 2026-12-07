#include "cam_config.h"
#include <Preferences.h>
#include <esp_system.h>

CamConfig cfg;
static Preferences prefs;
static const char *NS = "cam";

static void setDefaults(CamConfig &c) {
    memset(&c, 0, sizeof(c));
    strlcpy(c.bleName, BLE_NAME_DEFAULT, sizeof(c.bleName));
    c.allowMask     = XPORT_ALL;
    c.espnowEnabled = true;
    c.pycarAuto     = true;
    c.wifiAuto      = false;
    c.ntpAuto       = true;
    c.tzMin         = 0;
    c.sizeStream    = 1;     // QVGA - what the watch expects
    c.sizePhoto     = 6;     // SXGA
    c.sizeVideo     = 1;     // QVGA
    c.qStream       = 12;
    c.qPhoto        = 10;
    c.vflip         = true;  // previous firmware hard-coded a 180 degree rotation
    c.hmirror       = true;
    c.maxRecSec     = 300;
}

static void clampConfig(CamConfig &c) {
    if (c.sizeStream >= FRAME_SIZE_COUNT) c.sizeStream = 1;
    if (c.sizePhoto  >= FRAME_SIZE_COUNT) c.sizePhoto  = 6;
    if (c.sizeVideo  >= FRAME_SIZE_COUNT) c.sizeVideo  = 1;
    if (c.qStream < 4 || c.qStream > 63) c.qStream = 12;
    if (c.qPhoto  < 4 || c.qPhoto  > 63) c.qPhoto  = 10;
    if (c.bright   < -2 || c.bright   > 2) c.bright   = 0;
    if (c.contrast < -2 || c.contrast > 2) c.contrast = 0;
    if (c.sat      < -2 || c.sat      > 2) c.sat      = 0;
    if (c.fpsCap > 30) c.fpsCap = 0;
    if (c.maxRecSec < 5 || c.maxRecSec > 3600) c.maxRecSec = 300;
    c.allowMask &= XPORT_ALL;
    c.bleName[BLE_NAME_MAX] = 0;
    if (!c.bleName[0]) strlcpy(c.bleName, BLE_NAME_DEFAULT, sizeof(c.bleName));
}

static void makeToken(char *out) {
    static const char *hex = "0123456789abcdef";
    for (int i = 0; i < 16; i++) out[i] = hex[esp_random() & 0x0F];
    out[16] = 0;
}

void cfgLoad() {
    setDefaults(cfg);
    prefs.begin(NS, false);

    char tmp[64];
    if (prefs.getString("bname", tmp, sizeof(tmp)) > 0) strlcpy(cfg.bleName, tmp, sizeof(cfg.bleName));
    if (prefs.getString("wssid", tmp, sizeof(tmp)) > 0) strlcpy(cfg.wifiSsid, tmp, sizeof(cfg.wifiSsid));
    if (prefs.getString("wpass", tmp, sizeof(tmp)) > 0) strlcpy(cfg.wifiPass, tmp, sizeof(cfg.wifiPass));
    if (prefs.getString("token", tmp, sizeof(tmp)) > 0) strlcpy(cfg.httpToken, tmp, sizeof(cfg.httpToken));

    cfg.allowMask     = prefs.getUChar("allow", cfg.allowMask);
    cfg.espnowEnabled = prefs.getBool("espnow", cfg.espnowEnabled);
    cfg.pycarAuto     = prefs.getBool("pycar", cfg.pycarAuto);
    cfg.wifiAuto      = prefs.getBool("wauto", cfg.wifiAuto);
    cfg.ntpAuto       = prefs.getBool("ntpauto", cfg.ntpAuto);
    cfg.tzMin         = prefs.getShort("tz", cfg.tzMin);
    cfg.sizeStream    = prefs.getUChar("fss", cfg.sizeStream);
    cfg.sizePhoto     = prefs.getUChar("fsp", cfg.sizePhoto);
    cfg.sizeVideo     = prefs.getUChar("fsv", cfg.sizeVideo);
    cfg.qStream       = prefs.getUChar("qs", cfg.qStream);
    cfg.qPhoto        = prefs.getUChar("qp", cfg.qPhoto);
    cfg.vflip         = prefs.getBool("vf", cfg.vflip);
    cfg.hmirror       = prefs.getBool("hm", cfg.hmirror);
    cfg.bright        = prefs.getChar("br", cfg.bright);
    cfg.contrast      = prefs.getChar("ct", cfg.contrast);
    cfg.sat           = prefs.getChar("sa", cfg.sat);
    cfg.fpsCap        = prefs.getUChar("fps", cfg.fpsCap);
    cfg.maxRecSec     = prefs.getUShort("maxrec", cfg.maxRecSec);
    cfg.fileCounter   = prefs.getUInt("fcnt", cfg.fileCounter);

    clampConfig(cfg);
    if (strlen(cfg.httpToken) != 16) {
        makeToken(cfg.httpToken);
        prefs.putString("token", cfg.httpToken);
    }
}

void cfgSave() {
    clampConfig(cfg);
    prefs.putString("bname", cfg.bleName);
    prefs.putString("wssid", cfg.wifiSsid);
    prefs.putString("wpass", cfg.wifiPass);
    prefs.putString("token", cfg.httpToken);
    prefs.putUChar("allow", cfg.allowMask);
    prefs.putBool("espnow", cfg.espnowEnabled);
    prefs.putBool("pycar", cfg.pycarAuto);
    prefs.putBool("wauto", cfg.wifiAuto);
    prefs.putBool("ntpauto", cfg.ntpAuto);
    prefs.putShort("tz", cfg.tzMin);
    prefs.putUChar("fss", cfg.sizeStream);
    prefs.putUChar("fsp", cfg.sizePhoto);
    prefs.putUChar("fsv", cfg.sizeVideo);
    prefs.putUChar("qs", cfg.qStream);
    prefs.putUChar("qp", cfg.qPhoto);
    prefs.putBool("vf", cfg.vflip);
    prefs.putBool("hm", cfg.hmirror);
    prefs.putChar("br", cfg.bright);
    prefs.putChar("ct", cfg.contrast);
    prefs.putChar("sa", cfg.sat);
    prefs.putUChar("fps", cfg.fpsCap);
    prefs.putUShort("maxrec", cfg.maxRecSec);
}

void cfgSaveCounter() {
    prefs.putUInt("fcnt", cfg.fileCounter);
}

void cfgFactoryReset() {
    prefs.clear();
    setDefaults(cfg);
    makeToken(cfg.httpToken);
    prefs.putString("token", cfg.httpToken);
}
