#include "audio_upload.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_coexist.h"
#include "esp_event.h"
#include "esp_mac.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "action_log.hpp"
#include "bluetooth.hpp"
#include "audio_manager.hpp"
#include "dfplayer.hpp"
#include "ota_manager.hpp"
#include "wifi_manager.hpp"
#include "sd_share.hpp"
#include "transfer_arbiter.hpp"

namespace
{
const char* TAG = "AUDIO_UPLOAD";

/*
 * Access point only (2026-12-11): the phone joins the board's own network, so the
 * upload does not depend on the home router or on the phone being on the same LAN.
 * SSID FROST_Audio_XXXX (last 4 hex digits of the BLE MAC) and a fixed WPA2 password
 * (2026-12-12, same on every device); both still go to the app in the READY line over BLE.
 * Uploads stay protected by the per-session token.
 */
constexpr const char* AP_SSID_PREFIX = "FROST_Audio_";
constexpr const char* AP_PASSWORD = "aura7890";   // WPA2 needs 8 to 63 characters
constexpr size_t AP_PASSWORD_LEN = 8;
char ap_ssid[24] = "FROST_Audio";
char ap_password[AP_PASSWORD_LEN + 1] = "";
constexpr uint8_t AP_CHANNEL = 6;
constexpr uint64_t IDLE_TIMEOUT_MS = 120000;     // stop 2 minutes after the last upload / start
constexpr size_t MAX_FILE_BYTES = 16U * 1024U * 1024U;
constexpr size_t CHUNK = 4096;
constexpr int USER_TRACK_MIN = 1000;              // 1..999 are the built-in tones and prompts

enum class Request : uint8_t { NONE, START, STOP, LIST };
/* The only step left in app_main's loop: stop the audio player before the card leaves it (about 0.1 s). */
enum class CardOp : uint8_t { NONE, SUSPEND_AUDIO, DONE };

/*
 * Upload state machine. Everything here runs in the upload worker and the
 * upload web server, both pinned to core 1: the card hand-over
 * (mux, power cycle, SPI mount), file writes, deletes and track scans.
 * Core 0 keeps the main loop (display, buttons, reminders), Wi-Fi and BLE.
 */
enum class State : uint8_t { IDLE, SUSPENDING_AUDIO, TAKING_CARD, STARTING_AP, READY, RECEIVING, STOPPING, RETURNING_CARD, SCANNING };
const char* state_name(State s)
{
    switch (s)
    {
        case State::IDLE: return "IDLE";
        case State::SUSPENDING_AUDIO: return "SUSPENDING_AUDIO";
        case State::TAKING_CARD: return "TAKING_CARD";
        case State::STARTING_AP: return "STARTING_AP";
        case State::READY: return "READY";
        case State::RECEIVING: return "RECEIVING";
        case State::STOPPING: return "STOPPING";
        case State::RETURNING_CARD: return "RETURNING_CARD";
        case State::SCANNING: return "SCANNING";
    }
    return "?";
}
std::atomic<State> state{State::IDLE};

std::atomic<Request> request{Request::NONE};
std::atomic<uint8_t> wanted_mode{0};               // AudioUploadMode
std::atomic<CardOp> card_op{CardOp::NONE};         // card hand-over, done by app_main's loop
TaskHandle_t worker = nullptr;
bool home_mode = false;                            // current session runs on the home Wi-Fi
char token[33] = "";                               // per-session upload token
std::atomic<bool> active{false};
std::atomic<bool> receiving{false};
std::atomic<uint64_t> last_activity_ms{0};
std::atomic<int> delete_request{0};     // track to delete, set by BLE (core 0), done by the worker
std::atomic<int> delete_result{-1};

portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;
char status_text[160] = "AUDIO_UPLOAD_IDLE";
constexpr size_t TRACK_CACHE_SIZE = 50000;   // up to 9999 numbers, comma separated
char empty_cache[1] = "";
char* track_cache = empty_cache;               // PSRAM buffer once allocated
bool track_cache_valid = false;
SemaphoreHandle_t cache_mutex = nullptr;       // track_cache: written on core 1, read by BLE on core 0
StaticSemaphore_t cache_mutex_buf;

bool lock_cache(uint32_t timeout_ms)
{
    if (!cache_mutex) cache_mutex = xSemaphoreCreateMutexStatic(&cache_mutex_buf);
    return xSemaphoreTake(cache_mutex, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}
void unlock_cache() { xSemaphoreGive(cache_mutex); }

httpd_handle_t server = nullptr;
esp_netif_t* ap_netif = nullptr;

/* Reads /mp3 of the mounted card into the track cache (core 1 only: it reads the card). */
void refresh_cache()
{
    if (!lock_cache(5000)) return;
    if (track_cache == empty_cache)
    {
        auto* p = static_cast<char*>(heap_caps_malloc(TRACK_CACHE_SIZE, MALLOC_CAP_SPIRAM));
        if (p)
        {
            p[0] = '\0';
            track_cache = p;
        }
    }
    if (track_cache != empty_cache)
    {
        sd_share_list_tracks(track_cache, TRACK_CACHE_SIZE);
        track_cache_valid = true;
    }
    unlock_cache();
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

void set_state(State next)
{
    const State prev = state.exchange(next);
    if (prev != next) ESP_LOGI(TAG, "State %s -> %s", state_name(prev), state_name(next));
}

/* For the web server: change the state only if the worker has not moved it on (e.g. to STOPPING). */
void swap_state(State from, State to)
{
    State expected = from;
    if (state.compare_exchange_strong(expected, to)) ESP_LOGI(TAG, "State %s -> %s", state_name(from), state_name(to));
}

/* ------------------------------------------------------------------ HTTP */

/* Served only on the FROST_Audio access point (WPA2), where the page may carry the token. */
const char UPLOAD_PAGE_HEAD[] = R"HTML(<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>FROST audio upload</title>
<style>body{font-family:sans-serif;max-width:420px;margin:24px auto;padding:0 16px}button{padding:8px 16px}</style>
</head><body><h2>FROST: upload an MP3</h2>
<p>Name the file with a four-digit track number from <b>1000.mp3</b> to <b>9999.mp3</b>. One file at a time.</p>
<form method="POST" action="/upload?token=)HTML";
const char UPLOAD_PAGE_TAIL[] = R"HTML(" enctype="multipart/form-data">
<input type="file" name="audio" accept=".mp3,audio/mpeg" required> <button type="submit">Upload</button>
</form></body></html>)HTML";

/* X-Frost-Token header or ?token= query must match this session's token. */
bool token_ok(httpd_req_t* req)
{
    if (!token[0]) return false;
    char given[40] = {};
    if (httpd_req_get_hdr_value_str(req, "X-Frost-Token", given, sizeof(given)) == ESP_OK)
        return std::strcmp(given, token) == 0;
    char query[96] = {};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "token", given, sizeof(given)) == ESP_OK)
        return std::strcmp(given, token) == 0;
    return false;
}


