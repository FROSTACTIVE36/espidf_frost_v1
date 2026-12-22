#include "frost_errors.hpp"
#include "ota_manager.hpp"
#include "audio_upload.hpp"
#include "transfer_arbiter.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>

#include "action_log.hpp"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_https_ota.h"
#include "esp_heap_caps.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "wifi_manager.hpp"

namespace
{
constexpr char TAG[] = "OTA_MANAGER";
constexpr size_t VERSION_RESPONSE_MAX = 2048;

/*
 * Local push update (FROST Console button): the board joins Wi-Fi, opens a
 * one-shot HTTP endpoint and the PC on the same network POSTs the new
 * application image to it. The one-time token is printed only on the USB
 * serial log, so only the PC wired to the board can use the endpoint.
 */
constexpr uint16_t RECEIVE_PORT = 8032;
constexpr uint32_t RECEIVE_WAIT_MS = 180000;
constexpr size_t RECEIVE_CHUNK = 4096;
char receive_token[33] = {};
SemaphoreHandle_t receive_done = nullptr;
std::atomic_int receive_result{0};   // 0 pending, 1 ok, -1 failed

enum class Request : uint8_t { CHECK, START, CANCEL, RECEIVE };
QueueHandle_t request_queue = nullptr;
TaskHandle_t task_handle = nullptr;
std::atomic_bool busy{false};
std::atomic_bool cancel_requested{false};
char status_text[128] = "OTA:READY";
portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;

/* FR-OTA-03 trial boot of a new image. */
constexpr uint64_t HEALTH_CONFIRM_MS = 60000;
bool pending_verify = false;
uint64_t healthy_since_ms = 0;

/*
 * FR-OTA-03: raise the catalogue code for an OTA failure status.
 * E42 = Wi-Fi join, E43 = update server, E27 = update failed.
 */
void raise_error_for_status(const char* text)
{
    static constexpr char PREFIX[] = "OTA:ERROR:";
    if (text == nullptr || std::strncmp(text, PREFIX, sizeof(PREFIX) - 1) != 0) return;
    const char* why = text + sizeof(PREFIX) - 1;
    auto is = [why](const char* p) { return std::strcmp(why, p) == 0; };
    if (is("WIFI") || is("NO_WIFI_CREDENTIALS") || is("NO_IP")) errors_raise(err::WIFI_JOIN, why);
    else if (is("VERSION_JSON") || is("SERVER")) errors_raise(err::OTA_SERVER, why);
    else if (is("AUDIO_UPLOAD_BUSY") || is("RECEIVE")) return;   // busy; RECEIVE already raised E27
    else errors_raise(err::OTA_FAILED, why);
}

void set_status(const char* text)
{
    taskENTER_CRITICAL(&status_lock);
    std::strncpy(status_text, text != nullptr ? text : "", sizeof(status_text) - 1);
    status_text[sizeof(status_text) - 1] = '\0';
    taskEXIT_CRITICAL(&status_lock);
    ESP_LOGI(TAG, "%s", status_text);
    raise_error_for_status(text);
}

struct HttpBuffer
{
    char data[VERSION_RESPONSE_MAX] = {};
    size_t length = 0;
};

esp_err_t http_event_handler(esp_http_client_event_t* event)
{
    if (event->event_id != HTTP_EVENT_ON_DATA || event->user_data == nullptr || event->data == nullptr)
    {
        return ESP_OK;
    }

    auto* buffer = static_cast<HttpBuffer*>(event->user_data);
    const size_t available = sizeof(buffer->data) - 1 - buffer->length;
    const size_t copy_length = static_cast<size_t>(event->data_len) < available
        ? static_cast<size_t>(event->data_len)
        : available;

    std::memcpy(buffer->data + buffer->length, event->data, copy_length);
    buffer->length += copy_length;
    buffer->data[buffer->length] = '\0';
    return ESP_OK;
}

bool fetch_version_json(char* version, size_t version_size, char* firmware_url, size_t url_size)
{
    HttpBuffer response;
    esp_http_client_config_t config = {};
    config.url = FROST_VERSION_JSON_URL;
    config.event_handler = http_event_handler;
    config.user_data = &response;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.timeout_ms = 20000;
    config.disable_auto_redirect = false;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr)
    {
        return false;
    }

