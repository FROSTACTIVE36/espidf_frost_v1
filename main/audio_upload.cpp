#include "audio_upload.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "action_log.hpp"
#include "audio_manager.hpp"
#include "dfplayer.hpp"
#include "ota_manager.hpp"
#include "sd_share.hpp"

namespace
{
const char* TAG = "AUDIO_UPLOAD";

constexpr const char* AP_SSID = "FROST_Audio";
constexpr const char* AP_PASSWORD = "12345678";   // as in the app developer spec
constexpr uint8_t AP_CHANNEL = 6;
constexpr uint64_t IDLE_TIMEOUT_MS = 120000;     // stop 2 minutes after the last upload / start
constexpr size_t MAX_FILE_BYTES = 16U * 1024U * 1024U;
constexpr size_t CHUNK = 4096;

enum class Request : uint8_t { NONE, START, STOP, LIST };

std::atomic<Request> request{Request::NONE};
std::atomic<bool> active{false};
std::atomic<bool> receiving{false};
std::atomic<uint64_t> last_activity_ms{0};

portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;
char status_text[96] = "AUDIO_UPLOAD_IDLE";
constexpr size_t TRACK_CACHE_SIZE = 50000;   // up to 9999 numbers, comma separated
char empty_cache[1] = "";
char* track_cache = empty_cache;               // PSRAM buffer once allocated
bool track_cache_valid = false;

httpd_handle_t server = nullptr;
esp_netif_t* ap_netif = nullptr;

/* Reads /mp3 of the mounted card into the track cache. */
void refresh_cache()
{
    if (track_cache == empty_cache)
    {
        auto* p = static_cast<char*>(heap_caps_malloc(TRACK_CACHE_SIZE, MALLOC_CAP_SPIRAM));
        if (!p) return;
        p[0] = '\0';
        track_cache = p;
    }
    sd_share_list_tracks(track_cache, TRACK_CACHE_SIZE);
    track_cache_valid = true;
}

uint64_t now_ms()
{
    return static_cast<uint64_t>(esp_timer_get_time() / 1000);
}

void set_status(const char* text)
{
    taskENTER_CRITICAL(&status_lock);
    std::strncpy(status_text, text, sizeof(status_text) - 1);
    status_text[sizeof(status_text) - 1] = '\0';
    taskEXIT_CRITICAL(&status_lock);
    ESP_LOGI(TAG, "%s", text);
}

/* ------------------------------------------------------------------ HTTP */

const char UPLOAD_PAGE[] = R"HTML(<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>FROST audio upload</title>
<style>body{font-family:sans-serif;max-width:420px;margin:24px auto;padding:0 16px}button{padding:8px 16px}</style>
</head><body><h2>FROST: upload an MP3</h2>
<p>Name the file with a four-digit track number, such as <b>0042.mp3</b>. One file at a time.</p>
<form method="POST" action="/upload" enctype="multipart/form-data">
<input type="file" name="audio" accept=".mp3,audio/mpeg" required> <button type="submit">Upload</button>
</form></body></html>)HTML";

bool track_name_ok(const char* name, char* out8)
{
    // NNNN.mp3, 0001..9999, any case for ".mp3"
    if (std::strlen(name) != 8 || strcasecmp(name + 4, ".mp3") != 0) return false;
    for (int i = 0; i < 4; ++i)
        if (!isdigit(static_cast<unsigned char>(name[i]))) return false;
    if (std::strncmp(name, "0000", 4) == 0) return false;
    std::memcpy(out8, name, 4);
    std::memcpy(out8 + 4, ".mp3", 5);
    return true;
}

esp_err_t send_text(httpd_req_t* req, const char* status, const char* text)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_sendstr(req, text);
}

esp_err_t root_handler(httpd_req_t* req)
{
    last_activity_ms.store(now_ms());
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, UPLOAD_PAGE, HTTPD_RESP_USE_STRLEN);
}