bool track_name_ok(const char* name, char* out8)
{
    // NNNN.mp3, 1000..9999 (user range), any case for ".mp3"
    if (std::strlen(name) != 8 || strcasecmp(name + 4, ".mp3") != 0) return false;
    for (int i = 0; i < 4; ++i)
        if (!isdigit(static_cast<unsigned char>(name[i]))) return false;
    if (std::atoi(name) < USER_TRACK_MIN) return false;
    std::memcpy(out8, name, 4);
    std::memcpy(out8 + 4, ".mp3", 5);
    return true;
}

/*
 * Diagnostics: one log line per HTTP request, so the Console's "Audio upload log" can show whether the
 * phone reached the board at all, from which address, with what body, and whether the token matched.
 * The token itself is never logged.
 */
void log_request(httpd_req_t* req)
{
    char ip[48] = "?";
    sockaddr_in6 addr = {};
    socklen_t len = sizeof(addr);
    if (getpeername(httpd_req_to_sockfd(req), reinterpret_cast<sockaddr*>(&addr), &len) == 0)
    {
        if (addr.sin6_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&addr.sin6_addr))
            inet_ntop(AF_INET, &addr.sin6_addr.un.u32_addr[3], ip, sizeof(ip));
        else if (addr.sin6_family == AF_INET6) inet_ntop(AF_INET6, &addr.sin6_addr, ip, sizeof(ip));
        else inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(&addr)->sin_addr, ip, sizeof(ip));
    }
    char path[64] = {};
    std::strncpy(path, req->uri, sizeof(path) - 1);
    if (char* q = std::strchr(path, '?')) *q = '\0';
    char query[96] = {}, track[8] = {}, folder[8] = {}, ctype[64] = {}, given[40] = {};
    const bool have_query = httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK;
    if (have_query) httpd_query_key_value(query, "track", track, sizeof(track));
    if (have_query) httpd_query_key_value(query, "folder", folder, sizeof(folder));
    httpd_req_get_hdr_value_str(req, "Content-Type", ctype, sizeof(ctype));
    const bool hdr = httpd_req_get_hdr_value_str(req, "X-Frost-Token", given, sizeof(given)) == ESP_OK;
    const bool qtok = !hdr && have_query && httpd_query_key_value(query, "token", given, sizeof(given)) == ESP_OK;
    const char* tok = !(hdr || qtok) ? "missing" : (token[0] && std::strcmp(given, token) == 0) ? "ok" : "wrong";
    const char* method = req->method == HTTP_POST ? "POST" : req->method == HTTP_GET ? "GET"
                       : req->method == HTTP_OPTIONS ? "OPTIONS" : "OTHER";
    ESP_LOGI(TAG, "HTTP %s %s from %s len=%u type=%s token=%s%s%s%s%s", method, path, ip,
             static_cast<unsigned>(req->content_len), ctype[0] ? ctype : "-", tok, hdr ? "(header)" : qtok ? "(query)" : "",
             track[0] ? " track=" : "", track, folder[0] ? " folder=set" : "");
}

esp_err_t send_text(httpd_req_t* req, const char* status, const char* text)
{
    if (status[0] != '2') ESP_LOGW(TAG, "HTTP reply %s: %s", status, text);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_sendstr(req, text);
}

esp_err_t root_handler(httpd_req_t* req)
{
    log_request(req);
    last_activity_ms.store(now_ms());
    if (home_mode) return send_text(req, "200 OK", "FROST audio upload: POST /upload with X-Frost-Token");
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr_chunk(req, UPLOAD_PAGE_HEAD);
    httpd_resp_sendstr_chunk(req, token);
    httpd_resp_sendstr_chunk(req, UPLOAD_PAGE_TAIL);
    return httpd_resp_sendstr_chunk(req, nullptr);
}

