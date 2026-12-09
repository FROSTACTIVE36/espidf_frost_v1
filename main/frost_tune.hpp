#pragma once

/*
 * FROST Aura firmware macros: tunable timing and threshold values per module
 * (RTC, Scale, Audio, Display, IR), adjustable live before or during EOL.
 *
 * Each value has a default (the old compile-time constant), a min and a max.
 * Values change at once in RAM; SAVE keeps them in NVS (namespace frost_tune)
 * so they survive a restart. RESET goes back to the defaults.
 *
 * USB serial (FROST Console > Macros tab):
 *   FROST TUNE LIST                 -> FROST_TUNE: ITEM key=... val=... def=... min=... max=... unit=... mod=... saved=0|1 | description
 *                                      FROST_TUNE: END n=<count>
 *   FROST TUNE GET <key>
 *   FROST TUNE SET <key> <value>    live, not saved
 *   FROST TUNE SAVE                 persist every value that differs from its default
 *   FROST TUNE RESET [<key>|<mod>]  back to default (all, one key, or one module), also in NVS
 */

#include <cstdint>

enum class TuneId : uint8_t
{
    /* RTC */
    RTC_I2C_TIMEOUT_MS,
    RTC_FAIL_LIMIT,
    HEALTH_CHECK_MS,
    /* Scale */
    SCALE_SAMPLE_MS,
    SCALE_STABLE_MS,
    SCALE_RANGE_G,
    SCALE_DRIFT_G,
    SCALE_SETTLE_MS,
    SCALE_MEASURE_TIMEOUT_MS,
    SCALE_MIN_DRINK_ML,
    SCALE_REFILL_ML,
    SCALE_ALMOST_EMPTY_PCT,
    SCALE_CAL_STEP_TIMEOUT_MS,
    SCALE_CAL_MIN_EMPTY_G,
    SCALE_CAL_MIN_CAPACITY_G,
    SCALE_FAIL_LIMIT,
    SCALE_WINDOW_MS,
    SCALE_NOISE_ML,
    SCALE_AZ_WAIT_MS,
    SCALE_AZ_MAX_G,
    SCALE_CAL_WAIT_TIMEOUT_MS,
    SCALE_EOL_NOISE_G,
    /* Audio */
    AUDIO_REPLY_MS,
    AUDIO_PROMPT_MAX_MS,
    AUDIO_FAIL_LIMIT,
    /* Display */
    DISPLAY_FADE_STEPS,
    DISPLAY_FADE_STEP_MS,
    DISPLAY_IDLE_REFRESH_MS,
    DISPLAY_DRINK_SCREEN_MS,
    DISPLAY_CAL_DONE_MS,
    DISPLAY_CAL_RESULT_MS,
    DISPLAY_TOAST_MS,
    DISPLAY_RING_WARN_H,
    DISPLAY_RING_BAD_H,
    DISPLAY_RING_WARN_MISSED,
    DISPLAY_RING_BAD_MISSED,
    /* IR */
    IR_POLL_MS,
    IR_DEBOUNCE_MS,
    IR_DOCK_STABLE_MS,
    IR_TAP_MIN_MS,
    IR_TAP_GAP_MS,
    IR_TAP_WINDOW_MS,
    COUNT
};

/* Load saved values from NVS. Call once after nvs_flash_init(). */
void tune_init();

float tune_f(TuneId id);
uint32_t tune_u(TuneId id);

/* FROST TUNE ... from USB serial. Returns true if the line was one. */
bool tune_handle_line(const char* line);
