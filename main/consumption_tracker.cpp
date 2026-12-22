#include "consumption_tracker.hpp"
#include "frost_tune.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>

#include "display.hpp"
#include "audio_manager.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "reminder_engine.hpp"
#include "frost_errors.hpp"
#include "scale.hpp"
#include "scale_window.hpp"
#include "user_statistics.hpp"

namespace
{
const char* TAG = "CONSUMPTION";

/* Mandatory physical settling period requested for bottle return. */
#define BOTTLE_SETTLING_DELAY_MS (tune_u(TuneId::SCALE_SETTLE_MS))  /* Macros tab (frost_tune) */

/* Separate hydration-consumption screen remains visible for 5 seconds. */
#define CONSUMPTION_SCREEN_DURATION_MS (tune_u(TuneId::DISPLAY_DRINK_SCREEN_MS))

/* Same Arduino classification thresholds. */
#define MIN_CONSUMPTION_ML (tune_f(TuneId::SCALE_MIN_DRINK_ML))
#define REFILL_THRESHOLD_ML (-tune_f(TuneId::SCALE_REFILL_ML))
constexpr float CAPACITY_NOISE_ALLOWANCE_ML = 20.0f;
#define ALMOST_EMPTY_CAPACITY_FRACTION (tune_f(TuneId::SCALE_ALMOST_EMPTY_PCT) / 100.0f)

/* Non-blocking stable reading window (scale_window.hpp, sized in time). */
#define SAMPLE_INTERVAL_MS (tune_u(TuneId::SCALE_SAMPLE_MS))
#define WINDOW_MS (tune_u(TuneId::SCALE_WINDOW_MS))
/* Level changes under this re-zero the baseline; between this and MIN_CONSUMPTION_ML they add up. */
#define NOISE_ML (tune_f(TuneId::SCALE_NOISE_ML))
/* Auto-zero on an empty dock. */
#define AUTOZERO_WAIT_MS (tune_u(TuneId::SCALE_AZ_WAIT_MS))
#define AUTOZERO_MAX_G (tune_f(TuneId::SCALE_AZ_MAX_G))
constexpr uint32_t AUTOZERO_REPEAT_MS = 60000;   // one correction a minute at most
constexpr float AUTOZERO_STEP_MAX_G = 1.0f;     // largest correction per pass
#define MAX_TRIMMED_RANGE_G (tune_f(TuneId::SCALE_RANGE_G))
#define MAX_MEAN_DRIFT_G (tune_f(TuneId::SCALE_DRIFT_G))
#define REQUIRED_STABLE_MS (tune_u(TuneId::SCALE_STABLE_MS))
#define MEASUREMENT_TIMEOUT_MS (tune_u(TuneId::SCALE_MEASURE_TIMEOUT_MS))

constexpr const char* NVS_NAMESPACE = "hydration";
constexpr const char* NVS_KEY = "daily";
constexpr uint32_t STORED_VERSION = 1;
constexpr uint32_t DEFAULT_DAILY_GOAL_ML = 3000;

struct StoredDaily
{
    uint32_t version;
    uint32_t yyyymmdd;
    uint32_t consumed_ml;
    uint32_t goal_ml;
};

enum class TrackerState : uint8_t
{
    IDLE,
    SETTLING,
    MEASURING,
    ZEROING   // dock empty: check the zero point
};

TrackerState state = TrackerState::IDLE;
bool refill_pending = false;
bool sip_pending = false;
bool initialized = false;
bool daily_loaded = false;
bool tracking_enabled = true;
bool dock_state_known = false;
bool docked = false;

uint64_t settling_started_ms = 0;
uint64_t measuring_started_ms = 0;
uint64_t last_sample_ms = 0;
StableWindow window;

/* Auto-zero: when the dock became empty, the last zero check, and the correction applied since setup. */
uint64_t undocked_since_ms = 0;
uint64_t last_autozero_ms = 0;
float autozero_total_g = 0.0f;

float last_remaining_ml = 0.0f;
// Valid only after the actual bottle level has been measured this boot/session.
bool remaining_baseline_valid = false;
bool bottle_almost_empty = false;
bool announce_low_water_on_measurement = false;
uint32_t last_consumed_ml = 0;
uint32_t daily_consumed_ml = 0;
uint32_t daily_goal_ml = DEFAULT_DAILY_GOAL_ML;

bool screen_active = false;
uint64_t screen_started_ms = 0;

uint64_t now_ms()
{
    return static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
}

bool is_bottle_almost_empty(float remaining_ml)
{
    const ScaleCalibration calibration = scale_get_calibration();
    return calibration.valid && calibration.capacity_ml > 0.0f &&
           remaining_ml < calibration.capacity_ml * ALMOST_EMPTY_CAPACITY_FRACTION;
}

uint32_t current_yyyymmdd()
{
    const time_t now = time(nullptr);
    struct tm value = {};
    localtime_r(&now, &value);

    const int year = value.tm_year + 1900;

    if (year < 2025)
    {
        return 0;
    }

    return static_cast<uint32_t>(
        year * 10000 +
        (value.tm_mon + 1) * 100 +
        value.tm_mday
    );
}

void reset_measurement_window()
{
    window.reset();
    last_sample_ms = 0;
}

void save_daily()
{
    StoredDaily stored = {};
    stored.version = STORED_VERSION;
    stored.yyyymmdd = current_yyyymmdd();
    stored.consumed_ml = daily_consumed_ml;
    stored.goal_ml = daily_goal_ml;

    nvs_handle_t handle = 0;

    esp_err_t error = nvs_open(
        NVS_NAMESPACE,
        NVS_READWRITE,
        &handle
    );

    if (error != ESP_OK)
    {
        ESP_LOGW(TAG, "Unable to open hydration NVS: %s", esp_err_to_name(error));
        return;
    }

    error = nvs_set_blob(handle, NVS_KEY, &stored, sizeof(stored));

    if (error == ESP_OK)
    {
        error = nvs_commit(handle);
    }

    nvs_close(handle);

    if (error != ESP_OK)
    {
        ESP_LOGW(TAG, "Unable to save hydration data: %s", esp_err_to_name(error));
    }
}

void load_daily()
{
    nvs_handle_t handle = 0;

    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK)
    {
        if (current_yyyymmdd() != 0) daily_loaded = true;
        return;
    }

