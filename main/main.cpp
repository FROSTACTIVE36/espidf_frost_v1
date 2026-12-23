#include <cstddef>
#include "frost_tune.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/gpio.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "sdkconfig.h"

#include "acknowledgement_input.hpp"
#include "audio_manager.hpp"
#include "bluetooth.hpp"
#include "config_parser.hpp"
#include "engine_lock.hpp"
#include "display.hpp"
#include "morning_greeting.hpp"
#include "pomodoro.hpp"
#include "reminder_engine.hpp"
#include "reminder_types.hpp"
#include "rtc_ds3231.hpp"
#include "configuration_storage.hpp"
#include "scale.hpp"
#include "sd_share.hpp"
#include "audio_upload.hpp"
#include "dfplayer.hpp"
#include "bottle_away.hpp"
#include "bottle_calibration.hpp"
#include "consumption_tracker.hpp"
#include "statistics_history.hpp"
#include "user_statistics.hpp"
#include "action_log.hpp"
#include "wifi_manager.hpp"
#include "ota_manager.hpp"
#include "demo_mode.hpp"
#include "aura_ui.hpp"
#include "sadhana.hpp"
#include "onboarding.hpp"
#include "fault_detect.hpp"
#include "frost_errors.hpp"
#include "esp_heap_caps.h"

/* =========================================================
 * Logging
 * ========================================================= */

static const char* TAG = "FROST_MAIN";

/*
 * Demo mode is intentionally isolated behind one switch.
 * Set to 0 for production builds; the normal firmware flow is then unchanged.
 */
#ifndef FROST_ENABLE_DEMO_MODE
#define FROST_ENABLE_DEMO_MODE 1
#endif

/*
 * FR-REM-05: reminders are answered by a logged sip or "Done" in the app.
 * Set to 1 to let an IR tap acknowledge a reminder again (bench only).
 */
#ifndef FROST_IR_ACKNOWLEDGES
#define FROST_IR_ACKNOWLEDGES 0
#endif

/* Set to 1 to allow an idle IR double tap to toggle Pomodoro. */
#ifndef FROST_ENABLE_IR_DOUBLE_TAP
#define FROST_ENABLE_IR_DOUBLE_TAP 0
#endif

/* =========================================================
 * Top-level system state machine
 * ========================================================= */

enum class SystemState : uint8_t
{
    IDLE = 0,
    ONBOARDING,
    REMINDER,
    POMODORO,
    CALIBRATION,
    OTA,
    AUDIO_UPLOAD,   // audio transfer (priority 2 after OTA): owns the display, reminders wait
    CONSUMPTION,
    DEMO,
    SERVICE_ERROR
};

static uint64_t application_millis();
static SystemState system_state = SystemState::IDLE;
static uint8_t service_error = 0;
static uint64_t service_bypass_until_ms = 0;
static constexpr uint64_t SERVICE_BYPASS_DURATION_MS = 10ULL * 60ULL * 1000ULL;
static bool service_bypass_active(uint64_t now_ms)
{
    return service_bypass_until_ms != 0 && now_ms < service_bypass_until_ms;
}

static uint64_t last_service_check_ms = 0;
#define SERVICE_CHECK_INTERVAL_MS (tune_u(TuneId::HEALTH_CHECK_MS))  /* Macros tab (frost_tune) */
#define SCALE_FAIL_LIMIT (tune_u(TuneId::SCALE_FAIL_LIMIT))
#define RTC_FAIL_LIMIT (tune_u(TuneId::RTC_FAIL_LIMIT))
#define AUDIO_FAIL_LIMIT (tune_u(TuneId::AUDIO_FAIL_LIMIT))
/* Health failure counters saturate here (above any fail limit). */
static constexpr uint8_t FAIL_COUNT_CAP = 250;
static uint8_t scale_failures = 0;
static uint8_t rtc_failures = 0;
static uint8_t audio_failures = 0;


static constexpr uint32_t MAIN_LOOP_PERIOD_MS = 20;
static constexpr uint32_t SYSTEM_DIAGNOSTIC_INTERVAL_MS = 5000;

static uint64_t state_entered_ms = 0;
static uint64_t diagnostic_window_started_us = 0;
static uint64_t diagnostic_busy_us = 0;
static uint32_t diagnostic_loop_count = 0;

/*
 * True per-core CPU usage is derived from FreeRTOS run-time statistics.
 *
 * IDLE0 and IDLE1 are pinned to Core 0 and Core 1 respectively, so:
 *
 *     CPU usage = 100% - idle percentage
 *
 * We use deltas between diagnostic windows rather than percentages since
 * boot. This makes the values represent the current 5-second state.
 *
 * The storage is static so diagnostics do not consume the main task stack.
 */
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
static constexpr UBaseType_t CPU_STATS_MAX_TASKS = 48;
static TaskStatus_t cpu_task_status[CPU_STATS_MAX_TASKS] = {};

static uint64_t previous_total_runtime = 0;
static uint64_t previous_idle0_runtime = 0;
static uint64_t previous_idle1_runtime = 0;
static bool cpu_runtime_baseline_valid = false;
#endif

static const char* system_state_name(SystemState state)
{
    switch (state)
    {
        case SystemState::SERVICE_ERROR:
            return "SERVICE_ERROR";

        case SystemState::IDLE:
            return "IDLE";

        case SystemState::ONBOARDING:
            return "ONBOARDING";

        case SystemState::REMINDER:
            return "REMINDER";

        case SystemState::POMODORO:
            return "POMODORO";

        case SystemState::CALIBRATION:
            return "CALIBRATION";

        case SystemState::OTA:
            return "OTA";

        case SystemState::AUDIO_UPLOAD:
            return "AUDIO_UPLOAD";

        case SystemState::CONSUMPTION:
            return "CONSUMPTION";

        case SystemState::DEMO:
            return "DEMO";

        default:
            return "UNKNOWN";
    }
}

static void transition_system_state(
    SystemState new_state,
    const char* reason
)
{
    if (new_state == system_state)
    {
        return;
    }

    const uint64_t current_ms =
        static_cast<uint64_t>(
            esp_timer_get_time() / 1000ULL
        );

    const uint64_t previous_duration_ms =
        state_entered_ms == 0
            ? 0
            : current_ms - state_entered_ms;

    ESP_LOGI(
        TAG,
        "STATE: %s -> %s | reason=%s | previous_duration=%llu ms",
        system_state_name(system_state),
        system_state_name(new_state),
        reason != nullptr ? reason : "none",
        static_cast<unsigned long long>(previous_duration_ms)
    );

    system_state = new_state;
    state_entered_ms = current_ms;
}

/*
 * FR-REM-06: while something else owns the display (OTA, audio upload, bottle
 * calibration, onboarding, the consumption result screen, a service error),
 * reminders that come due are queued, not lost, and shown once it ends. One on
 * screen when the hold starts goes back to the front of the queue.
 */
/*
 * FR-CON-06: no QR screen and no onboarding block. An unpaired Aura runs on
 * the factory default settings straight away and shows a small settings icon
 * at the top of the home screen until the app pairs (BIND:OK).
 * Set FROST_ONBOARDING_BLOCKS=1 to bring back the old QR screen block.
 */
#ifndef FROST_ONBOARDING_BLOCKS
#define FROST_ONBOARDING_BLOCKS 0
#endif

static bool onboarding_blocks()
{
    return FROST_ONBOARDING_BLOCKS && onboarding_is_required();
}

static bool reminder_hold_wanted(uint64_t now_ms)
{
    return ota_manager_is_busy() ||
           audio_upload_is_busy() ||
           bottle_calibration_is_active() ||
           onboarding_blocks() ||
           // A reminder already on screen outranks the drink result, as before.
           (consumption_tracker_screen_active() && !reminder_engine_has_active_reminder()) ||
           (service_error != 0 && !service_bypass_active(now_ms));
}

static void update_reminder_hold(uint64_t now_ms)
{
    static bool held = false;
    const bool hold = reminder_hold_wanted(now_ms);
    if (hold != held)
    {
        held = hold;
        if (hold && reminder_engine_has_active_reminder()) aura_ui_note_outcome(AuraOutcome::CANCEL);
        reminder_engine_set_hold(hold);
    }
}

static SystemState determine_system_state()
{
    if (service_error != 0 && !service_bypass_active(application_millis())) return SystemState::SERVICE_ERROR;

    if (onboarding_blocks())
    {
        return SystemState::ONBOARDING;
    }

    /*
     * Priority order:
     *
     * 1. Calibration
     * 2. OTA
     * 3. Active reminder
     * 4. Consumption result screen
     * 5. Pomodoro
     * 6. Demo mode
     * 7. Idle/home clock
     *
     * Demo intentionally has the lowest active-mode priority so a real
     * reminder, OTA, calibration, consumption result, or Pomodoro can win.
     */
    if (bottle_calibration_is_active())
    {
        return SystemState::CALIBRATION;
    }

    if (ota_manager_is_busy())
    {
        return SystemState::OTA;
    }

    if (audio_upload_is_busy())
    {
        return SystemState::AUDIO_UPLOAD;
    }

    if (reminder_engine_has_active_reminder())
    {
        return SystemState::REMINDER;
    }

    if (consumption_tracker_screen_active())
    {
        return SystemState::CONSUMPTION;
    }

    if (pomodoro_is_running())
    {
        return SystemState::POMODORO;
    }

#if FROST_ENABLE_DEMO_MODE
    if (demo_mode_is_active())
    {
        return SystemState::DEMO;
    }
#endif

    return SystemState::IDLE;
}

struct CpuUsageSnapshot
{
    bool valid = false;
    double core0_percent = 0.0;
    double core1_percent = 0.0;
    double total_percent = 0.0;
};

static double clamp_cpu_percent(double value)
{
    if (value < 0.0)
    {
        return 0.0;
    }

    if (value > 100.0)
    {
        return 100.0;
    }

    return value;
}

