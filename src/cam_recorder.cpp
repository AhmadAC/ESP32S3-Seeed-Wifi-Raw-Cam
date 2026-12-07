#include "cam_recorder.h"
#include "cam_config.h"
#include "cam_storage.h"

// Fixed 224 byte header: RIFF/AVI + hdrl(avih,strl(strh,strf)) + LIST movi
#define AVI_HDR_LEN      224
#define OFF_RIFF_SIZE    4
#define OFF_AVIH         32
#define OFF_STRH         108
#define OFF_STRF         172
#define OFF_MOVI_SIZE    216
#define OFF_MOVI_FOURCC  220

static struct {
    bool      active = false;
    File      file;
    char      name[48];
    uint32_t  frames = 0;
    uint32_t  moviBytes = 0;     // bytes of chunk data after the 'movi' fourcc
    uint32_t  startMs = 0;
    uint32_t  maxChunk = 0;
    uint32_t  freeAtStart = 0;
    uint32_t  written = 0;
    uint32_t  margin = 0;        // space to keep free
    uint32_t *index = nullptr;   // pairs of {offset,size}
    uint32_t  indexCap = 0;
} R;

static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }

static bool patch32(uint32_t pos, uint32_t v) {
    uint8_t b[4];
    put32(b, v);
    return R.file.seek(pos) && R.file.write(b, 4) == 4;
}

static void buildHeader(uint8_t *h, uint16_t w, uint16_t ht) {
    memset(h, 0, AVI_HDR_LEN);
    memcpy(h, "RIFF", 4);                 put32(h + 4, 0);          memcpy(h + 8, "AVI ", 4);
    memcpy(h + 12, "LIST", 4);            put32(h + 16, 192);       memcpy(h + 20, "hdrl", 4);
    memcpy(h + 24, "avih", 4);            put32(h + 28, 56);
    uint8_t *a = h + OFF_AVIH;
    put32(a + 0, 100000);                 // us per frame (patched)
    put32(a + 12, 0x10);                  // AVIF_HASINDEX
    put32(a + 24, 1);                     // streams
    put32(a + 32, w);  put32(a + 36, ht);
    memcpy(h + 88, "LIST", 4);            put32(h + 92, 116);       memcpy(h + 96, "strl", 4);
    memcpy(h + 100, "strh", 4);           put32(h + 104, 56);
    uint8_t *s = h + OFF_STRH;
    memcpy(s, "vids", 4);  memcpy(s + 4, "MJPG", 4);
    put32(s + 20, 1);  put32(s + 24, 10); // scale / rate (patched)
    put32(s + 40, 0xFFFFFFFFu);           // quality
    put16(s + 52, w);  put16(s + 54, ht); // rcFrame right / bottom
    memcpy(h + 164, "strf", 4);           put32(h + 168, 40);
    uint8_t *f = h + OFF_STRF;
    put32(f + 0, 40);  put32(f + 4, w);  put32(f + 8, ht);
    put16(f + 12, 1);  put16(f + 14, 24);
    memcpy(f + 16, "MJPG", 4);
    put32(f + 20, (uint32_t)w * ht * 3);
    memcpy(h + 212, "LIST", 4);           put32(h + 216, 4);        memcpy(h + 220, "movi", 4);
}

bool recActive()        { return R.active; }
uint32_t recFrames()    { return R.frames; }
uint32_t recElapsedMs() { return R.active ? millis() - R.startMs : 0; }

bool recStart(uint16_t w, uint16_t h, char *nameOut, size_t nameLen, const char **err) {
    if (R.active) { *err = "already recording"; return false; }
    if (!storageReady()) { *err = "no storage"; return false; }

    uint64_t total, used;
    storageStats(total, used, true);
    uint64_t freeB = total > used ? total - used : 0;
    R.margin = storageIsSd() ? 1024UL * 1024UL : 64UL * 1024UL;
    if (freeB < 4 * (uint64_t)R.margin) { *err = storageIsSd() ? "storage full" : "no SD card (internal flash too small for video)"; return false; }

    if (!storageNewName("VID", "avi", R.name, sizeof(R.name))) { *err = "name"; return false; }
    char path[96];
    storagePath(R.name, path, sizeof(path));
    R.file = storageFS().open(path, FILE_WRITE);
    if (!R.file) { *err = "open failed"; return false; }

    uint8_t hdr[AVI_HDR_LEN];
    buildHeader(hdr, w, h);
    if (R.file.write(hdr, AVI_HDR_LEN) != AVI_HDR_LEN) {
        R.file.close();
        storageFS().remove(path);
        *err = "write failed";
        return false;
    }

    R.indexCap = (uint32_t)cfg.maxRecSec * 30 + 64;           // upper bound at 30 fps
    R.index = (uint32_t *)ps_malloc((size_t)R.indexCap * 8);
    if (!R.index) R.index = (uint32_t *)malloc((size_t)R.indexCap * 8);
    if (!R.index) {
        R.file.close();
        storageFS().remove(path);
        *err = "no memory";
        return false;
    }

    R.frames = 0; R.moviBytes = 0; R.maxChunk = 0; R.written = 0;
    R.freeAtStart = freeB > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)freeB;
    R.startMs = millis();
    R.active = true;
    strlcpy(nameOut, R.name, nameLen);
    return true;
}

