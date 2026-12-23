#include "scale.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

#include "hx711.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "frost_errors.hpp"
#include "nvs.h"

namespace
{
const char* TAG = "SCALE";
ScaleCalibration calibration = {};
bool initialized = false;

/* Guards `calibration`: written by the main loop, read by BLE and serial tasks. */
portMUX_TYPE cal_mux = portMUX_INITIALIZER_UNLOCKED;

/*
 * HX711 is bit-banged; the main loop and the serial console (EOL station)
 * may both read it, so one read at a time.
 */
SemaphoreHandle_t read_mutex = nullptr;

/*
 * Factory scale factor (grams per raw unit), measured at the EOL station
 * with a known weight. Stored apart from the user's bottle calibration so
 * a new bottle calibration never loses it.
 */
constexpr const char* FACTORY_NVS_NAMESPACE = "frost_factory";
constexpr const char* FACTORY_NVS_KEY_GPU = "scale_gpu";
float factory_gpu = 0.0f;   // 0 = not calibrated, use the default

/* Health history: the last raw readings, from any caller. */
constexpr int HISTORY = 16;
constexpr int HISTORY_MIN = 8;          // readings needed before "stuck" is judged
constexpr uint32_t NO_DATA_MS = 1000;   // no new conversion this long = fault
portMUX_TYPE hist_mux = portMUX_INITIALIZER_UNLOCKED;
int32_t history[HISTORY] = {};
int history_count = 0;
int history_head = 0;
uint64_t last_ok_ms = 0;
bool last_health_ok = true;

uint64_t now_ms()
{
    return static_cast<uint64_t>(esp_timer_get_time() / 1000);
}

void record(int32_t raw)
{
    portENTER_CRITICAL(&hist_mux);
    history[history_head] = raw;
    history_head = (history_head + 1) % HISTORY;
    if (history_count < HISTORY) ++history_count;
    last_ok_ms = now_ms();
    portEXIT_CRITICAL(&hist_mux);
}

void load_factory_gpu()
{
    nvs_handle_t handle = 0;
    if (nvs_open(FACTORY_NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK)
    {
        return;
    }
    float value = 0.0f;
    std::size_t size = sizeof(value);
    const esp_err_t err = nvs_get_blob(handle, FACTORY_NVS_KEY_GPU, &value, &size);
    nvs_close(handle);
    if (err == ESP_OK && size == sizeof(value) && value > 0.0f)
    {
        factory_gpu = value;
    }
}

/* Bottle weights are raw-count differences times the factor: keep the counts when the factor changes. */
void rescale_bottle(ScaleCalibration& c, float new_gpu)
{
    const float old_gpu = c.grams_per_raw_unit;
    if (old_gpu > 0.0f && new_gpu > 0.0f && std::fabs(new_gpu - old_gpu) > old_gpu * 1e-5f)
    {
        const float k = new_gpu / old_gpu;
        c.empty_bottle_g *= k;
        c.full_bottle_g *= k;
        c.capacity_ml *= k;
        if (c.valid)
        {
            ESP_LOGI(TAG, "Bottle weights rescaled x%.4f for the factor %.6f -> %.6f", k, old_gpu, new_gpu);
        }
    }
    c.grams_per_raw_unit = new_gpu;
}

bool locked_read(int32_t& raw_value, uint32_t timeout_us)
{
    if (!initialized)
    {
        return false;
    }
    if (read_mutex != nullptr && xSemaphoreTake(read_mutex, pdMS_TO_TICKS(200)) != pdTRUE)
    {
        return false;
    }
    const bool ok = hx711_read_raw_wait(raw_value, timeout_us);
    if (read_mutex != nullptr)
    {
        xSemaphoreGive(read_mutex);
    }
    if (ok)
    {
        record(raw_value);
    }
    return ok;
}
}

esp_err_t scale_init()
{
    Hx711Config config;
    config.dout_gpio = GPIO_NUM_5;
    config.sck_gpio = GPIO_NUM_6;
    config.ready_timeout_us = 0;   // scale_read_raw() never blocks; see scale_read_raw_wait()

    const esp_err_t result = hx711_init(config);

    if (result != ESP_OK)
    {
        return result;
    }

    if (read_mutex == nullptr)
    {
        read_mutex = xSemaphoreCreateMutex();
    }

    load_factory_gpu();
    initialized = true;

    if (factory_gpu > 0.0f)
    {
        calibration.grams_per_raw_unit = factory_gpu;
        ESP_LOGI(TAG, "Scale initialized, factory grams/raw-unit=%.6f", factory_gpu);
    }
    else
    {
        ESP_LOGI(
            TAG,
            "Scale initialized, default grams/raw-unit=%.6f (no factory calibration)",
            DEFAULT_SCALE_CALIB_G_PER_UNIT
        );
    }

    return ESP_OK;
}

float scale_factory_g_per_unit()
{
    return factory_gpu;
}

bool scale_save_factory_g_per_unit(float grams_per_raw_unit)
{
    if (!(grams_per_raw_unit > 0.0f))
    {
        return false;
    }
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(FACTORY_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK)
    {
        return false;
    }
    err = nvs_set_blob(handle, FACTORY_NVS_KEY_GPU, &grams_per_raw_unit, sizeof(grams_per_raw_unit));
    if (err == ESP_OK)
    {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK)
    {
        return false;
    }
    factory_gpu = grams_per_raw_unit;
    portENTER_CRITICAL(&cal_mux);
    rescale_bottle(calibration, factory_gpu);
    portEXIT_CRITICAL(&cal_mux);
    ESP_LOGI(TAG, "Factory grams/raw-unit saved: %.6f", factory_gpu);
    return true;
}

bool scale_is_initialized()
{
    return initialized;
}

void scale_set_calibration(const ScaleCalibration& value)
{
    ScaleCalibration next = value;

    if (factory_gpu > 0.0f)
    {
        /* The factory (EOL) factor always wins over the built-in default. */
        rescale_bottle(next, factory_gpu);
    }
    else if (next.grams_per_raw_unit == 0.0f)
    {
        next.grams_per_raw_unit = DEFAULT_SCALE_CALIB_G_PER_UNIT;
    }

    portENTER_CRITICAL(&cal_mux);
    calibration = next;
    portEXIT_CRITICAL(&cal_mux);
}

ScaleCalibration scale_get_calibration()
{
    portENTER_CRITICAL(&cal_mux);
    const ScaleCalibration copy = calibration;
    portEXIT_CRITICAL(&cal_mux);
    return copy;
}

float scale_grams_per_raw_unit()
{
    return factory_gpu > 0.0f ? factory_gpu : DEFAULT_SCALE_CALIB_G_PER_UNIT;
}

void scale_adjust_offset(int32_t delta_raw)
{
    portENTER_CRITICAL(&cal_mux);
    calibration.offset_raw += delta_raw;
    portEXIT_CRITICAL(&cal_mux);
}

bool scale_read_raw(int32_t& raw_value)
{
    return locked_read(raw_value, 0);
}

bool scale_read_raw_wait(int32_t& raw_value, uint32_t timeout_ms)
{
    return locked_read(raw_value, timeout_ms * 1000);
}

float scale_raw_to_grams(int32_t raw_value)
{
    portENTER_CRITICAL(&cal_mux);
    const int32_t offset = calibration.offset_raw;
    const float gpu = calibration.grams_per_raw_unit;
    portEXIT_CRITICAL(&cal_mux);
    return static_cast<float>(raw_value - offset) * gpu;
}

bool scale_read_weight_g(float& weight_g)
{
    int32_t raw = 0;

    if (!scale_read_raw(raw))
    {
        return false;
    }

    weight_g = scale_raw_to_grams(raw);
    return true;
}

bool scale_last_weight_g(float& weight_g)
{
    portENTER_CRITICAL(&hist_mux);
    const bool fresh = history_count > 0 && now_ms() - last_ok_ms <= NO_DATA_MS;
    const int32_t raw = history[(history_head - 1 + HISTORY) % HISTORY];
    portEXIT_CRITICAL(&hist_mux);
    if (!fresh) return false;
    weight_g = scale_raw_to_grams(raw);
    return true;
}

ScaleHealth scale_health()
{
    ScaleHealth h;
    if (!initialized)
    {
        return h;
    }
    int32_t copy[HISTORY];
    portENTER_CRITICAL(&hist_mux);
    h.samples = history_count;
    for (int i = 0; i < history_count; ++i) copy[i] = history[(history_head - 1 - i + HISTORY) % HISTORY];
    const uint64_t ok_ms = last_ok_ms;
    portEXIT_CRITICAL(&hist_mux);

    h.no_data = h.samples == 0 || now_ms() - ok_ms > NO_DATA_MS;
    if (h.samples > 0)
    {
        h.min_raw = *std::min_element(copy, copy + h.samples);
        h.max_raw = *std::max_element(copy, copy + h.samples);
        const bool all_rail = h.min_raw >= HX711_RAIL_RAW || h.max_raw <= -HX711_RAIL_RAW;
        h.stuck = (h.samples >= HISTORY_MIN && h.min_raw == h.max_raw) || all_rail;
        if (!h.stuck)
        {
            const int recent = std::min(h.samples, HISTORY_MIN);
            for (int i = 0; i < recent; ++i)
            {
                if (copy[i] >= HX711_RAIL_RAW || copy[i] <= -HX711_RAIL_RAW) h.overload = true;
            }
        }
    }
    h.ok = !h.no_data && !h.stuck;
    return h;
}

bool scale_is_healthy()
{
    if (!initialized)
    {
        return false;
    }

    /* One fresh conversion (10 SPS = 100 ms apart); a burst until there is enough history to judge. */
    int32_t raw = 0;
    scale_read_raw_wait(raw, 150);
    for (int i = 0; i < HISTORY_MIN && scale_health().samples < HISTORY_MIN; ++i)
    {
        if (!scale_read_raw_wait(raw, 150)) break;
    }

    const ScaleHealth h = scale_health();
    errors_set(err::SCALE_OVERLOAD, h.ok && h.overload, "reading at the HX711 limit");
    if (h.ok != last_health_ok)
    {
        last_health_ok = h.ok;
        if (h.ok)
            ESP_LOGI(TAG, "Scale healthy again (raw %ld..%ld)", static_cast<long>(h.min_raw), static_cast<long>(h.max_raw));
        else
            ESP_LOGW(TAG, "Scale fault: %s (raw %ld..%ld over %d samples)",
                     h.no_data ? "no data from HX711" : "value stuck", static_cast<long>(h.min_raw),
                     static_cast<long>(h.max_raw), h.samples);
    }
    return h.ok;
}