static CpuUsageSnapshot read_cpu_usage_snapshot()
{
    CpuUsageSnapshot result;

#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    const UBaseType_t task_count =
        uxTaskGetNumberOfTasks();

    if (task_count > CPU_STATS_MAX_TASKS)
    {
        ESP_LOGW(
            TAG,
            "CPU stats skipped: tasks=%u exceeds buffer=%u",
            static_cast<unsigned>(task_count),
            static_cast<unsigned>(CPU_STATS_MAX_TASKS)
        );

        return result;
    }

    configRUN_TIME_COUNTER_TYPE total_runtime = 0;

    const UBaseType_t captured =
        uxTaskGetSystemState(
            cpu_task_status,
            CPU_STATS_MAX_TASKS,
            &total_runtime
        );

    if (captured == 0)
    {
        ESP_LOGW(
            TAG,
            "CPU stats unavailable: uxTaskGetSystemState returned 0"
        );

        return result;
    }

    uint64_t idle0_runtime = 0;
    uint64_t idle1_runtime = 0;
    bool idle0_found = false;
    bool idle1_found = false;

    for (UBaseType_t index = 0; index < captured; ++index)
    {
        const TaskStatus_t& task =
            cpu_task_status[index];

        if (task.pcTaskName == nullptr)
        {
            continue;
        }

        if (std::strcmp(task.pcTaskName, "IDLE0") == 0)
        {
            idle0_runtime =
                static_cast<uint64_t>(
                    task.ulRunTimeCounter
                );

            idle0_found = true;
        }
        else if (std::strcmp(task.pcTaskName, "IDLE1") == 0)
        {
            idle1_runtime =
                static_cast<uint64_t>(
                    task.ulRunTimeCounter
                );

            idle1_found = true;
        }
    }

    /*
     * ESP32-S3 is dual-core in this project, therefore both idle tasks are
     * expected. If either is missing, do not report a misleading percentage.
     */
    if (!idle0_found || !idle1_found)
    {
        ESP_LOGW(
            TAG,
            "CPU stats unavailable: IDLE0=%s IDLE1=%s",
            idle0_found ? "found" : "missing",
            idle1_found ? "found" : "missing"
        );

        return result;
    }

    const uint64_t current_total =
        static_cast<uint64_t>(
            total_runtime
        );

    if (!cpu_runtime_baseline_valid)
    {
        previous_total_runtime = current_total;
        previous_idle0_runtime = idle0_runtime;
        previous_idle1_runtime = idle1_runtime;
        cpu_runtime_baseline_valid = true;

        return result;
    }

    /*
     * The configured run-time counter may wrap. If that happens, rebuild
     * the baseline instead of producing a bogus utilization value.
     */
    if (
        current_total <= previous_total_runtime ||
        idle0_runtime < previous_idle0_runtime ||
        idle1_runtime < previous_idle1_runtime
    )
    {
        previous_total_runtime = current_total;
        previous_idle0_runtime = idle0_runtime;
        previous_idle1_runtime = idle1_runtime;

        ESP_LOGW(
            TAG,
            "CPU run-time counter wrapped/reset; baseline restarted"
        );

        return result;
    }

    const uint64_t total_delta =
        current_total - previous_total_runtime;

    const uint64_t idle0_delta =
        idle0_runtime - previous_idle0_runtime;

    const uint64_t idle1_delta =
        idle1_runtime - previous_idle1_runtime;

    previous_total_runtime = current_total;
    previous_idle0_runtime = idle0_runtime;
    previous_idle1_runtime = idle1_runtime;

    if (total_delta == 0)
    {
        return result;
    }

    /*
     * Each idle task belongs to exactly one core. total_runtime is the
     * run-time-stat timer elapsed during the window, so each core had
     * total_delta units available in that same interval.
     */
    const double idle0_percent =
        (static_cast<double>(idle0_delta) * 100.0) /
        static_cast<double>(total_delta);

    const double idle1_percent =
        (static_cast<double>(idle1_delta) * 100.0) /
        static_cast<double>(total_delta);

    result.core0_percent =
        clamp_cpu_percent(
            100.0 - idle0_percent
        );

    result.core1_percent =
        clamp_cpu_percent(
            100.0 - idle1_percent
        );

    result.total_percent =
        (result.core0_percent +
         result.core1_percent) / 2.0;

    result.valid = true;
#else
    /*
     * Enable:
     * Component config -> FreeRTOS -> Kernel ->
     * Enable FreeRTOS to collect run time stats
     */
#endif

    return result;
}

static void log_system_diagnostics()
{
    const uint64_t current_us =
        static_cast<uint64_t>(
            esp_timer_get_time()
        );

    if (diagnostic_window_started_us == 0)
    {
        diagnostic_window_started_us = current_us;
        diagnostic_busy_us = 0;
        diagnostic_loop_count = 0;
        return;
    }

    const uint64_t elapsed_us =
        current_us - diagnostic_window_started_us;

    if (
        elapsed_us <
        static_cast<uint64_t>(
            SYSTEM_DIAGNOSTIC_INTERVAL_MS
        ) * 1000ULL
    )
    {
        return;
    }

    /*
     * This is the main-loop busy percentage, not total chip utilization.
     * It measures how much wall-clock time app_main spent doing work
     * versus sleeping/yielding during the diagnostic window.
     */
    double main_busy_percent = 0.0;

    if (elapsed_us > 0)
    {
        main_busy_percent =
            (static_cast<double>(diagnostic_busy_us) * 100.0) /
            static_cast<double>(elapsed_us);
    }

    const UBaseType_t stack_high_water =
        uxTaskGetStackHighWaterMark(nullptr);

    const CpuUsageSnapshot cpu =
        read_cpu_usage_snapshot();

    if (cpu.valid)
    {
        ESP_LOGI(
            TAG,
            "SYSTEM: state=%s CPU0=%.1f%% CPU1=%.1f%% TOTAL=%.1f%% "
            "main_busy=%.1f%% loops=%u stack_free_min=%u heap_free=%u",
            system_state_name(system_state),
            cpu.core0_percent,
            cpu.core1_percent,
            cpu.total_percent,
            main_busy_percent,
            static_cast<unsigned>(diagnostic_loop_count),
            static_cast<unsigned>(stack_high_water),
            static_cast<unsigned>(esp_get_free_heap_size())
        );
    }
    else
    {
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
        ESP_LOGI(
            TAG,
            "SYSTEM: state=%s CPU=BASELINING main_busy=%.1f%% loops=%u "
            "stack_free_min=%u heap_free=%u",
            system_state_name(system_state),
            main_busy_percent,
            static_cast<unsigned>(diagnostic_loop_count),
            static_cast<unsigned>(stack_high_water),
            static_cast<unsigned>(esp_get_free_heap_size())
        );
#else
        ESP_LOGW(
            TAG,
            "SYSTEM: state=%s CPU=N/A main_busy=%.1f%% loops=%u "
            "stack_free_min=%u heap_free=%u | "
            "Enable CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS",
            system_state_name(system_state),
            main_busy_percent,
            static_cast<unsigned>(diagnostic_loop_count),
            static_cast<unsigned>(stack_high_water),
            static_cast<unsigned>(esp_get_free_heap_size())
        );
#endif
    }

    diagnostic_window_started_us = current_us;
    diagnostic_busy_us = 0;
    diagnostic_loop_count = 0;
}

/* =========================================================
 * Shared IR sensor
 *
 * GPIO7 is used for:
 * 1. Reminder acknowledgement
 * 2. Pomodoro double-tap gesture
 * 3. Healing dock-presence gate
 *
 * A stable-state filter prevents short gestures from changing
 * the healing dock state.
 * ========================================================= */

static constexpr gpio_num_t SHARED_IR_PIN = GPIO_NUM_7;
static constexpr bool SHARED_IR_ACTIVE_LOW = true;
#define DOCK_STABLE_TIME_MS (static_cast<uint64_t>(tune_u(TuneId::IR_DOCK_STABLE_MS)))

static bool dock_filter_initialized = false;
static bool dock_candidate_state = false;
static bool dock_reported_state = false;
static uint64_t dock_candidate_since_ms = 0;

/*
 * IR-driven scheduling.
 *
 * Raw IR reads remain cheap and frequent. Heavier consumption/Pomodoro work
 * is only serviced when the sensor changes or while the dock stability filter
 * is still settling.
 */
static bool ir_activity_pending = false;
static bool dock_stability_pending = false;
static bool last_raw_ir_docked = false;
static uint32_t dock_ir_edges = 0;   // raw sensor changes since boot (FR-ERR-06, E10)
static uint64_t last_ir_poll_ms = 0;

#define IR_POLL_INTERVAL_MS (tune_u(TuneId::IR_POLL_MS))
#define IDLE_DISPLAY_INTERVAL_MS (tune_u(TuneId::DISPLAY_IDLE_REFRESH_MS))
static constexpr uint32_t ACTION_LOG_DISPLAY_INTERVAL_MS = 50;
static constexpr uint32_t REMINDER_ENGINE_INTERVAL_MS = 100;
static constexpr uint32_t STATISTICS_INTERVAL_MS = 1000;

static uint64_t last_idle_display_ms = 0;
static uint64_t last_reminder_update_ms = 0;
static uint64_t last_statistics_update_ms = 0;

/*
 * Tracks the Action Log visibility edge so the display can immediately
 * redraw a clean home frame when the island finishes collapsing.
 */
static bool previous_action_log_visible = false;


/* =========================================================
 * Shared IR tap gesture detection
 *
 * 1 tap  : no action when idle
 * 2 taps : Pomodoro toggle
 * 3 taps : Demo mode start/stop (development build only)
 *
 * IMPORTANT:
 * The Pomodoro action is delayed until the triple-tap window closes.
 * Otherwise the second tap would start Pomodoro before a third tap could
 * be recognized as the demo gesture.
 * ========================================================= */

static uint8_t ir_tap_count = 0;
static uint64_t ir_first_tap_ms = 0;
static uint64_t ir_last_tap_ms = 0;

#define IR_MULTI_TAP_MIN_MS (static_cast<uint64_t>(tune_u(TuneId::IR_TAP_MIN_MS)))
#define IR_MULTI_TAP_MAX_GAP_MS (static_cast<uint64_t>(tune_u(TuneId::IR_TAP_GAP_MS)))
#define IR_MULTI_TAP_TOTAL_WINDOW_MS (static_cast<uint64_t>(tune_u(TuneId::IR_TAP_WINDOW_MS)))

