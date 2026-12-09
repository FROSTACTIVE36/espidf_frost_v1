#include "factory_eol.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_psram.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include "audio_manager.hpp"
#include "bluetooth.hpp"
#include "demo_mode.hpp"
#include "frost_tune.hpp"
#include "rtc_ds3231.hpp"
#include "scale.hpp"

namespace
{
const char* TAG = "FROST_EOL";

constexpr const char* NVS_NAMESPACE = "frost_factory";
constexpr const char* NVS_KEY_RESULT = "eol";
constexpr std::size_t RESULT_MAX = 120;

constexpr gpio_num_t IR_PIN = GPIO_NUM_7;   // shared IR dock sensor (see main.cpp)

constexpr int SAMPLE_COUNT = 16;
constexpr uint32_t SAMPLE_TIMEOUT_MS = 6000;

/* Raw HX711 value with nothing on the dock, from FROST EOL SCALE TARE. */
bool tare_valid = false;
int32_t tare_raw = 0;

/* Accept grams/raw-unit within this factor of the design default. */
constexpr float GPU_MIN_FACTOR = 0.25f;
constexpr float GPU_MAX_FACTOR = 4.0f;

struct RawStats
{
    int count = 0;
    double mean = 0.0;
    int32_t min = 0;
    int32_t max = 0;
};

bool collect_raw(RawStats& out)
{
    out = {};
    const TickType_t start = xTaskGetTickCount();
    int64_t sum = 0;
    while (out.count < SAMPLE_COUNT &&
           (xTaskGetTickCount() - start) < pdMS_TO_TICKS(SAMPLE_TIMEOUT_MS))
    {
        int32_t raw = 0;
        if (scale_read_raw_wait(raw, 150))
        {
            if (out.count == 0)
            {
                out.min = raw;
                out.max = raw;
            }
            out.min = std::min(out.min, raw);
            out.max = std::max(out.max, raw);
            sum += raw;
            ++out.count;
        }
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    if (out.count < SAMPLE_COUNT / 2)
    {
        return false;
    }
    out.mean = static_cast<double>(sum) / out.count;
    return true;
}

void mac_text(esp_mac_type_t type, char* text, std::size_t size)
{
    uint8_t mac[6] = {};
    if (esp_read_mac(mac, type) != ESP_OK)
    {
        std::snprintf(text, size, "?");
        return;
    }
    std::snprintf(text, size, "%02X:%02X:%02X:%02X:%02X:%02X",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

bool load_result(char* text, std::size_t size)
{
    text[0] = '\0';
    nvs_handle_t handle = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK)
    {
        return false;
    }
    std::size_t len = size;
    const esp_err_t err = nvs_get_str(handle, NVS_KEY_RESULT, text, &len);
    nvs_close(handle);
    if (err != ESP_OK)
    {
        text[0] = '\0';
        return false;
    }
    return true;
}

bool save_result(const char* text)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK)
    {
        return false;
    }
    err = nvs_set_str(handle, NVS_KEY_RESULT, text);
    if (err == ESP_OK)
    {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err == ESP_OK;
}

void cmd_info()
{
    char bt[18] = {};
    char wifi[18] = {};
    mac_text(ESP_MAC_BT, bt, sizeof(bt));
    mac_text(ESP_MAC_WIFI_STA, wifi, sizeof(wifi));

    const esp_app_desc_t* app = esp_app_get_description();
    char elf[10] = {};
    esp_app_get_elf_sha256(elf, sizeof(elf));

    esp_chip_info_t chip = {};
    esp_chip_info(&chip);
    uint32_t flash_bytes = 0;
    esp_flash_get_size(nullptr, &flash_bytes);
    const std::size_t psram_bytes = esp_psram_is_initialized() ? esp_psram_get_size() : 0;

    char result[RESULT_MAX] = {};
    load_result(result, sizeof(result));

    const char* name = bluetooth_get_device_name();
    /* One line per group keeps each log line short enough for any terminal. */
    ESP_LOGI(TAG, "FROST_EOL: INFO bt_mac=%s wifi_mac=%s name=%s", bt, wifi, name ? name : "?");
    ESP_LOGI(TAG, "FROST_EOL: INFO fw=%s elf=%s idf=%s chip_rev=%u cores=%u flash_mb=%u psram_mb=%u",
             app->version, elf, app->idf_ver,
             static_cast<unsigned>(chip.revision), static_cast<unsigned>(chip.cores),
             static_cast<unsigned>(flash_bytes / (1024U * 1024U)),
             static_cast<unsigned>(psram_bytes / (1024U * 1024U)));
    ESP_LOGI(TAG, "FROST_EOL: INFO scale_gpu=%.6f factory_cal=%d eol=%s",
             static_cast<double>(scale_get_calibration().grams_per_raw_unit),
             scale_factory_g_per_unit() > 0.0f ? 1 : 0,
             result[0] ? result : "none");
}

void cmd_health()
{
    const bool scale_ok = scale_is_healthy();
    const ScaleHealth sh = scale_health();
    const bool rtc_ok = rtc_ds3231_is_healthy();
    const bool ble_ok = bluetooth_is_initialized() && !bluetooth_controller_init_failed();
    ESP_LOGI(TAG, "FROST_EOL: HEALTH scale=%d rtc=%d ble=%d scale_stuck=%d scale_nodata=%d scale_overload=%d",
             scale_ok ? 1 : 0, rtc_ok ? 1 : 0, ble_ok ? 1 : 0, sh.stuck ? 1 : 0, sh.no_data ? 1 : 0,
             sh.overload ? 1 : 0);
}

void cmd_display(const char* arg)
{
    if (std::strcmp(arg, "OFF") == 0)
    {
        demo_mode_request(DemoRequest::STOP);
        ESP_LOGI(TAG, "FROST_EOL: DISPLAY OFF");
        return;
    }
    char* end = nullptr;
    const long n = std::strtol(arg, &end, 10);
    if (end == arg || *end != '\0' || n < 0 || n > 5)
    {
        ESP_LOGW(TAG, "FROST_EOL: ERR DISPLAY (use 0..5 or OFF)");
        return;
    }
    demo_mode_request_pattern(static_cast<int>(n));
    ESP_LOGI(TAG, "FROST_EOL: DISPLAY %ld queued", n);
}

void cmd_ir()
{
    const int level = gpio_get_level(IR_PIN);
    /* Active low: 0 = something in front of the sensor / bottle docked. */
    ESP_LOGI(TAG, "FROST_EOL: IR level=%d blocked=%d", level, level == 0 ? 1 : 0);
}

void cmd_rtc()
{
    char text[40] = {};
    const bool have_time = rtc_ds3231_get_time_string(text, sizeof(text));
    const bool ok = rtc_ds3231_is_healthy();
    const time_t now = time(nullptr);
    struct tm local = {};
    localtime_r(&now, &local);
    ESP_LOGI(TAG, "FROST_EOL: RTC ok=%d rtc=%s sys=%04d-%02d-%02d %02d:%02d:%02d", ok ? 1 : 0,
             have_time ? text : "?", local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
             local.tm_hour, local.tm_min, local.tm_sec);
}

void cmd_scale(const char* arg)
{
    if (!scale_is_initialized())
    {
        ESP_LOGW(TAG, "FROST_EOL: ERR SCALE not initialized");
        return;
    }

    RawStats s;
    if (!collect_raw(s))
    {
        ESP_LOGW(TAG, "FROST_EOL: ERR SCALE no samples (HX711 not ready)");
        return;
    }
    const int32_t spread = s.max - s.min;
    const float gpu = scale_get_calibration().grams_per_raw_unit;

    /*
     * A live load cell always has a few counts of noise. A perfectly flat
     * value (often exactly 0, or the 24-bit rails) means DOUT is stuck:
     * HX711 or load cell not connected.
     */
    const bool stuck = spread == 0 || s.min <= -8388607 || s.max >= 8388607;
    /* CAL and CHECK need a steady load: one bump during CAL would store a wrong factor for life. */
    const float steady_max_g = tune_f(TuneId::SCALE_EOL_NOISE_G);
    const float spread_ref_g = static_cast<float>(spread) * DEFAULT_SCALE_CALIB_G_PER_UNIT;
    if (stuck && std::strcmp(arg, "RAW") != 0)
    {
        ESP_LOGW(TAG, "FROST_EOL: ERR SCALE stuck at raw=%ld (HX711 or load cell not connected?)",
                 static_cast<long>(s.min));
        return;
    }

    if (std::strcmp(arg, "RAW") == 0)
    {
        ESP_LOGI(TAG, "FROST_EOL: SCALE RAW mean=%.1f spread=%ld n=%d spread_g=%.2f stuck=%d", s.mean,
                 static_cast<long>(spread), s.count, static_cast<double>(spread * gpu), stuck ? 1 : 0);
        return;
    }

    if (std::strcmp(arg, "TARE") == 0)
    {
        tare_raw = static_cast<int32_t>(std::lround(s.mean));
        tare_valid = true;
        ESP_LOGI(TAG, "FROST_EOL: SCALE TARE OK raw=%ld spread=%ld spread_g=%.2f",
                 static_cast<long>(tare_raw), static_cast<long>(spread),
                 static_cast<double>(spread * gpu));
        return;
    }

    if (std::strcmp(arg, "READ") == 0)
    {
        const int32_t offset = tare_valid ? tare_raw : scale_get_calibration().offset_raw;
        const double grams = (s.mean - offset) * gpu;
        ESP_LOGI(TAG, "FROST_EOL: SCALE READ grams=%.1f raw=%.1f tare=%ld gpu=%.6f spread_g=%.2f",
                 grams, s.mean, static_cast<long>(offset), static_cast<double>(gpu),
                 static_cast<double>(spread * gpu));
        return;
    }

    if (std::strncmp(arg, "CAL ", 4) == 0)
    {
        const float known_g = std::strtof(arg + 4, nullptr);
        if (!(known_g >= 10.0f && known_g <= 5000.0f))
        {
            ESP_LOGW(TAG, "FROST_EOL: ERR CAL weight (10..5000 g)");
            return;
        }
        if (!tare_valid)
        {
            ESP_LOGW(TAG, "FROST_EOL: ERR CAL tare first (FROST EOL SCALE TARE)");
            return;
        }
        if (spread_ref_g > steady_max_g)
        {
            ESP_LOGW(TAG, "FROST_EOL: ERR CAL not steady spread_g=%.2f (max %.1f g), keep the weight still",
                     static_cast<double>(spread_ref_g), static_cast<double>(steady_max_g));
            return;
        }
        const double delta = s.mean - tare_raw;
        if (std::fabs(delta) < 100.0)
        {
            ESP_LOGW(TAG, "FROST_EOL: ERR CAL no load change (delta=%.1f)", delta);
            return;
        }
        if (delta < 0.0)
        {
            ESP_LOGW(TAG, "FROST_EOL: ERR CAL load cell reversed (raw fell by %.0f under load): swap the "
                          "load cell signal wires (A+/A-)", -delta);
            return;
        }
        const float new_gpu = static_cast<float>(known_g / delta);
        const float ref = DEFAULT_SCALE_CALIB_G_PER_UNIT;
        if (!(new_gpu > ref * GPU_MIN_FACTOR && new_gpu < ref * GPU_MAX_FACTOR))
        {
            ESP_LOGW(TAG, "FROST_EOL: ERR CAL factor out of range gpu=%.6f (design %.6f)",
                     static_cast<double>(new_gpu), static_cast<double>(ref));
            return;
        }
        if (!scale_save_factory_g_per_unit(new_gpu))
        {
            ESP_LOGW(TAG, "FROST_EOL: ERR CAL save failed");
            return;
        }
        ESP_LOGI(TAG, "FROST_EOL: SCALE CAL OK gpu=%.6f known_g=%.1f raw=%.1f tare=%ld spread_g=%.2f",
                 static_cast<double>(new_gpu), static_cast<double>(known_g), s.mean,
                 static_cast<long>(tare_raw), static_cast<double>(spread * new_gpu));
        return;
    }

    /* Second-weight check after CAL: linearity with another known weight (the station judges the %). */
    if (std::strncmp(arg, "CHECK ", 6) == 0)
    {
        const float known_g = std::strtof(arg + 6, nullptr);
        if (!(known_g >= 10.0f && known_g <= 5000.0f))
        {
            ESP_LOGW(TAG, "FROST_EOL: ERR CHECK weight (10..5000 g)");
            return;
        }
        if (!tare_valid)
        {
            ESP_LOGW(TAG, "FROST_EOL: ERR CHECK tare first (FROST EOL SCALE TARE)");
            return;
        }
        if (spread_ref_g > steady_max_g)
        {
            ESP_LOGW(TAG, "FROST_EOL: ERR CHECK not steady spread_g=%.2f (max %.1f g), keep the weight still",
                     static_cast<double>(spread_ref_g), static_cast<double>(steady_max_g));
            return;
        }
        const double grams = (s.mean - tare_raw) * gpu;
        const double err_pct = std::fabs(grams - known_g) / known_g * 100.0;
        ESP_LOGI(TAG, "FROST_EOL: SCALE CHECK grams=%.1f known_g=%.1f err_pct=%.2f gpu=%.6f spread_g=%.2f",
                 grams, static_cast<double>(known_g), err_pct, static_cast<double>(gpu),
                 static_cast<double>(spread * gpu));
        return;
    }

    ESP_LOGW(TAG, "FROST_EOL: ERR SCALE (RAW | TARE | CAL <g> | CHECK <g> | READ)");
}

void cmd_result(const char* arg)
{
    if (std::strcmp(arg, "CLEAR") == 0)
    {
        nvs_handle_t handle = 0;
        if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK)
        {
            nvs_erase_key(handle, NVS_KEY_RESULT);
            nvs_commit(handle);
            nvs_close(handle);
        }
        ESP_LOGI(TAG, "FROST_EOL: RESULT OK cleared");
        return;
    }
    if (std::strncmp(arg, "PASS", 4) != 0 && std::strncmp(arg, "FAIL", 4) != 0)
    {
        ESP_LOGW(TAG, "FROST_EOL: ERR RESULT (PASS|FAIL <note>)");
        return;
    }
    char text[RESULT_MAX] = {};
    std::snprintf(text, sizeof(text), "%s", arg);
    /* Keep it on one line and free of '=' so INFO stays easy to parse. */
    for (char* p = text; *p; ++p)
    {
        if (*p == '\r' || *p == '\n' || *p == '=')
        {
            *p = ' ';
        }
    }
    if (!save_result(text))
    {
        ESP_LOGW(TAG, "FROST_EOL: ERR RESULT save failed");
        return;
    }
    ESP_LOGI(TAG, "FROST_EOL: RESULT OK %s", text);
}
}  // namespace

bool factory_eol_handle_line(const char* line)
{
    static const char PREFIX[] = "FROST EOL ";
    if (std::strncmp(line, PREFIX, sizeof(PREFIX) - 1) != 0)
    {
        return false;
    }
    const char* cmd = line + sizeof(PREFIX) - 1;

    if (std::strcmp(cmd, "INFO") == 0) cmd_info();
    else if (std::strcmp(cmd, "HEALTH") == 0) cmd_health();
    else if (std::strncmp(cmd, "DISPLAY ", 8) == 0) cmd_display(cmd + 8);
    else if (std::strcmp(cmd, "AUDIO") == 0)
    {
        audio_manager_request_test_tone();
        ESP_LOGI(TAG, "FROST_EOL: AUDIO queued");
    }
    else if (std::strcmp(cmd, "IR") == 0) cmd_ir();
    else if (std::strcmp(cmd, "RTC") == 0) cmd_rtc();
    else if (std::strncmp(cmd, "SCALE ", 6) == 0) cmd_scale(cmd + 6);
    else if (std::strncmp(cmd, "RESULT ", 7) == 0) cmd_result(cmd + 7);
    else ESP_LOGW(TAG, "FROST_EOL: ERR UNKNOWN %s", cmd);
    return true;
}