esp_err_t tracks_handler(httpd_req_t* req)
{
    last_activity_ms.store(now_ms());
    char list[1024];
    sd_share_list_tracks(list, sizeof(list));
    return send_text(req, "200 OK", list);
}

esp_err_t options_handler(httpd_req_t* req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "POST, GET, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, nullptr, 0);
}

/* Replace /mp3/NNNN.mp3 with the finished temporary file, keeping the old one until the rename works. */
bool commit_file(const char* tmp_path, const char* final_path)
{
    char bak[48];
    std::snprintf(bak, sizeof(bak), "%s.bak", final_path);
    struct stat st = {};
    const bool replacing = stat(final_path, &st) == 0;
    unlink(bak);
    if (replacing && rename(final_path, bak) != 0) return false;
    if (rename(tmp_path, final_path) != 0)
    {
        if (replacing) rename(bak, final_path);
        return false;
    }
    if (replacing) unlink(bak);
    return true;
}

/*
 * POST /upload, multipart/form-data with one file part (field "audio").
 * Streams the part body to /mp3/NNNN.mp3.tmp, then renames it.
 */
esp_err_t upload_handler(httpd_req_t* req)
{
    last_activity_ms.store(now_ms());
    if (sd_share_owner() != SdOwner::ESP32) return send_text(req, "503 Service Unavailable", "SD card not ready");
    bool expected = false;
    if (!receiving.compare_exchange_strong(expected, true))
        return send_text(req, "409 Conflict", "Another upload is in progress");
    set_status("AUDIO_UPLOAD_BUSY");

    auto fail = [&](const char* http_status, const char* reason, FILE* f, const char* tmp) {
        if (f) fclose(f);
        if (tmp && tmp[0]) unlink(tmp);
        char line[96];
        std::snprintf(line, sizeof(line), "AUDIO_UPLOAD_ERROR:%s", reason);
        set_status(line);
        receiving.store(false);
        last_activity_ms.store(now_ms());
        return send_text(req, http_status, reason);
    };

    char ctype[160] = {};
    if (httpd_req_get_hdr_value_str(req, "Content-Type", ctype, sizeof(ctype)) != ESP_OK)
        return fail("400 Bad Request", "NO_CONTENT_TYPE", nullptr, nullptr);
    const char* b = std::strstr(ctype, "boundary=");
    if (!b) return fail("400 Bad Request", "NOT_MULTIPART", nullptr, nullptr);
    b += 9;
    char boundary[80] = "\r\n--";
    size_t bl = 4;
    const bool quoted = *b == '"';
    if (quoted) ++b;
    while (*b && *b != ';' && *b != '"' && *b != ' ' && bl < sizeof(boundary) - 1) boundary[bl++] = *b++;
    boundary[bl] = '\0';
    if (bl <= 4) return fail("400 Bad Request", "BAD_BOUNDARY", nullptr, nullptr);
    if (req->content_len == 0 || req->content_len > MAX_FILE_BYTES + 4096)
        return fail("413 Payload Too Large", "FILE_SIZE", nullptr, nullptr);

    static char buf[CHUNK + 96];
    size_t have = 0;
    size_t remaining = req->content_len;

    auto fill = [&]() -> bool {
        if (remaining == 0) return false;
        const size_t room = sizeof(buf) - 1 - have;
        if (room == 0) return false;
        const int r = httpd_req_recv(req, buf + have, std::min(remaining, room));
        // A stalled client ends the upload (each wait is recv_wait_timeout = 15 s).
        if (r <= 0) return false;
        have += static_cast<size_t>(r);
        remaining -= static_cast<size_t>(r);
        return true;
    };

    // 1) Part headers: everything up to the first blank line after the first boundary.
    char* hdr_end = nullptr;
    while (!(hdr_end = static_cast<char*>(memmem(buf, have, "\r\n\r\n", 4))))
    {
        if (have >= sizeof(buf) - 1 || !fill()) return fail("400 Bad Request", "NO_PART_HEADER", nullptr, nullptr);
    }
    *hdr_end = '\0';
    char name8[9] = {};
    {
        char query[32] = {}, track[8] = {};
        // ?track=42 overrides the file name (app convenience).
        if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
            httpd_query_key_value(query, "track", track, sizeof(track)) == ESP_OK)
        {
            const int n = std::atoi(track);
            if (n >= 1 && n <= 9999) std::snprintf(name8, sizeof(name8), "%04d.mp3", n);
        }
        const char* fn = std::strstr(buf, "filename=\"");
        if (!name8[0] && fn)
        {
            fn += 10;
            const char* end = std::strchr(fn, '"');
            char given[64] = {};
            if (end) std::memcpy(given, fn, std::min<size_t>(static_cast<size_t>(end - fn), sizeof(given) - 1));
            const char* base = std::max(std::strrchr(given, '/'), std::strrchr(given, '\\'));
            if (!track_name_ok(base ? base + 1 : given, name8)) name8[0] = '\0';
        }
    }
    if (!name8[0]) return fail("400 Bad Request", "BAD_NAME use 0001.mp3 .. 9999.mp3", nullptr, nullptr);

    char final_path[40], tmp_path[44];
    std::snprintf(final_path, sizeof(final_path), "%s/mp3/%s", SD_SHARE_MOUNT, name8);
    std::snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);
    FILE* f = fopen(tmp_path, "wb");
    if (!f) return fail("500 Internal Server Error", "SD_OPEN", nullptr, nullptr);

    // Drop the headers; keep the body bytes already read.
    const size_t used = static_cast<size_t>(hdr_end + 4 - buf);
    std::memmove(buf, buf + used, have - used);
    have -= used;

    // 2) Body: write everything before "\r\n--boundary"; keep bl-1 bytes back in case it straddles chunks.
    size_t written = 0;
    bool found = false;
    while (true)
    {
        void* hit = memmem(buf, have, boundary, bl);
        if (hit)
        {
            const size_t n = static_cast<size_t>(static_cast<char*>(hit) - buf);
            if (n && fwrite(buf, 1, n, f) != n) return fail("500 Internal Server Error", "SD_WRITE", f, tmp_path);
            written += n;
            found = true;
            break;
        }
        if (have > bl)
        {
            const size_t n = have - bl;
            if (fwrite(buf, 1, n, f) != n) return fail("500 Internal Server Error", "SD_WRITE", f, tmp_path);
            written += n;
            std::memmove(buf, buf + n, bl);
            have = bl;
        }
        if (!fill()) break;
        last_activity_ms.store(now_ms());
        if (written > MAX_FILE_BYTES) return fail("413 Payload Too Large", "FILE_SIZE", f, tmp_path);
    }
    // Drain anything left of the request (closing boundary).
    while (remaining > 0)
    {
        const int r = httpd_req_recv(req, buf, std::min(remaining, CHUNK));
        if (r <= 0 && r != HTTPD_SOCK_ERR_TIMEOUT) break;
        if (r > 0) remaining -= static_cast<size_t>(r);
    }
    if (!found || written == 0) return fail("400 Bad Request", "INCOMPLETE", f, tmp_path);
    if (fclose(f) != 0) return fail("500 Internal Server Error", "SD_WRITE", nullptr, tmp_path);
    if (!commit_file(tmp_path, final_path)) return fail("500 Internal Server Error", "SD_RENAME", nullptr, tmp_path);

    char line[96];
    std::snprintf(line, sizeof(line), "AUDIO_UPLOAD_OK:%s", name8);
    set_status(line);
    ESP_LOGI(TAG, "Saved %s (%u bytes)", final_path, static_cast<unsigned>(written));
    track_cache_valid = false;
    receiving.store(false);
    last_activity_ms.store(now_ms());
    char reply[64];
    std::snprintf(reply, sizeof(reply), "Upload complete: %s", name8);
    return send_text(req, "200 OK", reply);
}

