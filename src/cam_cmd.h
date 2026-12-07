// cam_cmd.h - text command interpreter for the BLE control channel.
#pragma once
#include <Arduino.h>

void cmdExecute(uint16_t conn, char *line);     // called from loop() context only
void cmdLoop();                                  // deferred actions (reboot)
void cmdFinishRecording(const char *reason);     // stops a recording, restores stream size, announces it