    StoredDaily stored = {};
    std::size_t size = sizeof(stored);

    const esp_err_t error = nvs_get_blob(
        handle,
        NVS_KEY,
        &stored,
        &size
    );

    nvs_close(handle);

    if (
        error != ESP_OK ||
        size != sizeof(stored) ||
        stored.version != STORED_VERSION
    )
    {
        if (current_yyyymmdd() != 0) daily_loaded = true;
        return;
    }

    if (stored.goal_ml > 0)
    {
        daily_goal_ml = stored.goal_ml;
    }

    const uint32_t today = current_yyyymmdd();
    if (today == 0)
    {
        // RTC has not established the date. Never erase or rewrite saved data.
        ESP_LOGW(TAG, "Hydration restore deferred until RTC date is valid");
        return;
    }
    daily_loaded = true;

    if (stored.yyyymmdd == today)
    {
        daily_consumed_ml = stored.consumed_ml;
    }
    else
    {
        daily_consumed_ml = 0;
        save_daily();
    }
}

void reset_for_new_day_if_needed()
{
    const uint32_t today = current_yyyymmdd();

    if (today == 0)
    {
        return;
    }

    /*
     * Compare against the date persisted with the hydration total.
     * This makes rollover reliable even after reboot or when the tracker
     * was not being updated continuously at midnight.
     */
    nvs_handle_t handle = 0;
    StoredDaily stored = {};
    std::size_t size = sizeof(stored);
    uint32_t stored_day = today;

    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK)
    {
        const esp_err_t error =
            nvs_get_blob(handle, NVS_KEY, &stored, &size);

        nvs_close(handle);

        if (
            error == ESP_OK &&
            size == sizeof(stored) &&
            stored.version == STORED_VERSION &&
            stored.yyyymmdd != 0
        )
        {
            stored_day = stored.yyyymmdd;
        }
    }

    if (stored_day == today)
    {
        return;
    }

    // Reset consumed hydration only. Keep the user's daily goal.
    daily_consumed_ml = 0;
    last_consumed_ml = 0;
    save_daily();

    /* Keep HYD:ML statistics synchronized with the tracker rollover. */
    user_statistics_reset_hydration_ml();

    ESP_LOGI(
        TAG,
        "Daily hydration total reset: %lu -> %lu",
        static_cast<unsigned long>(stored_day),
        static_cast<unsigned long>(today)
    );
}