bool start_server()
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.ctrl_port = 32790;   // OTA receive uses 8033
    config.stack_size = 8192;
    config.max_open_sockets = 3;
    config.recv_wait_timeout = 15;
    config.send_wait_timeout = 15;
    config.lru_purge_enable = true;
    if (httpd_start(&server, &config) != ESP_OK)
    {
        server = nullptr;
        return false;
    }
    httpd_uri_t u = {};
    u.uri = "/";
    u.method = HTTP_GET;
    u.handler = root_handler;
    httpd_register_uri_handler(server, &u);
    u.uri = "/tracks";
    u.handler = tracks_handler;
    httpd_register_uri_handler(server, &u);
    u.uri = "/upload";
    u.method = HTTP_POST;
    u.handler = upload_handler;
    httpd_register_uri_handler(server, &u);
    u.method = HTTP_OPTIONS;
    u.handler = options_handler;
    httpd_register_uri_handler(server, &u);
    return true;
}

/* ------------------------------------------------------------------ Wi-Fi AP */

bool start_ap()
{
    if (!ap_netif) ap_netif = esp_netif_create_default_wifi_ap();
    if (!ap_netif) return false;
    esp_wifi_disconnect();
    if (esp_wifi_set_mode(WIFI_MODE_AP) != ESP_OK) return false;
    wifi_config_t cfg = {};
    std::snprintf(reinterpret_cast<char*>(cfg.ap.ssid), sizeof(cfg.ap.ssid), "%s", AP_SSID);
    std::snprintf(reinterpret_cast<char*>(cfg.ap.password), sizeof(cfg.ap.password), "%s", AP_PASSWORD);
    cfg.ap.ssid_len = static_cast<uint8_t>(std::strlen(AP_SSID));
    cfg.ap.channel = AP_CHANNEL;
    cfg.ap.max_connection = 2;
    cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    if (esp_wifi_set_config(WIFI_IF_AP, &cfg) != ESP_OK) return false;
    // The driver is already running (Wi-Fi manager, STA): the mode switch starts the AP.
    const esp_err_t err = esp_wifi_start();
    return err == ESP_OK || err == ESP_ERR_WIFI_CONN;
}