static uint64_t application_millis()
{
    return static_cast<uint64_t>(
        esp_timer_get_time() / 1000ULL
    );
}


static bool read_shared_ir_docked()
{
    const int level = gpio_get_level(SHARED_IR_PIN);

    return SHARED_IR_ACTIVE_LOW
        ? level == 0
        : level == 1;
}

static void initialize_shared_ir_dock_state()
{
    const bool current_docked = read_shared_ir_docked();

    dock_filter_initialized = true;
    dock_candidate_state = current_docked;
    dock_reported_state = current_docked;
    last_raw_ir_docked = current_docked;
    dock_candidate_since_ms = application_millis();
    dock_stability_pending = false;
    ir_activity_pending = false;

    audio_manager_set_dock_state(current_docked);
    bottle_calibration_set_docked(current_docked);
    consumption_tracker_set_docked(current_docked);

    ESP_LOGI(
        TAG,
        "Initial shared IR dock state: %s",
        current_docked ? "DOCKED" : "UNDOCKED"
    );
}

static bool update_shared_ir_dock_state()
{
    const uint64_t current_ms = application_millis();

    if (
        current_ms - last_ir_poll_ms <
        IR_POLL_INTERVAL_MS
    )
    {
        return false;
    }

    last_ir_poll_ms = current_ms;

    const bool sampled_docked = read_shared_ir_docked();

    if (!dock_filter_initialized)
    {
        initialize_shared_ir_dock_state();
        return false;
    }

    if (sampled_docked != last_raw_ir_docked)
    {
        last_raw_ir_docked = sampled_docked;
        ++dock_ir_edges;
        ir_activity_pending = true;
    }

    if (sampled_docked != dock_candidate_state)
    {
        dock_candidate_state = sampled_docked;
        dock_candidate_since_ms = current_ms;
        dock_stability_pending = true;
        return false;
    }

    if (dock_candidate_state == dock_reported_state)
    {
        dock_stability_pending = false;
        return false;
    }

    if (
        current_ms - dock_candidate_since_ms <
        DOCK_STABLE_TIME_MS
    )
    {
        dock_stability_pending = true;
        return false;
    }

    dock_reported_state = dock_candidate_state;
    dock_stability_pending = false;
    ir_activity_pending = true;

    action_log_show_bottle(
        dock_reported_state
            ? "Docked"
            : "Undocked"
    );

    audio_manager_set_dock_state(dock_reported_state);
    bottle_calibration_set_docked(dock_reported_state);
    consumption_tracker_set_docked(dock_reported_state);

    ESP_LOGI(
        TAG,
        "Stable shared IR dock state: %s",
        dock_reported_state ? "DOCKED" : "UNDOCKED"
    );

    return true;
}

/* =========================================================
 * Reminder and Pomodoro JSON
 * ========================================================= */

/* Factory default configuration: used on the first power-on and whenever no valid saved
 * configuration exists. Edited in the Console (Reminders > Default configuration), which
 * writes main/assets/default_config.json; the file is embedded at build time. */
extern const char default_config_json_start[] asm("_binary_default_config_json_start");
static const char* const REMINDER_JSON = default_config_json_start;

/* =========================================================
 * Reminder trigger callback
 * ========================================================= */

/* The config's "sound" for this reminder (a user upload, 1000..9999), 0 = built-in tone. */
static uint16_t reminder_user_sound(ReminderType type, int item_index)
{
    switch (type)
    {
        case ReminderType::HYDRATION:
        case ReminderType::STRETCH:
        case ReminderType::EYE:
        case ReminderType::WALK:
        {
            const ReminderConfig* c = reminder_engine_get_config(type);
            return c ? c->sound : 0;
        }
        case ReminderType::MEDICATION:
        {
            const MedicationConfig* c = reminder_engine_get_medication_config();
            return (c && item_index >= 0 && item_index < static_cast<int>(c->medicine_count)) ? c->medicines[item_index].sound : 0;
        }
        case ReminderType::CUSTOM:
        {
            const CustomReminderConfig* c = reminder_engine_get_custom_config();
            return (c && item_index >= 0 && item_index < static_cast<int>(c->event_count)) ? c->events[item_index].sound : 0;
        }
        case ReminderType::BOTTLE_CLEAN:
        {
            const BottleCleanConfig* c = reminder_engine_get_bottle_clean_config();
            return c ? c->sound : 0;
        }
        default:
            return 0;
    }
}

static void on_reminder_triggered(
    ReminderType type,
    int item_index,
    int schedule_index
)
{
    ESP_LOGI(
        TAG,
        "Reminder triggered: type=%d item=%d schedule=%d",
        static_cast<int>(type),
        item_index,
        schedule_index
    );

    /*
     * Meditation uses track 22 as looping background music for the
     * complete meditation reminder duration. Other reminder types
     * use their normal announcement tone.
     */
    if (type == ReminderType::MEDITATION && reminder_engine_meditation_is_chakra())
    {
        /* Chakra session: no background music; the mantra plays on each exhale (aura_ui). */
    }
    else if (type == ReminderType::SADHANA)
    {
        /* Sadhana session: no tone; its mantra starts the session (aura_ui). */
    }
    else if (type == ReminderType::MEDITATION)
    {
        audio_manager_start_meditation();
    }
    else
    {
        audio_manager_play_reminder_sound(type, reminder_user_sound(type, item_index));
    }

#ifndef FROST_LEGACY_REMINDER_SCREENS
    /* FROST Aura faces and cards (aura_ui.cpp). */
    aura_ui_reminder_started(type, item_index, schedule_index);
#else
    switch (type)
    {
        case ReminderType::HYDRATION:
        {
            ESP_LOGI(
                TAG,
                "Showing hydration reminder"
            );

            display_show_hydration_reminder();

            break;
        }

        case ReminderType::STRETCH:
        {
            ESP_LOGI(
                TAG,
                "Showing stretch reminder"
            );

            display_show_stretch_reminder();

            break;
        }

        case ReminderType::EYE:
        {
            ESP_LOGI(
                TAG,
                "Showing eye reminder"
            );

            display_show_eye_reminder();

            break;
        }

        case ReminderType::WALK:
        {
            ESP_LOGI(
                TAG,
                "Showing walk reminder"
            );

            display_show_walk_reminder();

            break;
        }

        case ReminderType::BOTTLE_CLEAN:
        {
            ESP_LOGI(TAG, "Showing bottle-clean reminder");
            display_show_bottle_clean_reminder();
            break;
        }

        case ReminderType::MEDITATION:
        {
            ESP_LOGI(
                TAG,
                "Showing meditation reminder"
            );

            display_show_meditation_reminder();

            break;
        }

        case ReminderType::MEDICATION:
        {
            const MedicationConfig* medication_config =
                reminder_engine_get_medication_config();

            if (medication_config == nullptr)
            {
                ESP_LOGE(
                    TAG,
                    "Medication configuration is null"
                );

                break;
            }

            if (
                item_index < 0 ||
                item_index >=
                    static_cast<int>(
                        medication_config->medicine_count
                    )
            )
            {
                ESP_LOGE(
                    TAG,
                    "Invalid medication item index: %d",
                    item_index
                );

                break;
            }

            const MedicationItem& medicine =
                medication_config->medicines[
                    item_index
                ];

            ESP_LOGI(
                TAG,
                "Medication: %s, dose index: %d",
                medicine.label,
                schedule_index
            );

            display_show_medication_reminder(
                medicine.label,
                medicine.text_x,
                medicine.text_y,
                medicine.text_size,
                medicine.text_color,
                medicine.text_align,
                medicine.text_width
            );

            break;
        }

        case ReminderType::CUSTOM:
        {
            const CustomReminderConfig* custom_config =
                reminder_engine_get_custom_config();

            if (custom_config == nullptr)
            {
                ESP_LOGE(
                    TAG,
                    "Custom reminder configuration is null"
                );

                break;
            }

            if (
                item_index < 0 ||
                item_index >=
                    static_cast<int>(
                        custom_config->event_count
                    )
            )
            {
                ESP_LOGE(
                    TAG,
                    "Invalid custom event index: %d",
                    item_index
                );

                break;
            }

            const CustomEvent& event =
                custom_config->events[
                    item_index
                ];

            ESP_LOGI(
                TAG,
                "Custom reminder: %s",
                event.label
            );

            display_show_custom_reminder(
                event.label,
                event.text_x,
                event.text_y,
                event.text_size,
                event.text_color,
                event.text_align,
                event.text_width
            );

            break;
        }

        default:
        {
            ESP_LOGW(
                TAG,
                "Unknown reminder type: %d",
                static_cast<int>(type)
            );

            break;
        }
    }
#endif
}

/* =========================================================
 * Reminder finished callback
 * ========================================================= */

static void on_reminder_finished(
    ReminderType type,
    int item_index,
    int schedule_index
)
{
    ESP_LOGI(
        TAG,
        "Reminder finished: type=%d item=%d schedule=%d",
        static_cast<int>(type),
        item_index,
        schedule_index
    );

    if (type == ReminderType::MEDITATION)
    {
        audio_manager_stop_meditation();
    }

    aura_ui_reminder_finished(type, item_index, schedule_index);

    /*
     * A reminder may have covered the Pomodoro break screen.
     * Force Pomodoro to redraw after the reminder finishes.
     */
    pomodoro_force_redraw();
}

/* =========================================================
 * Load configuration
 * ========================================================= */