esp_err_t tracks_handler(httpd_req_t* req)
{
    log_request(req);
    last_activity_ms.store(now_ms());
    if (!token_ok(req)) return send_text(req, "403 Forbidden", "BAD_TOKEN");
    refresh_cache();
    return send_text(req, "200 OK", track_cache);
}

/* POST /delete?track=N (user range only). */
esp_err_t delete_handler(httpd_req_t* req)
{
    log_request(req);
    last_activity_ms.store(now_ms());
    if (!token_ok(req)) return send_text(req, "403 Forbidden", "BAD_TOKEN");
    char query[96] = {}, track[8] = {};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "track", track, sizeof(track)) != ESP_OK)
        return send_text(req, "400 Bad Request", "track=N needed");
    const int n = std::atoi(track);
    const int rc = audio_upload_delete_track(n);
    return rc == 0 ? send_text(req, "200 OK", "Deleted")
                   : send_text(req, rc == 1 ? "404 Not Found" : "400 Bad Request", rc == 1 ? "NOT_FOUND" : "RANGE");
}

esp_err_t options_handler(httpd_req_t* req)
{
    log_request(req);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "POST, GET, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type, X-Frost-Token");
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, nullptr, 0);
}

/*
 * The upload is gathered in a PSRAM batch and written to the card while no
 * network data is read: on this board SD writes fail while Wi-Fi is receiving
 * (seen on the bench). Writes go out in 4 KB blocks from a DMA-capable buffer,
 * so the SD driver needs no bounce buffer from the scarce internal RAM.
 */
constexpr size_t STAGE_SIZE = 4096;
constexpr size_t BATCH_SIZE = 256U * 1024U;
uint8_t* stage = nullptr;
uint8_t* batch = nullptr;
char* recv_buf = nullptr;   // HTTP receive buffer, PSRAM