bool recWriteFrame(const camera_fb_t *fb) {
    if (!R.active || !fb || fb->len == 0) return true;
    if (R.frames >= R.indexCap) return true;     // recCheckLimits() will stop us

    uint32_t len = fb->len;
    uint32_t pad = len & 1;
    uint8_t ck[8];
    memcpy(ck, "00dc", 4);
    put32(ck + 4, len);

    R.index[R.frames * 2]     = 4 + R.moviBytes;   // offset relative to the 'movi' fourcc
    R.index[R.frames * 2 + 1] = len;

    if (R.file.write(ck, 8) != 8) return false;
    if (R.file.write(fb->buf, len) != len) return false;
    if (pad) { uint8_t z = 0; if (R.file.write(&z, 1) != 1) return false; }

    R.frames++;
    R.moviBytes += 8 + len + pad;
    R.written   += 8 + len + pad;
    if (len > R.maxChunk) R.maxChunk = len;
    return true;
}

const char *recCheckLimits() {
    if (!R.active) return nullptr;
    if (millis() - R.startMs >= (uint32_t)cfg.maxRecSec * 1000UL) return "time limit";
    if (R.frames >= R.indexCap) return "frame limit";
    if (R.written + R.margin > R.freeAtStart) return "storage full";
    return nullptr;
}

bool recStop(RecInfo &info) {
    memset(&info, 0, sizeof(info));
    if (!R.active) return false;
    R.active = false;

    uint32_t ms = millis() - R.startMs;
    bool ok = true;

    // idx1 index
    uint32_t idxBytes = R.frames * 16;
    uint8_t eh[8];
    memcpy(eh, "idx1", 4);
    put32(eh + 4, idxBytes);
    ok = ok && R.file.seek(AVI_HDR_LEN + R.moviBytes) && R.file.write(eh, 8) == 8;

    uint8_t block[16 * 32];
    uint32_t i = 0;
    while (ok && i < R.frames) {
        uint32_t n = R.frames - i;
        if (n > 32) n = 32;
        for (uint32_t k = 0; k < n; k++) {
            uint8_t *e = block + k * 16;
            memcpy(e, "00dc", 4);
            put32(e + 4, 0x10);                       // AVIIF_KEYFRAME
            put32(e + 8, R.index[(i + k) * 2]);
            put32(e + 12, R.index[(i + k) * 2 + 1]);
        }
        ok = R.file.write(block, n * 16) == n * 16;
        i += n;
    }

    uint32_t fileSize = AVI_HDR_LEN + R.moviBytes + 8 + idxBytes;
    uint32_t usPerFrame = R.frames ? (uint32_t)(((uint64_t)ms * 1000) / R.frames) : 100000;
    uint32_t scale = ms ? ms : 1;
    uint32_t rate = R.frames ? R.frames * 1000 : 10;

    ok = ok && patch32(OFF_RIFF_SIZE, fileSize - 8);
    ok = ok && patch32(OFF_MOVI_SIZE, 4 + R.moviBytes);
    ok = ok && patch32(OFF_AVIH + 0,  usPerFrame);
    ok = ok && patch32(OFF_AVIH + 16, R.frames);
    ok = ok && patch32(OFF_AVIH + 28, R.maxChunk);
    ok = ok && patch32(OFF_STRH + 20, scale);
    ok = ok && patch32(OFF_STRH + 24, rate);
    ok = ok && patch32(OFF_STRH + 32, R.frames);
    ok = ok && patch32(OFF_STRH + 36, R.maxChunk);
    R.file.close();

    strlcpy(info.name, R.name, sizeof(info.name));
    info.frames = R.frames;
    info.ms = ms;
    info.bytes = fileSize;

    if (R.index) { free(R.index); R.index = nullptr; }
    uint64_t t, u;
    storageStats(t, u, true);
    return ok;
}
