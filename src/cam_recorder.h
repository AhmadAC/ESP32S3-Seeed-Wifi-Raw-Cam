// cam_recorder.h - MJPEG .avi writer (standard AVI, plays in VLC/ffmpeg and in the web app).
#pragma once
#include <Arduino.h>
#include "esp_camera.h"

struct RecInfo {
    char     name[48];
    uint32_t frames;
    uint32_t ms;
    uint32_t bytes;
};

bool        recStart(uint16_t width, uint16_t height, char *nameOut, size_t nameLen, const char **err);
bool        recActive();
bool        recWriteFrame(const camera_fb_t *fb);     // false = write error, caller should stop
const char *recCheckLimits();                          // returns a stop reason, or nullptr
bool        recStop(RecInfo &info);                    // finalises headers + index
uint32_t    recElapsedMs();
uint32_t    recFrames();
