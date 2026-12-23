#include "reminder_engine.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <new>

#include "esp_log.h"
#include "nvs.h"
#include "esp_timer.h"
#include "sadhana.hpp"
#include "user_statistics.hpp"

static const char* TAG = "REMINDER_ENGINE";

static constexpr std::size_t STANDARD_REMINDER_COUNT = 4;
static constexpr std::size_t REMINDER_QUEUE_SIZE = 16;
static constexpr uint32_t ACK_QUEUE_PREVIEW_MS = 5000;






struct QueuedReminder
{
    ReminderType type = ReminderType::HYDRATION;

    int item_index = -1;
    int schedule_index = -1;
    int sched_minute = -1;   // set by enqueue_reminder(): minute of the day it fired for

    uint32_t display_ms = 0;

    bool require_ack = false;
    uint16_t snooze_min = 0;
};

struct SnoozedReminder
{
    bool valid = false;

    QueuedReminder reminder = {};

    uint64_t due_ms = 0;
};

static std::array<
    ReminderConfig,
    STANDARD_REMINDER_COUNT
> standard_configs;


static MeditationConfig meditation_config;

static MedicationConfig medication_config;


static CustomReminderConfig custom_config;

static BottleCleanConfig bottle_clean_config;


static SadhanaConfig sadhana_config;



static ActiveReminder active_reminder;

/* FR-REM-04 grace: the last reminder that ended unanswered, for a late sip. */
static constexpr uint64_t GRACE_MS = 10ULL * 60ULL * 1000ULL;
struct RecentMiss
{
    bool valid = false;
    ReminderType type = ReminderType::HYDRATION;
    int item_index = -1;
    int sched_minute = -1;
    bool counted = false;     // a miss was recorded in the statistics
    uint64_t ended_ms = 0;
};
static RecentMiss recent_miss;

/* FR-REM-04 pause: until this time only medication reminders are queued. */
static uint64_t pause_until_ms = 0;

/* ---------- Fired ledger (FR-REM-02) ----------
 * Every scheduled time has a slot that records the minute it last fired for,
 * today. It is saved in NVS ("frost_fired"), so a reboot does not fire a time
 * again, and a time whose minute was missed (reboot, a stalled loop) is still
 * fired up to CATCHUP_MINUTES late. A new day clears it. */
static constexpr int CATCHUP_MINUTES = 30;
static constexpr int SLOT_STANDARD = 0;
static constexpr int SLOT_MEDITATION = SLOT_STANDARD + STANDARD_REMINDER_COUNT * MAX_STANDARD_TIMES;
static constexpr int SLOT_MEDICATION = SLOT_MEDITATION + MAX_ABSOLUTE_TIMES;
static constexpr int SLOT_CUSTOM = SLOT_MEDICATION + MAX_MEDICINES * MAX_DOSES_PER_MEDICINE;
static constexpr int SLOT_BOTTLE = SLOT_CUSTOM + MAX_CUSTOM_EVENTS * MAX_ABSOLUTE_TIMES;
static constexpr int SLOT_SADHANA = SLOT_BOTTLE + 1;
static constexpr int SLOT_COUNT = SLOT_SADHANA + MAX_SADHANAS;
static constexpr uint16_t SLOT_NONE = 0xFFFF;
constexpr const char* FIRED_NVS_NAMESPACE = "frost_fired";
constexpr const char* FIRED_NVS_KEY = "v1";

struct FiredLedger
{
    int32_t day = -1;                 // yyyymmdd the minutes belong to
    uint16_t minute[SLOT_COUNT];      // minute of the day fired for, SLOT_NONE = not yet
};
static FiredLedger fired_ledger;
static bool fired_ledger_loaded = false;

static int32_t ledger_day(const std::tm& d)
{
    return (d.tm_year + 1900) * 10000 + (d.tm_mon + 1) * 100 + d.tm_mday;
}

static void ledger_clear(int32_t day)
{
    fired_ledger.day = day;
    std::fill(std::begin(fired_ledger.minute), std::end(fired_ledger.minute), SLOT_NONE);
}