    const esp_err_t result = esp_http_client_perform(client);
    const int status_code = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (result != ESP_OK || status_code < 200 || status_code >= 300)
    {
        return false;
    }

    cJSON* root = cJSON_Parse(response.data);
    if (root == nullptr)
    {
        return false;
    }

    const cJSON* version_item = cJSON_GetObjectItemCaseSensitive(root, "version");
    const cJSON* url_item = cJSON_GetObjectItemCaseSensitive(root, "firmware_url");

    bool success = cJSON_IsString(version_item) && version_item->valuestring != nullptr;
    if (success)
    {
        std::strncpy(version, version_item->valuestring, version_size - 1);
        version[version_size - 1] = '\0';

        const char* selected_url =
            cJSON_IsString(url_item) && url_item->valuestring != nullptr
                ? url_item->valuestring
                : FROST_FIRMWARE_BIN_URL;
        std::strncpy(firmware_url, selected_url, url_size - 1);
        firmware_url[url_size - 1] = '\0';
    }

    cJSON_Delete(root);
    return success;
}

int compare_versions(const char* left, const char* right)
{
    int l[3] = {};
    int r[3] = {};
    std::sscanf(left != nullptr ? left : "0", "%d.%d.%d", &l[0], &l[1], &l[2]);
    std::sscanf(right != nullptr ? right : "0", "%d.%d.%d", &r[0], &r[1], &r[2]);

    for (int index = 0; index < 3; ++index)
    {
        if (l[index] != r[index])
        {
            return l[index] < r[index] ? -1 : 1;
        }
    }
    return 0;
}

bool prepare_update(char* firmware_url, size_t firmware_url_size, bool& update_available)
{
    action_log_show_ota("WiFi connecting...", true);
    set_status("OTA:WIFI_CONNECTING");

    if (!wifi_manager_connect(45000))
    {
        action_log_show_ota_result("WiFi connection failed", 3500);
        set_status("OTA:ERROR:WIFI");
        return false;
    }

    action_log_show_ota("Checking update...", true);
    set_status("OTA:CHECKING");

    char remote_version[32] = {};
    if (!fetch_version_json(remote_version, sizeof(remote_version), firmware_url, firmware_url_size))
    {
        action_log_show_ota_result("Update check failed", 3500);
        set_status("OTA:ERROR:VERSION_JSON");
        return false;
    }

    update_available = compare_versions(FROST_FIRMWARE_VERSION, remote_version) < 0;

    char response[128] = {};
    std::snprintf(
        response,
        sizeof(response),
        "OTA:current=%s,remote=%s,available=%s",
        FROST_FIRMWARE_VERSION,
        remote_version,
        update_available ? "yes" : "no"
    );
    set_status(response);
    return true;
}

