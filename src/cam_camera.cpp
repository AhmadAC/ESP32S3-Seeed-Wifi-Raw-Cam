#include "cam_camera.h"
#include "cam_config.h"
#include "cam_storage.h"
#include "cam_recorder.h"

// Seeed Studio XIAO ESP32S3 Sense OV2640 pinout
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

// Index order is part of the control protocol (the web app uses the same list).
static const FrameSizeInfo SIZES[FRAME_SIZE_COUNT] = {
    { FRAMESIZE_QQVGA,  160,  120 },
    { FRAMESIZE_QVGA,   320,  240 },
    { FRAMESIZE_CIF,    400,  296 },
    { FRAMESIZE_VGA,    640,  480 },
    { FRAMESIZE_SVGA,   800,  600 },
    { FRAMESIZE_XGA,   1024,  768 },
    { FRAMESIZE_SXGA,  1280, 1024 },
    { FRAMESIZE_UXGA,  1600, 1200 },
};

static bool    g_ok = false;
static uint8_t g_size = 1;

bool cameraReady() { return g_ok; }
uint8_t cameraCurrentSize() { return g_size; }

const FrameSizeInfo &cameraSizeInfo(uint8_t idx) {
    return SIZES[idx < FRAME_SIZE_COUNT ? idx : 1];
}

bool cameraBegin() {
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
    // Frame buffers are sized from the INITIAL frame size, so start at the largest size
    // we will ever use (photos) and switch down to the stream size right after init.
    config.frame_size   = FRAMESIZE_UXGA;
    config.jpeg_quality = cfg.qStream;
    config.fb_count     = 2;
    config.fb_location  = CAMERA_FB_IN_PSRAM;
    config.grab_mode    = CAMERA_GRAB_LATEST;

    if (esp_camera_init(&config) != ESP_OK) {
        Serial.println("Camera Init Failed");
        g_ok = false;
        return false;
    }
    g_ok = true;
    cameraApplyImageSettings();
    cameraSetSize(cfg.sizeStream);
    Serial.println("Camera initialized!");
    return true;
}

void cameraFlush(int frames) {
    for (int i = 0; i < frames; i++) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb) esp_camera_fb_return(fb);
    }
}

bool cameraSetSize(uint8_t idx) {
    if (!g_ok || idx >= FRAME_SIZE_COUNT) return false;
    sensor_t *s = esp_camera_sensor_get();
    if (!s) return false;
    if (idx == g_size) return true;
    if (s->set_framesize(s, SIZES[idx].fs) != 0) return false;
    g_size = idx;
    cameraFlush(2);                 // frames already in the pipeline still have the old size
    return true;
}

void cameraSetQuality(uint8_t q) {
    sensor_t *s = g_ok ? esp_camera_sensor_get() : nullptr;
    if (s) s->set_quality(s, q);
}

void cameraApplyImageSettings() {
    sensor_t *s = g_ok ? esp_camera_sensor_get() : nullptr;
    if (!s) return;
    s->set_vflip(s, cfg.vflip ? 1 : 0);        // vflip + hmirror = 180 degree rotation
    s->set_hmirror(s, cfg.hmirror ? 1 : 0);
    s->set_brightness(s, cfg.bright);
    s->set_contrast(s, cfg.contrast);
    s->set_saturation(s, cfg.sat);
    s->set_quality(s, cfg.qStream);
}

bool cameraCapturePhoto(char *nameOut, size_t nameLen, size_t &bytes, uint8_t &sizeIdx, const char **err) {
    if (!g_ok)            { *err = "camera not ready"; return false; }
    if (!storageReady())  { *err = "no storage";       return false; }

    // The SD card needs a few MB of headroom; the tiny internal flash only needs room for one JPEG.
    uint64_t need = storageIsSd() ? 2ULL * 1024 * 1024 : 160ULL * 1024;
    if (storageFreeBytes() < need) {
        *err = storageIsSd() ? "storage full" : "no SD card (internal flash is full)";
        return false;
    }

    // While a video is recording the sensor must not change resolution: keep the current mode.
    bool rec = recActive();
    uint8_t prev = g_size;
    bool qualityChanged = false;

    if (!rec) {
        bool sizeChanged = cfg.sizePhoto != g_size;
        if (sizeChanged) cameraSetSize(cfg.sizePhoto);
        if (cfg.qPhoto != cfg.qStream) { cameraSetQuality(cfg.qPhoto); qualityChanged = true; }
        if (sizeChanged || qualityChanged) cameraFlush(2);
    }

    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) fb = esp_camera_fb_get();

    bool ok = false;
    if (!fb || fb->len == 0) {
        *err = "capture failed";
    } else if (!storageNewName("IMG", "jpg", nameOut, nameLen)) {
        *err = "name";
    } else if (!storageSaveBuffer(nameOut, fb->buf, fb->len)) {
        *err = "write failed";
    } else {
        bytes = fb->len;
        sizeIdx = g_size;
        ok = true;
    }
    if (fb) esp_camera_fb_return(fb);

    if (!rec) {
        if (qualityChanged) cameraSetQuality(cfg.qStream);
        if (prev != g_size) cameraSetSize(prev);
        else if (qualityChanged) cameraFlush(2);
    }
    return ok;
}