struct Sink
{
    int fd = -1;
    size_t used = 0;
    bool put(const char* data, size_t n)
    {
        while (n > 0)
        {
            const size_t k = std::min(n, BATCH_SIZE - used);
            std::memcpy(batch + used, data, k);
            used += k;
            data += k;
            n -= k;
            if (used == BATCH_SIZE && !flush()) return false;
        }
        return true;
    }
    bool flush()
    {
        SdLock lock(10000);
        if (!lock) return false;
        bool ok = true;
        for (size_t off = 0; ok && off < used; off += STAGE_SIZE)
        {
            const size_t k = std::min(STAGE_SIZE, used - off);
            std::memcpy(stage, batch + off, k);
            ok = write(fd, stage, k) == static_cast<ssize_t>(k);
        }
        used = 0;
        return ok;
    }
    bool close_file()
    {
        const bool ok = flush();
        const bool closed = close(fd) == 0;
        fd = -1;
        return ok && closed;
    }
};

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
    log_request(req);
    last_activity_ms.store(now_ms());
    if (!token_ok(req)) return send_text(req, "403 Forbidden", "BAD_TOKEN");
    if (sd_share_owner() != SdOwner::ESP32) return send_text(req, "503 Service Unavailable", "SD card not ready");
    bool expected = false;
    if (!receiving.compare_exchange_strong(expected, true))
        return send_text(req, "409 Conflict", "Another upload is in progress");
    set_status("AUDIO_UPLOAD_BUSY");
    swap_state(State::READY, State::RECEIVING);

    Sink sink;
    auto fail = [&](const char* http_status, const char* reason, Sink* f, const char* tmp) {
        if ((f && f->fd >= 0) || (tmp && tmp[0]))
        {
            SdLock lock(5000);
            if (f && f->fd >= 0) { close(f->fd); f->fd = -1; }
            if (tmp && tmp[0]) unlink(tmp);
        }
        char line[96];
        std::snprintf(line, sizeof(line), "AUDIO_UPLOAD_ERROR:%s", reason);
        set_status(line);
        swap_state(State::RECEIVING, State::READY);
        action_log_show_ota("Upload failed: send again", true);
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

    // Receive buffer in PSRAM (allocated with the server): internal RAM is short while Wi-Fi and BLE run.
    char* const buf = recv_buf;
    constexpr size_t BUF_SIZE = CHUNK + 96;
    if (!buf) return fail("500 Internal Server Error", "NO_MEMORY", nullptr, nullptr);
    size_t have = 0;
    size_t remaining = req->content_len;

    auto fill = [&]() -> bool {
        if (remaining == 0) return false;
        const size_t room = BUF_SIZE - 1 - have;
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
        if (have >= BUF_SIZE - 1 || !fill()) return fail("400 Bad Request", "NO_PART_HEADER", nullptr, nullptr);
    }
    *hdr_end = '\0';
    char name8[9] = {};
    char folder_dir[4] = "mp3";   // "mp3", or "01".."99" for a voice pack
    {
        char query[96] = {}, track[8] = {}, folder[8] = {};
        const bool have_query = httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK;
        const bool have_track = have_query && httpd_query_key_value(query, "track", track, sizeof(track)) == ESP_OK;
        if (have_query && httpd_query_key_value(query, "folder", folder, sizeof(folder)) == ESP_OK)
        {
            // Voice pack prompt: ?folder=2&track=11 -> /02/011.mp3 (DFPlayer folder play: 01..99, 001..255).
            const int f = std::atoi(folder), n = have_track ? std::atoi(track) : 0;
            if (f < 1 || f > 99 || n < 1 || n > 255)
                return fail("400 Bad Request", "BAD_NAME folder 1..99 and track 1..255", nullptr, nullptr);
            std::snprintf(folder_dir, sizeof(folder_dir), "%02d", f);
            std::snprintf(name8, sizeof(name8), "%03d.mp3", n);
        }
        // ?track=1042 overrides the file name (app convenience).
        else if (have_track)
        {
            const int n = std::atoi(track);
            if (n >= USER_TRACK_MIN && n <= 9999) std::snprintf(name8, sizeof(name8), "%04d.mp3", n);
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
    if (!name8[0]) return fail("400 Bad Request", "BAD_NAME use 1000.mp3 .. 9999.mp3", nullptr, nullptr);

    char final_path[40], tmp_path[44], label[16];
    std::snprintf(final_path, sizeof(final_path), "%s/%s/%s", SD_SHARE_MOUNT, folder_dir, name8);
    std::snprintf(label, sizeof(label), "%s%s%s", std::strcmp(folder_dir, "mp3") ? folder_dir : "",
                  std::strcmp(folder_dir, "mp3") ? "/" : "", name8);
    if (std::strcmp(folder_dir, "mp3") != 0)
    {
        char dir[16];
        std::snprintf(dir, sizeof(dir), "%s/%s", SD_SHARE_MOUNT, folder_dir);
        SdLock lock(5000);
        mkdir(dir, 0775);
    }
    std::snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);
    ESP_LOGI(TAG, "Receiving %s (%u bytes in the request)", label, static_cast<unsigned>(req->content_len));
    if (!stage || !batch) return fail("500 Internal Server Error", "NO_MEMORY", nullptr, nullptr);
    {
        SdLock lock(5000);
        if (lock) sink.fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    }
    if (sink.fd < 0) return fail("500 Internal Server Error", "SD_OPEN", nullptr, nullptr);
    Sink* f = &sink;

    // Drop the headers; keep the body bytes already read.
    const size_t used = static_cast<size_t>(hdr_end + 4 - buf);
    std::memmove(buf, buf + used, have - used);
    have -= used;

    // The DFPlayer plays MP3 only: the file must start with an ID3 tag or an MPEG audio frame.
    while (have < 3 && fill()) {}
    {
        const auto* u = reinterpret_cast<const unsigned char*>(buf);
        const bool id3 = have >= 3 && u[0] == 'I' && u[1] == 'D' && u[2] == '3';
        const bool frame = have >= 2 && u[0] == 0xFF && (u[1] & 0xE0) == 0xE0;
        if (!id3 && !frame) return fail("415 Unsupported Media Type", "NOT_MP3", f, tmp_path);
    }

    // 2) Body: write everything before "\r\n--boundary"; keep bl-1 bytes back in case it straddles chunks.
    size_t written = 0, last_progress = 0;
    int shown_percent = -1;
    action_log_show_transfer_progress("Receiving", 0);
    bool found = false;
    while (true)
    {
        void* hit = memmem(buf, have, boundary, bl);
        if (hit)
        {
            const size_t n = static_cast<size_t>(static_cast<char*>(hit) - buf);
            if (n && !sink.put(buf, n)) return fail("500 Internal Server Error", "SD_WRITE", f, tmp_path);
            written += n;
            found = true;
            break;
        }
        if (have > bl)
        {
            const size_t n = have - bl;
            if (!sink.put(buf, n)) return fail("500 Internal Server Error", "SD_WRITE", f, tmp_path);
            written += n;
            std::memmove(buf, buf + n, bl);
            have = bl;
        }
        if (!fill()) break;
        last_activity_ms.store(now_ms());
        const int percent = static_cast<int>(std::min<uint64_t>(100, written * 100ULL / std::max<size_t>(1, req->content_len)));
        if (percent != shown_percent)
        {
            shown_percent = percent;
            action_log_show_transfer_progress("Receiving", percent);
        }
        if (written / (512U * 1024U) != last_progress)
        {
            last_progress = written / (512U * 1024U);
            ESP_LOGI(TAG, "Receiving %s: %u KB of about %u KB (internal free %u, largest DMA %u)", label,
                     static_cast<unsigned>(written / 1024), static_cast<unsigned>(req->content_len / 1024),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL)));
        }
        if (written > MAX_FILE_BYTES) return fail("413 Payload Too Large", "FILE_SIZE", f, tmp_path);
    }
    // Drain anything left of the request (closing boundary).
    while (remaining > 0)
    {
        const int r = httpd_req_recv(req, buf, std::min(remaining, CHUNK));
        if (r <= 0 && r != HTTPD_SOCK_ERR_TIMEOUT) break;
        if (r > 0) remaining -= static_cast<size_t>(r);
    }
    if (!found || written == 0)
    {
        ESP_LOGW(TAG, "Upload of %s ended early: %u bytes, %u of the request not received, closing boundary %s",
                 label, static_cast<unsigned>(written), static_cast<unsigned>(remaining), found ? "found" : "missing");
        return fail("400 Bad Request", "INCOMPLETE", f, tmp_path);
    }
    bool closed = false, committed = false;
    {
        SdLock lock(5000);
        closed = lock && sink.close_file();
        committed = closed && commit_file(tmp_path, final_path);
    }
    if (!closed) return fail("500 Internal Server Error", "SD_WRITE", nullptr, tmp_path);
    if (!committed) return fail("500 Internal Server Error", "SD_RENAME", nullptr, tmp_path);

    char line[96];
    std::snprintf(line, sizeof(line), "AUDIO_UPLOAD_OK:%s bytes=%u", label, static_cast<unsigned>(written));
    set_status(line);
    ESP_LOGI(TAG, "Saved %s (%u bytes)", final_path, static_cast<unsigned>(written));
    refresh_cache();   // this task is on core 1: the BLE track list then needs no card access
    char shown[40];
    std::snprintf(shown, sizeof(shown), "Saved %s", label);
    action_log_show_ota(shown, true);
    swap_state(State::RECEIVING, State::READY);
    receiving.store(false);
    last_activity_ms.store(now_ms());
    char reply[64];
    std::snprintf(reply, sizeof(reply), "Upload complete: %s (%u bytes)", label, static_cast<unsigned>(written));
    return send_text(req, "200 OK", reply);
}