bool collect_stable_weight(float& accepted_grams)
{
    const uint64_t current = now_ms();

    if (last_sample_ms != 0 && current - last_sample_ms < SAMPLE_INTERVAL_MS)
    {
        return false;
    }

    float grams = 0.0f;

    /* Non-blocking: no conversion waiting yet means try again next loop. */
    if (!scale_read_weight_g(grams))
    {
        return false;
    }

    last_sample_ms = current;
    return window.add(grams, current, WINDOW_MS, MAX_TRIMMED_RANGE_G, MAX_MEAN_DRIFT_G, REQUIRED_STABLE_MS,
                      accepted_grams);
}

/*
 * Dock empty and steady: the reading should be 0 g. Follow slow HX711 and
 * temperature drift (at most 1 g a pass, once a minute), up to AUTOZERO_MAX_G
 * in total since the bottle setup. Past that the zero point has moved too far
 * to be drift: raise E35 (re-run bottle setup) and leave the offset alone.
 */
void apply_autozero(float empty_g)
{
    const ScaleCalibration calibration = scale_get_calibration();
    if (!calibration.valid || calibration.grams_per_raw_unit <= 0.0f)
    {
        return;
    }
    if (std::fabs(empty_g) > AUTOZERO_MAX_G || std::fabs(autozero_total_g + empty_g) > AUTOZERO_MAX_G)
    {
        errors_raise(err::TARE_DRIFT, "empty dock reads off zero");
        ESP_LOGW(TAG, "Zero point off by %.1f g (corrected %.1f g so far); E35", empty_g, autozero_total_g);
        return;
    }
    errors_clear(err::TARE_DRIFT);
    const float step = std::clamp(empty_g, -AUTOZERO_STEP_MAX_G, AUTOZERO_STEP_MAX_G);
    const int32_t delta = static_cast<int32_t>(std::lround(step / calibration.grams_per_raw_unit));
    if (delta != 0)
    {
        scale_adjust_offset(delta);
        autozero_total_g += step;
        ESP_LOGI(TAG, "Auto-zero: empty dock %.2f g, offset %+ld (total %.2f g)", empty_g,
                 static_cast<long>(delta), autozero_total_g);
    }
}

void trigger_screen()
{
    screen_active = true;
    screen_started_ms = now_ms();

    display_show_consumption_screen(
        last_consumed_ml,
        daily_consumed_ml,
        daily_goal_ml
    );
}

