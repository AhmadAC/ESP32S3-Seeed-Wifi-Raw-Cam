// cam_storage.h - SD card (preferred) or internal LittleFS, file naming, listing, CRC32, clock helpers.
#pragma once
#include <Arduino.h>
#include <FS.h>
#include <time.h>

typedef void (*StorageListCb)(const char *name, size_t size, time_t mtime, void *ctx);

bool        storageBegin();                 // mount SD, else fall back to LittleFS
bool        storageReady();
bool        storageIsSd();
uint64_t    storageFreeBytes();
const char *storageKind();                  // "sd", "flash" or "none"
fs::FS     &storageFS();
void        storageStats(uint64_t &total, uint64_t &used, bool force = false);
bool        storageNameOk(const char *name);                     // [A-Za-z0-9._-], no path tricks
bool        storagePath(const char *name, char *out, size_t n);  // "/DCIM/<name>"
bool        storageNewName(const char *prefix, const char *ext, char *out, size_t n);
bool        storageSaveBuffer(const char *name, const uint8_t *buf, size_t len);
uint32_t    storageList(uint32_t start, uint32_t maxCount, StorageListCb cb, void *ctx, uint32_t &total);
bool        storageDelete(const char *name);

uint32_t    crc32Update(uint32_t crc, const uint8_t *buf, size_t len);   // start with 0xFFFFFFFF, xor result with 0xFFFFFFFF

bool        timeValid();
void        timeStamp(char *out, size_t n);   // local "YYYYMMDD_HHMMSS" (uses cfg.tzMin)