bool start_server()
{
    if (!stage) stage = static_cast<uint8_t*>(heap_caps_aligned_alloc(4, STAGE_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!batch) batch = static_cast<uint8_t*>(heap_caps_malloc(BATCH_SIZE, MALLOC_CAP_SPIRAM));
    if (!recv_buf) recv_buf = static_cast<char*>(heap_caps_malloc(CHUNK + 96, MALLOC_CAP_SPIRAM));
    if (!stage || !batch || !recv_buf) return false;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.ctrl_port = 32790;   // OTA receive uses 8033
    config.stack_size = 8192;
    config.core_id = 1;   // core 0 carries Wi-Fi and BLE; the file transfer and SD writes run on core 1
    config.max_open_sockets = 3;
    config.recv_wait_timeout = 15;
    config.send_wait_timeout = 15;
    config.lru_purge_enable = true;
    config.uri_match_fn = httpd_uri_match_wildcard;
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
    u.uri = "/delete";
    u.handler = delete_handler;
    httpd_register_uri_handler(server, &u);
    u.uri = "/*";
    u.method = HTTP_OPTIONS;
    u.handler = options_handler;
    httpd_register_uri_handler(server, &u);
    return true;
}

/* ------------------------------------------------------------------ Wi-Fi AP */

/* One log line per phone join / leave / address, for the Console's Audio upload log. */
void ap_event_handler(void*, esp_event_base_t base, int32_t id, void* data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED)
    {
        const auto* e = static_cast<const wifi_event_ap_staconnected_t*>(data);
        ESP_LOGI(TAG, "AP: device joined %02x:%02x:%02x:%02x:%02x:%02x aid=%d",
                 e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5], e->aid);
    }
    else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED)
    {
        const auto* e = static_cast<const wifi_event_ap_stadisconnected_t*>(data);
        ESP_LOGW(TAG, "AP: device left %02x:%02x:%02x:%02x:%02x:%02x aid=%d reason=%d",
                 e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5], e->aid, e->reason);
    }
    else if (base == IP_EVENT && id == IP_EVENT_ASSIGNED_IP_TO_CLIENT)
    {
        const auto* e = static_cast<const ip_event_assigned_ip_to_client_t*>(data);
        ESP_LOGI(TAG, "AP: IP " IPSTR " given to %02x:%02x:%02x:%02x:%02x:%02x", IP2STR(&e->ip),
                 e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5]);
    }
}

/*
 * Start the access point the way a plain Wi-Fi sketch does: driver stopped first, AP mode and config
 * set while it is stopped, then started fresh (not a live STA -> AP mode switch). WPA2 with AES only,
 * PMF capable, room for 4 devices. While it is up Wi-Fi has priority on the shared radio and BLE is
 * slowed down (bluetooth_set_upload_mode).
 */
bool start_ap()
{
    if (!ap_netif) ap_netif = esp_netif_create_default_wifi_ap();   // once per boot, then reused
    if (!ap_netif) return false;

    esp_wifi_disconnect();
    esp_wifi_stop();   // ESP_ERR_WIFI_NOT_INIT / NOT_STARTED are fine here
    if (esp_wifi_set_mode(WIFI_MODE_AP) != ESP_OK) return false;

    wifi_config_t cfg = {};
    std::snprintf(reinterpret_cast<char*>(cfg.ap.ssid), sizeof(cfg.ap.ssid), "%s", ap_ssid);
    std::snprintf(reinterpret_cast<char*>(cfg.ap.password), sizeof(cfg.ap.password), "%s", ap_password);
    cfg.ap.ssid_len = static_cast<uint8_t>(std::strlen(ap_ssid));
    cfg.ap.channel = AP_CHANNEL;
    cfg.ap.max_connection = 4;                        // phone + laptop + stale slots from random MACs
    cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    cfg.ap.pairwise_cipher = WIFI_CIPHER_TYPE_CCMP;   // WPA2-AES only, no TKIP
    cfg.ap.pmf_cfg.capable = true;
    cfg.ap.pmf_cfg.required = false;
    cfg.ap.beacon_interval = 100;
    if (esp_wifi_set_config(WIFI_IF_AP, &cfg) != ESP_OK) return false;

    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, ap_event_handler, nullptr);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, ap_event_handler, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_ASSIGNED_IP_TO_CLIENT, ap_event_handler, nullptr);

    esp_coex_preference_set(ESP_COEX_PREFER_WIFI);
    bluetooth_set_upload_mode(true);

    const esp_err_t err = esp_wifi_start();
    ESP_LOGI(TAG, "AP start %s: %s ch %u, max 4, WPA2-AES", esp_err_to_name(err), ap_ssid,
             static_cast<unsigned>(AP_CHANNEL));
    return err == ESP_OK;
}