/* One line per reminder type so a sync from the web app can be checked in the log. */
static void log_reminder_schedule(const char* json_text)
{
    aura_ui_apply_json(json_text);
    static const ReminderType standard[] = {ReminderType::HYDRATION, ReminderType::STRETCH, ReminderType::EYE, ReminderType::WALK};
    static const char* const names[] = {"hydration", "stretch", "eye", "walk"};
    for (int i = 0; i < 4; ++i)
    {
        const ReminderConfig* c = reminder_engine_get_config(standard[i]);
        if (c == nullptr) continue;
        ESP_LOGI(TAG, "SCHEDULE %s: %s, %u times, %04d-%02u-%02u..%04d-%02u-%02u", names[i], c->enabled ? "on" : "off",
                 static_cast<unsigned>(c->absolute_time_count), c->start_date.year, c->start_date.month, c->start_date.day,
                 c->end_date.year, c->end_date.month, c->end_date.day);
    }
    if (const MeditationConfig* m = reminder_engine_get_meditation_config())
        ESP_LOGI(TAG, "SCHEDULE meditation: %s, %u sessions", m->enabled ? "on" : "off", static_cast<unsigned>(m->time_count));
    if (const MedicationConfig* m = reminder_engine_get_medication_config())
        ESP_LOGI(TAG, "SCHEDULE medication: %s, %u medicines", m->enabled ? "on" : "off", static_cast<unsigned>(m->medicine_count));
    if (const CustomReminderConfig* c = reminder_engine_get_custom_config())
        ESP_LOGI(TAG, "SCHEDULE custom: %s, %u events", c->enabled ? "on" : "off", static_cast<unsigned>(c->event_count));
    if (const BottleCleanConfig* b = reminder_engine_get_bottle_clean_config())
        ESP_LOGI(TAG, "SCHEDULE bottle clean: %s, every %u days at %02u:%02u", b->enabled ? "on" : "off",
                 static_cast<unsigned>(b->interval_days), b->time.hour, b->time.minute);
}

static bool apply_configuration_json(
    const char* json_text,
    const char* source_name
)
{
    if (json_text == nullptr)
    {
        return false;
    }

    char parser_error[160] = {};

    const bool parsed =
        reminder_config_parse_and_apply(
            json_text,
            parser_error,
            sizeof(parser_error)
        );

    if (!parsed)
    {
        ESP_LOGE(
            TAG,
            "Failed to parse %s configuration: %s",
            source_name,
            parser_error[0] != '\0'
                ? parser_error
                : "Unknown parser error"
        );

        return false;
    }

    log_reminder_schedule(json_text);
    pomodoro_force_redraw();

    ESP_LOGI(
        TAG,
        "%s configuration applied successfully",
        source_name
    );

    return true;
}

static bool load_startup_configuration()
{
    char* saved_json = nullptr;
    std::size_t saved_length = 0;

    const esp_err_t load_error =
        configuration_storage_load(
            &saved_json,
            &saved_length
        );

    if (load_error == ESP_OK)
    {
        ESP_LOGI(
            TAG,
            "Applying saved user configuration"
        );

        const bool applied =
            apply_configuration_json(
                saved_json,
                "saved user"
            );

        free(saved_json);

        if (applied)
        {
            return true;
        }

        /*
         * Saved JSON exists but is corrupted or incompatible.
         * Clear it so the same failure does not repeat every boot.
         */
        ESP_LOGW(
            TAG,
            "Saved configuration is invalid; clearing it"
        );
        errors_raise(err::CONFIG_CORRUPT, "saved configuration invalid");

        configuration_storage_clear();
    }
    else if (
        load_error != ESP_ERR_NVS_NOT_FOUND
    )
    {
        ESP_LOGW(
            TAG,
            "Could not load saved configuration: %s",
            esp_err_to_name(load_error)
        );
    }

    ESP_LOGI(
        TAG,
        "No valid saved configuration; applying default JSON"
    );

    return apply_configuration_json(
        REMINDER_JSON,
        "default"
    );
}

/* =========================================================
 * Validate system time
 * ========================================================= */

static bool system_time_is_valid()
{
    const time_t now =
        time(nullptr);

    struct tm time_info = {};

    localtime_r(
        &now,
        &time_info
    );

    const int current_year =
        time_info.tm_year + 1900;

    return current_year >= 2025;
}

static void log_system_time()
{
    const time_t now =
        time(nullptr);

    struct tm time_info = {};

    localtime_r(
        &now,
        &time_info
    );

    ESP_LOGI(
        TAG,
        "Current system time: %04d-%02d-%02d %02d:%02d:%02d",
        time_info.tm_year + 1900,
        time_info.tm_mon + 1,
        time_info.tm_mday,
        time_info.tm_hour,
        time_info.tm_min,
        time_info.tm_sec
    );

    if (!system_time_is_valid())
    {
        ESP_LOGW(
            TAG,
            "System time is invalid. Medication, custom and "
            "absolute reminders may not trigger correctly."
        );
    }
}

/* =========================================================
 * Reminder controls
 * ========================================================= */

static void acknowledge_current_reminder()
{
    if (!reminder_engine_has_active_reminder())
    {
        ESP_LOGI(
            TAG,
            "No active reminder to acknowledge"
        );

        return;
    }

    ESP_LOGI(
        TAG,
        "Acknowledging active reminder"
    );

    aura_ui_note_outcome(AuraOutcome::ACK);
    reminder_engine_acknowledge_active();
}

/*
 * Input behaviour:
 *
 * Active reminder:
 *     acknowledge reminder
 *
 * No active reminder:
 *     start or stop Pomodoro
 */
static void reset_ir_tap_gesture()
{
    ir_tap_count = 0;
    ir_first_tap_ms = 0;
    ir_last_tap_ms = 0;
}

static void on_acknowledgement_input()
{
    ir_activity_pending = true;

    /*
     * A real reminder always owns the IR input. Demo/Pomodoro gestures must
     * never delay or steal acknowledgement from an active reminder.
     */
    if (reminder_engine_has_active_reminder())
    {
        reset_ir_tap_gesture();
#if FROST_IR_ACKNOWLEDGES
        acknowledge_current_reminder();
#else
        ESP_LOGI(TAG, "IR tap ignored: answer with a sip or Done in the app");
#endif
        return;
    }

    const uint64_t now_ms = application_millis();

#if FROST_ENABLE_DEMO_MODE
    /*
     * While demo is already running, a fresh triple tap stops it.
     * Individual taps do not affect the currently displayed demo frame.
     */
#endif

    if (ir_tap_count == 0)
    {
        ir_tap_count = 1;
        ir_first_tap_ms = now_ms;
        ir_last_tap_ms = now_ms;

        ESP_LOGI(TAG, "IR gesture: tap 1");
        return;
    }

    const uint64_t gap_ms = now_ms - ir_last_tap_ms;

    /*
     * Reject acknowledgement-input bounce/noise without destroying the
     * current gesture.
     */
    if (gap_ms < IR_MULTI_TAP_MIN_MS)
    {
        ESP_LOGW(
            TAG,
            "IR gesture tap ignored as bounce: %llu ms",
            static_cast<unsigned long long>(gap_ms)
        );
        return;
    }

    /*
     * A tap arriving after the allowed gap begins a new gesture.
     */
    if (gap_ms > IR_MULTI_TAP_MAX_GAP_MS ||
        now_ms - ir_first_tap_ms > IR_MULTI_TAP_TOTAL_WINDOW_MS)
    {
        ir_tap_count = 1;
        ir_first_tap_ms = now_ms;
        ir_last_tap_ms = now_ms;

        ESP_LOGI(TAG, "IR gesture restarted with tap 1");
        return;
    }

    ++ir_tap_count;
    ir_last_tap_ms = now_ms;

    ESP_LOGI(
        TAG,
        "IR gesture: tap %u",
        static_cast<unsigned>(ir_tap_count)
    );

#if FROST_ENABLE_DEMO_MODE
    if (ir_tap_count >= 3)
    {
        reset_ir_tap_gesture();

        if (demo_mode_is_active())
        {
            ESP_LOGI(TAG, "Triple tap: stopping demo mode");
            demo_mode_stop();
        }
        else
        {
            /*
             * Do not let a development demo take ownership while another
             * important subsystem is already active.
             */
            if (bottle_calibration_is_active() ||
                ota_manager_is_busy() || audio_upload_is_busy() ||
                consumption_tracker_screen_active() ||
                pomodoro_is_running())
            {
                ESP_LOGW(
                    TAG,
                    "Triple tap ignored: another subsystem owns the UI"
                );
                return;
            }

            ESP_LOGI(TAG, "Triple tap: starting demo mode");
            demo_mode_start();
        }

        return;
    }
#endif
}

#if FROST_ENABLE_DEMO_MODE
/*
 * Applies a demo request from the serial console or BLE (set on another
 * task) here in the main loop, with the same guards as the triple tap.
 */
static void apply_demo_request()
{
    const DemoRequest request = demo_mode_take_request();

    if (request == DemoRequest::NONE)
    {
        return;
    }

    if (request == DemoRequest::STOP)
    {
        demo_mode_stop();
        return;
    }

    if (bottle_calibration_is_active() ||
        ota_manager_is_busy() || audio_upload_is_busy() ||
        consumption_tracker_screen_active() ||
        pomodoro_is_running() ||
        reminder_engine_has_active_reminder() ||
        system_state == SystemState::SERVICE_ERROR)
    {
        ESP_LOGW(TAG, "Demo request ignored: another subsystem owns the UI (state %s)",
                 system_state_name(system_state));
        return;
    }

    if (request == DemoRequest::START_GALLERY)
    {
        demo_mode_start_gallery();
    }
    else if (request == DemoRequest::START_JOURNEY)
    {
        demo_mode_start_journey();
    }
    else if (request == DemoRequest::PLAY_LIVE)
    {
        demo_mode_play_live();
    }
    else if (request == DemoRequest::EOL_PATTERN)
    {
        demo_mode_show_pattern();
    }
    else
    {
        demo_mode_start();
    }
}
#endif

static void update_ir_tap_gesture()
{
    if (ir_tap_count == 0)
    {
        return;
    }

    const uint64_t now_ms = application_millis();

    /*
     * Once two taps are present, wait one full inter-tap gap for a possible
     * third tap. If none arrives, it is a genuine Pomodoro double tap.
     */
    if (ir_tap_count == 2 &&
        now_ms - ir_last_tap_ms > IR_MULTI_TAP_MAX_GAP_MS)
    {
        reset_ir_tap_gesture();

#if FROST_ENABLE_DEMO_MODE
        if (demo_mode_is_active())
        {
            ESP_LOGI(TAG, "Double tap ignored while demo mode is active");
            return;
        }
#endif

#if FROST_ENABLE_IR_DOUBLE_TAP
        ESP_LOGI(TAG, "IR double tap: toggling Pomodoro");
        pomodoro_toggle();
#else
        ESP_LOGI(TAG, "IR double tap: Pomodoro gesture disabled");
#endif
        return;
    }

    /*
     * A lone tap simply expires. This preserves the existing behaviour where
     * one idle tap does not start a feature.
     */
    if (ir_tap_count == 1 &&
        now_ms - ir_last_tap_ms > IR_MULTI_TAP_MAX_GAP_MS)
    {
        ESP_LOGI(TAG, "IR single tap expired");
        reset_ir_tap_gesture();
        return;
    }

    if (now_ms - ir_first_tap_ms > IR_MULTI_TAP_TOTAL_WINDOW_MS)
    {
        reset_ir_tap_gesture();
    }
}