void stop_ap()
{
    esp_wifi_set_mode(WIFI_MODE_STA);   // the Wi-Fi manager reconnects to the home network on its own
}

/* ------------------------------------------------------------------ steps */

bool take_card()
{
    audio_manager_suspend_for_sd();
    if (sd_share_take_for_esp32() == ESP_OK) return true;
    sd_share_return_to_dfplayer();
    audio_manager_resume_after_sd();
    return false;
}

void give_card_back()
{
    sd_share_return_to_dfplayer();
    audio_manager_resume_after_sd();
}

void do_start()
{
    if (active.load()) return;
    if (ota_manager_is_busy())
    {
        set_status("AUDIO_UPLOAD_ERROR:OTA_BUSY");
        return;
    }
    set_status("AUDIO_UPLOAD_STARTED");
    action_log_show_ota("Preparing audio upload", true);
    active.store(true);
    if (!take_card())
    {
        active.store(false);
        set_status("AUDIO_UPLOAD_ERROR:SD_MOUNT");
        action_log_show_ota_result("SD card not found", 3500);
        return;
    }
    refresh_cache();
    if (!start_ap() || !start_server())
    {
        if (server) httpd_stop(server);
        server = nullptr;
        stop_ap();
        give_card_back();
        active.store(false);
        set_status("AUDIO_UPLOAD_ERROR:WIFI_AP");
        action_log_show_ota_result("Wi-Fi start failed", 3500);
        return;
    }
    last_activity_ms.store(now_ms());
    char line[96];
    std::snprintf(line, sizeof(line), "AUDIO_UPLOAD_READY ssid=%s ip=192.168.4.1", AP_SSID);
    set_status(line);
    action_log_show_ota("Wi-Fi FROST_Audio: send file", true);
}

