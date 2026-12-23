#pragma once

#include <cstdint>

#include "esp_err.h"

static constexpr float DEFAULT_SCALE_CALIB_G_PER_UNIT = 0.023125f;

/* 24-bit HX711 rails: a reading here is saturated (overload) or a dead line. */
static constexpr int32_t HX711_RAIL_RAW = 8388000;

struct ScaleCalibration
{
    bool valid = false;
    int32_t offset_raw = 0;
    float grams_per_raw_unit = DEFAULT_SCALE_CALIB_G_PER_UNIT;
    float empty_bottle_g = 0.0f;
    float full_bottle_g = 0.0f;
    float capacity_ml = 0.0f;
};

esp_err_t scale_init();
bool scale_is_initialized();

/*
 * The live calibration. When a factory (EOL) factor is stored it replaces
 * grams_per_raw_unit, and bottle weights saved with another factor are
 * rescaled by new/old so they stay true to the same raw counts.
 */
void scale_set_calibration(const ScaleCalibration& calibration);
/* A copy, taken under a lock (safe from the BLE and serial tasks). */
ScaleCalibration scale_get_calibration();
/* Factor in use: factory when set, else the default. */
float scale_grams_per_raw_unit();
/* Auto-zero: move the tare offset by delta raw counts (not saved to NVS). */
void scale_adjust_offset(int32_t delta_raw);

/*
 * scale_read_raw() reads only when a conversion is already waiting (DOUT
 * low) and never blocks; poll it again on the next loop. The _wait form
 * waits up to timeout_ms for the next conversion (EOL and health checks).
 * Every good read feeds the health history.
 */
bool scale_read_raw(int32_t& raw_value);
bool scale_read_raw_wait(int32_t& raw_value, uint32_t timeout_ms);
bool scale_read_weight_g(float& weight_g);
/* Weight from the newest raw reading, without a new read. False if it is over 1 s old. */
bool scale_last_weight_g(float& weight_g);

float scale_raw_to_grams(int32_t raw_value);

/*
 * Health from the last 16 raw readings: fails when no new conversion came
 * for more than 1 s, when the value never moves (spread 0, a stuck DOUT),
 * or when every reading sits on a 24-bit rail. Readings near a rail while
 * the value still moves raise E14 (overload) instead.
 */
struct ScaleHealth
{
    bool ok = false;
    bool stuck = false;
    bool no_data = false;
    bool overload = false;
    int samples = 0;
    int32_t min_raw = 0;
    int32_t max_raw = 0;
};
bool scale_is_healthy();
ScaleHealth scale_health();

/* Factory scale factor from the EOL station (0 = not calibrated). */
float scale_factory_g_per_unit();
bool scale_save_factory_g_per_unit(float grams_per_raw_unit);