void stop_ap()
{
    // Access point off, back to station mode but not connected: Wi-Fi is only up while needed (OTA joins
    // the home network itself).
    esp_wifi_stop();
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, ap_event_handler);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, ap_event_handler);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_ASSIGNED_IP_TO_CLIENT, ap_event_handler);
    // The AP interface is kept for the next session: destroying it and creating a new one left the
    // DHCP server of the second hotspot since boot silent (phones joined but got no address).
    esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
    bluetooth_set_upload_mode(false);

    esp_wifi_set_mode(WIFI_MODE_STA);
    wifi_manager_skip_next_autoconnect();   // don't rejoin the home network on the station start
    esp_wifi_start();
}

/* After the transfer: give back the upload buffers (4 KB internal DMA, 260 KB PSRAM). Only when no
 * request handler can still be using them; otherwise they stay for the next session. */
void release_upload_buffers()
{
    if (receiving.load()) return;
    heap_caps_free(stage);
    heap_caps_free(batch);
    heap_caps_free(recv_buf);
    stage = nullptr;
    batch = nullptr;
    recv_buf = nullptr;
}

/* SSID from the BLE MAC (the app already knows it from AUDIO:GET_DEVICE_ID); the fixed password. */
void new_ap_credentials()
{
    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_BT);
    std::snprintf(ap_ssid, sizeof(ap_ssid), "%s%02X%02X", AP_SSID_PREFIX, mac[4], mac[5]);
    std::snprintf(ap_password, sizeof(ap_password), "%s", AP_PASSWORD);
}

/* ------------------------------------------------------------------ steps */

void new_token()
{
    uint8_t b[16];
    esp_fill_random(b, sizeof(b));
    for (size_t i = 0; i < sizeof(b); ++i) std::snprintf(token + i * 2, 3, "%02x", b[i]);
}


/*
 * The worker's step machine. Each step starts when its millisecond deadline
 * (esp_timer) is reached; the worker wakes every 20 ms while a step is due
 * and never runs two hand-over steps back to back:
 *
 *   START: SUSPENDING_AUDIO (main loop stops the player)
 *          -> TAKING_CARD: mux -> 500 ms -> supply off 1000 ms -> on -> 500 ms -> mount (5 tries, 500 ms apart)
 *          -> 500 ms -> STARTING_AP: access point, then the web server -> READY
 *   STOP:  STOPPING (a file being received finishes) -> server and AP off -> 500 ms
 *          -> RETURNING_CARD: mux -> 500 ms -> supply off 1000 ms -> on -> 500 ms -> DFPlayer reconnect -> IDLE
 *   LIST:  SCANNING: the same take, read /mp3, the same return.
 */
constexpr uint32_t STEP_GAP_MS = 500;          // between mount and access point, and between AP off and card return
constexpr uint32_t SUSPEND_TIMEOUT_MS = 2000;   // main loop answers within 0.2 s, up to 1.4 s while it stops a playing DFPlayer
constexpr uint32_t STOP_WAIT_MS = 30000;        // a file being received may finish

bool scan_only = false;          // this card visit is a track scan, not an upload session
bool start_after_scan = false;   // AUDIO:UPLOAD_START arrived during a scan
bool stop_requested = false;     // AUDIO:UPLOAD_STOP arrived before READY
uint64_t step_due_ms = 0;
uint64_t stop_deadline_ms = 0;
char end_status[96] = "";        // status line once the card is back with the DFPlayer
char end_display[40] = "";

void end_session()
{
    active.store(false);
    set_state(State::IDLE);
    transfer_release(TransferOwner::AUDIO);
}

/* Starts giving the card back; `status` and `display` are shown when it is done. */
void begin_return(uint64_t now, const char* status, const char* display)
{
    std::snprintf(end_status, sizeof(end_status), "%s", status);
    std::snprintf(end_display, sizeof(end_display), "%s", display);
    action_log_show_ota("Returning SD card", true);
    set_state(State::RETURNING_CARD);
    sd_share_handover_begin(SdOwner::DFPLAYER, now_ms());
}

void begin_start(uint64_t now)
{
    // OTA is priority 1: no audio upload while it runs, and none can start until it ends.
    if (ota_manager_is_busy() || !transfer_claim(TransferOwner::AUDIO))
    {
        set_status("AUDIO_UPLOAD_ERROR:OTA_BUSY");
        return;
    }
    scan_only = false;
    stop_requested = false;
    set_status("AUDIO_UPLOAD_STARTED");
    active.store(true);
    new_token();
    action_log_show_ota("Preparing SD card", true);
    set_state(State::SUSPENDING_AUDIO);
    card_op.store(CardOp::SUSPEND_AUDIO);
    step_due_ms = now + SUSPEND_TIMEOUT_MS;
}

void begin_scan(uint64_t now)
{
    if (!transfer_claim(TransferOwner::AUDIO))   // not during OTA
    {
        set_status("AUDIO_UPLOAD_ERROR:OTA_BUSY");
        return;
    }
    scan_only = true;
    set_status("AUDIO_TRACKS_SCANNING");
    action_log_show_ota("Reading track list", true);
    set_state(State::SUSPENDING_AUDIO);
    card_op.store(CardOp::SUSPEND_AUDIO);
    step_due_ms = now + SUSPEND_TIMEOUT_MS;
}