void process_weight(float total_grams)
{
    const ScaleCalibration calibration = scale_get_calibration();

    if (
        !calibration.valid ||
        calibration.capacity_ml <= 0.0f ||
        calibration.empty_bottle_g <= 0.0f
    )
    {
        ESP_LOGW(TAG, "Bottle not learned; consumption calculation skipped");
        return;
    }

    /* Arduino formula: water = total scale weight - empty bottle weight. */
    float water_ml = total_grams - calibration.empty_bottle_g;

    water_ml = std::clamp(
        water_ml,
        0.0f,
        calibration.capacity_ml + CAPACITY_NOISE_ALLOWANCE_ML
    );

    ESP_LOGI(
        TAG,
        "total=%.2fg empty=%.2fg water=%.2fml previous=%.2fml",
        total_grams,
        calibration.empty_bottle_g,
        water_ml,
        last_remaining_ml
    );

    /* First stable reading after boot establishes the actual bottle baseline only. */
    if (!remaining_baseline_valid)
    {
        last_remaining_ml = water_ml;
        remaining_baseline_valid = true;
        bottle_almost_empty = is_bottle_almost_empty(water_ml);
        if (bottle_almost_empty && announce_low_water_on_measurement)
        {
            audio_manager_play_low_water_announcement();
        }
        ESP_LOGI(TAG, "Runtime bottle baseline established at %.1fml; no consumption recorded", water_ml);
        return;
    }

    const float consumed_ml = last_remaining_ml - water_ml;

    if (
        consumed_ml >= MIN_CONSUMPTION_ML &&
        consumed_ml <= calibration.capacity_ml
    )
    {
        last_consumed_ml = static_cast<uint32_t>(std::lround(consumed_ml));
        daily_consumed_ml += last_consumed_ml;
        reminder_engine_note_drink(std::time(nullptr));
        user_statistics_add_hydration_ml(last_consumed_ml);
        sip_pending = true;   // FR-REM-05: main.cpp answers the reminder on screen
        save_daily();

        ESP_LOGI(
            TAG,
            "Consumed %lu ml; daily total %lu/%lu ml",
            static_cast<unsigned long>(last_consumed_ml),
            static_cast<unsigned long>(daily_consumed_ml),
            static_cast<unsigned long>(daily_goal_ml)
        );

        trigger_screen();
    }
    else if (consumed_ml < REFILL_THRESHOLD_ML)
    {
        ESP_LOGI(
            TAG,
            "Refill detected: %.1fml -> %.1fml",
            last_remaining_ml,
            water_ml
        );
        refill_pending = true;
    }
    else if (consumed_ml > 0.0f && consumed_ml >= NOISE_ML)
    {
        /*
         * A sip too small to count yet: keep the old baseline so the next
         * sips add up until together they pass MIN_CONSUMPTION_ML.
         */
        ESP_LOGI(TAG, "Small sip %.1fml pending (counts at %.0fml)", consumed_ml, MIN_CONSUMPTION_ML);
        bottle_almost_empty = is_bottle_almost_empty(water_ml);
        return;
    }
    else
    {
        ESP_LOGI(
            TAG,
            "Change %.1fml inside the noise band; baseline re-zeroed",
            consumed_ml
        );
    }

    /* A counted drink, a refill or noise moves the baseline. */
    last_remaining_ml = water_ml;
    bottle_almost_empty = is_bottle_almost_empty(water_ml);
    if (bottle_almost_empty && announce_low_water_on_measurement)
    {
        audio_manager_play_low_water_announcement();
    }
}
}

esp_err_t consumption_tracker_init()
{
    if (!scale_is_initialized())
    {
        return ESP_ERR_INVALID_STATE;
    }

    load_daily();

    // Never assume the bottle is full after reboot. Measure its actual level first.
    last_remaining_ml = 0.0f;
    remaining_baseline_valid = false;
    bottle_almost_empty = false;
    announce_low_water_on_measurement = false;

    initialized = true;

    ESP_LOGI(
        TAG,
        "Initialized; daily=%lu goal=%lu settle=%lums screen=%lums",
        static_cast<unsigned long>(daily_consumed_ml),
        static_cast<unsigned long>(daily_goal_ml),
        static_cast<unsigned long>(BOTTLE_SETTLING_DELAY_MS),
        static_cast<unsigned long>(CONSUMPTION_SCREEN_DURATION_MS)
    );

    return ESP_OK;
}

void consumption_tracker_set_enabled(bool enabled)
{
    if (tracking_enabled == enabled)
    {
        return;
    }

    tracking_enabled = enabled;
    state = TrackerState::IDLE;
    reset_measurement_window();

    /* Re-synchronise with the current filtered IR state after calibration. */
    dock_state_known = false;

    if (!tracking_enabled)
    {
        screen_active = false;
        bottle_almost_empty = false;
        announce_low_water_on_measurement = false;
    }
}