bool perform_update(const char* firmware_url)
{
    action_log_show_ota_progress(0);
    set_status("OTA:DOWNLOADING:0");

    /*
     * Keep the HTTP buffers small because Wi-Fi, BLE, TLS and the display
     * are active at the same time. The OTA receive buffer itself is placed
     * in PSRAM below.
     */
    esp_http_client_config_t http_config = {};
    http_config.url = firmware_url;
    http_config.crt_bundle_attach = esp_crt_bundle_attach;
    http_config.timeout_ms = 30000;
    http_config.keep_alive_enable = false;
    http_config.buffer_size = 2048;
    http_config.buffer_size_tx = 1024;
    http_config.disable_auto_redirect = false;
    http_config.max_redirection_count = 5;

    esp_https_ota_config_t ota_config = {};
    ota_config.http_config = &http_config;

    /*
     * ESP-IDF 6.x supports selecting the allocation capabilities used by
     * the OTA buffer. Use the already initialized external PSRAM.
     */
    ota_config.buffer_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;

#if CONFIG_ESP_HTTPS_OTA_ENABLE_PARTIAL_DOWNLOAD
    /*
     * Partial download reduces TLS receive-buffer pressure by downloading
     * the image through smaller HTTP range requests.
     */
    ota_config.partial_http_download = true;
    ota_config.max_http_request_size = 4096;
#endif

    const size_t internal_free =
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t internal_largest =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t psram_free =
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const size_t psram_largest =
        heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    ESP_LOGI(
        TAG,
        "OTA heap before begin: internal=%u largest_internal=%u "
        "psram=%u largest_psram=%u",
        static_cast<unsigned>(internal_free),
        static_cast<unsigned>(internal_largest),
        static_cast<unsigned>(psram_free),
        static_cast<unsigned>(psram_largest)
    );

#if CONFIG_ESP_HTTPS_OTA_ENABLE_PARTIAL_DOWNLOAD
    ESP_LOGI(TAG, "Partial HTTP OTA enabled; request size=4096");
#else
    ESP_LOGW(
        TAG,
        "Partial HTTP OTA is disabled. Enable "
        "CONFIG_ESP_HTTPS_OTA_ENABLE_PARTIAL_DOWNLOAD to reduce TLS memory use."
    );
#endif

    esp_https_ota_handle_t handle = nullptr;
    esp_err_t result = esp_https_ota_begin(&ota_config, &handle);
    if (result != ESP_OK)
    {
        ESP_LOGE(
            TAG,
            "esp_https_ota_begin failed: %s (0x%x)",
            esp_err_to_name(result),
            static_cast<unsigned>(result)
        );
        set_status("OTA:ERROR:BEGIN");
        return false;
    }

    const int image_size = esp_https_ota_get_image_size(handle);
    ESP_LOGI(TAG, "Remote OTA image size: %d bytes", image_size);

    int last_percentage = -1;

    while (true)
    {
        if (cancel_requested.load())
        {
            esp_https_ota_abort(handle);
            set_status("OTA:CANCELLED");
            return false;
        }

        result = esp_https_ota_perform(handle);
        const int read_size = esp_https_ota_get_image_len_read(handle);

        if (image_size > 0 && read_size >= 0)
        {
            const int percentage = (read_size * 100) / image_size;
            if (percentage != last_percentage)
            {
                last_percentage = percentage;
                action_log_show_ota_progress(percentage);

                char progress_status[48] = {};
                std::snprintf(
                    progress_status,
                    sizeof(progress_status),
                    "OTA:DOWNLOADING:%d",
                    percentage
                );
                set_status(progress_status);
            }
        }

        if (result != ESP_ERR_HTTPS_OTA_IN_PROGRESS)
        {
            break;
        }
    }

    if (result != ESP_OK)
    {
        ESP_LOGE(
            TAG,
            "esp_https_ota_perform failed: %s (0x%x), bytes_read=%d",
            esp_err_to_name(result),
            static_cast<unsigned>(result),
            esp_https_ota_get_image_len_read(handle)
        );
        esp_https_ota_abort(handle);
        set_status("OTA:ERROR:DOWNLOAD");
        return false;
    }

    action_log_show_ota("Verifying firmware...", true);
    set_status("OTA:VERIFYING");

    result = esp_https_ota_finish(handle);
    if (result != ESP_OK)
    {
        ESP_LOGE(
            TAG,
            "esp_https_ota_finish failed: %s (0x%x)",
            esp_err_to_name(result),
            static_cast<unsigned>(result)
        );
        set_status("OTA:ERROR:FINISH");
        return false;
    }

    return true;
}

void finish_receive(int result)
{
    receive_result.store(result);
    if (receive_done != nullptr)
    {
        xSemaphoreGive(receive_done);
    }
}

esp_err_t reject_upload(httpd_req_t* req, httpd_err_code_t code, const char* message)
{
    ESP_LOGE(TAG, "Upload rejected: %s", message);
    httpd_resp_send_err(req, code, message);
    return ESP_FAIL;
}