void begin_stop(uint64_t now, const char* why)
{
    ESP_LOGI(TAG, "Stopping upload mode (%s)", why);
    set_status("AUDIO_UPLOAD_STOPPING");
    action_log_show_ota("Finishing audio upload", true);
    set_state(State::STOPPING);
    stop_deadline_ms = now + STOP_WAIT_MS;
    step_due_ms = 0;
}

/* One pass of the step machine. */
void tick(uint64_t now)
{
    switch (state.load())
    {
        case State::IDLE:
        case State::RECEIVING:   // the web server moves RECEIVING back to READY
            return;

        case State::SUSPENDING_AUDIO:
            if (card_op.load() != CardOp::DONE && now < step_due_ms) return;
            if (card_op.load() != CardOp::DONE)
            {
                ESP_LOGW(TAG, "Main loop did not stop the audio player in %u ms; taking the card anyway",
                         static_cast<unsigned>(SUSPEND_TIMEOUT_MS));
                dfplayer_set_card_available(false);
            }
            card_op.store(CardOp::NONE);
            ESP_LOGI(TAG, "Memory before the card hand-over: internal free %u (largest DMA %u), PSRAM free %u",
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
            set_state(scan_only ? State::SCANNING : State::TAKING_CARD);
            sd_share_handover_begin(SdOwner::ESP32, now_ms());
            return;

        case State::TAKING_CARD:
        case State::SCANNING:
        {
            const SdHandover r = sd_share_handover_poll(now);
            if (r == SdHandover::BUSY) return;
            if (r == SdHandover::FAILED)
            {
                // An upload start that arrived during a scan reports its own result.
                const bool quiet = scan_only && start_after_scan;
                begin_return(now, quiet ? "" : "AUDIO_UPLOAD_ERROR:SD_MOUNT", "SD card not found");
                return;
            }
            refresh_cache();
            if (scan_only)
            {
                char line[96];
                std::snprintf(line, sizeof(line), "TRACKS_READY count=%u",
                              static_cast<unsigned>(std::count(track_cache, track_cache + std::strlen(track_cache), ',') +
                                                    (track_cache[0] ? 1 : 0)));
                begin_return(now, line, "Track list ready");
                return;
            }
            // Mounted: the access point starts one step later, not in the same breath.
            set_state(State::STARTING_AP);
            action_log_show_ota("Starting Wi-Fi", true);
            step_due_ms = now_ms() + STEP_GAP_MS;   // from the end of the mount and the track scan
            return;
        }

        case State::STARTING_AP:
        {
            if (now < step_due_ms) return;
            new_ap_credentials();
            if (!start_ap())
            {
                stop_ap();
                begin_return(now, "AUDIO_UPLOAD_ERROR:WIFI_AP", "Wi-Fi start failed");
                return;
            }
            if (!start_server())
            {
                stop_ap();
                begin_return(now, "AUDIO_UPLOAD_ERROR:SERVER", "Upload server failed");
                return;
            }
            last_activity_ms.store(now);
            char line[160];
            std::snprintf(line, sizeof(line), "AUDIO_UPLOAD_READY mode=ap ssid=%s pass=%s ip=192.168.4.1 port=80 token=%s",
                          ap_ssid, ap_password, token);
            set_state(State::READY);
            set_status(line);
            action_log_show_ota("Ready: send audio from the app", true);
            if (stop_requested) begin_stop(now, "app request during start");
            return;
        }

        case State::READY:
            if (!receiving.load() && now - last_activity_ms.load() >= IDLE_TIMEOUT_MS)
                begin_stop(now, "2 min without an upload");
            return;

        case State::STOPPING:
            if (step_due_ms == 0)
            {
                // Let a running upload finish (its handler ends within the receive timeout).
                if (receiving.load() && now < stop_deadline_ms) return;
                if (server) httpd_stop(server);
                server = nullptr;
                token[0] = '\0';
                stop_ap();   // Wi-Fi is only up while needed
                release_upload_buffers();
                ap_password[0] = '\0';
                ESP_LOGI(TAG, "Access point off and upload buffers freed: internal free %u, PSRAM free %u",
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
                if (sd_share_owner() == SdOwner::ESP32) refresh_cache();
                step_due_ms = now_ms() + STEP_GAP_MS;
                return;
            }
            if (now < step_due_ms) return;
            begin_return(now, "AUDIO_UPLOAD_STOPPED", "Audio upload finished");
            return;

        case State::RETURNING_CARD:
        {
            if (sd_share_handover_poll(now) == SdHandover::BUSY) return;
            audio_manager_resume_after_sd();   // DFPlayer reconnect (waits for its power-on frame, up to 5 s)
            const bool was_scan = scan_only;
            scan_only = false;
            if (was_scan)
            {
                set_state(State::IDLE);
                transfer_release(TransferOwner::AUDIO);
            }
            else
            {
                end_session();
            }
            if (end_status[0]) set_status(end_status);
            action_log_show_ota_result(end_display, 2500);
            if (start_after_scan)
            {
                start_after_scan = false;
                begin_start(now_ms());
            }
            return;
        }
    }
}

/* Deletes /mp3/NNNN.mp3; runs on core 1 (worker or web server). 0 ok, 1 not found, 3 not possible now. */
int delete_on_core1(int n)
{
    if (!active.load() || sd_share_owner() != SdOwner::ESP32 || receiving.load()) return 3;
    char path[40];
    std::snprintf(path, sizeof(path), "%s/mp3/%04d.mp3", SD_SHARE_MOUNT, n);
    int rc = 0;
    {
        SdLock lock(5000);
        if (!lock) return 3;
        rc = unlink(path) == 0 ? 0 : 1;
    }
    if (rc == 0)
    {
        refresh_cache();
        ESP_LOGI(TAG, "Deleted %s", path);
    }
    last_activity_ms.store(now_ms());
    return rc;
}

void worker_task(void*)
{
    while (true)
    {
        const State st = state.load();
        const bool stepping = st != State::IDLE && st != State::READY && st != State::RECEIVING;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(stepping ? 20 : 500));
        const uint64_t now = now_ms();

        const Request r = request.exchange(Request::NONE);
        if (r == Request::START)
        {
            if (state.load() == State::IDLE) begin_start(now);
            else if (scan_only) start_after_scan = true;   // after the running scan
        }
        else if (r == Request::STOP && active.load())
        {
            const State s = state.load();
            if (s == State::READY || s == State::RECEIVING) begin_stop(now, "app request");
            else if (s != State::STOPPING && s != State::RETURNING_CARD) stop_requested = true;
        }
        else if (r == Request::LIST && state.load() == State::IDLE)
        {
            begin_scan(now);
        }
        if (const int d = delete_request.exchange(0)) delete_result.store(delete_on_core1(d));

        tick(now);
    }
}

bool post(Request r)
{
    if (!worker && xTaskCreatePinnedToCore(worker_task, "audio_upload", 6144, nullptr, 4, &worker, 1) != pdPASS)
    {
        worker = nullptr;
        return false;
    }
    request.store(r);
    xTaskNotifyGive(worker);
    return true;
}
} // namespace