void do_stop(const char* why)
{
    if (!active.load()) return;
    set_status("AUDIO_UPLOAD_STOPPING");
    // Let a running upload finish (the handler ends on its own within the receive timeout).
    for (int i = 0; i < 300 && receiving.load(); ++i) vTaskDelay(pdMS_TO_TICKS(100));
    if (server) httpd_stop(server);
    server = nullptr;
    stop_ap();
    if (sd_share_owner() == SdOwner::ESP32) refresh_cache();
    give_card_back();
    active.store(false);
    set_status("AUDIO_UPLOAD_STOPPED");
    action_log_show_ota_result("Audio upload finished", 2500);
    ESP_LOGI(TAG, "Upload mode ended (%s)", why);
}

void do_list()
{
    // Idle: borrow the card for a moment to read /mp3, then give it back.
    set_status("AUDIO_TRACKS_SCANNING");
    if (!take_card())
    {
        set_status("AUDIO_UPLOAD_ERROR:SD_MOUNT");
        return;
    }
    refresh_cache();
    give_card_back();
    char line[96];
    std::snprintf(line, sizeof(line), "TRACKS_READY count=%u", static_cast<unsigned>(std::count(track_cache, track_cache + std::strlen(track_cache), ',') + (track_cache[0] ? 1 : 0)));
    set_status(line);
}
} // namespace

bool audio_upload_request_start()
{
    if (active.load()) return true;
    Request expected = Request::NONE;
    return request.compare_exchange_strong(expected, Request::START);
}

bool audio_upload_request_stop()
{
    if (!active.load()) return false;
    request.store(Request::STOP);
    return true;
}

bool audio_upload_is_active()
{
    return active.load();
}

void audio_upload_service()
{
    const Request r = request.exchange(Request::NONE);
    if (r == Request::START) do_start();
    else if (r == Request::STOP) do_stop("app request");
    else if (r == Request::LIST && !active.load()) do_list();

    if (active.load() && !receiving.load() && now_ms() - last_activity_ms.load() >= IDLE_TIMEOUT_MS)
        do_stop("2 min without an upload");
}

void audio_upload_get_status(char* out, size_t out_size)
{
    taskENTER_CRITICAL(&status_lock);
    std::snprintf(out, out_size, "%s", status_text);
    taskEXIT_CRITICAL(&status_lock);
}

void audio_upload_list_tracks(char* out, size_t out_size, int first)
{
    if (active.load() && sd_share_owner() == SdOwner::ESP32 && !receiving.load())
    {
        refresh_cache();
    }
    if (track_cache_valid)
    {
        size_t used = static_cast<size_t>(std::snprintf(out, out_size, "TRACKS:"));
        bool any = false;
        for (const char* p = track_cache; *p;)
        {
            const int n = std::atoi(p);
            if (n >= first)
            {
                char item[8];
                const int w = std::snprintf(item, sizeof(item), "%s%d", any ? "," : "", n);
                if (used + static_cast<size_t>(w) + 3 >= out_size)
                {
                    std::snprintf(out + used, out_size - used, ",+");
                    return;
                }
                std::memcpy(out + used, item, static_cast<size_t>(w) + 1);
                used += static_cast<size_t>(w);
                any = true;
            }
            const char* c = std::strchr(p, ',');
            if (!c) break;
            p = c + 1;
        }
        return;
    }
    // Not known yet: scan on the main loop; the app reads AUDIO:UPLOAD_STATUS, then asks again.
    Request expected = Request::NONE;
    request.compare_exchange_strong(expected, Request::LIST);
    std::snprintf(out, out_size, "AUDIO_TRACKS_SCANNING");
}
