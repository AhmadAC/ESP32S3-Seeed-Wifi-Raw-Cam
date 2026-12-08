// cam_stream.cpp - see cam_stream.h
//
// Kept in its own translation unit on purpose: <esp_http_server.h> and <WebServer.h> both define HTTP_GET & co,
// so they must not be included in the same .cpp file.
#include "cam_stream.h"
#include "cam_config.h"
#include "cam_camera.h"
#include "cam_recorder.h"
#include <Arduino.h>
#include "esp_camera.h"
#include "esp_http_server.h"
#include <lwip/sockets.h>

#define STREAM_PORT      81
#define STREAM_BOUNDARY  "pycamframe"

static httpd_handle_t  g_stream = nullptr;
static volatile bool   g_quit   = false;     // asks a running handler to return so httpd_stop() can finish

static bool tokenOk(httpd_req_t *req) {
    char q[96];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return false;
    char tok[24];
    if (httpd_query_key_value(q, "t", tok, sizeof(tok)) != ESP_OK) return false;
    return strcmp(tok, cfg.httpToken) == 0;
}

static esp_err_t streamHandler(httpd_req_t *req) {
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Private-Network", "true");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!tokenOk(req)) {
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_send(req, "forbidden", HTTPD_RESP_USE_STRLEN);
    }
    if (!cameraReady()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_send(req, "camera not ready", HTTPD_RESP_USE_STRLEN);
    }

    // Small header + big JPEG: without TCP_NODELAY the Nagle / delayed-ACK interaction can add ~200 ms per frame.
    int fd = httpd_req_to_sockfd(req);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    httpd_resp_set_type(req, "multipart/x-mixed-replace;boundary=" STREAM_BOUNDARY);

    esp_err_t res = ESP_OK;
    uint32_t last = 0;
    while (res == ESP_OK && !g_quit) {
        // Photos / recordings switch the sensor to another size and need the frames for themselves: step aside.
        if (recActive() || cameraCurrentSize() != cfg.sizeStream) {
            vTaskDelay(pdMS_TO_TICKS(30));
            continue;
        }

        // Honour the camera's frame-rate limit (0 = as fast as the link allows).
        if (cfg.fpsCap) {
            uint32_t gap = 1000UL / cfg.fpsCap;
            uint32_t el  = millis() - last;
            if (el < gap) vTaskDelay(pdMS_TO_TICKS(gap - el));
            last = millis();
        }

        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        if (fb->len == 0) { esp_camera_fb_return(fb); vTaskDelay(pdMS_TO_TICKS(10)); continue; }

        char hdr[128];
        int n = snprintf(hdr, sizeof(hdr),
                         "\r\n--" STREAM_BOUNDARY "\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                         (unsigned)fb->len);
        res = httpd_resp_send_chunk(req, hdr, n);
        if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char *)fb->buf, fb->len);
        esp_camera_fb_return(fb);
    }
    return res;     // anything but ESP_OK makes esp_http_server close the socket
}

void streamStart() {
    if (g_stream) return;
    g_quit = false;
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.server_port       = STREAM_PORT;
    c.ctrl_port         = 32769;          // the default (32768) is left free for any other httpd instance
    c.max_open_sockets  = 3;              // lwIP only has ~10 sockets in total, port 80 and BLE/NTP need theirs
    c.lru_purge_enable  = true;           // a stale half-open socket never locks the phone out
    c.stack_size        = 6144;
    c.recv_wait_timeout = 4;
    c.send_wait_timeout = 4;              // a phone that vanished frees the task within a few seconds

    httpd_uri_t uri = {};
    uri.uri      = "/stream";
    uri.method   = HTTP_GET;
    uri.handler  = streamHandler;
    uri.user_ctx = nullptr;

    if (httpd_start(&g_stream, &c) == ESP_OK) {
        httpd_register_uri_handler(g_stream, &uri);
        Serial.println("MJPEG stream server started (port 81)");
    } else {
        g_stream = nullptr;
        Serial.println("MJPEG stream server failed to start");
    }
}

void streamStop() {
    if (!g_stream) return;
    g_quit = true;                        // the handler checks this, otherwise httpd_stop() would wait for it forever
    httpd_stop(g_stream);
    g_stream = nullptr;
    g_quit = false;
}

bool streamRunning() { return g_stream != nullptr; }