bool audio_upload_request_start(AudioUploadMode mode)
{
    if (active.load()) return true;
    // A track scan still waiting (or running) must not make the upload start fail: the app often asks for
    // the list and starts the upload half a second apart. START replaces a waiting LIST and runs after a running one.
    const Request pending = request.load();
    if (pending != Request::NONE && pending != Request::LIST) return false;
    wanted_mode.store(static_cast<uint8_t>(mode));
    return post(Request::START);
}

int audio_upload_delete_track(int n)
{
    if (n < USER_TRACK_MIN || n > 9999) return 2;
    if (!active.load() || sd_share_owner() != SdOwner::ESP32 || receiving.load()) return 3;
    if (xPortGetCoreID() == 1) return delete_on_core1(n);   // the upload web server
    // From BLE (core 0): the card is only touched on core 1, so the worker deletes and reports back.
    if (!worker) return 3;
    delete_result.store(-1);
    delete_request.store(n);
    xTaskNotifyGive(worker);
    for (int i = 0; i < 60; ++i)
    {
        const int rc = delete_result.load();
        if (rc >= 0) return rc;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return 3;
}

bool audio_upload_request_stop()
{
    if (!active.load()) return false;
    return post(Request::STOP);
}

bool audio_upload_is_active()
{
    return active.load();
}

bool audio_upload_is_busy()
{
    return state.load() != State::IDLE;
}

/* Main loop side (core 0): only stops the audio player before the card leaves it (about 0.1 s). */
void audio_upload_service()
{
    if (card_op.load() == CardOp::SUSPEND_AUDIO)
    {
        audio_manager_suspend_for_sd();
        card_op.store(CardOp::DONE);
    }
}

void audio_upload_get_status(char* out, size_t out_size)
{
    taskENTER_CRITICAL(&status_lock);
    std::snprintf(out, out_size, "%s", status_text);
    taskEXIT_CRITICAL(&status_lock);
}

void audio_upload_track_summary(char* out, size_t out_size)
{
    // TRACKS_MAX:<highest user track, 0 = none> count=<user tracks> next=<max + 1, 1000 if none, 0 if 9999 is used>.
    // A fixed-size reply however many files the card holds (the full list no longer fits one BLE read).
    if (!lock_cache(500))
    {
        std::snprintf(out, out_size, "AUDIO_TRACKS_SCANNING");
        return;
    }
    if (track_cache_valid)
    {
        int max_track = 0;
        unsigned count = 0;
        for (const char* p = track_cache; *p;)
        {
            const int n = std::atoi(p);
            if (n >= 1000 && n <= 9999)
            {
                ++count;
                if (n > max_track) max_track = n;
            }
            const char* c = std::strchr(p, ',');
            if (!c) break;
            p = c + 1;
        }
        unlock_cache();
        const int next = max_track == 0 ? 1000 : (max_track >= 9999 ? 0 : max_track + 1);
        std::snprintf(out, out_size, "TRACKS_MAX:%d count=%u next=%d", max_track, count, next);
        return;
    }
    unlock_cache();
    if (request.load() == Request::NONE) post(Request::LIST);
    std::snprintf(out, out_size, "AUDIO_TRACKS_SCANNING");
}

void audio_upload_list_tracks(char* out, size_t out_size, int first)
{
    // The cache is refreshed on core 1 (after each upload, delete and scan); BLE only reads it.
    if (!lock_cache(500))
    {
        std::snprintf(out, out_size, "AUDIO_TRACKS_SCANNING");
        return;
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
                    unlock_cache();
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
        unlock_cache();
        return;
    }
    unlock_cache();
    // Not known yet: scan in the background; the app reads AUDIO:UPLOAD_STATUS, then asks again.
    if (request.load() == Request::NONE) post(Request::LIST);
    std::snprintf(out, out_size, "AUDIO_TRACKS_SCANNING");
}
