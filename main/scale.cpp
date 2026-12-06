#include "scale.hpp"

#include <cstddef>

#include "hx711.hpp"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

namespace
{
const char* TAG = "SCALE";
ScaleCalibration calibration = {};
bool initialized = false;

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
}

esp_err_t scale_init()
{
    Hx711Config config;
    config.dout_gpio = GPIO_NUM_5;
    config.sck_gpio = GPIO_NUM_6;
    config.ready_timeout_us = 3000;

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
    calibration.grams_per_raw_unit = factory_gpu;
    ESP_LOGI(TAG, "Factory grams/raw-unit saved: %.6f", factory_gpu);
    return true;
}

bool scale_is_initialized()
{
    return initialized;
}

void scale_set_calibration(const ScaleCalibration& value)
{
    calibration = value;

    if (factory_gpu > 0.0f)
    {
        /* The factory (EOL) factor always wins over the built-in default. */
        calibration.grams_per_raw_unit = factory_gpu;
    }
    else if (calibration.grams_per_raw_unit == 0.0f)
    {
        calibration.grams_per_raw_unit =
            DEFAULT_SCALE_CALIB_G_PER_UNIT;
    }
}

const ScaleCalibration& scale_get_calibration()
{
    return calibration;
}

static bool locked_read(int32_t& raw_value)
{
    if (!initialized)
    {
        return false;
    }
    if (read_mutex != nullptr && xSemaphoreTake(read_mutex, pdMS_TO_TICKS(200)) != pdTRUE)
    {
        return false;
    }
    const bool ok = hx711_read_raw(raw_value);
    if (read_mutex != nullptr)
    {
        xSemaphoreGive(read_mutex);
    }
    return ok;
}

bool scale_read_raw(int32_t& raw_value)
{
    return locked_read(raw_value);
}

float scale_raw_to_grams(int32_t raw_value)
{
    return
        static_cast<float>(raw_value - calibration.offset_raw) *
        calibration.grams_per_raw_unit;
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
bool scale_is_healthy()
{
    int32_t sample = 0;
    return locked_read(sample);
}
