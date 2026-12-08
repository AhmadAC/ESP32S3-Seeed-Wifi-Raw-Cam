// cam_stream.h - MJPEG live-view server on port 81 (esp_http_server, runs in its own task).
//
// Why a second server: the Arduino WebServer on port 80 is single threaded, handles one request at a time and
// closes the socket after every reply. Polling /snap over it costs a TCP handshake + request round trip per
// frame, and one idle or half-open connection stalls everything for up to 5 s. This server keeps ONE
// connection open and pushes frames as fast as the phone can take them.
//
//   GET /stream?t=<token>   multipart/x-mixed-replace, one JPEG per part, each part carries Content-Length
//
// It is started and stopped together with the port 80 server (see cam_wifi.cpp).
#pragma once

void streamStart();
void streamStop();
bool streamRunning();