/*
 * The running image's descriptor sits right after the image header and the
 * first segment header. Refuse images built for another project so a wrong
 * .bin cannot be installed by mistake.
 */
bool image_matches_this_project(const uint8_t* data, size_t length)
{
    constexpr size_t offset = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
    if (length < offset + sizeof(esp_app_desc_t))
    {
        return false;
    }
    esp_app_desc_t incoming;
    std::memcpy(&incoming, data + offset, sizeof(incoming));
    const esp_app_desc_t* running = esp_app_get_description();
    if (incoming.magic_word != ESP_APP_DESC_MAGIC_WORD)
    {
        return false;
    }
    ESP_LOGI(TAG, "Incoming image: project=%s version=%s built=%s %s",
             incoming.project_name, incoming.version, incoming.date, incoming.time);
    return std::strncmp(incoming.project_name, running->project_name, sizeof(incoming.project_name)) == 0;
}

esp_err_t ota_upload_handler(httpd_req_t* req)
{
    char query[96] = {};
    char token[40] = {};
    if (
        receive_token[0] == '\0' ||
        httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "token", token, sizeof(token)) != ESP_OK ||
        std::strcmp(token, receive_token) != 0
    )
    {
        return reject_upload(req, HTTPD_403_FORBIDDEN, "Wrong or used token");
    }
    receive_token[0] = '\0';   // one upload per request

    const esp_partition_t* target = esp_ota_get_next_update_partition(nullptr);
    const int total = static_cast<int>(req->content_len);
    if (target == nullptr || total <= 0 || static_cast<size_t>(total) > target->size)
    {
        finish_receive(-1);
        return reject_upload(req, HTTPD_400_BAD_REQUEST, "Image is empty or larger than the OTA slot");
    }

    ESP_LOGI(TAG, "Receiving %d bytes into %s at 0x%lx", total, target->label,
             static_cast<unsigned long>(target->address));

    uint8_t* buffer = static_cast<uint8_t*>(heap_caps_malloc(RECEIVE_CHUNK, MALLOC_CAP_8BIT));
    if (buffer == nullptr)
    {
        finish_receive(-1);
        return reject_upload(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    }

    esp_ota_handle_t ota = 0;
    bool started = false;
    int remaining = total;
    int timeouts = 0;
    int last_percentage = -1;
    const char* failure = nullptr;

    while (remaining > 0)
    {
        if (cancel_requested.load())
        {
            failure = "Cancelled";
            break;
        }

        const int wanted = remaining < static_cast<int>(RECEIVE_CHUNK) ? remaining : static_cast<int>(RECEIVE_CHUNK);
        const int received = httpd_req_recv(req, reinterpret_cast<char*>(buffer), wanted);
        if (received == HTTPD_SOCK_ERR_TIMEOUT)
        {
            if (++timeouts > 6)
            {
                failure = "Upload stalled";
                break;
            }
            continue;
        }
        if (received <= 0)
        {
            failure = "Connection lost";
            break;
        }
        timeouts = 0;

        if (!started)
        {
            if (!image_matches_this_project(buffer, static_cast<size_t>(received)))
            {
                failure = "Not a FROST firmware image for this board";
                break;
            }
            if (esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK)
            {
                failure = "Could not open the OTA slot";
                break;
            }
            started = true;
        }

        if (esp_ota_write(ota, buffer, static_cast<size_t>(received)) != ESP_OK)
        {
            failure = "Flash write failed";
            break;
        }

        remaining -= received;
        const int percentage = static_cast<int>((static_cast<int64_t>(total - remaining) * 100) / total);
        if (percentage != last_percentage)
        {
            last_percentage = percentage;
            action_log_show_ota_progress(percentage);
            char progress_status[48] = {};
            std::snprintf(progress_status, sizeof(progress_status), "OTA:RECEIVING:%d", percentage);
            set_status(progress_status);
        }
    }

    heap_caps_free(buffer);

    if (failure == nullptr)
    {
        action_log_show_ota("Verifying firmware...", true);
        set_status("OTA:VERIFYING");
        const esp_err_t end_result = esp_ota_end(ota);
        started = false;
        if (end_result != ESP_OK)
        {
            ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(end_result));
            failure = "Image failed verification";
        }
        else if (esp_ota_set_boot_partition(target) != ESP_OK)
        {
            failure = "Could not select the new image";
        }
    }

    if (started)
    {
        esp_ota_abort(ota);
    }

    if (failure != nullptr)
    {
        if (std::strcmp(failure, "Cancelled") != 0) errors_raise(err::OTA_FAILED, failure);
        finish_receive(-1);
        return reject_upload(req, HTTPD_500_INTERNAL_SERVER_ERROR, failure);
    }

    httpd_resp_sendstr(req, "OK: firmware installed, restarting");
    finish_receive(1);
    return ESP_OK;
}