static void snooze_current_reminder()
{
    if (!reminder_engine_has_active_reminder())
    {
        ESP_LOGI(
            TAG,
            "No active reminder to snooze"
        );

        return;
    }

    ESP_LOGI(
        TAG,
        "Snoozing active reminder"
    );

    if (reminder_engine_get_active_type() == ReminderType::MEDICATION) aura_ui_note_outcome(AuraOutcome::SNOOZE);
    reminder_engine_snooze_active();
}

static void dismiss_current_reminder()
{
    if (!reminder_engine_has_active_reminder())
    {
        ESP_LOGI(
            TAG,
            "No active reminder to dismiss"
        );

        return;
    }

    ESP_LOGI(
        TAG,
        "Dismissing active reminder"
    );

    aura_ui_note_outcome(AuraOutcome::CANCEL);
    reminder_engine_cancel_active();
}

/* =========================================================
 * Apply Bluetooth JSON
 * ========================================================= */

static bool apply_bluetooth_json(
    const char* json_text,
    std::size_t json_length
)
{
    if (
        json_text == nullptr ||
        json_length == 0
    )
    {
        ESP_LOGE(
            TAG,
            "Bluetooth JSON is empty"
        );

        return false;
    }

    ESP_LOGI(
        TAG,
        "Applying Bluetooth JSON, size=%u bytes",
        static_cast<unsigned int>(
            json_length
        )
    );

    char parser_error[160] = {};

    const bool applied =
        reminder_config_parse_and_apply(
            json_text,
            parser_error,
            sizeof(parser_error)
        );

    if (!applied)
    {
        ESP_LOGE(
            TAG,
            "Bluetooth JSON rejected: %s",
            parser_error[0] != '\0'
                ? parser_error
                : "Unknown parser error"
        );

        return false;
    }

    /* A new configuration may carry a default volume. Preserve a volume
     * explicitly chosen with SET VOLUME across configuration syncs. */
    bluetooth_restore_saved_volume();
    log_reminder_schedule(json_text);

     const esp_err_t save_error =
        configuration_storage_save(
            json_text,
            json_length
        );

    if (save_error != ESP_OK)
    {
        ESP_LOGE(
            TAG,
            "Configuration applied but could not be saved: %s",
            esp_err_to_name(save_error)
        );

        /*
         * Return false so Bluetooth can report that persistence failed.
         * The configuration is active now, but would be lost on reboot.
         */
        return false;
    }

    /*
     * JSON changes may include counter coordinates or colors.
     */
    pomodoro_force_redraw();

    /*
     * This path is used only for configuration received from the app over
     * BLE. Show the confirmation only after the JSON was successfully parsed,
     * applied and persisted in NVS. Startup/default configuration loading
     * therefore does not generate this Action Log notification.
     */
    action_log_show_configuration_updated();

    ESP_LOGI(
        TAG,
        "Bluetooth configuration applied"
    );

    return true;
}

static constexpr char DND_NVS_NAMESPACE[] = "frost_dnd";
static constexpr char DND_NVS_KEY[] = "enabled";

static bool load_dnd_state()
{
    nvs_handle_t handle = 0;
    if (nvs_open(DND_NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK)
        return false;
    uint8_t value = 0;
    const esp_err_t err = nvs_get_u8(handle, DND_NVS_KEY, &value);
    nvs_close(handle);
    return err == ESP_OK && value != 0;
}

static bool save_dnd_state(bool enabled)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(DND_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) return false;
    err = nvs_set_u8(handle, DND_NVS_KEY, enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err == ESP_OK;
}

static void apply_dnd_state(bool enabled)
{
    reminder_engine_set_dnd(enabled);
    display_set_dnd_indicator(enabled);

    // If DND is switched on while a non-medication reminder is visible,
    // stop it immediately. Medication is always allowed.
    if (enabled && reminder_engine_has_active_reminder() &&
        reminder_engine_get_active_type() != ReminderType::MEDICATION)
    {
        reminder_engine_cancel_active();
    }

    last_idle_display_ms = 0;
    ESP_LOGI(TAG, "DND %s", enabled ? "ON" : "OFF");
}

/* =========================================================
 * Initialize NVS
 * ========================================================= */

static bool nvs_was_erased = false;

/* FR-ERR-06: E10 (dock sensor stuck) and E34 (dock sensor and scale disagree). */
static DockCheck dock_check;

static void update_dock_check(uint64_t now_ms)
{
    const ScaleCalibration calibration = scale_get_calibration();
    float weight_g = 0.0f;
    if (!dock_filter_initialized || scale_failures != 0 || !calibration.valid ||
        bottle_calibration_is_active() || !scale_last_weight_g(weight_g))
    {
        dock_check.reset();
        return;
    }
    DockSample sample;
    sample.ir_docked = dock_reported_state;
    sample.ir_edges = dock_ir_edges;
    sample.weight_g = weight_g;
    sample.empty_bottle_g = calibration.empty_bottle_g;
    dock_check.sample(sample, now_ms);
}

/*
 * Turn the health counters into error codes (frost_errors) and return the
 * STOP code to show, 0 if none. Called at boot and every SERVICE_CHECK_INTERVAL_MS.
 */
static uint8_t refresh_health_errors()
{
    errors_set(err::SCALE_FAIL, scale_failures >= SCALE_FAIL_LIMIT);
    errors_set(err::RTC_MISSING, rtc_failures >= RTC_FAIL_LIMIT);
    errors_set(err::AUDIO_NO_REPLY, audio_failures >= AUDIO_FAIL_LIMIT);
    errors_set(err::WIFI_RADIO, wifi_manager_driver_init_failed());
    errors_set(err::BT_RADIO, bluetooth_controller_init_failed());

    /* Badges. Time before 2025 means the clock was never set. */
    errors_set(err::RTC_TIME_INVALID, rtc_failures < RTC_FAIL_LIMIT && time(nullptr) < 1735689600);
    errors_set(err::BOTTLE_NOT_CALIBRATED, scale_failures < SCALE_FAIL_LIMIT && !scale_get_calibration().valid);

    /* FR-ERR-06: parts without a direct self-test. */
    errors_set(err::RTC_POWER_LOST, rtc_failures == 0 && rtc_ds3231_power_lost(), "clock had no power, coin cell");
    errors_set(err::SD_CARD, dfplayer_card_fault(), "card missing or files not found");
    errors_set(err::AUDIO_BUSY_STUCK, dfplayer_busy_stuck(), "BUSY pin does not follow the player");
    errors_set(err::IR_STUCK, dock_check.sensor_stuck(), "bottle moved, sensor did not change");
    errors_set(err::DOCK_MISMATCH, dock_check.mismatch(), "dock sensor and scale disagree");

    /* Low internal RAM, with hysteresis: raise under 16 KB, clear above 24 KB. */
    const size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (free_internal < 16 * 1024) errors_raise(err::LOW_MEMORY, "internal heap under 16 KB");
    else if (free_internal > 24 * 1024) errors_clear(err::LOW_MEMORY);

    return errors_top_stop();
}

static bool initialize_nvs()
{
    esp_err_t error =
        nvs_flash_init();

    if (
        error == ESP_ERR_NVS_NO_FREE_PAGES ||
        error == ESP_ERR_NVS_NEW_VERSION_FOUND
    )
    {
        ESP_LOGW(
            TAG,
            "NVS requires erase and reinitialization"
        );

        error =
            nvs_flash_erase();
        nvs_was_erased = true;

        if (error != ESP_OK)
        {
            ESP_LOGE(
                TAG,
                "NVS erase failed: %s",
                esp_err_to_name(error)
            );

            return false;
        }

        error =
            nvs_flash_init();
    }

    if (error != ESP_OK)
    {
        ESP_LOGE(
            TAG,
            "NVS initialization failed: %s",
            esp_err_to_name(error)
        );

        return false;
    }

    ESP_LOGI(
        TAG,
        "NVS initialized"
    );

    return true;
}

/* =========================================================
 * Initialize RTC
 * ========================================================= */

static void initialize_rtc()
{
    const esp_err_t init_error =
        rtc_ds3231_init();

    if (init_error != ESP_OK)
    {
        ESP_LOGE(
            TAG,
            "DS3231 initialization failed: %s",
            esp_err_to_name(init_error)
        );

        ESP_LOGW(
            TAG,
            "BLE can start, but SET time will fail until RTC is available"
        );

        return;
    }

    ESP_LOGI(
        TAG,
        "DS3231 initialized"
    );

    const esp_err_t sync_error =
        rtc_ds3231_sync_system_time();

    if (sync_error != ESP_OK)
    {
        ESP_LOGW(
            TAG,
            "Initial RTC synchronization failed: %s",
            esp_err_to_name(sync_error)
        );

        ESP_LOGW(
            TAG,
            "Send SET YYYY-MM-DD HH:MM:SS through BLE"
        );

        return;
    }

    ESP_LOGI(
        TAG,
        "ESP32 system time synchronized from DS3231"
    );
}

/* =========================================================
 * Initialize Bluetooth
 * ========================================================= */

static void initialize_bluetooth()
{
    const esp_err_t bluetooth_error =
        bluetooth_init(
            apply_bluetooth_json
        );

    if (bluetooth_error != ESP_OK)
    {
        ESP_LOGE(
            TAG,
            "Bluetooth initialization failed: %s",
            esp_err_to_name(
                bluetooth_error
            )
        );

        return;
    }

    ESP_LOGI(
        TAG,
        "Bluetooth ready; advertising as %s",
        bluetooth_get_device_name()
    );
}

/* =========================================================
 * Application entry point
 * ========================================================= */

extern "C" void app_main()
{
    /* NFR-CON-01: must exist before any task that touches engine state starts. */
    engine_lock_init();

    ESP_LOGI(
        TAG,
        "================================"
    );

    ESP_LOGI(
        TAG,
        "Starting FROST firmware"
    );

    ESP_LOGI(
        TAG,
        "================================"
    );

    /* -----------------------------------------------------
     * Initialize NVS
     * ----------------------------------------------------- */

    if (!initialize_nvs())
    {
        return;
    }

    /* Macros (frost_tune): saved tuning values, before anything reads them. */
    tune_init();

    /* Error codes (docs/ERROR_CODES.md): reset reason, crash loop, rollback. */
    errors_init();

    /* Shared SD card board: SD/DFPlayer supply on, card lines on the DFPlayer. */
    sd_share_board_init();
    if (nvs_was_erased) errors_raise(err::NVS_ERASED, "NVS erased at boot");
#if CONFIG_SPIRAM
    if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) == 0) errors_raise(err::PSRAM_FAIL, "PSRAM not found");
