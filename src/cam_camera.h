// cam_camera.h - OV2640 setup, runtime settings, photo capture.
#pragma once
#include <Arduino.h>
#include "esp_camera.h"

struct FrameSizeInfo { framesize_t fs; uint16_t w; uint16_t h; };

bool                 cameraBegin();
bool                 cameraReady();
const FrameSizeInfo &cameraSizeInfo(uint8_t idx);
uint8_t              cameraCurrentSize();
bool                 cameraResync();                   // re-applies the current size to the sensor
bool                 cameraSetSize(uint8_t idx);       // switches resolution and discards stale frames
void                 cameraSetQuality(uint8_t q);
void                 cameraApplyImageSettings();       // flip, mirror, brightness, contrast, saturation
void                 cameraFlush(int frames);
bool                 cameraCapturePhoto(char *nameOut, size_t nameLen, size_t &bytes, uint8_t &sizeIdx, const char **err);
