#include "bottle_calibration.hpp"
#include "frost_tune.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "display.hpp"
#include "frost_errors.hpp"
#include "audio_manager.hpp"
#include "consumption_tracker.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "scale.hpp"
#include "scale_window.hpp"

namespace
{
const char* TAG = "BOTTLE_CAL";

constexpr const char* NVS_NAMESPACE = "bottle_cal";
constexpr const char* NVS_KEY = "values";

#define SAMPLE_INTERVAL_MS (tune_u(TuneId::SCALE_SAMPLE_MS))  /* Macros tab (frost_tune) */
#define WINDOW_MS (tune_u(TuneId::SCALE_WINDOW_MS))
#define WAIT_TIMEOUT_MS (tune_u(TuneId::SCALE_CAL_WAIT_TIMEOUT_MS))
#define REQUIRED_STABLE_MS (tune_u(TuneId::SCALE_STABLE_MS))
#define STEP_TIMEOUT_MS (tune_u(TuneId::SCALE_CAL_STEP_TIMEOUT_MS))
#define CALIBRATION_COMPLETE_DISPLAY_MS (tune_u(TuneId::DISPLAY_CAL_DONE_MS))
#define CALIBRATION_OTHER_RESULT_DISPLAY_MS (tune_u(TuneId::DISPLAY_CAL_RESULT_MS))

/*
 * ADC values fluctuate continuously. We accept a window (scale_window.hpp) when:
 * - the middle 80% span is within this tolerance
 * - the trimmed mean moves less than MAX_MEAN_DRIFT_G over 1 s
 */
#define MAX_TRIMMED_RANGE_G (tune_f(TuneId::SCALE_RANGE_G))
#define MAX_MEAN_DRIFT_G (tune_f(TuneId::SCALE_DRIFT_G))
#define MIN_EMPTY_BOTTLE_G (tune_f(TuneId::SCALE_CAL_MIN_EMPTY_G))
#define MIN_CAPACITY_G (tune_f(TuneId::SCALE_CAL_MIN_CAPACITY_G))

struct StoredCalibration
{
    uint32_t version;
    int32_t offset_raw;
    float grams_per_raw_unit;
    float empty_bottle_g;
    float full_bottle_g;
    float capacity_ml;
};

BottleCalibrationState state = BottleCalibrationState::IDLE;
bool docked = false;

uint64_t state_started_ms = 0;
uint64_t last_sample_ms = 0;
StableWindow window;

/*
 * Setup works on a private copy. The live calibration is only replaced at
 * COMPLETE; on cancel, timeout or error the calibration from before the
 * setup is put back, so tracking keeps working.
 */
ScaleCalibration working_calibration = {};
ScaleCalibration previous_calibration = {};
bool setup_running = false;
bool wait_expired = false;   // cancelled because nobody acted, not by the app

uint64_t now_ms()
{
    return static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
}

void reset_window()
{
    window.reset();
}

void restore_previous_calibration(const char* why)
{
    if (!setup_running)
    {
        return;
    }
    setup_running = false;
    scale_set_calibration(previous_calibration);
    ESP_LOGI(TAG, "Bottle setup %s; previous calibration kept (valid=%d)", why, previous_calibration.valid ? 1 : 0);
}

void enter_state(BottleCalibrationState next)
{
    state = next;
    state_started_ms = now_ms();
    last_sample_ms = 0;
    reset_window();

    switch (state)
    {
        case BottleCalibrationState::WAIT_REMOVE_FOR_TARE:
            display_show_calibration_remove_bottle();
            audio_manager_play_calibration_announcement(
                CalibrationAnnouncement::REMOVE_BOTTLE
            );
            break;

        case BottleCalibrationState::TARING:
            display_show_calibration_measuring("Balancing", "Keep dock empty");
            break;

        case BottleCalibrationState::WAIT_EMPTY_BOTTLE:
            display_show_calibration_place_empty();
            audio_manager_play_calibration_announcement(
                CalibrationAnnouncement::PLACE_EMPTY_BOTTLE
            );
            break;

        case BottleCalibrationState::MEASURE_EMPTY:
            display_show_calibration_measuring(
                "EMPTY BOTTLE",
                "Keep bottle still"
            );
            break;

        case BottleCalibrationState::WAIT_REMOVE_TO_FILL:
            display_show_calibration_fill_bottle();
            break;

        case BottleCalibrationState::WAIT_FULL_BOTTLE:
            display_show_calibration_place_full();
            audio_manager_play_calibration_announcement(
                CalibrationAnnouncement::PLACE_FULL_BOTTLE
            );
            break;

        case BottleCalibrationState::MEASURE_FULL:
            display_show_calibration_measuring(
                "FULL BOTTLE",
                "Keep bottle still"
            );
            break;

        case BottleCalibrationState::COMPLETE:
            display_show_calibration_complete(
                working_calibration.capacity_ml
            );
            audio_manager_play_calibration_announcement(
                CalibrationAnnouncement::CALIBRATION_SUCCESS
            );
            break;

        case BottleCalibrationState::ERROR:
            restore_previous_calibration("failed");
            display_show_calibration_error("Calibration failed");
            audio_manager_play_calibration_announcement(
                CalibrationAnnouncement::CALIBRATION_FAILED
            );
            break;

        case BottleCalibrationState::CANCELLED:
            restore_previous_calibration("cancelled");
            display_show_calibration_error(wait_expired ? "Time is up, try again" : "Calibration cancelled");
            wait_expired = false;
            break;

        case BottleCalibrationState::IDLE:
        default:
            break;
    }

    ESP_LOGI(TAG, "Calibration state=%u", static_cast<unsigned>(state));
}

bool save_calibration(const ScaleCalibration& calibration)
{
    StoredCalibration stored = {};
    /*
     * Version 2: grams_per_raw_unit is the factor the weights were measured
     * with, so a later factory re-calibration rescales them on load.
     */
    stored.version = 2;
    stored.offset_raw = calibration.offset_raw;
    stored.grams_per_raw_unit = calibration.grams_per_raw_unit;
    stored.empty_bottle_g = calibration.empty_bottle_g;
    stored.full_bottle_g = calibration.full_bottle_g;
    stored.capacity_ml = calibration.capacity_ml;

    nvs_handle_t handle = 0;
    esp_err_t error = nvs_open(
        NVS_NAMESPACE,
        NVS_READWRITE,
        &handle
    );

    if (error != ESP_OK)
    {
        return false;
    }

    error = nvs_set_blob(
        handle,
        NVS_KEY,
        &stored,
        sizeof(stored)
    );

    if (error == ESP_OK)
    {
        error = nvs_commit(handle);
    }

    nvs_close(handle);
    return error == ESP_OK;
}

bool load_calibration()
{
    nvs_handle_t handle = 0;
    esp_err_t error = nvs_open(
        NVS_NAMESPACE,
        NVS_READONLY,
        &handle
    );

    if (error != ESP_OK)
    {
        return false;
    }

    StoredCalibration stored = {};
    std::size_t size = sizeof(stored);

    error = nvs_get_blob(
        handle,
        NVS_KEY,
        &stored,
        &size
    );

    nvs_close(handle);

    if (
        error != ESP_OK ||
        size != sizeof(stored) ||
        (stored.version != 1 && stored.version != 2)
    )
    {
        return false;
    }

    ScaleCalibration loaded;
    loaded.valid = true;
    loaded.offset_raw = stored.offset_raw;
    loaded.grams_per_raw_unit = stored.grams_per_raw_unit;
    loaded.empty_bottle_g = stored.empty_bottle_g;
    loaded.full_bottle_g = stored.full_bottle_g;
    loaded.capacity_ml = stored.capacity_ml;

    if (stored.version == 1)
    {
        /*
         * Version 1 always stored the design default factor, but the weights
         * were measured with the factor in use at the time (factory when set).
         * Take them as they are and store them again as version 2.
         */
        loaded.grams_per_raw_unit = scale_grams_per_raw_unit();
        save_calibration(loaded);
        ESP_LOGI(TAG, "Calibration record upgraded to version 2 (factor %.6f)", loaded.grams_per_raw_unit);
    }

    scale_set_calibration(loaded);
    working_calibration = scale_get_calibration();   // rescaled when the factory factor changed
    consumption_tracker_set_initial_remaining(working_calibration.capacity_ml);

    ESP_LOGI(
        TAG,
        "Loaded calibration: empty=%.1fg full=%.1fg capacity=%.0fml",
        loaded.empty_bottle_g,
        loaded.full_bottle_g,
        loaded.capacity_ml
    );

    return true;
}

/*
 * One steady reading for setup, in grams of the setup's own tare
 * (working_calibration), or in raw counts for the tare itself. Reads only
 * when a conversion is waiting; the sample clock moves on a good read only.
 */
bool collect_stable(bool tare, float& accepted)
{
    const uint64_t current = now_ms();

    if (last_sample_ms != 0 && current - last_sample_ms < SAMPLE_INTERVAL_MS)
    {
        return false;
    }

    int32_t raw = 0;

    if (!scale_read_raw(raw))
    {
        return false;
    }

    last_sample_ms = current;

    /* Steadiness limits are in grams with the factor in use (factory when set). */
    const float gpu = working_calibration.grams_per_raw_unit;
    const float grams = tare
        ? static_cast<float>(raw) * gpu
        : static_cast<float>(raw - working_calibration.offset_raw) * gpu;

    float mean_g = 0.0f;
    if (!window.add(grams, current, WINDOW_MS, MAX_TRIMMED_RANGE_G, MAX_MEAN_DRIFT_G, REQUIRED_STABLE_MS, mean_g))
    {
        return false;
    }
    accepted = tare ? mean_g / gpu : mean_g;
    return true;
}

bool timed_out()
{
    return now_ms() - state_started_ms >= STEP_TIMEOUT_MS;
}

/* A WAIT_ step the user walks away from ends the setup (BUG-04). */
bool wait_timed_out()
{
    if (now_ms() - state_started_ms < WAIT_TIMEOUT_MS)
    {
        return false;
    }
    ESP_LOGW(TAG, "Bottle setup: no action for %lu s; cancelled", static_cast<unsigned long>(WAIT_TIMEOUT_MS / 1000));
    wait_expired = true;
    enter_state(BottleCalibrationState::CANCELLED);
    return true;
}
}