void consumption_tracker_set_initial_remaining(float remaining_ml)
{
    if (remaining_ml < 0.0f)
    {
        remaining_ml = 0.0f;
    }

    last_remaining_ml = remaining_ml;
    remaining_baseline_valid = true;
    bottle_almost_empty = is_bottle_almost_empty(remaining_ml);
    autozero_total_g = 0.0f;   // a new or reloaded bottle setup is the zero point again
    errors_clear(err::TARE_DRIFT);
    ESP_LOGI(TAG, "Consumption baseline set to %.1f ml", last_remaining_ml);
}

void consumption_tracker_set_docked(bool new_docked)
{
    if (!initialized || !tracking_enabled)
    {
        return;
    }

    if (!dock_state_known)
    {
        dock_state_known = true;
        docked = new_docked;
        undocked_since_ms = docked ? 0 : now_ms();

        // If the bottle is already docked after reboot, measure it once to
        // establish the real baseline without recording consumption.
        if (docked && !remaining_baseline_valid)
        {
            announce_low_water_on_measurement = false;
            state = TrackerState::SETTLING;
            settling_started_ms = now_ms();
            reset_measurement_window();
            ESP_LOGI(TAG, "Initial docked bottle detected; establishing reboot baseline");
        }

        return;
    }

    if (new_docked == docked)
    {
        return;
    }

    const bool was_docked = docked;
    docked = new_docked;

    if (!docked)
    {
        bottle_almost_empty = false;
        announce_low_water_on_measurement = false;
        /* Bottle removed: cancel a pending return measurement. */
        state = TrackerState::IDLE;
        reset_measurement_window();
        undocked_since_ms = now_ms();
        ESP_LOGI(TAG, "Bottle removed");
        return;
    }

    if (!was_docked && docked)
    {
        announce_low_water_on_measurement = true;
        /* Removed -> docked edge: mandatory five-second settle delay. */
        state = TrackerState::SETTLING;
        settling_started_ms = now_ms();
        reset_measurement_window();
        ESP_LOGI(TAG, "Bottle returned; settling for 5 seconds");
    }
}

/* True when the dock has been empty long enough for the next zero check. */
static bool autozero_due(uint64_t current)
{
    return state == TrackerState::IDLE && dock_state_known && !docked && undocked_since_ms != 0 &&
           current - undocked_since_ms >= AUTOZERO_WAIT_MS &&
           (last_autozero_ms == 0 || current - last_autozero_ms >= AUTOZERO_REPEAT_MS);
}

