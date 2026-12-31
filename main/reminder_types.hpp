#pragma once

#include <cstddef>
#include <cstdint>

static constexpr std::size_t MAX_ABSOLUTE_TIMES = 24;   // hourly all day

static constexpr std::size_t MAX_MEDICINES = 8;
static constexpr std::size_t MAX_DOSES_PER_MEDICINE = 8;

static constexpr std::size_t MAX_CUSTOM_EVENTS = 16;

static constexpr std::size_t REMINDER_ID_LENGTH = 24;
static constexpr std::size_t REMINDER_LABEL_LENGTH = 64;

enum class ReminderType : uint8_t
{
    HYDRATION,
    STRETCH,
    EYE,
    WALK,
    MEDITATION,
    MEDICATION,
    CUSTOM,
    BOTTLE_CLEAN,
    COUNT
};

struct ReminderTime
{
    uint8_t hour = 0;
    uint8_t minute = 0;
};

struct ReminderDate
{
    int year = 0;
    uint8_t month = 0;
    uint8_t day = 0;
};

/*
 * Hydration, stretch, eye and walk.
 */
struct ReminderConfig
{
    bool enabled = false;
    uint32_t display_ms = 10000;
    bool require_ack = true;

    // 0 means every day; bit 0 is Sunday.
    uint8_t day_mask = 0;
    ReminderDate start_date = {};
    ReminderDate end_date = {};

    ReminderTime absolute_times[MAX_ABSOLUTE_TIMES] = {};
    std::size_t absolute_time_count = 0;

    // User sound: /mp3/NNNN.mp3 uploaded by the app (1000..9999), 0 = built-in tone.
    uint16_t sound = 0;
};

struct MeditationWindow
{
    ReminderTime start = {};
    ReminderTime end = {};
};

struct MeditationConfig
{
    bool enabled = false;
    uint32_t display_ms = 600000;
    bool require_ack = true;
    uint8_t day_mask = 0;
    ReminderDate start_date = {};
    ReminderDate end_date = {};
    MeditationWindow times[MAX_ABSOLUTE_TIMES] = {};
    std::size_t time_count = 0;
    // Meditation music (e.g. an uploaded OM mantra) is set with audio.meditation.tracks.
};

struct MedicationItem
{
    bool enabled = true;

    char id[REMINDER_ID_LENGTH] = {};
    char label[REMINDER_LABEL_LENGTH] = {};

    ReminderDate start_date = {};
    ReminderDate end_date = {};

    uint8_t day_mask = 0;

    ReminderTime doses[MAX_DOSES_PER_MEDICINE] = {};
    std::size_t dose_count = 0;

    // User sound: /mp3/NNNN.mp3 uploaded by the app (1000..9999), 0 = built-in tone.
    uint16_t sound = 0;

    /*
     * Label drawing configuration.
     */
    int16_t text_x = 120;
    int16_t text_y = 160;

    uint8_t text_size = 1;
    uint16_t text_color = 0xFFFF;

    /*
     * Text alignment:
     * 0 = left
     * 1 = center
     * 2 = right
     */
    uint8_t text_align = 1;

    /*
     * Maximum width available for wrapped text.
     */
    uint16_t text_width = 180;
};

struct MedicationConfig
{
    bool enabled = false;

    bool require_ack = true;

    /*
     * Snooze exists only for medication.
     */
    uint16_t snooze_min = 10;

    uint32_t display_ms = 60000;

    MedicationItem medicines[MAX_MEDICINES] = {};
    std::size_t medicine_count = 0;
};

struct CustomEvent
{
    bool enabled = true;
    char id[REMINDER_ID_LENGTH] = {};
    char label[REMINDER_LABEL_LENGTH] = {};
    uint32_t display_ms = 0;   // 0 = use the display_ms of the whole custom block
    uint8_t day_mask = 0;
    ReminderDate start_date = {};
    ReminderDate end_date = {};
    ReminderTime times[MAX_ABSOLUTE_TIMES] = {};
    std::size_t time_count = 0;

    // This reminder's own song: /mp3/NNNN.mp3 uploaded by the app (1000..9999).
    // 0 = placeholder, no song chosen yet: the built-in custom tone plays.
    uint16_t sound = 0;

    // The label is the card's title line: colour, align and width apply there. The line sits below the
    // picture and picks its own font size, so text_x, text_y and text_size are only used by the
    // FROST_LEGACY_REMINDER_SCREENS build.
    int16_t text_x = 120;
    int16_t text_y = 160;
    uint8_t text_size = 1;
    uint16_t text_color = 0xFFFF;
    uint8_t text_align = 1;
    uint16_t text_width = 180;
};

struct CustomReminderConfig
{
    bool enabled = false;
    uint32_t display_ms = 60000;
    bool require_ack = true;
    CustomEvent events[MAX_CUSTOM_EVENTS] = {};
    std::size_t event_count = 0;
};

/*
 * Bottle-clean reminder. Calendar-day intervals are anchored to start_date.
 */
struct BottleCleanConfig
{
    bool enabled = false;
    ReminderDate start_date = {};
    ReminderDate end_date = {};
    uint16_t interval_days = 7;
    ReminderTime time = {9, 0};
    uint32_t display_ms = 15000;
    bool require_ack = true;

    // User sound: /mp3/NNNN.mp3 uploaded by the app (1000..9999), 0 = built-in tone.
    uint16_t sound = 0;
};

struct ActiveReminder
{
    bool active = false;

    ReminderType type = ReminderType::HYDRATION;

    /*
     * Medication:
     * item_index = medicine index
     * schedule_index = dose index
     *
     * Custom:
     * item_index = event index
     */
    int item_index = -1;
    int schedule_index = -1;
    int sched_minute = -1;   // minute of the day it was scheduled for (home dots), -1 = not from the schedule

    uint64_t started_ms = 0;
    uint32_t display_ms = 0;

    bool require_ack = false;

    /*
     * Kept here because the currently active medication reminder
     * needs to store its snooze duration.
     * It remains 0 for every non-medication reminder.
     */
    uint16_t snooze_min = 0;
};