esp_err_t bottle_calibration_init()
{
    working_calibration = {};
    working_calibration.grams_per_raw_unit =
        DEFAULT_SCALE_CALIB_G_PER_UNIT;

    load_calibration();
    state = BottleCalibrationState::IDLE;
    return ESP_OK;
}

bool bottle_calibration_start()
{
    if (!scale_is_initialized())
    {
        return false;
    }

    previous_calibration = scale_get_calibration();
    setup_running = true;
    working_calibration = {};
    working_calibration.grams_per_raw_unit = scale_grams_per_raw_unit();

    enter_state(BottleCalibrationState::WAIT_REMOVE_FOR_TARE);
    return true;
}

void bottle_calibration_cancel()
{
    if (!bottle_calibration_is_active())
    {
        return;
    }

    enter_state(BottleCalibrationState::CANCELLED);
}

void bottle_calibration_set_docked(bool value)
{
    docked = value;
}

void bottle_calibration_update()
{
    switch (state)
    {
        case BottleCalibrationState::WAIT_REMOVE_FOR_TARE:
            if (!docked)
            {
                enter_state(BottleCalibrationState::TARING);
            }
            else
            {
                wait_timed_out();
            }
            break;

        case BottleCalibrationState::TARING:
        {
            float tare_mean = 0.0f;

            if (collect_stable(true, tare_mean))
            {
                const int32_t tare_raw = static_cast<int32_t>(std::lround(tare_mean));
                working_calibration.offset_raw = tare_raw;
                working_calibration.valid = false;

                ESP_LOGI(TAG, "Tare raw=%ld", static_cast<long>(tare_raw));
                enter_state(BottleCalibrationState::WAIT_EMPTY_BOTTLE);
            }
            else if (timed_out())
            {
                errors_raise(err::WEIGHT_NOT_SETTLED, "calibration timed out");
                enter_state(BottleCalibrationState::ERROR);
            }
            break;
        }

        case BottleCalibrationState::WAIT_EMPTY_BOTTLE:
            if (docked)
            {
                enter_state(BottleCalibrationState::MEASURE_EMPTY);
            }
            else
            {
                wait_timed_out();
            }
            break;

        case BottleCalibrationState::MEASURE_EMPTY:
        {
            if (!docked)
            {
                enter_state(BottleCalibrationState::WAIT_EMPTY_BOTTLE);
                break;
            }

            float empty_g = 0.0f;

            if (collect_stable(false, empty_g))
            {
                if (empty_g < MIN_EMPTY_BOTTLE_G)
                {
                    errors_raise(err::BOTTLE_OUT_OF_RANGE, "empty bottle too light");
                    enter_state(BottleCalibrationState::ERROR);
                    break;
                }

                working_calibration.empty_bottle_g = empty_g;

                ESP_LOGI(TAG, "Empty bottle=%.1fg", empty_g);
                enter_state(BottleCalibrationState::WAIT_REMOVE_TO_FILL);
            }
            else if (timed_out())
            {
                errors_raise(err::WEIGHT_NOT_SETTLED, "calibration timed out");
                enter_state(BottleCalibrationState::ERROR);
            }
            break;
        }

        case BottleCalibrationState::WAIT_REMOVE_TO_FILL:
            if (!docked)
            {
                enter_state(BottleCalibrationState::WAIT_FULL_BOTTLE);
            }
            else
            {
                wait_timed_out();
            }
            break;

        case BottleCalibrationState::WAIT_FULL_BOTTLE:
            if (docked)
            {
                enter_state(BottleCalibrationState::MEASURE_FULL);
            }
            else
            {
                wait_timed_out();
            }
            break;

        case BottleCalibrationState::MEASURE_FULL:
        {
            if (!docked)
            {
                enter_state(BottleCalibrationState::WAIT_FULL_BOTTLE);
                break;
            }

            float full_g = 0.0f;

            if (collect_stable(false, full_g))
            {
                const float capacity =
                    full_g - working_calibration.empty_bottle_g;

                if (capacity < MIN_CAPACITY_G)
                {
                    errors_raise(err::BOTTLE_OUT_OF_RANGE, "capacity too small");
                    enter_state(BottleCalibrationState::ERROR);
                    break;
                }

                working_calibration.full_bottle_g = full_g;
                working_calibration.capacity_ml = capacity;
                working_calibration.valid = true;

                if (!save_calibration(working_calibration))
                {
                    errors_raise(err::CALIBRATION_FAILED, "could not save calibration");
                    enter_state(BottleCalibrationState::ERROR);
                    break;
                }

                /* Only now does the new calibration go live. */
                setup_running = false;
                scale_set_calibration(working_calibration);
                consumption_tracker_set_initial_remaining(capacity);

                ESP_LOGI(
                    TAG,
                    "Full=%.1fg capacity=%.0fml",
                    full_g,
                    capacity
                );

                errors_clear(err::BOTTLE_NOT_CALIBRATED);

                enter_state(BottleCalibrationState::COMPLETE);
            }
            else if (timed_out())
            {
                errors_raise(err::WEIGHT_NOT_SETTLED, "calibration timed out");
                enter_state(BottleCalibrationState::ERROR);
            }
            break;
        }

        case BottleCalibrationState::COMPLETE:
        case BottleCalibrationState::CANCELLED:
        case BottleCalibrationState::ERROR:
            /*
             * Give the measured capacity longer to read; errors and
             * cancellation retain their shorter display duration.
             */
            if (now_ms() - state_started_ms >=
                (state == BottleCalibrationState::COMPLETE
                    ? CALIBRATION_COMPLETE_DISPLAY_MS
                    : CALIBRATION_OTHER_RESULT_DISPLAY_MS))
            {
                state = BottleCalibrationState::IDLE;
            }
            break;

        case BottleCalibrationState::IDLE:
        default:
            break;
    }
}

bool bottle_calibration_is_active()
{
    return state != BottleCalibrationState::IDLE;
}

BottleCalibrationState bottle_calibration_get_state()
{
    return state;
}

void bottle_calibration_get_status(
    char* destination,
    std::size_t destination_size
)
{
    if (destination == nullptr || destination_size == 0)
    {
        return;
    }

    const ScaleCalibration calibration =
        scale_get_calibration();

    std::snprintf(
        destination,
        destination_size,
        "BOTTLE:state=%u,valid=%u,empty=%.1f,full=%.1f,capacity=%.0f",
        static_cast<unsigned>(state),
        calibration.valid ? 1U : 0U,
        calibration.empty_bottle_g,
        calibration.full_bottle_g,
        calibration.capacity_ml
    );
}