void consumption_tracker_update()
{
    if (!initialized || !tracking_enabled)
    {
        return;
    }

    if (!daily_loaded && current_yyyymmdd() != 0)
    {
        load_daily();
        // Do not apply a rollover until the saved total has been restored.
    }
    if (daily_loaded) reset_for_new_day_if_needed();

    const uint64_t current = now_ms();

    if (
        screen_active &&
        current - screen_started_ms >= CONSUMPTION_SCREEN_DURATION_MS
    )
    {
        screen_active = false;
    }

    /* Empty dock for a while: check the zero point (auto-zero, E35). */
    if (autozero_due(current))
    {
        state = TrackerState::ZEROING;
        measuring_started_ms = current;
        reset_measurement_window();
    }

    if (state == TrackerState::ZEROING)
    {
        if (docked)
        {
            state = TrackerState::IDLE;
            reset_measurement_window();
            return;
        }
        float empty_g = 0.0f;
        if (collect_stable_weight(empty_g))
        {
            last_autozero_ms = current;
            state = TrackerState::IDLE;
            reset_measurement_window();
            apply_autozero(empty_g);
        }
        else if (current - measuring_started_ms >= MEASUREMENT_TIMEOUT_MS)
        {
            last_autozero_ms = current;   // something on or touching the dock: try again later
            state = TrackerState::IDLE;
            reset_measurement_window();
        }
        return;
    }

    if (state == TrackerState::IDLE)
    {
        return;
    }

    if (!docked)
    {
        state = TrackerState::IDLE;
        reset_measurement_window();
        return;
    }

    if (state == TrackerState::SETTLING)
    {
        if (current - settling_started_ms < BOTTLE_SETTLING_DELAY_MS)
        {
            return;
        }

        state = TrackerState::MEASURING;
        measuring_started_ms = current;
        reset_measurement_window();
        ESP_LOGI(TAG, "Settling complete; reading stable HX711 weight");
    }

    if (state != TrackerState::MEASURING)
    {
        return;
    }

    if (current - measuring_started_ms >= MEASUREMENT_TIMEOUT_MS)
    {
        announce_low_water_on_measurement = false;
        errors_raise(err::WEIGHT_MOVING, "no steady weight after docking");
        ESP_LOGW(TAG, "Stable weight timeout (spread %.1f g, drift %.1f g); measurement cancelled",
                 window.last_range, window.last_drift);
        state = TrackerState::IDLE;
        reset_measurement_window();
        return;
    }

    float total_grams = 0.0f;

    if (!collect_stable_weight(total_grams))
    {
        return;
    }

    state = TrackerState::IDLE;
    reset_measurement_window();
    errors_clear(err::WEIGHT_MOVING);
    process_weight(total_grams);
    announce_low_water_on_measurement = false;
}

bool consumption_tracker_is_busy()
{
    if (!initialized || !tracking_enabled)
    {
        return false;
    }

    // The main loop services the tracker only on IR activity or while this is true, so an
    // empty-dock zero check (ZEROING) must count as busy too, or it would never run.
    return
        state == TrackerState::SETTLING ||
        state == TrackerState::MEASURING ||
        state == TrackerState::ZEROING ||
        autozero_due(now_ms());
}

bool consumption_tracker_bottle_learned()
{
    const ScaleCalibration calibration = scale_get_calibration();
    return calibration.valid && calibration.capacity_ml > 0.0f && calibration.empty_bottle_g > 0.0f;
}

bool consumption_tracker_is_measuring()
{
    if (!initialized || !tracking_enabled) return false;
    if (state != TrackerState::SETTLING && state != TrackerState::MEASURING) return false;
    return consumption_tracker_bottle_learned();
}

bool consumption_tracker_take_sip()
{
    const bool sip = sip_pending;
    sip_pending = false;
    return sip;
}

bool consumption_tracker_take_refill()
{
    const bool was = refill_pending;
    refill_pending = false;
    return was;
}

bool consumption_tracker_screen_active()
{
    return screen_active;
}

void consumption_tracker_render_screen()
{
    if (!screen_active)
    {
        return;
    }

    display_show_consumption_screen(
        last_consumed_ml,
        daily_consumed_ml,
        daily_goal_ml
    );
}

uint32_t consumption_tracker_last_consumed_ml()
{
    return last_consumed_ml;
}

uint32_t consumption_tracker_daily_consumed_ml()
{
    return daily_consumed_ml;
}

uint32_t consumption_tracker_daily_goal_ml()
{
    return daily_goal_ml;
}

bool consumption_tracker_bottle_almost_empty()
{
    return docked && remaining_baseline_valid && bottle_almost_empty;
}

void consumption_tracker_set_daily_goal_ml(uint32_t goal_ml)
{
    if (goal_ml == 0)
    {
        return;
    }

    daily_goal_ml = goal_ml;
    save_daily();
}

void consumption_tracker_reset_daily()
{
    /*
     * Reset the running hydration total but preserve the current bottle
     * baseline so the next real drink is measured normally.
     */
    daily_consumed_ml = 0;
    last_consumed_ml = 0;
    save_daily();

    /* Reset only hydration ML in statistics; keep all other counters. */
    user_statistics_reset_hydration_ml();

    ESP_LOGI(TAG, "Hydration consumption total and HYD:ML reset to 0");
}