bool board_ip(char* output, size_t output_size)
{
    esp_netif_t* station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info = {};
    if (station == nullptr || esp_netif_get_ip_info(station, &info) != ESP_OK || info.ip.addr == 0)
    {
        return false;
    }
    std::snprintf(output, output_size, IPSTR, IP2STR(&info.ip));
    return true;
}

/* Returns true when a new image was installed (the caller restarts). */
bool receive_update()
{
    action_log_show_ota("WiFi connecting...", true);
    set_status("OTA:WIFI_CONNECTING");

    if (!wifi_manager_has_credentials())
    {
        action_log_show_ota_result("No WiFi saved", 3500);
        set_status("OTA:ERROR:NO_WIFI_CREDENTIALS");
        return false;
    }
    if (!wifi_manager_connect(60000))
    {
        char failed[48] = {};
        std::snprintf(failed, sizeof(failed), "WiFi failed after %u tries", wifi_manager_last_attempts());
        action_log_show_ota_result(failed, 5000);
        std::snprintf(failed, sizeof(failed), "OTA:ERROR:WIFI tries=%u", wifi_manager_last_attempts());
        set_status(failed);
        wifi_manager_disconnect();
        return false;
    }

    char ip[20] = {};
    if (!board_ip(ip, sizeof(ip)))
    {
        action_log_show_ota_result("No IP address", 3500);
        set_status("OTA:ERROR:NO_IP");
        wifi_manager_disconnect();
        return false;
    }

    if (receive_done == nullptr)
    {
        receive_done = xSemaphoreCreateBinary();
    }
    xSemaphoreTake(receive_done, 0);
    receive_result.store(0);

    uint8_t random_bytes[16];
    esp_fill_random(random_bytes, sizeof(random_bytes));
    for (size_t index = 0; index < sizeof(random_bytes); ++index)
    {
        std::snprintf(receive_token + index * 2, 3, "%02x", random_bytes[index]);
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = RECEIVE_PORT;
    config.ctrl_port = RECEIVE_PORT + 1;
    config.stack_size = 8192;
    config.core_id = 1;
    config.max_open_sockets = 2;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;
    config.lru_purge_enable = true;

    httpd_handle_t server = nullptr;
    if (httpd_start(&server, &config) != ESP_OK)
    {
        receive_token[0] = '\0';
        action_log_show_ota_result("Update server failed", 3500);
        set_status("OTA:ERROR:SERVER");
        wifi_manager_disconnect();
        return false;
    }

    httpd_uri_t upload = {};
    upload.uri = "/ota";
    upload.method = HTTP_POST;
    upload.handler = ota_upload_handler;
    httpd_register_uri_handler(server, &upload);

    char ready[80] = {};
    std::snprintf(ready, sizeof(ready), "OTA:RECV_READY ip=%s port=%u", ip, RECEIVE_PORT);
    set_status(ready);
    /* The console reads this line from the USB log; the token never goes over BLE. */
    ESP_LOGI(TAG, "OTA:RECV_READY ip=%s port=%u token=%s", ip, RECEIVE_PORT, receive_token);
    action_log_show_ota("Waiting for PC...", true);

    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(RECEIVE_WAIT_MS);
    bool finished = false;
    while (!finished && xTaskGetTickCount() < deadline)
    {
        finished = xSemaphoreTake(receive_done, pdMS_TO_TICKS(500)) == pdTRUE;
        if (!finished && cancel_requested.load() && receive_result.load() == 0 && receive_token[0] != '\0')
        {
            break;   // cancelled before any upload started
        }
    }
    if (!finished && receive_token[0] == '\0')
    {
        /* An upload is in progress: let it finish or fail on its own. */
        finished = xSemaphoreTake(receive_done, pdMS_TO_TICKS(120000)) == pdTRUE;
    }

    receive_token[0] = '\0';
    httpd_stop(server);

    if (finished && receive_result.load() == 1)
    {
        return true;
    }

    if (cancel_requested.load())
    {
        action_log_show_ota_result("Update cancelled", 3000);
        set_status("OTA:CANCELLED");
    }
    else if (!finished)
    {
        action_log_show_ota_result("No upload received", 3500);
        set_status("OTA:ERROR:TIMEOUT");
    }
    else
    {
        action_log_show_ota_result("OTA failed", 3500);
        set_status("OTA:ERROR:RECEIVE");
    }
    wifi_manager_disconnect();
    return false;
}

/* Ends an OTA run: frees the Wi-Fi/display ownership for an audio upload. */
void release_ota()
{
    transfer_release(TransferOwner::OTA);
    busy.store(false);
}

/*
 * OTA has priority over an audio upload: ask a running upload to stop (a file
 * being received may finish first), then wait until it has given the SD card back.
 */
bool claim_transfer_for_ota()
{
    if (transfer_claim(TransferOwner::OTA)) return true;
    ESP_LOGW(TAG, "Audio upload running: stopping it for the OTA");
    set_status("OTA:WAITING_AUDIO_UPLOAD");
    action_log_show_ota("Stopping audio upload", true);
    for (int i = 0; i < 600; ++i)   // up to 60 s: a file in progress plus the SD hand-back
    {
        if (transfer_claim(TransferOwner::OTA)) return true;
        if (audio_upload_is_active()) audio_upload_request_stop();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    set_status("OTA:ERROR:AUDIO_UPLOAD_BUSY");
    action_log_show_ota_result("Audio upload busy", 3000);
    return false;
}

void ota_task(void*)
{
    for (;;)
    {
        Request request;
        if (xQueueReceive(request_queue, &request, portMAX_DELAY) != pdTRUE)
        {
            continue;
        }

        if (request == Request::CANCEL)
        {
            cancel_requested.store(true);
            continue;
        }

        if (busy.exchange(true))
        {
            continue;
        }

        cancel_requested.store(false);

        // OTA (priority 1) and audio upload (priority 2) never run together.
        if (!claim_transfer_for_ota())
        {
            release_ota();
            continue;
        }

        if (request == Request::RECEIVE)
        {
            if (!receive_update())
            {
                release_ota();
                continue;
            }
            set_status("OTA:COMPLETE");
            action_log_show_ota_result("Update complete", 1200);
            vTaskDelay(pdMS_TO_TICKS(1200));
            action_log_show_ota_result("Restarting...", 800);
            vTaskDelay(pdMS_TO_TICKS(800));
            esp_restart();
        }

        char firmware_url[320] = {};
        bool update_available = false;
        const bool prepared = prepare_update(firmware_url, sizeof(firmware_url), update_available);

        if (!prepared)
        {
            release_ota();
            continue;
        }

        if (!update_available)
        {
            action_log_show_ota_result("No update available", 3000);
            release_ota();
            continue;
        }

        if (request == Request::CHECK)
        {
            action_log_show_ota_result("Update available", 3000);
            release_ota();
            continue;
        }

        /*
         * For a START request, transition directly from "Checking update..."
         * to "Downloading 0%" inside perform_update(). This keeps the
         * Action Log continuous and avoids an unnecessary intermediate state.
         */
        if (!perform_update(firmware_url))
        {
            if (cancel_requested.load())
            {
                action_log_show_ota_result("Update cancelled", 3000);
            }
            else
            {
                action_log_show_ota_result("OTA failed", 3500);
            }
            release_ota();
            continue;
        }

        set_status("OTA:COMPLETE");
        action_log_show_ota_result("Update complete", 1200);
        vTaskDelay(pdMS_TO_TICKS(1200));
        action_log_show_ota_result("Restarting...", 800);
        vTaskDelay(pdMS_TO_TICKS(800));
        esp_restart();
    }
}
}

esp_err_t ota_manager_init()
{
    if (request_queue != nullptr)
    {
        return ESP_OK;
    }

    /*
     * FR-OTA-03: a new image boots as PENDING_VERIFY. It is not marked valid
     * here any more: ota_manager_health_tick() confirms it once the main loop
     * has run healthily, otherwise the bootloader rolls back on the next reset.
     */
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    pending_verify = esp_ota_get_state_partition(running, &state) == ESP_OK &&
                     state == ESP_OTA_IMG_PENDING_VERIFY;
    if (pending_verify)
    {
        ESP_LOGW(TAG, "New firmware on trial: confirming after %u s of healthy running",
                 static_cast<unsigned>(HEALTH_CONFIRM_MS / 1000));
    }

    request_queue = xQueueCreate(4, sizeof(Request));
    if (request_queue == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }

    /*
     * Keep OTA work away from the main UI task.
     *
     * app_main and all LovyanGFX rendering run on Core 0. During version
     * checking and esp_https_ota_begin(), TLS/HTTP calls may remain runnable
     * for long periods. A higher-priority OTA task on the same core can then
     * starve the display task and make the Action Log appear frozen.
     *
     * Run OTA on Core 1 at a moderate priority so the display continues
     * refreshing smoothly during:
     *
     * WiFi connecting -> Checking update -> Downloading.
     */
    if (
        xTaskCreatePinnedToCore(
            ota_task,
            "ota_task",
            12288,
            nullptr,
            3,
            &task_handle,
            1
        ) != pdPASS
    )
    {
        vQueueDelete(request_queue);
        request_queue = nullptr;
        return ESP_ERR_NO_MEM;
    }

    set_status("OTA:READY");
    return ESP_OK;
}

bool ota_manager_request_check()
{
    if (request_queue == nullptr || busy.load()) return false;
    const Request request = Request::CHECK;
    return xQueueSend(request_queue, &request, 0) == pdTRUE;
}

bool ota_manager_request_start()
{
    if (request_queue == nullptr || busy.load()) return false;
    const Request request = Request::START;
    return xQueueSend(request_queue, &request, 0) == pdTRUE;
}

bool ota_manager_request_receive()
{
    if (request_queue == nullptr || busy.load()) return false;
    const Request request = Request::RECEIVE;
    return xQueueSend(request_queue, &request, 0) == pdTRUE;
}

bool ota_manager_request_cancel()
{
    if (!busy.load()) return false;
    cancel_requested.store(true);
    return true;
}

bool ota_manager_is_busy()
{
    return busy.load();
}

void ota_manager_get_status(char* output, std::size_t output_size)
{
    if (output == nullptr || output_size == 0) return;
    taskENTER_CRITICAL(&status_lock);
    std::strncpy(output, status_text, output_size - 1);
    output[output_size - 1] = '\0';
    taskEXIT_CRITICAL(&status_lock);
}

void ota_manager_health_tick(uint64_t now_ms, bool healthy)
{
    if (!pending_verify) return;
    if (!healthy)
    {
        healthy_since_ms = 0;
        return;
    }
    if (healthy_since_ms == 0) healthy_since_ms = now_ms == 0 ? 1 : now_ms;
    if (now_ms - healthy_since_ms < HEALTH_CONFIRM_MS) return;

    pending_verify = false;
    const esp_err_t result = esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGI(TAG, "Health check passed: new firmware confirmed (%s)", esp_err_to_name(result));
}

bool ota_manager_on_trial()
{
    return pending_verify;
}