#endif

    const esp_err_t onboarding_result = onboarding_init();
    if (onboarding_result != ESP_OK)
    {
        ESP_LOGE(TAG,"Onboarding init failed: %s",esp_err_to_name(onboarding_result));
        return;
    }

    // Restore the RTC date before any daily counters read or compare NVS dates.
    initialize_rtc();

    /* Mount SPIFFS and load the rolling 30-day statistics history. */
    const esp_err_t history_result = statistics_history_init();
    if (history_result != ESP_OK)
    {
        ESP_LOGE(TAG, "Statistics history initialization failed: %s",
                 esp_err_to_name(history_result));
        errors_raise(err::STATS_STORAGE, esp_err_to_name(history_result));
        /* Continue: today's NVS statistics still work. */
    }

    /* -----------------------------------------------------
     * Initialize HX711 scale and bottle calibration
     * ----------------------------------------------------- */

    const esp_err_t scale_result = scale_init();

    if (scale_result != ESP_OK)
    {
        ESP_LOGE(
            TAG,
            "Scale initialization failed: %s",
            esp_err_to_name(scale_result)
        );
    }

    bottle_calibration_init();

    const esp_err_t consumption_result = consumption_tracker_init();
    if (consumption_result != ESP_OK)
    {
        ESP_LOGE(
            TAG,
            "Consumption tracker initialization failed: %s",
            esp_err_to_name(consumption_result)
        );
    }



  /* -----------------------------------------------------
     * Initialize Bluetooth
     * ----------------------------------------------------- */

    initialize_bluetooth();

    /* -----------------------------------------------------
     * Initialize display
     * ----------------------------------------------------- */

    if (!display_init())
    {
        ESP_LOGE(
            TAG,
            "Display initialization failed"
        );
        errors_raise(err::DISPLAY_FAIL, "display_init failed");

        return;
    }

    /* Always show the FROST logo first. */
    display_show_frost_logo();

    /* -----------------------------------------------------
     * Initialize DFPlayer/audio manager
     * ----------------------------------------------------- */

    const esp_err_t audio_result =
        audio_manager_init();

    if (audio_result != ESP_OK)
    {
        ESP_LOGE(
            TAG,
            "Audio initialization failed: %s",
            esp_err_to_name(audio_result)
        );
    }
    else
    {
        /* Play the welcome note while the FROST logo remains visible. */
        bluetooth_restore_saved_volume();
        vTaskDelay(pdMS_TO_TICKS(200));
        audio_manager_play_welcome();
    }

    /* Keep the logo visible during the welcome sequence. */
    vTaskDelay(pdMS_TO_TICKS(2500));

    /* Show onboarding only after logo + welcome on an unbound device. */
    if (onboarding_blocks())
    {
        display_show_onboarding_qr();
    }

    /* -----------------------------------------------------
     * Initialize engines
     * ----------------------------------------------------- */

    reminder_engine_init();
    pomodoro_init();

    const bool saved_dnd_enabled = load_dnd_state();
    apply_dnd_state(saved_dnd_enabled);

#if FROST_ENABLE_DEMO_MODE
    demo_mode_init();
    aura_ui_init();
    demo_mode_start_console_listener();
#endif

    reminder_engine_set_trigger_callback(
        on_reminder_triggered
    );

    reminder_engine_set_finished_callback(
        on_reminder_finished
    );

    /* -----------------------------------------------------
     * Initialize acknowledgement/Pomodoro input
     * ----------------------------------------------------- */

    AcknowledgementInputConfig acknowledgement_config;

    acknowledgement_config.gpio =
        SHARED_IR_PIN;

    acknowledgement_config.active_low =
        true;

    acknowledgement_config.debounce_ms =
        50;

    const esp_err_t acknowledgement_error =
        acknowledgement_input_init(
            acknowledgement_config,
            on_acknowledgement_input
        );

    if (acknowledgement_error != ESP_OK)
    {
        ESP_LOGE(
            TAG,
            "Acknowledgement input initialization failed: %s",
            esp_err_to_name(
                acknowledgement_error
            )
        );
    }
    else
    {
        initialize_shared_ir_dock_state();
    }

    /* -----------------------------------------------------
     * Load default JSON
     * ----------------------------------------------------- */

    if (!load_startup_configuration())
    {
        ESP_LOGE(
            TAG,
            "No valid configuration could be loaded"
        );
    }

    /* JSON has its own default volume; keep the user's saved choice. */
    if (audio_result == ESP_OK)
    {
        bluetooth_restore_saved_volume();
    }

    /* -----------------------------------------------------
     * Initialize action log, Wi-Fi and OTA
     * ----------------------------------------------------- */

    action_log_init();

    const esp_err_t wifi_result = wifi_manager_init();
    if (wifi_result != ESP_OK)
    {
        ESP_LOGE(TAG, "Wi-Fi manager initialization failed: %s", esp_err_to_name(wifi_result));
    }

    const esp_err_t ota_result = ota_manager_init();
    if (ota_result != ESP_OK)
    {
        ESP_LOGE(TAG, "OTA manager initialization failed: %s", esp_err_to_name(ota_result));
    }

  

    /* -----------------------------------------------------
     * Show current time in logs
     * ----------------------------------------------------- */

    log_system_time();

    ESP_LOGI(
        TAG,
        "Entering main loop"
    );

    /* -----------------------------------------------------
     * Main loop
     * ----------------------------------------------------- */

    state_entered_ms = application_millis();
    diagnostic_window_started_us =
        static_cast<uint64_t>(esp_timer_get_time());

    // Take an initial measurement before entering the screen state machine.
    // A failed scale sample is retried on subsequent checks.
    scale_failures = scale_is_healthy() ? 0 : FAIL_COUNT_CAP;
#ifdef FROST_IGNORE_RTC_ERROR
    // Bench-test builds only: a missing DS3231 does not raise service error E02.
    rtc_failures = 0;
    ESP_LOGW(TAG, "FROST_IGNORE_RTC_ERROR build: RTC failures will not block the UI");
#else
    rtc_failures = rtc_ds3231_is_healthy() ? 0 : FAIL_COUNT_CAP;
#endif
#ifdef FROST_IGNORE_AUDIO_ERROR
    // Bench-test builds only: no DFPlayer status reply does not raise service error E03.
    if (!dfplayer_is_healthy()) ESP_LOGW(TAG, "DFPlayer status query got no reply (ignored in this build)");
    audio_failures = 0;
    ESP_LOGW(TAG, "FROST_IGNORE_AUDIO_ERROR build: DFPlayer health failures will not block the UI");
#else
    audio_failures = dfplayer_is_healthy() ? 0 : FAIL_COUNT_CAP;
#endif
    if (onboarding_is_required()) errors_raise(err::NOT_PAIRED, "waiting for app pairing");
    service_error = refresh_health_errors();
    if (service_error != 0)
    {
        ESP_LOGW(TAG, "Initial service error E%02u (scale_failures=%u rtc_failures=%u audio_failures=%u)",
                 service_error, scale_failures, rtc_failures, audio_failures);
        display_show_service_error(service_error);
    }
    last_service_check_ms = application_millis();

#if FROST_ENABLE_DEMO_MODE && defined(FROST_DEMO_AUTOSTART)
    // Bench builds only: start the demo at boot instead of waiting for a triple tap.
    if (service_error == 0)
    {
        ESP_LOGW(TAG, "FROST_DEMO_AUTOSTART build: starting demo mode at boot");
        demo_mode_start();
    }