static void ledger_roll(const std::tm& d)
{
    const int32_t day = ledger_day(d);
    if (!fired_ledger_loaded && d.tm_year + 1900 >= 2025)
    {
        fired_ledger_loaded = true;
        FiredLedger saved;
        size_t len = sizeof(saved);
        nvs_handle_t h;
        if (nvs_open(FIRED_NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK)
        {
            if (nvs_get_blob(h, FIRED_NVS_KEY, &saved, &len) == ESP_OK &&
                len == sizeof(saved) && saved.day == day)
            {
                fired_ledger = saved;
                ESP_LOGI(TAG, "Fired times of today restored");
            }
            nvs_close(h);
        }
    }
    if (fired_ledger.day != day) ledger_clear(day);
}

static void ledger_save()
{
    if (fired_ledger.day / 10000 < 2025) return;   // clock not set yet
    nvs_handle_t h;
    if (nvs_open(FIRED_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_blob(h, FIRED_NVS_KEY, &fired_ledger, sizeof(fired_ledger)) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

/* A time is due if its minute has come today, at most CATCHUP_MINUTES ago,
 * and its slot has not fired for that minute yet. */
static bool slot_due(int slot, int due_minute, int current_minute)
{
    return slot >= 0 && slot < SLOT_COUNT &&
           due_minute <= current_minute &&
           current_minute - due_minute <= CATCHUP_MINUTES &&
           fired_ledger.minute[slot] != static_cast<uint16_t>(due_minute);
}

static ReminderTriggerCallback trigger_callback = nullptr;
static ReminderFinishedCallback finished_callback = nullptr;

/* Home ring: last drink and missed water reminders (RAM, today only). */
static std::time_t hydration_last_drink = 0;
static unsigned hydration_missed = 0;
static int hydration_missed_day = -1;   // tm_year * 400 + tm_yday of the misses

static int hydration_day_key(std::time_t t)
{
    std::tm d = {};
    localtime_r(&t, &d);
    return d.tm_year * 400 + d.tm_yday;
}

void reminder_engine_note_drink(std::time_t now)
{
    hydration_last_drink = now;
    hydration_missed = 0;
    hydration_missed_day = -1;
}

std::time_t reminder_engine_last_drink_today(std::time_t now)
{
    if (hydration_last_drink <= 0 || hydration_last_drink > now ||
        hydration_day_key(hydration_last_drink) != hydration_day_key(now))
    {
        return 0;
    }
    return hydration_last_drink;
}

unsigned reminder_engine_hydration_missed_today(std::time_t now)
{
    return hydration_missed_day == hydration_day_key(now) ? hydration_missed : 0;
}

/* Card status ring: per type, misses since the last acknowledge (today only). */
static unsigned type_missed[static_cast<int>(ReminderType::COUNT)] = {};
static int type_missed_day[static_cast<int>(ReminderType::COUNT)] = {};

unsigned reminder_engine_missed_since_ack(ReminderType type, std::time_t now)
{
    if (type == ReminderType::HYDRATION) return reminder_engine_hydration_missed_today(now);
    const int i = static_cast<int>(type);
    if (i < 0 || i >= static_cast<int>(ReminderType::COUNT)) return 0;
    return type_missed_day[i] == hydration_day_key(now) ? type_missed[i] : 0;
}

static void type_note_miss(ReminderType type)
{
    const int i = static_cast<int>(type);
    if (i < 0 || i >= static_cast<int>(ReminderType::COUNT)) return;
    const int day = hydration_day_key(std::time(nullptr));
    if (type_missed_day[i] != day)
    {
        type_missed[i] = 0;
        type_missed_day[i] = day;
    }
    if (type_missed[i] < 9) ++type_missed[i];
}

/* Home dots: reminders done today, as (type, scheduled minute). Cleared on a new day. Saved to NVS
 * as one small blob on each acknowledge, and loaded once the clock is valid, only if it is today's. */
struct DoneToday
{
    ReminderType type;
    int16_t minute;
};
static DoneToday done_today[64];
static std::size_t done_today_count = 0;
static int done_today_day = -1;
static bool done_today_loaded = false;

constexpr const char* DONE_NVS_NAMESPACE = "frost_dots";
constexpr const char* DONE_NVS_KEY = "today";

struct DoneBlob
{
    int32_t day;   // hydration_day_key(): tm_year * 400 + tm_yday
    uint8_t count;
    uint8_t type[64];
    int16_t minute[64];
};

static bool clock_valid(std::time_t t)
{
    std::tm d = {};
    localtime_r(&t, &d);
    return d.tm_year + 1900 >= 2025;
}

static void done_today_load(std::time_t now)
{
    if (done_today_loaded || !clock_valid(now)) return;
    done_today_loaded = true;
    nvs_handle_t h;
    if (nvs_open(DONE_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;
    DoneBlob b = {};
    size_t len = sizeof(b);
    const esp_err_t err = nvs_get_blob(h, DONE_NVS_KEY, &b, &len);
    nvs_close(h);
    if (err != ESP_OK || len != sizeof(b) || b.day != hydration_day_key(now) || b.count > 64) return;
    if (done_today_day == b.day) return;   // already acknowledged something today before loading
    done_today_day = b.day;
    done_today_count = b.count;
    for (std::size_t i = 0; i < done_today_count; ++i)
        done_today[i] = {static_cast<ReminderType>(b.type[i]), b.minute[i]};
    ESP_LOGI(TAG, "Home dots: %u done today restored", static_cast<unsigned>(done_today_count));
}

static void done_today_save()
{
    DoneBlob b = {};
    b.day = done_today_day;
    b.count = static_cast<uint8_t>(done_today_count);
    for (std::size_t i = 0; i < done_today_count; ++i)
    {
        b.type[i] = static_cast<uint8_t>(done_today[i].type);
        b.minute[i] = done_today[i].minute;
    }
    nvs_handle_t h;
    if (nvs_open(DONE_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_blob(h, DONE_NVS_KEY, &b, sizeof(b)) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

static void done_today_add(ReminderType type, int minute)
{
    if (minute < 0) return;
    const std::time_t now = std::time(nullptr);
    done_today_load(now);
    const int day = hydration_day_key(now);
    if (done_today_day != day)
    {
        done_today_day = day;
        done_today_count = 0;
    }
    if (done_today_count < sizeof(done_today) / sizeof(done_today[0]))
    {
        done_today[done_today_count++] = {type, static_cast<int16_t>(minute)};
        if (clock_valid(now)) done_today_save();
    }
}

static void type_note_ack(ReminderType type)
{
    const int i = static_cast<int>(type);
    if (i >= 0 && i < static_cast<int>(ReminderType::COUNT)) type_missed[i] = 0;
}

static void hydration_note_miss()
{
    const std::time_t now = std::time(nullptr);
    const int day = hydration_day_key(now);
    if (hydration_missed_day != day)
    {
        hydration_missed = 0;
        hydration_missed_day = day;
    }
    if (hydration_missed < 9) ++hydration_missed;
    ESP_LOGI(TAG, "Water reminder missed; %u today", hydration_missed);
}

static QueuedReminder reminder_queue[REMINDER_QUEUE_SIZE];

static std::size_t queue_head = 0;
static std::size_t queue_tail = 0;
static std::size_t queue_count = 0;

/*
 * After one acknowledgement, only the reminders that were already
 * waiting in the queue are previewed. Each is shown for five seconds
 * and then cleared automatically without requiring another ACK.
 */
static std::size_t ack_preview_remaining = 0;
static bool ack_preview_active = false;

static SnoozedReminder snoozed_reminder;

/*
 * When true, only medication reminders are permitted to become active.
 * All reminder schedules are still evaluated and non-medication reminders
 * remain queued until normal activation is restored.
 */
static bool medication_only_activation = false;
static bool activation_hold = false;   // OTA / audio upload own the display
static bool dnd_enabled = false;

static uint64_t current_millis()
{
    return static_cast<uint64_t>(
        esp_timer_get_time() / 1000ULL
    );
}

static int minutes_from_midnight(
    int hour,
    int minute
)
{
    return (hour * 60) + minute;
}

static bool time_inside_window(
    int current_hour,
    int current_minute,
    int start_hour,
    int start_minute,
    int end_hour,
    int end_minute
)
{
    const int current =
        minutes_from_midnight(
            current_hour,
            current_minute
        );

    const int start =
        minutes_from_midnight(
            start_hour,
            start_minute
        );

    const int end =
        minutes_from_midnight(
            end_hour,
            end_minute
        );

    if (start <= end)
    {
        return current >= start && current <= end;
    }

    /*
     * Overnight window, for example 22:00 to 07:00.
     */
    return current >= start || current <= end;
}

static bool day_allowed(
    uint8_t day_mask,
    int week_day
)
{
    if (day_mask == 0)
    {
        return true;
    }

    if (week_day < 0 || week_day > 6)
    {
        return false;
    }

    return (day_mask & (1U << week_day)) != 0;
}

static int date_to_number(
    int year,
    int month,
    int day
)
{
    return (year * 10000) +
           (month * 100) +
           day;
}

static bool valid_date(
    const ReminderDate& date
)
{
    return
        date.year > 0 &&
        date.month >= 1 &&
        date.month <= 12 &&
        date.day >= 1 &&
        date.day <= 31;
}

static bool date_inside_range(
    const std::tm& time_info,
    const ReminderDate& start_date,
    const ReminderDate& end_date
)
{
    const int current =
        date_to_number(
            time_info.tm_year + 1900,
            time_info.tm_mon + 1,
            time_info.tm_mday
        );

    if (valid_date(start_date))
    {
        const int start =
            date_to_number(
                start_date.year,
                start_date.month,
                start_date.day
            );

        if (current < start)
        {
            return false;
        }
    }

    if (valid_date(end_date))
    {
        const int end =
            date_to_number(
                end_date.year,
                end_date.month,
                end_date.day
            );

        if (current > end)
        {
            return false;
        }
    }

    return true;
}

static int standard_type_to_index(
    ReminderType type
)
{
    switch (type)
    {
        case ReminderType::HYDRATION:
            return 0;

        case ReminderType::STRETCH:
            return 1;

        case ReminderType::EYE:
            return 2;

        case ReminderType::WALK:
            return 3;

        default:
            return -1;
    }
}

static const char* reminder_type_name(
    ReminderType type
)
{
    switch (type)
    {
        case ReminderType::HYDRATION:
            return "hydration";

        case ReminderType::STRETCH:
            return "stretch";

        case ReminderType::EYE:
            return "eye";

        case ReminderType::WALK:
            return "walk";

        case ReminderType::MEDITATION:
            return "meditation";

        case ReminderType::MEDICATION:
            return "medication";

        case ReminderType::CUSTOM:
            return "custom";

        case ReminderType::BOTTLE_CLEAN:
            return "bottle_clean";

        case ReminderType::SADHANA:
            return "sadhana";

        default:
            return "unknown";
    }
}

static const char* statistics_token_id(
    ReminderType type,
    int item_index
)
{
    if (item_index < 0)
    {
        return nullptr;
    }

    if (type == ReminderType::MEDICATION)
    {
        if (
            static_cast<std::size_t>(item_index) <
            medication_config.medicine_count
        )
        {
            return medication_config.medicines[item_index].id;
        }
    }
    else if (type == ReminderType::CUSTOM)
    {
        if (
            static_cast<std::size_t>(item_index) <
            custom_config.event_count
        )
        {
            return custom_config.events[item_index].id;
        }
    }
    else if (type == ReminderType::SADHANA)
    {
        if (static_cast<std::size_t>(item_index) < sadhana_config.count)
        {
            return sadhana_config.items[item_index].id;
        }
    }

    return nullptr;
}

static bool queue_contains(
    ReminderType type,
    int item_index,
    int schedule_index
)
{
    if (
        active_reminder.active &&
        active_reminder.type == type &&
        active_reminder.item_index == item_index &&
        active_reminder.schedule_index == schedule_index
    )
    {
        return true;
    }

    for (std::size_t i = 0; i < queue_count; ++i)
    {
        const std::size_t index =
            (queue_head + i) % REMINDER_QUEUE_SIZE;

        const QueuedReminder& queued =
            reminder_queue[index];

        if (
            queued.type == type &&
            queued.item_index == item_index &&
            queued.schedule_index == schedule_index
        )
        {
            return true;
        }
    }

    return false;
}

static bool enqueue_reminder(
    const QueuedReminder& reminder
)
{
    if (dnd_enabled && reminder.type != ReminderType::MEDICATION)
    {
        /*
         * DND suppression counts as a consumed schedule event.
         * This prevents repeated retries and prevents the reminder from
         * firing later after DND is disabled.
         */
        ESP_LOGI(
            TAG,
            "DND skipped %s",
            reminder_type_name(reminder.type)
        );
        return true;
    }

    if (reminder.type != ReminderType::MEDICATION && pause_until_ms != 0 &&
        current_millis() < pause_until_ms)
    {
        /* Like DND: a paused time counts as consumed and does not fire later. */
        ESP_LOGI(TAG, "Paused: skipped %s", reminder_type_name(reminder.type));
        return true;
    }

    if (queue_count >= REMINDER_QUEUE_SIZE)
    {
        ESP_LOGW(
            TAG,
            "Queue full, dropping %s",
            reminder_type_name(reminder.type)
        );

        return false;
    }

    if (
        queue_contains(
            reminder.type,
            reminder.item_index,
            reminder.schedule_index
        )
    )
    {
        return false;
    }

    reminder_queue[queue_tail] = reminder;
    if (reminder_queue[queue_tail].sched_minute < 0)   // scheduled reminders fire on their own minute
    {
        const std::time_t t = std::time(nullptr);
        std::tm lt = {};
        localtime_r(&t, &lt);
        reminder_queue[queue_tail].sched_minute = lt.tm_hour * 60 + lt.tm_min;
    }

    queue_tail =
        (queue_tail + 1) %
        REMINDER_QUEUE_SIZE;

    ++queue_count;

    return true;
}

/* Queue a scheduled time and record it in the ledger. A copy already queued
 * or on screen counts as fired; a full queue is tried again next tick. */
static void fire_slot(int slot, int due_minute, QueuedReminder reminder)
{
    reminder.sched_minute = due_minute;
    if (enqueue_reminder(reminder) ||
        queue_contains(reminder.type, reminder.item_index, reminder.schedule_index))
    {
        fired_ledger.minute[slot] = static_cast<uint16_t>(due_minute);
        ledger_save();
    }
}

/*
 * A config sent while running (not the saved one applied at boot, which comes
 * before the first update) must not fire times that already passed today: mark
 * them as fired. At boot the ledger is not loaded yet, so a time missed during
 * a reboot still catches up.
 */
static void ledger_mark_past_times()
{
    if (!fired_ledger_loaded) return;
    const std::time_t now = std::time(nullptr);
    std::tm d = {};
    localtime_r(&now, &d);
    ledger_roll(d);
    const int current = minutes_from_midnight(d.tm_hour, d.tm_min);
    const auto mark = [current](int slot, int due) {
        if (due <= current) fired_ledger.minute[slot] = static_cast<uint16_t>(due);
    };
    for (std::size_t t = 0; t < STANDARD_REMINDER_COUNT; ++t)
        for (std::size_t i = 0; i < standard_configs[t].absolute_time_count; ++i)
            mark(SLOT_STANDARD + static_cast<int>(t * MAX_STANDARD_TIMES + i),
                 minutes_from_midnight(standard_configs[t].absolute_times[i].hour,
                                       standard_configs[t].absolute_times[i].minute));
    for (std::size_t i = 0; i < meditation_config.time_count; ++i)
        mark(SLOT_MEDITATION + static_cast<int>(i),
             minutes_from_midnight(meditation_config.times[i].start.hour, meditation_config.times[i].start.minute));
    for (std::size_t m = 0; m < medication_config.medicine_count; ++m)
        for (std::size_t i = 0; i < medication_config.medicines[m].dose_count; ++i)
            mark(SLOT_MEDICATION + static_cast<int>(m * MAX_DOSES_PER_MEDICINE + i),
                 minutes_from_midnight(medication_config.medicines[m].doses[i].hour,
                                       medication_config.medicines[m].doses[i].minute));
    for (std::size_t e = 0; e < custom_config.event_count; ++e)
        for (std::size_t i = 0; i < custom_config.events[e].time_count; ++i)
            mark(SLOT_CUSTOM + static_cast<int>(e * MAX_ABSOLUTE_TIMES + i),
                 minutes_from_midnight(custom_config.events[e].times[i].hour, custom_config.events[e].times[i].minute));
    mark(SLOT_BOTTLE, minutes_from_midnight(bottle_clean_config.time.hour, bottle_clean_config.time.minute));
    for (std::size_t i = 0; i < sadhana_config.count; ++i)
        mark(SLOT_SADHANA + static_cast<int>(i),
             minutes_from_midnight(sadhana_config.items[i].time.hour, sadhana_config.items[i].time.minute));
    ledger_save();
}

static bool dequeue_reminder(
    QueuedReminder& reminder
)
{
    if (queue_count == 0)
    {
        return false;
    }

    reminder = reminder_queue[queue_head];

    queue_head =
        (queue_head + 1) %
        REMINDER_QUEUE_SIZE;

    --queue_count;

    return true;
}

/*
 * Removes the first queued reminder of the requested type while preserving
 * the relative order of every other queued reminder.
 */
static bool dequeue_first_reminder_of_type(
    ReminderType requested_type,
    QueuedReminder& reminder
)
{
    if (queue_count == 0)
    {
        return false;
    }

    std::size_t match_offset = queue_count;

    for (std::size_t offset = 0; offset < queue_count; ++offset)
    {
        const std::size_t index =
            (queue_head + offset) % REMINDER_QUEUE_SIZE;

        if (reminder_queue[index].type == requested_type)
        {
            match_offset = offset;
            break;
        }
    }

    if (match_offset == queue_count)
    {
        return false;
    }

    const std::size_t match_index =
        (queue_head + match_offset) % REMINDER_QUEUE_SIZE;

    reminder = reminder_queue[match_index];

    /*
     * Shift later logical queue entries one position toward the head.
     */
    for (
        std::size_t offset = match_offset;
        offset + 1 < queue_count;
        ++offset
    )
    {
        const std::size_t destination =
            (queue_head + offset) % REMINDER_QUEUE_SIZE;

        const std::size_t source =
            (queue_head + offset + 1) % REMINDER_QUEUE_SIZE;

        reminder_queue[destination] =
            reminder_queue[source];
    }

    queue_tail =
        (queue_tail + REMINDER_QUEUE_SIZE - 1) %
        REMINDER_QUEUE_SIZE;

    --queue_count;

    return true;
}

static void start_reminder(
    const QueuedReminder& reminder
)
{
    active_reminder.active = true;
    active_reminder.type = reminder.type;

    active_reminder.item_index =
        reminder.item_index;

    active_reminder.schedule_index =
        reminder.schedule_index;

    active_reminder.sched_minute =
        reminder.sched_minute;

    active_reminder.started_ms =
        current_millis();

    active_reminder.display_ms =
        reminder.display_ms;

    active_reminder.require_ack =
        reminder.require_ack;

    active_reminder.snooze_min =
        reminder.snooze_min;

    ESP_LOGI(
        TAG,
        "Triggered %s, item=%d, schedule=%d",
        reminder_type_name(reminder.type),
        reminder.item_index,
        reminder.schedule_index
    );

    if (trigger_callback != nullptr)
    {
        trigger_callback(
            reminder.type,
            reminder.item_index,
            reminder.schedule_index
        );
    }
}

static void finish_active_reminder()
{
    if (!active_reminder.active)
    {
        return;
    }

    const ReminderType finished_type =
        active_reminder.type;

    const int finished_item =
        active_reminder.item_index;

    const int finished_schedule =
        active_reminder.schedule_index;

    active_reminder = {};

    if (finished_callback != nullptr)
    {
        finished_callback(
            finished_type,
            finished_item,
            finished_schedule
        );
    }
}

static void start_next_queued_reminder()
{
    if (active_reminder.active || activation_hold)
    {
        return;
    }

    QueuedReminder reminder;

    /*
     * Priority 1:
     * Always select the first queued medication reminder before any
     * hydration, stretch, eye, walk, meditation, or custom reminder.
     *
     * This preserves the relative order of all non-medication reminders.
     */
    bool reminder_available =
        dequeue_first_reminder_of_type(
            ReminderType::MEDICATION,
            reminder
        );

    if (!reminder_available)
    {
        /*
         * During Pomodoro focus, only medication reminders may become
         * active. Non-medication reminders remain queued until focus ends.
         */
        if (medication_only_activation)
        {
            return;
        }

        /*
         * No medication is waiting, so continue with normal FIFO order.
         */
        reminder_available =
            dequeue_reminder(reminder);
    }

    if (!reminder_available)
    {
        ack_preview_active = false;
        ack_preview_remaining = 0;
        return;
    }

    /*
     * During the acknowledge-all sequence, queued reminders are only
     * previews. They are displayed for five seconds and do not wait for
     * another acknowledgement.
     */
    if (ack_preview_active && ack_preview_remaining > 0)
    {
        reminder.display_ms = ACK_QUEUE_PREVIEW_MS;
        reminder.require_ack = false;
        reminder.snooze_min = 0;
        done_today_add(reminder.type, reminder.sched_minute);   // cleared by the same acknowledge

        --ack_preview_remaining;

        ESP_LOGI(
            TAG,
            "ACK queue preview: %s, remaining after this=%u",
            reminder_type_name(reminder.type),
            static_cast<unsigned>(ack_preview_remaining)
        );
    }

    start_reminder(reminder);

    /*
     * The current preview is the final reminder from the queue snapshot.
     * Clear preview mode now; the active reminder still runs for five
     * seconds because its copied ActiveReminder values are already set.
     * Any reminders queued later retain their normal behaviour.
     */
    if (ack_preview_active && ack_preview_remaining == 0)
    {
        ack_preview_active = false;
    }
}

static void update_standard_reminder(ReminderType type, const std::tm& time_info)
{
    const int index = standard_type_to_index(type);
    if (index < 0) return;
    const ReminderConfig& config = standard_configs[index];
    if (!config.enabled || !day_allowed(config.day_mask, time_info.tm_wday) ||
        !valid_date(config.start_date) || !valid_date(config.end_date) ||
        !date_inside_range(time_info, config.start_date, config.end_date))
    {
        return;
    }
    const int current_minute = minutes_from_midnight(
        time_info.tm_hour, time_info.tm_min);
    for (std::size_t i = 0; i < config.absolute_time_count; ++i)
    {
        const ReminderTime& time = config.absolute_times[i];
        const int due = minutes_from_midnight(time.hour, time.minute);
        const int slot = SLOT_STANDARD + index * static_cast<int>(MAX_STANDARD_TIMES) + static_cast<int>(i);
        if (!slot_due(slot, due, current_minute)) continue;
        QueuedReminder reminder;
        reminder.type = type;
        reminder.display_ms = config.display_ms;
        reminder.require_ack = config.require_ack;
        reminder.snooze_min = config.snooze_min;
        reminder.schedule_index = static_cast<int>(i);
        fire_slot(slot, due, reminder);
    }
}

static void update_meditation(const std::tm& time_info)
{
    if (!meditation_config.enabled ||
        !day_allowed(meditation_config.day_mask, time_info.tm_wday) ||
        !valid_date(meditation_config.start_date) ||
        !valid_date(meditation_config.end_date) ||
        !date_inside_range(time_info, meditation_config.start_date,
                           meditation_config.end_date))
        return;
    const int current_minute = minutes_from_midnight(
        time_info.tm_hour, time_info.tm_min);
    for (std::size_t i = 0; i < meditation_config.time_count; ++i)
    {
        const MeditationWindow& window = meditation_config.times[i];
        const int due = minutes_from_midnight(window.start.hour, window.start.minute);
        const int slot = SLOT_MEDITATION + static_cast<int>(i);
        if (!slot_due(slot, due, current_minute)) continue;
        QueuedReminder reminder;
        reminder.type = ReminderType::MEDITATION;
        reminder.schedule_index = static_cast<int>(i);
        reminder.display_ms = meditation_config.display_ms;
        reminder.require_ack = meditation_config.require_ack;
        fire_slot(slot, due, reminder);
    }
}

static void update_medication(
    const std::tm& time_info
)
{
    if (!medication_config.enabled)
    {
        return;
    }

    const int current_minute =
        minutes_from_midnight(
            time_info.tm_hour,
            time_info.tm_min
        );

    for (
        std::size_t medicine_index = 0;
        medicine_index <
            medication_config.medicine_count;
        ++medicine_index
    )
    {
        const MedicationItem& medicine =
            medication_config.medicines[
                medicine_index
            ];

        if (!medicine.enabled)
        {
            continue;
        }

        if (
            !date_inside_range(
                time_info,
                medicine.start_date,
                medicine.end_date
            )
        )
        {
            continue;
        }

        if (
            !day_allowed(
                medicine.day_mask,
                time_info.tm_wday
            )
        )
        {
            continue;
        }

        for (
            std::size_t dose_index = 0;
            dose_index < medicine.dose_count;
            ++dose_index
        )
        {
            const ReminderTime& dose =
                medicine.doses[dose_index];

            const int dose_minute =
                minutes_from_midnight(dose.hour, dose.minute);
            const int slot = SLOT_MEDICATION +
                static_cast<int>(medicine_index * MAX_DOSES_PER_MEDICINE + dose_index);
            if (!slot_due(slot, dose_minute, current_minute))
            {
                continue;
            }

            QueuedReminder reminder;
            reminder.type = ReminderType::MEDICATION;
            reminder.item_index = static_cast<int>(medicine_index);
            reminder.schedule_index = static_cast<int>(dose_index);
            reminder.display_ms = medication_config.display_ms;
            reminder.require_ack = medication_config.require_ack;
            reminder.snooze_min = medication_config.snooze_min;
            fire_slot(slot, dose_minute, reminder);
        }
    }
}

static int64_t calendar_day_number(int year, unsigned month, unsigned day)
{
    // Civil day number: independent of boot time, timezone and DST.
    year -= month <= 2;
    const int era = year / 400;
    const unsigned year_of_era = static_cast<unsigned>(year - era * 400);
    const unsigned day_of_year =
        (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned year_in_era =
        year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return static_cast<int64_t>(era) * 146097 + year_in_era;
}

static void update_bottle_clean(const std::tm& time_info)
{
    if (!bottle_clean_config.enabled || bottle_clean_config.interval_days == 0)
    {
        return;
    }

    if (!valid_date(bottle_clean_config.start_date) ||
        !valid_date(bottle_clean_config.end_date) ||
        !date_inside_range(time_info, bottle_clean_config.start_date,
                           bottle_clean_config.end_date))
        return;

    const int due = minutes_from_midnight(bottle_clean_config.time.hour, bottle_clean_config.time.minute);
    if (!slot_due(SLOT_BOTTLE, due, minutes_from_midnight(time_info.tm_hour, time_info.tm_min)))
    {
        return;
    }

    const int64_t today = calendar_day_number(
        time_info.tm_year + 1900,
        static_cast<unsigned>(time_info.tm_mon + 1),
        static_cast<unsigned>(time_info.tm_mday));
    const ReminderDate& start = bottle_clean_config.start_date;
    const int64_t elapsed_days = today - calendar_day_number(
        start.year, start.month, start.day);
    if (elapsed_days < 0 ||
        elapsed_days % bottle_clean_config.interval_days != 0)
    {
        return;
    }

    QueuedReminder reminder;
    reminder.type = ReminderType::BOTTLE_CLEAN;
    reminder.display_ms = bottle_clean_config.display_ms;
    reminder.require_ack = bottle_clean_config.require_ack;
    reminder.snooze_min = bottle_clean_config.snooze_min;

    fire_slot(SLOT_BOTTLE, due, reminder);
}

static void update_custom(const std::tm& time_info)
{
    if (!custom_config.enabled) return;
    const int current_minute = minutes_from_midnight(
        time_info.tm_hour, time_info.tm_min);
    for (std::size_t event_index = 0;
         event_index < custom_config.event_count; ++event_index)
    {
        const CustomEvent& event = custom_config.events[event_index];
        if (!day_allowed(event.day_mask, time_info.tm_wday) ||
            !valid_date(event.start_date) || !valid_date(event.end_date) ||
            !date_inside_range(time_info, event.start_date, event.end_date))
            continue;
        for (std::size_t i = 0; i < event.time_count; ++i)
        {
            const ReminderTime& time = event.times[i];
            const int due = minutes_from_midnight(time.hour, time.minute);
            const int slot = SLOT_CUSTOM +
                static_cast<int>(event_index * MAX_ABSOLUTE_TIMES + i);
            if (!slot_due(slot, due, current_minute)) continue;
            QueuedReminder reminder;
            reminder.type = ReminderType::CUSTOM;
            reminder.item_index = static_cast<int>(event_index);
            reminder.schedule_index = static_cast<int>(i);
            reminder.display_ms = custom_config.display_ms;
            reminder.require_ack = custom_config.require_ack;
            reminder.snooze_min = custom_config.snooze_min;
            fire_slot(slot, due, reminder);
        }
    }
}

/* Sadhana due on this day (its days, start and end date), not completed and not done today.
 * With done_today_out (home dots), one already done today still counts as due and is reported there. */
static bool sadhana_due_on(const SadhanaItem& s, int index, const std::tm& d, std::time_t now,
                           bool* done_today_out = nullptr)
{
    if (!s.enabled || !day_allowed(s.day_mask, d.tm_wday)) return false;
    if (valid_date(s.start_date) && !date_inside_range(d, s.start_date, ReminderDate{})) return false;
    if (valid_date(s.end_date) && !date_inside_range(d, ReminderDate{}, s.end_date)) return false;
    const SadhanaProgress p = sadhana_progress(index, now);
    if (p.completed) return false;
    std::tm today{};
    localtime_r(&now, &today);
    const bool done_on_d = p.done_today && d.tm_year == today.tm_year && d.tm_yday == today.tm_yday;
    if (done_today_out != nullptr)
    {
        *done_today_out = done_on_d;
        return true;
    }
    return !done_on_d;
}

static QueuedReminder sadhana_reminder(int index)
{
    QueuedReminder reminder;
    reminder.type = ReminderType::SADHANA;
    reminder.item_index = index;
    reminder.schedule_index = 0;
    // No fixed length: the screen waits for the bottle and pauses with it, then ends the
    // reminder itself (acknowledged when done, reminder_engine_expire_active when not).
    reminder.display_ms = 0;
    reminder.require_ack = true;
    return reminder;
}

static void update_sadhana(const std::tm& time_info, std::time_t now)
{
    if (!sadhana_config.enabled) return;
    for (std::size_t i = 0; i < sadhana_config.count; ++i)
    {
        const SadhanaItem& s = sadhana_config.items[i];
        const int due = minutes_from_midnight(s.time.hour, s.time.minute);
        const int slot = SLOT_SADHANA + static_cast<int>(i);
        if (!slot_due(slot, due, minutes_from_midnight(time_info.tm_hour, time_info.tm_min))) continue;
        if (!sadhana_due_on(s, static_cast<int>(i), time_info, now)) continue;
        fire_slot(slot, due, sadhana_reminder(static_cast<int>(i)));
    }
}

/* ---------- Next reminder for the home screen ----------
 * Same rules as the update_* functions above; earliest time wins, ties go to
 * the first type checked (hydration, stretch, eye, walk, meditation,
 * medication, custom, bottle), as in the portal's home preview. */
namespace
{
struct NextSearch
{
    std::tm day = {};
    int from_minute = 0;
    int best_minute = 24 * 60;
    bool found = false;
    NextReminder* out = nullptr;
    DayDot* collect = nullptr;   // set: list every reminder of the day instead of finding the next
    std::size_t collect_max = 0, collected = 0;
};

void next_consider(NextSearch& s, ReminderType type, int hour, int minute, const char* label)
{
    const int m = minutes_from_midnight(hour, minute);
    if (s.collect)
    {
        if (dnd_enabled && type != ReminderType::MEDICATION) return;
        if (s.collected < s.collect_max) s.collect[s.collected++] = {type, static_cast<int16_t>(m), false};
        return;
    }
    if (m < s.from_minute || m >= s.best_minute) return;
    if (dnd_enabled && type != ReminderType::MEDICATION) return;
    s.best_minute = m;
    s.found = true;
    s.out->type = type;
    std::tm t = s.day;
    t.tm_hour = hour;
    t.tm_min = minute;
    t.tm_sec = 0;
    t.tm_isdst = -1;
    s.out->due = std::mktime(&t);
    std::snprintf(s.out->label, sizeof(s.out->label), "%s", label ? label : "");
}

void next_search_day(NextSearch& s)
{
    const std::tm& d = s.day;
    static const ReminderType STANDARD[] = {
        ReminderType::HYDRATION, ReminderType::STRETCH, ReminderType::EYE, ReminderType::WALK};
    for (ReminderType type : STANDARD)
    {
        const int index = standard_type_to_index(type);
        if (index < 0) continue;
        const ReminderConfig& c = standard_configs[index];
        if (!c.enabled || !day_allowed(c.day_mask, d.tm_wday) || !valid_date(c.start_date) ||
            !valid_date(c.end_date) || !date_inside_range(d, c.start_date, c.end_date))
            continue;
        for (std::size_t i = 0; i < c.absolute_time_count; ++i)
            next_consider(s, type, c.absolute_times[i].hour, c.absolute_times[i].minute, nullptr);
    }

    const MeditationConfig& me = meditation_config;
    if (me.enabled && day_allowed(me.day_mask, d.tm_wday) && valid_date(me.start_date) &&
        valid_date(me.end_date) && date_inside_range(d, me.start_date, me.end_date))
    {
        for (std::size_t i = 0; i < me.time_count; ++i)
            next_consider(s, ReminderType::MEDITATION, me.times[i].start.hour, me.times[i].start.minute, nullptr);
    }

    if (medication_config.enabled)
    {
        for (std::size_t mi = 0; mi < medication_config.medicine_count; ++mi)
        {
            const MedicationItem& x = medication_config.medicines[mi];
            if (!x.enabled || !date_inside_range(d, x.start_date, x.end_date) || !day_allowed(x.day_mask, d.tm_wday))
                continue;
            for (std::size_t k = 0; k < x.dose_count; ++k)
                next_consider(s, ReminderType::MEDICATION, x.doses[k].hour, x.doses[k].minute, x.label);
        }
    }

    if (custom_config.enabled)
    {
        for (std::size_t ei = 0; ei < custom_config.event_count; ++ei)
        {
            const CustomEvent& e = custom_config.events[ei];
            if (!day_allowed(e.day_mask, d.tm_wday) || !valid_date(e.start_date) || !valid_date(e.end_date) ||
                !date_inside_range(d, e.start_date, e.end_date))
                continue;
            for (std::size_t i = 0; i < e.time_count; ++i)
                next_consider(s, ReminderType::CUSTOM, e.times[i].hour, e.times[i].minute, e.label);
        }
    }

    const BottleCleanConfig& b = bottle_clean_config;
    if (b.enabled && b.interval_days > 0 && valid_date(b.start_date) && valid_date(b.end_date) &&
        date_inside_range(d, b.start_date, b.end_date))
    {
        const int64_t elapsed =
            calendar_day_number(d.tm_year + 1900, static_cast<unsigned>(d.tm_mon + 1),
                                static_cast<unsigned>(d.tm_mday)) -
            calendar_day_number(b.start_date.year, b.start_date.month, b.start_date.day);
        if (elapsed >= 0 && elapsed % b.interval_days == 0)
            next_consider(s, ReminderType::BOTTLE_CLEAN, b.time.hour, b.time.minute, nullptr);
    }

    if (sadhana_config.enabled)
    {
        const std::time_t now = std::time(nullptr);
        for (std::size_t i = 0; i < sadhana_config.count; ++i)
        {
            const SadhanaItem& x = sadhana_config.items[i];
            // Home dots: a Sadhana finished today stays listed, as a filled dot (its full-session streak).
            bool done = false;
            if (sadhana_due_on(x, static_cast<int>(i), d, now, s.collect ? &done : nullptr))
            {
                const std::size_t before = s.collected;
                next_consider(s, ReminderType::SADHANA, x.time.hour, x.time.minute, x.label);
                if (done && s.collected > before) s.collect[s.collected - 1].done = true;
            }
        }
    }
}
}  // namespace

bool reminder_engine_next(std::time_t now, NextReminder& out)
{
    NextSearch s;
    s.out = &out;
    localtime_r(&now, &s.day);
    s.from_minute = minutes_from_midnight(s.day.tm_hour, s.day.tm_min) + 1;
    next_search_day(s);
    if (s.found) return true;

    // Nothing left today: tomorrow from midnight (noon keeps mktime clear of DST edges).
    std::tm tomorrow = s.day;
    tomorrow.tm_mday += 1;
    tomorrow.tm_hour = 12;
    tomorrow.tm_min = 0;
    tomorrow.tm_sec = 0;
    tomorrow.tm_isdst = -1;
    const std::time_t t = std::mktime(&tomorrow);
    localtime_r(&t, &s.day);
    s.from_minute = 0;
    s.best_minute = 24 * 60;
    next_search_day(s);
    return s.found;
}

std::size_t reminder_engine_today_dots(std::time_t now, DayDot* out, std::size_t max)
{
    NextSearch s;
    localtime_r(&now, &s.day);
    s.collect = out;
    s.collect_max = max;
    next_search_day(s);
    const std::size_t n = s.collected;
    std::sort(out, out + n, [](const DayDot& a, const DayDot& b) { return a.minute < b.minute; });

    // Mark done: each acknowledged (type, minute) fills one matching dot.
    done_today_load(now);
    const bool today = done_today_day == hydration_day_key(now);
    bool used[sizeof(done_today) / sizeof(done_today[0])] = {};
    for (std::size_t i = 0; today && i < n; ++i)
    {
        for (std::size_t k = 0; k < done_today_count; ++k)
        {
            if (!used[k] && done_today[k].type == out[i].type && done_today[k].minute == out[i].minute)
            {
                used[k] = true;
                out[i].done = true;
                break;
            }
        }
    }
    return n;
}

/* Resets to the defaults in place. "x = {}" builds a temporary first, and for all these
 * configs together that is 2.8 KB of the main task's 8 KB stack. */
template <typename T>
static void reset_in_place(T& object)
{
    object.~T();
    new (&object) T();
}

void reminder_engine_init()
{
    reset_in_place(standard_configs);

    reset_in_place(meditation_config);

    reset_in_place(medication_config);


    reset_in_place(custom_config);

    reset_in_place(bottle_clean_config);


    reset_in_place(sadhana_config);

    reset_in_place(active_reminder);

    /* FR-REM-02: reloaded from NVS on the first update with a valid clock. */
    fired_ledger_loaded = false;
    ledger_clear(-1);

    queue_head = 0;
    queue_tail = 0;
    queue_count = 0;

    ack_preview_remaining = 0;
    ack_preview_active = false;

    reset_in_place(snoozed_reminder);

    medication_only_activation = false;
    dnd_enabled = false;

    user_statistics_init();

    ESP_LOGI(TAG, "Reminder engine initialized");
}

void reminder_engine_set_trigger_callback(
    ReminderTriggerCallback callback
)
{
    trigger_callback = callback;
}

void reminder_engine_set_finished_callback(
    ReminderFinishedCallback callback
)
{
    finished_callback = callback;
}

bool reminder_engine_set_config(
    ReminderType type,
    const ReminderConfig& config
)
{
    const int index =
        standard_type_to_index(type);

    if (index < 0)
    {
        return false;
    }

    standard_configs[index] = config;
    ledger_mark_past_times();

    return true;
}

const ReminderConfig*
reminder_engine_get_config(
    ReminderType type
)
{
    const int index =
        standard_type_to_index(type);

    if (index < 0)
    {
        return nullptr;
    }

    return &standard_configs[index];
}

void reminder_engine_set_meditation_config(
    const MeditationConfig& config
)
{
    meditation_config = config;
    ledger_mark_past_times();
}

const MeditationConfig*
reminder_engine_get_meditation_config()
{
    return &meditation_config;
}

/* Chakra session started by hand (CHAKRA:START), whatever the meditation style is. */
static bool chakra_once = false;

bool reminder_engine_start_chakra_now()
{
    QueuedReminder reminder;
    reminder.type = ReminderType::MEDITATION;
    reminder.schedule_index = 0;
    reminder.display_ms = chakra_session_ms(meditation_config.inhale_s, meditation_config.exhale_s) + 5000U;
    reminder.require_ack = true;
    chakra_once = true;
    if (!enqueue_reminder(reminder))
    {
        chakra_once = false;
        return false;
    }
    return true;
}

bool reminder_engine_meditation_is_chakra()
{
    return meditation_config.chakra || chakra_once;
}

void reminder_engine_chakra_finished()
{
    chakra_once = false;
}

void reminder_engine_set_sadhana_config(const SadhanaConfig& config)
{
    sadhana_config = config;
    sadhana_progress_apply_config(sadhana_config);
    ledger_mark_past_times();
}

const SadhanaConfig* reminder_engine_get_sadhana_config()
{
    return &sadhana_config;
}

/* Item started by a command: its session starts at once, without the ready screen. */
static int sadhana_direct_item = -1;

bool reminder_engine_take_sadhana_direct(int index)
{
    const bool direct = index >= 0 && index == sadhana_direct_item;
    if (direct) sadhana_direct_item = -1;
    return direct;
}

void reminder_engine_expire_active()
{
    // The next update times it out like any reminder left unanswered (counted as missed).
    if (active_reminder.active) active_reminder.display_ms = 1;
}

int reminder_engine_start_sadhana_now(int index)
{
    if (sadhana_config.count == 0) return -1;
    if (index < 0 || index >= static_cast<int>(sadhana_config.count))
    {
        index = 0;   // the first enabled one, else the first
        for (std::size_t i = 0; i < sadhana_config.count; ++i)
        {
            if (sadhana_config.items[i].enabled)
            {
                index = static_cast<int>(i);
                break;
            }
        }
    }
    if (!enqueue_reminder(sadhana_reminder(index))) return -1;
    sadhana_direct_item = index;
    return index;
}

void reminder_engine_set_medication_config(
    const MedicationConfig& config
)
{
    medication_config = config;
    ledger_mark_past_times();
}

const MedicationConfig*
reminder_engine_get_medication_config()
{
    return &medication_config;
}

void reminder_engine_set_custom_config(
    const CustomReminderConfig& config
)
{
    custom_config = config;
    ledger_mark_past_times();
}

const CustomReminderConfig*
reminder_engine_get_custom_config()
{
    return &custom_config;
}

void reminder_engine_set_bottle_clean_config(
    const BottleCleanConfig& config
)
{
    bottle_clean_config = config;
    ledger_mark_past_times();
}

const BottleCleanConfig*
reminder_engine_get_bottle_clean_config()
{
    return &bottle_clean_config;
}

void reminder_engine_set_medication_only_activation(
    bool enabled
)
{
    if (medication_only_activation == enabled)
    {
        return;
    }

    medication_only_activation = enabled;

    ESP_LOGI(
        TAG,
        "Medication-only activation %s",
        enabled ? "enabled" : "disabled"
    );

    /*
     * When focus ends, immediately allow the oldest queued reminder
     * to start instead of waiting for another scheduling cycle.
     */
    if (!medication_only_activation)
    {
        start_next_queued_reminder();
    }
}

void reminder_engine_set_dnd(bool enabled)
{
    if (dnd_enabled == enabled)
    {
        return;
    }

    dnd_enabled = enabled;

    if (dnd_enabled)
    {
        /*
         * DND means skip, not postpone.
         * Keep only medication reminders that were already queued.
         */
        QueuedReminder retained[REMINDER_QUEUE_SIZE] = {};
        std::size_t retained_count = 0;

        for (std::size_t i = 0; i < queue_count; ++i)
        {
            const std::size_t index =
                (queue_head + i) % REMINDER_QUEUE_SIZE;

            if (reminder_queue[index].type == ReminderType::MEDICATION)
            {
                retained[retained_count++] =
                    reminder_queue[index];
            }
        }

        queue_head = 0;
        queue_tail = 0;
        queue_count = 0;

        for (std::size_t i = 0; i < retained_count; ++i)
        {
            reminder_queue[queue_tail] = retained[i];

            queue_tail =
                (queue_tail + 1) %
                REMINDER_QUEUE_SIZE;

            ++queue_count;
        }

        ack_preview_active = false;
        ack_preview_remaining = 0;
    }

    ESP_LOGI(
        TAG,
        "DND %s",
        enabled ? "enabled" : "disabled"
    );
}

bool reminder_engine_is_dnd_enabled()
{
    return dnd_enabled;
}

void reminder_engine_update(
    std::time_t current_time
)
{
    const uint64_t now_ms =
        current_millis();

    user_statistics_update_day();

    if (active_reminder.active)
    {
        const bool timed_out =
            active_reminder.display_ms > 0 &&
            now_ms - active_reminder.started_ms >=
                active_reminder.display_ms;

        if (timed_out)
        {
            if (active_reminder.type == ReminderType::HYDRATION)
            {
                hydration_note_miss();
            }
            else
            {
                type_note_miss(active_reminder.type);
            }
            if (active_reminder.require_ack)
            {
                user_statistics_record_miss(
                    active_reminder.type,
                    statistics_token_id(
                        active_reminder.type,
                        active_reminder.item_index
                    )
                );
            }

            recent_miss.valid = true;
            recent_miss.type = active_reminder.type;
            recent_miss.item_index = active_reminder.item_index;
            recent_miss.sched_minute = active_reminder.sched_minute;
            recent_miss.counted = active_reminder.require_ack;
            recent_miss.ended_ms = now_ms;

            finish_active_reminder();
        }
    }

    if (
        snoozed_reminder.valid &&
        now_ms >= snoozed_reminder.due_ms
    )
    {
        enqueue_reminder(
            snoozed_reminder.reminder
        );

        snoozed_reminder.valid = false;
    }

    std::tm time_info = {};

    localtime_r(
        &current_time,
        &time_info
    );

    ledger_roll(time_info);

    update_standard_reminder(
        ReminderType::HYDRATION,
        time_info
    );

    update_standard_reminder(
        ReminderType::STRETCH,
        time_info
    );

    update_standard_reminder(
        ReminderType::EYE,
        time_info
    );

    update_standard_reminder(
        ReminderType::WALK,
        time_info
    );

    update_meditation(time_info);
    update_medication(time_info);
    update_custom(time_info);
    update_bottle_clean(time_info);
    update_sadhana(time_info, current_time);

    start_next_queued_reminder();
}

bool reminder_engine_has_active_reminder()
{
    return active_reminder.active;
}

const ActiveReminder*
reminder_engine_get_active_reminder()
{
    if (!active_reminder.active)
    {
        return nullptr;
    }

    return &active_reminder;
}

ReminderType reminder_engine_get_active_type()
{
    return active_reminder.type;
}

void reminder_engine_acknowledge_active()
{
    if (!active_reminder.active)
    {
        ESP_LOGW(TAG, "No active reminder to acknowledge");
        return;
    }

    if (active_reminder.type == ReminderType::HYDRATION)
    {
        reminder_engine_note_drink(std::time(nullptr));
    }
    type_note_ack(active_reminder.type);
    done_today_add(active_reminder.type, active_reminder.sched_minute);

    user_statistics_record_ack(
        active_reminder.type,
        statistics_token_id(
            active_reminder.type,
            active_reminder.item_index
        )
    );

    /*
     * Snapshot the queue before finishing the current reminder.
     * One ACK clears the current reminder normally, then every reminder
     * already waiting is shown for five seconds and auto-cleared.
     */
    ack_preview_remaining = queue_count;
    ack_preview_active = ack_preview_remaining > 0;

    ESP_LOGI(
        TAG,
        "Acknowledging active reminder; queued previews=%u",
        static_cast<unsigned>(ack_preview_remaining)
    );

    finish_active_reminder();
    start_next_queued_reminder();
}


std::size_t reminder_engine_get_queue_count()
{
    return queue_count;
}

bool reminder_engine_is_ack_preview_active()
{
    return ack_preview_active ||
           (
               active_reminder.active &&
               !active_reminder.require_ack &&
               active_reminder.display_ms == ACK_QUEUE_PREVIEW_MS
           );
}

void reminder_engine_snooze_active()
{
    if (!active_reminder.active)
    {
        ESP_LOGW(TAG, "No active reminder to snooze");
        return;
    }

    /*
     * FR-REM-05: snooze works for medication and for any reminder whose
     * config has snooze_min > 0 (sent from the app only). Others ignore it.
     */
    if (active_reminder.snooze_min == 0)
    {
        ESP_LOGW(
            TAG,
            "Snooze rejected for %s; snooze is off for it",
            reminder_type_name(active_reminder.type)
        );
        return;
    }

    if (active_reminder.type == ReminderType::MEDICATION)
    {
        user_statistics_record_medication_snooze(
            statistics_token_id(
                active_reminder.type,
                active_reminder.item_index
            )
        );
    }

    QueuedReminder reminder;

    reminder.type = active_reminder.type;
    reminder.item_index = active_reminder.item_index;
    reminder.schedule_index = active_reminder.schedule_index;
    reminder.sched_minute = active_reminder.sched_minute;   // a snoozed dose still fills its own dot
    reminder.display_ms = active_reminder.display_ms;
    reminder.require_ack = active_reminder.require_ack;
    reminder.snooze_min = active_reminder.snooze_min;

    snoozed_reminder.valid = true;
    snoozed_reminder.reminder = reminder;

    snoozed_reminder.due_ms =
        current_millis() +
        (
            static_cast<uint64_t>(
                active_reminder.snooze_min
            ) *
            60ULL *
            1000ULL
        );

    ESP_LOGI(
        TAG,
        "%s snoozed for %u minutes",
        reminder_type_name(active_reminder.type),
        static_cast<unsigned>(active_reminder.snooze_min)
    );

    finish_active_reminder();
    start_next_queued_reminder();
}

void reminder_engine_set_hold(bool hold)
{
    if (activation_hold == hold) return;
    activation_hold = hold;
    ESP_LOGI(TAG, "Reminder hold %s (queued: %u)", hold ? "on: OTA or audio upload owns the display" : "off",
             static_cast<unsigned>(queue_count));
    if (hold && active_reminder.active)
    {
        // Put the reminder on screen back at the front of the queue; it is shown again in full afterwards.
        QueuedReminder again;
        again.type = active_reminder.type;
        again.item_index = active_reminder.item_index;
        again.schedule_index = active_reminder.schedule_index;
        again.display_ms = active_reminder.display_ms;
        again.require_ack = active_reminder.require_ack;
        again.snooze_min = active_reminder.snooze_min;
        if (queue_count < REMINDER_QUEUE_SIZE)
        {
            queue_head = (queue_head + REMINDER_QUEUE_SIZE - 1) % REMINDER_QUEUE_SIZE;
            reminder_queue[queue_head] = again;
            ++queue_count;
        }
        else
        {
            ESP_LOGW(TAG, "Queue full: %s on screen is not requeued", reminder_type_name(again.type));
        }
        finish_active_reminder();
    }
    if (!hold) start_next_queued_reminder();
}

bool reminder_engine_is_held()
{
    return activation_hold;
}

void reminder_engine_cancel_active()
{
    finish_active_reminder();
    start_next_queued_reminder();
}

bool reminder_engine_answer_recent_miss()
{
    /*
     * FR-REM-04 grace: a sip up to GRACE_MS after a reminder ended unanswered
     * still counts as done: the miss becomes an acknowledgement.
     */
    if (!recent_miss.valid || current_millis() - recent_miss.ended_ms > GRACE_MS)
    {
        recent_miss.valid = false;
        return false;
    }
    const RecentMiss m = recent_miss;
    recent_miss.valid = false;

    const char* token = statistics_token_id(m.type, m.item_index);
    if (m.counted) user_statistics_undo_miss(m.type, token);
    user_statistics_record_ack(m.type, token);
    if (m.type == ReminderType::HYDRATION) reminder_engine_note_drink(std::time(nullptr));
    type_note_ack(m.type);
    done_today_add(m.type, m.sched_minute);
    ESP_LOGI(TAG, "Late sip within grace: %s counted as done", reminder_type_name(m.type));
    return true;
}

void reminder_engine_pause(uint32_t minutes)
{
    if (minutes == 0)
    {
        pause_until_ms = 0;
        ESP_LOGI(TAG, "Pause ended");
        return;
    }
    pause_until_ms = current_millis() + static_cast<uint64_t>(minutes) * 60000ULL;

    /* Drop waiting non-medication reminders, like DND. */
    QueuedReminder kept[REMINDER_QUEUE_SIZE] = {};
    std::size_t kept_count = 0;
    for (std::size_t i = 0; i < queue_count; ++i)
    {
        const QueuedReminder& q = reminder_queue[(queue_head + i) % REMINDER_QUEUE_SIZE];
        if (q.type == ReminderType::MEDICATION) kept[kept_count++] = q;
    }
    queue_head = 0;
    queue_tail = kept_count % REMINDER_QUEUE_SIZE;
    queue_count = kept_count;
    for (std::size_t i = 0; i < kept_count; ++i) reminder_queue[i] = kept[i];
    ack_preview_active = false;
    ack_preview_remaining = 0;
    ESP_LOGI(TAG, "Paused for %u minutes (medication still shown)", static_cast<unsigned>(minutes));
}

uint32_t reminder_engine_pause_remaining_s()
{
    const uint64_t now = current_millis();
    if (pause_until_ms == 0 || now >= pause_until_ms) return 0;
    return static_cast<uint32_t>((pause_until_ms - now + 999) / 1000);
}
