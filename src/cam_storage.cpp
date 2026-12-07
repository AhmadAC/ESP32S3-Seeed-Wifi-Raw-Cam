#include "cam_storage.h"
#include "cam_config.h"
#include <SD.h>
#include <SPI.h>
#include <LittleFS.h>

// XIAO ESP32S3 Sense microSD slot
#define SD_CS_PIN    21
#define SD_SCK_PIN   7
#define SD_MISO_PIN  8
#define SD_MOSI_PIN  9
#define SD_FREQ_HZ   20000000
#define MEDIA_DIR    "/DCIM"

static fs::FS    *g_fs = nullptr;
static bool       g_isSd = false;
static const char *g_kind = "none";
static uint64_t   g_total = 0, g_used = 0;
static bool       g_statsValid = false;
static uint32_t   g_statsAt = 0;

bool storageBegin() {
    g_fs = nullptr;
    g_kind = "none";
    g_statsValid = false;

    SPI.begin(SD_SCK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);
    bool sdOk = SD.begin(SD_CS_PIN, SPI, SD_FREQ_HZ) && SD.cardType() != CARD_NONE;
    if (!sdOk) {                                   // some cards/adapters only work at a slower clock
        SD.end();
        sdOk = SD.begin(SD_CS_PIN, SPI, 4000000) && SD.cardType() != CARD_NONE;
    }
    if (sdOk) {
        Serial.printf("SD card: %llu MB\n", (unsigned long long)(SD.cardSize() / (1024 * 1024)));
        g_fs = &SD;
        g_isSd = true;
        g_kind = "sd";
    } else {
        SD.end();
        Serial.println("No usable SD card (needs FAT32, fully inserted) - using the small internal flash instead");
        if (LittleFS.begin(true)) {      // true = format on first use
            g_fs = &LittleFS;
            g_isSd = false;
            g_kind = "flash";
        }
    }
    if (g_fs && !g_fs->exists(MEDIA_DIR)) g_fs->mkdir(MEDIA_DIR);
    Serial.printf("Storage: %s\n", g_kind);
    return g_fs != nullptr;
}

bool        storageReady() { return g_fs != nullptr; }
bool        storageIsSd()  { return g_fs != nullptr && g_isSd; }
uint64_t    storageFreeBytes() { uint64_t t, u; storageStats(t, u, false); return t > u ? t - u : 0; }
const char *storageKind()  { return g_kind; }
fs::FS     &storageFS()    { return *g_fs; }

void storageStats(uint64_t &total, uint64_t &used, bool force) {
    if (!g_fs) { total = used = 0; return; }
    if (force || !g_statsValid || millis() - g_statsAt > 30000) {
        if (g_isSd) { g_total = SD.totalBytes();      g_used = SD.usedBytes(); }
        else        { g_total = LittleFS.totalBytes(); g_used = LittleFS.usedBytes(); }
        g_statsValid = true;
        g_statsAt = millis();
    }
    total = g_total;
    used = g_used;
}

bool storageNameOk(const char *name) {
    if (!name || !name[0]) return false;
    size_t n = strlen(name);
    if (n > 60) return false;
    if (name[0] == '.') return false;
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

bool storagePath(const char *name, char *out, size_t n) {
    if (!storageNameOk(name)) return false;
    int w = snprintf(out, n, MEDIA_DIR "/%s", name);
    return w > 0 && (size_t)w < n;
}

bool timeValid() { return time(nullptr) > 1700000000; }

void timeStamp(char *out, size_t n) {
    time_t t = time(nullptr) + (time_t)cfg.tzMin * 60;
    struct tm tmv;
    gmtime_r(&t, &tmv);
    strftime(out, n, "%Y%m%d_%H%M%S", &tmv);
}

bool storageNewName(const char *prefix, const char *ext, char *out, size_t n) {
    if (!g_fs) return false;
    char path[96];
    if (timeValid()) {
        char stamp[20];
        timeStamp(stamp, sizeof(stamp));
        for (int i = 0; i < 100; i++) {
            if (i == 0) snprintf(out, n, "%s_%s.%s", prefix, stamp, ext);
            else        snprintf(out, n, "%s_%s_%d.%s", prefix, stamp, i, ext);
            if (!storagePath(out, path, sizeof(path))) return false;
            if (!g_fs->exists(path)) return true;
        }
        return false;
    }
    // No clock: use a persistent counter so names never repeat across reboots
    for (int i = 0; i < 100; i++) {
        cfg.fileCounter++;
        snprintf(out, n, "%s_N%06lu.%s", prefix, (unsigned long)cfg.fileCounter, ext);
        if (!storagePath(out, path, sizeof(path))) return false;
        if (!g_fs->exists(path)) { cfgSaveCounter(); return true; }
    }
    return false;
}

bool storageSaveBuffer(const char *name, const uint8_t *buf, size_t len) {
    char path[96];
    if (!g_fs || !storagePath(name, path, sizeof(path))) return false;
    File f = g_fs->open(path, FILE_WRITE);
    if (!f) return false;
    size_t w = f.write(buf, len);
    f.close();
    g_statsValid = false;
    if (w != len) { g_fs->remove(path); return false; }
    return true;
}

uint32_t storageList(uint32_t start, uint32_t maxCount, StorageListCb cb, void *ctx, uint32_t &total) {
    total = 0;
    if (!g_fs) return 0;
    File dir = g_fs->open(MEDIA_DIR);
    if (!dir || !dir.isDirectory()) return 0;

    uint32_t idx = 0, sent = 0;
    for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
        if (f.isDirectory()) { f.close(); continue; }
        const char *full = f.name();
        const char *base = strrchr(full, '/');
        base = base ? base + 1 : full;
        if (storageNameOk(base)) {
            if (idx >= start && sent < maxCount) {
                cb(base, (size_t)f.size(), f.getLastWrite(), ctx);
                sent++;
            }
            idx++;
        }
        f.close();
    }
    dir.close();
    total = idx;
    return sent;
}

bool storageDelete(const char *name) {
    char path[96];
    if (!g_fs || !storagePath(name, path, sizeof(path))) return false;
    bool ok = g_fs->remove(path);
    g_statsValid = false;
    return ok;
}

uint32_t crc32Update(uint32_t crc, const uint8_t *buf, size_t len) {
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        ready = true;
    }
    for (size_t i = 0; i < len; i++) crc = table[(crc ^ buf[i]) & 0xFF] ^ (crc >> 8);
    return crc;
}