#endif

    system_state = determine_system_state();

    ESP_LOGI(
        TAG,
        "STATE: initial=%s",
        system_state_name(system_state)
    );

    while (true)
    {
        const uint64_t loop_started_us =
            static_cast<uint64_t>(
                esp_timer_get_time()
            );

        const time_t now =
            time(nullptr);

        const uint64_t check_ms = application_millis();
        /*
         * FR-OTA-03 health check: the loop is running, the display works and
         * no software crash was seen. Hardware faults do not undo an update.
         */
        ota_manager_health_tick(
            check_ms,
            !errors_is_active(err::DISPLAY_FAIL) &&
            !errors_is_active(err::CRASH_LOOP) &&
            !errors_is_active(err::LOW_MEMORY)
        );
        if (bluetooth_take_service_bypass_off_request())
        {
            service_bypass_until_ms = 0;
            ESP_LOGW(TAG, "Developer service bypass disabled");
            if (service_error) display_show_service_error(service_error);
        }
        if (bluetooth_take_service_bypass_on_request())
        {
            service_bypass_until_ms = check_ms + SERVICE_BYPASS_DURATION_MS;
            ESP_LOGW(TAG, "Developer service bypass active for 10 minutes; error E%02u still monitored", service_error);
            last_idle_display_ms = 0;
            if (service_error)
            {
                if (onboarding_blocks()) display_show_onboarding_qr();
                else display_show_home_clock(now);
            }
        }
        if (service_bypass_until_ms != 0 && check_ms >= service_bypass_until_ms)
        {
            service_bypass_until_ms = 0;
            ESP_LOGW(TAG, "Developer service bypass expired; error E%02u", service_error);
            if (service_error) display_show_service_error(service_error);
        }
        if (check_ms - last_service_check_ms >= SERVICE_CHECK_INTERVAL_MS)
        {
            last_service_check_ms = check_ms;
            // Avoid consuming a conversion owned by the calibration workflow.
            if (!bottle_calibration_is_active())
            {
                const bool good = scale_is_healthy();
                scale_failures = good ? 0 : static_cast<uint8_t>(scale_failures < FAIL_COUNT_CAP ? scale_failures + 1 : FAIL_COUNT_CAP);
            }
            const bool rtc_good = rtc_ds3231_is_healthy();
#ifdef FROST_IGNORE_RTC_ERROR
            (void)rtc_good;
            rtc_failures = 0;
#else
            rtc_failures = rtc_good ? 0 : static_cast<uint8_t>(rtc_failures < FAIL_COUNT_CAP ? rtc_failures + 1 : FAIL_COUNT_CAP);
#endif
            const bool audio_good = !dfplayer_card_available() || dfplayer_is_healthy();  // the card is with the ESP32 during audio upload
#ifdef FROST_IGNORE_AUDIO_ERROR
            if (!audio_good) ESP_LOGW(TAG, "DFPlayer status query got no reply (ignored in this build)");
            audio_failures = 0;
#else
            audio_failures = audio_good ? 0 : static_cast<uint8_t>(audio_failures < FAIL_COUNT_CAP ? audio_failures + 1 : FAIL_COUNT_CAP);
#endif
            // With a fault screen up the dock sensor is not read, so there is nothing to compare.
            if (service_error != 0 && !service_bypass_active(check_ms)) dock_check.reset();
            else update_dock_check(check_ms);
            const uint8_t new_error = refresh_health_errors();
            if (new_error != service_error)
            {
                ESP_LOGW(TAG, "Service error: E%02u -> E%02u", service_error, new_error);
                service_error = new_error;
                if (service_error && !service_bypass_active(check_ms)) display_show_service_error(service_error);
                else last_idle_display_ms = 0;
            }
        }
        /* Audio upload (BLE AUDIO:UPLOAD_*): card hand-over and the 2-minute idle stop.
         * Runs before the service-error gate so uploads work on a board with a fault screen. */
        audio_upload_service();

        if (service_error != 0 && !service_bypass_active(check_ms))
        {
            // Hardware recovery is checked above; no other screen may replace this one.
            // FR-REM-06: reminders that come due meanwhile are queued for later.
            engine_lock_take();
            update_reminder_hold(check_ms);
            reminder_engine_update(now);
            engine_lock_give();
            vTaskDelay(pdMS_TO_TICKS(MAIN_LOOP_PERIOD_MS));
            continue;
        }

        /*
         * NFR-CON-01: from here to the end of the iteration the main loop reads
         * and changes reminder engine, Pomodoro, statistics and configuration
         * state. The BLE JSON worker and BLE commands take the same lock, so a
         * new configuration is never applied halfway through an engine update.
         * Released before the delay below so waiting tasks get their turn.
         */
        engine_lock_take();

        if (bluetooth_take_bind_reset_request())
        {
            if (onboarding_reset_binding() == ESP_OK)
            {
                errors_raise(err::NOT_PAIRED, "binding reset");
                if (onboarding_blocks()) display_show_onboarding_qr();
                else last_idle_display_ms = 0;   // redraw home with the settings icon
            }
        }

        if (bluetooth_take_bind_ok_request())
        {
            if (onboarding_confirm_binding() == ESP_OK)
            {
                errors_clear(err::NOT_PAIRED);
                last_idle_display_ms = 0;   // redraw home without the settings icon
            }
        }

        if (bluetooth_take_reminder_ack_request())
        {
            acknowledge_current_reminder();
        }
        if (bluetooth_take_reminder_snooze_request())
        {
            snooze_current_reminder();
        }
        /*
         * FR-REM-05: a logged sip answers the reminder on screen, whatever
         * its type. FR-REM-04: with none on screen, a sip within 10 minutes
         * of one that ended unanswered still counts it as done.
         */
        if (consumption_tracker_take_sip())
        {
            if (reminder_engine_has_active_reminder() &&
                reminder_engine_get_active_type() == ReminderType::SADHANA)
            {
                // The bottle starts and pauses a Sadhana: a sip is logged but does not end it.
                ESP_LOGI(TAG, "Sip logged during Sadhana: the session goes on");
            }
            else if (reminder_engine_has_active_reminder())
            {
                ESP_LOGI(TAG, "Sip logged: answering the reminder on screen");
                acknowledge_current_reminder();
            }
            else
            {
                reminder_engine_answer_recent_miss();
            }
        }
        {
            uint32_t pause_minutes = 0;
            if (bluetooth_take_pause_request(&pause_minutes))
            {
                if (pause_minutes > 0 && reminder_engine_has_active_reminder() &&
                    reminder_engine_get_active_type() != ReminderType::MEDICATION)
                {
                    aura_ui_note_outcome(AuraOutcome::CANCEL);
                    reminder_engine_cancel_active();
                }
                reminder_engine_pause(pause_minutes);
            }
        }
        if (bluetooth_take_pomodoro_stop_request())
        {
            ESP_LOGI(TAG, "Pomodoro stopped from the app");
            pomodoro_stop();
        }
        if (const int cycles = bluetooth_take_pomodoro_start_request())
        {
            pomodoro_start_instant(static_cast<uint8_t>(cycles));
        }
        if (bluetooth_take_chakra_start_request())
        {
            ESP_LOGI(TAG, "Chakra session requested: %s",
                     reminder_engine_start_chakra_now() ? "queued" : "queue full");
        }
        if (aura_ui_take_chakra_done())
        {
            acknowledge_current_reminder();   // all breaths done: the habit counts as done
        }
        {
            int sadhana_index = -1;
            if (bluetooth_take_sadhana_start_request(&sadhana_index))
            {
                const int queued = reminder_engine_start_sadhana_now(sadhana_index);
                if (queued >= 0) ESP_LOGI(TAG, "Sadhana session requested: item %d queued", queued);
                else ESP_LOGW(TAG, "Sadhana session requested: none configured or queue full");
            }
            if (bluetooth_take_sadhana_reset_request())
            {
                sadhana_progress_reset();
            }
            if (aura_ui_take_sadhana_done(&sadhana_index))
            {
                // The session ran to the end: count the day, then acknowledge like any reminder.
                const SadhanaProgress p = sadhana_progress_record_done(sadhana_index, std::time(nullptr));
                const SadhanaConfig* sc = reminder_engine_get_sadhana_config();
                const uint16_t target = (sc && sadhana_index >= 0 && sadhana_index < static_cast<int>(sc->count))
                                            ? sc->items[sadhana_index].streak_days : 0;
                char caption[24];
                if (p.completed) std::snprintf(caption, sizeof(caption), "Sadhana done!");
                else if (target > 0) std::snprintf(caption, sizeof(caption), "Day %u of %u", p.done_days, target);
                else std::snprintf(caption, sizeof(caption), "Day %u done", p.done_days);
                aura_ui_set_sadhana_caption(caption);
                acknowledge_current_reminder();
            }
        }
        if (bluetooth_take_dnd_on_request())
        {
            if (save_dnd_state(true))
            {
                apply_dnd_state(true);
            }
            else
            {
                ESP_LOGE(TAG, "Could not persist DND ON state");
            }
        }

        if (bluetooth_take_dnd_off_request())
        {
            if (save_dnd_state(false))
            {
                apply_dnd_state(false);
            }
            else
            {
                ESP_LOGE(TAG, "Could not persist DND OFF state");
            }
        }

        const bool onboarding_active =
            onboarding_blocks();

        /*
         * Lightweight common services.
         *
         * These remain active in every state because they maintain
         * user input, Action Log lifetime, audio/DFPlayer servicing,
         * dock detection, and BLE calibration requests.
         */
        bool dock_state_changed = false;

        // The action log island over any screen (none during onboarding, where it would cover the QR code).
        display_island_tick(!onboarding_active);

        if (!onboarding_active)
        {
            action_log_update();
            acknowledgement_input_update();
            dock_state_changed = update_shared_ir_dock_state();
            // Sadhana starts on a lift and return of the bottle and pauses while it is off (FR-SAD-02, FR-SAD-13).
            aura_ui_set_dock(dock_filter_initialized, dock_reported_state);
            // Pomodoro: each focus lap starts on a lift and return, and pauses while the bottle is off (FR-POM-05/06).
            pomodoro_set_dock(dock_filter_initialized, dock_reported_state);
            // FR-HYD-15: the prompt shows only over the home clock or Pomodoro, never over a card or a session.
            if (dock_filter_initialized)
            {
                const SystemState screen_state = determine_system_state();
                bottle_away_update(application_millis(), dock_reported_state,
                                   screen_state == SystemState::IDLE || screen_state == SystemState::POMODORO);
            }

            // Good morning: first lift of the day 04:00-11:59, only over the idle screen.
            if (dock_state_changed && !dock_reported_state && system_state == SystemState::IDLE)
            {
                morning_greeting_note_lift(now);
            }

            if (ir_tap_count > 0 || ir_activity_pending)
            {
                update_ir_tap_gesture();
            }

#if FROST_ENABLE_DEMO_MODE
            apply_demo_request();
#endif

            audio_manager_update(now);
        }

        /*
         * BLE callbacks queue calibration commands. Execute those requests
         * only from app_main so display/HX711 ownership remains deterministic.
         */
        if (bluetooth_take_bottle_calibration_cancel_request())
        {
            ESP_LOGI(
                TAG,
                "Processing BLE bottle calibration cancel request"
            );

            bottle_calibration_cancel();
        }

        if (bluetooth_take_bottle_calibration_start_request())
        {
            ESP_LOGI(
                TAG,
                "Processing BLE bottle calibration start request"
            );

            if (!bottle_calibration_start())
            {
                ESP_LOGE(
                    TAG,
                    "Bottle calibration could not start"
                );
            }
        }

        update_reminder_hold(check_ms);

        /*
         * Resolve the current state before state-specific work.
         */
        SystemState requested_state =
            determine_system_state();

        if (requested_state != system_state)
        {
            transition_system_state(
                requested_state,
                "priority evaluation"
            );
        }

        switch (system_state)
        {
            case SystemState::SERVICE_ERROR:
                if (service_error) display_show_service_error(service_error);
                break;

            case SystemState::ONBOARDING:
            {
                reminder_engine_update(now);   // FR-REM-06: queued, shown after setup
                if (!onboarding_blocks())
                {
                    transition_system_state(
                        determine_system_state(),
                        "binding confirmed"
                    );

                    display_show_home_clock(now);
                    last_idle_display_ms = application_millis();
                }

                break;
            }

            case SystemState::CALIBRATION:
            {
                /*
                 * Calibration owns HX711 processing and the full display.
                 * Normal reminders, Pomodoro rendering, consumption updates,
                 * and statistics rollover work are suspended.
                 */
                consumption_tracker_set_enabled(false);

                bottle_calibration_update();
                reminder_engine_update(now);   // FR-REM-06: queued, shown after calibration

                if (!bottle_calibration_is_active())
                {
                    consumption_tracker_set_enabled(true);

                    transition_system_state(
                        SystemState::IDLE,
                        "calibration finished"
                    );
                }

                break;
            }

            case SystemState::OTA:
            {
                /*
                 * OTA runs in its own task. Keep this main task focused on
                 * the Action Log / progress arc and essential common services.
                 *
                 * Reminders keep being scheduled but are held in the queue
                 * (reminder_engine_set_hold) until OTA ends. Pomodoro,
                 * consumption processing and statistics maintenance pause.
                 */
                display_show_home_clock(now);
                reminder_engine_update(now);

                if (!ota_manager_is_busy())
                {
                    transition_system_state(
                        determine_system_state(),
                        "OTA finished"
                    );
                }

                break;
            }

            case SystemState::AUDIO_UPLOAD:
            {
                /*
                 * Audio transfer runs on core 1 (audio_upload.cpp). Like OTA, the
                 * progress arc owns the display and due reminders are queued.
                 */
                display_show_home_clock(now);
                reminder_engine_update(now);

                if (!audio_upload_is_busy())
                {
                    transition_system_state(
                        determine_system_state(),
                        "audio upload finished"
                    );
                }

                break;
            }

            case SystemState::REMINDER:
            {
                /*
                 * The reminder callback already owns the reminder screen.
                 * Continue updating the reminder engine for timeout,
                 * acknowledgement, snooze, and completion behavior.
                 */
                reminder_engine_update(now);
                aura_ui_reminder_update();

                /* FR-REM-05: keep weighing the bottle so a sip can answer this reminder. */
                consumption_tracker_set_enabled(true);
                consumption_tracker_set_docked(dock_reported_state);
                consumption_tracker_update();

                if (!reminder_engine_has_active_reminder())
                {
                    transition_system_state(
                        determine_system_state(),
                        "reminder finished"
                    );
                }

                break;
            }

            case SystemState::POMODORO:
            {
                const bool pomodoro_focus_active =
                    pomodoro_is_running() &&
                    pomodoro_get_state() ==
                        PomodoroState::FOCUS;

                reminder_engine_set_medication_only_activation(
                    pomodoro_focus_active
                );

                /*
                 * Keep reminder detection active during Pomodoro so the
                 * existing focus/break reminder rules remain unchanged.
                 */
                reminder_engine_update(now);

                if (reminder_engine_has_active_reminder())
                {
                    transition_system_state(
                        SystemState::REMINDER,
                        "reminder activated during Pomodoro"
                    );

                    break;
                }

                pomodoro_update();

                if (pomodoro_is_running())
                {
                    bool pomodoro_needs_redraw = false;
                    const bool focus_face = aura_ui_pomodoro_update(
                        pomodoro_get_state() == PomodoroState::FOCUS,
                        &pomodoro_needs_redraw
                    );
                    if (pomodoro_needs_redraw)
                    {
                        pomodoro_force_redraw();
                    }
                    if (!focus_face)
                    {
                        pomodoro_render_if_needed();
                    }
                }
                else
                {
                    transition_system_state(
                        SystemState::IDLE,
                        "Pomodoro stopped"
                    );
                }

                break;
            }

            case SystemState::CONSUMPTION:
            {
                /*
                 * Keep the consumption result screen as the display owner.
                 * Continue tracker processing so its timeout/state can finish.
                 */
                consumption_tracker_set_enabled(true);
                consumption_tracker_set_docked(dock_reported_state);
                consumption_tracker_update();
                reminder_engine_update(now);   // FR-REM-06: queued, shown after this screen

                if (consumption_tracker_screen_active())
                {
                    consumption_tracker_render_screen();
                }
                else
                {
                    transition_system_state(
                        determine_system_state(),
                        "consumption screen finished"
                    );
                }

                break;
            }

            case SystemState::DEMO:
            {
#if FROST_ENABLE_DEMO_MODE
                /*
                 * Real reminders continue to be evaluated during the demo.
                 * If one becomes active it immediately takes display/audio
                 * ownership because REMINDER has higher state priority.
                 */
                reminder_engine_set_medication_only_activation(false);

                const uint64_t current_ms = application_millis();

                if (
                    current_ms - last_reminder_update_ms >=
                    REMINDER_ENGINE_INTERVAL_MS
                )
                {
                    last_reminder_update_ms = current_ms;
                    reminder_engine_update(now);
                }

                if (reminder_engine_has_active_reminder())
                {
                    demo_mode_stop();

                    transition_system_state(
                        SystemState::REMINDER,
                        "real reminder interrupted demo"
                    );
                    break;
                }

                demo_mode_update();

                if (!demo_mode_is_active())
                {
                    transition_system_state(
                        determine_system_state(),
                        "demo finished"
                    );
                }
#else
                transition_system_state(
                    SystemState::IDLE,
                    "demo disabled at build time"
                );
#endif
                break;
            }

            case SystemState::IDLE:
            default:
            {
                const uint64_t current_ms =
                    application_millis();

                if (
                    current_ms - last_statistics_update_ms >=
                    STATISTICS_INTERVAL_MS
                )
                {
                    last_statistics_update_ms = current_ms;
                    user_statistics_update_day();
                }

                if (
                    current_ms - last_reminder_update_ms >=
                    REMINDER_ENGINE_INTERVAL_MS
                )
                {
                    last_reminder_update_ms = current_ms;

                    reminder_engine_set_medication_only_activation(false);
                    reminder_engine_update(now);
                }

                if (reminder_engine_has_active_reminder())
                {
                    transition_system_state(
                        SystemState::REMINDER,
                        "reminder activated"
                    );

                    break;
                }

                /*
                 * Service lap-mode scheduling while Pomodoro is stopped.
                 * pomodoro_update() detects whether the current RTC time is
                 * inside an enabled lap and auto-starts the first focus stage.
                 *
                 * This must run from IDLE because SystemState::POMODORO is
                 * entered only after pomodoro_is_running() becomes true.
                 */
                pomodoro_update();

                if (pomodoro_is_running())
                {
                    transition_system_state(
                        SystemState::POMODORO,
                        "scheduled Pomodoro lap activated"
                    );

                    break;
                }

                /*
                 * A bottle edge starts the tracker, but SETTLING and
                 * MEASURING continue after the IR flags clear.
                 */
                const bool consumption_tracker_busy =
                    consumption_tracker_is_busy();

                if (
                    ir_activity_pending ||
                    dock_state_changed ||
                    dock_stability_pending ||
                    consumption_tracker_busy
                )
                {
                    consumption_tracker_set_enabled(true);
                    consumption_tracker_set_docked(dock_reported_state);
                    consumption_tracker_update();
                }

                requested_state =
                    determine_system_state();

                if (requested_state != SystemState::IDLE)
                {
                    ir_activity_pending = false;
                    morning_greeting_cancel();

                    transition_system_state(
                        requested_state,
                        "subsystem activated"
                    );

                    break;
                }

                const bool action_log_visible =
                    action_log_is_visible();

                const bool action_log_just_closed =
                    previous_action_log_visible &&
                    !action_log_visible;

                previous_action_log_visible =
                    action_log_visible;

                /*
                 * Good morning greeting owns the screen while it plays (8 s);
                 * then the home screen comes back in full.
                 */
                {
                    static bool morning_was_playing = false;
                    if (morning_greeting_update(now))
                    {
                        morning_was_playing = true;
                        ir_activity_pending = false;
                        break;
                    }
                    if (morning_was_playing)
                    {
                        morning_was_playing = false;
                        last_idle_display_ms = current_ms;
                        display_show_home_clock(now);
                    }
                }

                /*
                 * FROST Aura idle faces: the clock for 50 s, then a face
                 * for 10 s, plus reactions after a reminder and the
                 * check-in face when the web app connects.
                 */
                aura_ui_set_bottle_measuring(consumption_tracker_is_measuring());
                if (consumption_tracker_take_refill()) aura_ui_bottle_refilled();
                if (aura_ui_idle_update(now, reminder_engine_is_dnd_enabled(), action_log_visible))
                {
                    ir_activity_pending = false;
                    break;
                }

                /*
                 * When the Action Log disappears, immediately push one clean
                 * home frame. Without this, the refresh interval changes from
                 * 50 ms to 250 ms at exactly the same moment, which can leave
                 * the final partially-collapsed island visible for up to one
                 * idle refresh period.
                 */
                if (action_log_just_closed)
                {
                    last_idle_display_ms =
                        current_ms;

                    display_show_home_clock(
                        now
                    );
                }
                else
                {
                    const uint32_t display_interval_ms =
                        action_log_visible
                            ? ACTION_LOG_DISPLAY_INTERVAL_MS
                            : IDLE_DISPLAY_INTERVAL_MS;

                    if (
                        current_ms -
                            last_idle_display_ms >=
                        display_interval_ms
                    )
                    {
                        last_idle_display_ms =
                            current_ms;

                        display_show_home_clock(
                            now
                        );
                    }
                }

                ir_activity_pending = false;

                break;
            }
        }

        const uint64_t loop_finished_us =
            static_cast<uint64_t>(
                esp_timer_get_time()
            );

        if (loop_finished_us >= loop_started_us)
        {
            diagnostic_busy_us +=
                loop_finished_us - loop_started_us;
        }

        ++diagnostic_loop_count;

        log_system_diagnostics();

        engine_lock_give();

        vTaskDelay(
            pdMS_TO_TICKS(
                MAIN_LOOP_PERIOD_MS
            )
        );
    }
}
