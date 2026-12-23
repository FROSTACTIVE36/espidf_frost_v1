#pragma once

#include <cstddef>
#include <cstdint>

static constexpr std::size_t MAX_ABSOLUTE_TIMES = 24;   // hourly all day
// Hydration, stretch, eye and walk: fixed times plus interval times (FR-REM-01), e.g. every 30 min all day.
static constexpr std::size_t MAX_STANDARD_TIMES = 48;
static constexpr uint16_t MIN_INTERVAL_MIN = 15;
static constexpr uint16_t MAX_INTERVAL_MIN = 720;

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
    SADHANA,        // daily spiritual practice: mantra, picture, repetitions, streak (Frost_Spiritual)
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

    // Sorted fixed times, including the ones an interval expands to.
    ReminderTime absolute_times[MAX_STANDARD_TIMES] = {};
    std::size_t absolute_time_count = 0;
    // FR-REM-01 interval mode: every interval_min minutes from interval_start to interval_end
    // (0 = no interval). Kept for logs; the times above already include it.
    uint16_t interval_min = 0;
    // FR-REM-05: snooze from the app (0 = off, 1..120 min). Medication has its own.
    uint16_t snooze_min = 0;
    ReminderTime interval_start = {};
    ReminderTime interval_end = {};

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
    // Temporary Chakra habit ("style": "chakra"): 7 chakra screens with a breathing ring,
    // 7 breaths each and 21 on the last; display_ms is then set from the breaths.
    bool chakra = false;
    uint8_t inhale_s = 4;
    uint8_t exhale_s = 4;
};

/* Chakra habit: each chakra screen lasts as long as its mantra recording (played once at its start),
 * with the breathing ring running 4 s in / 4 s out meanwhile, and a 30 s rest between two chakras. */
constexpr int CHAKRA_COUNT = 7;
constexpr uint32_t CHAKRA_REST_MS = 30000;
// = length of /mp3/0081.mp3 .. /mp3/0087.mp3 on the SD card (Muladhara .. Sahasrara), in ms;
// update if the recordings change.
constexpr uint32_t CHAKRA_MS[CHAKRA_COUNT] = {14237, 15073, 15073, 19749, 25443, 23589, 23589};
inline uint32_t chakra_ms(int chakra) { return CHAKRA_MS[chakra < 0 ? 0 : chakra >= CHAKRA_COUNT ? CHAKRA_COUNT - 1 : chakra]; }
// The session opens with the intro picture (meditating figure, 7 chakras) before Muladhara;
// its last CHAKRA_INTRO_FADE_MS cross-fade into the Muladhara picture.
constexpr uint32_t CHAKRA_INTRO_MS = 3000;
constexpr uint32_t CHAKRA_INTRO_FADE_MS = 300;

// inhale_s / exhale_s only pace the ring now; the length follows the recordings.
inline uint32_t chakra_session_ms(uint8_t /*inhale_s*/ = 4, uint8_t /*exhale_s*/ = 4)
{
    uint32_t ms = CHAKRA_INTRO_MS + (CHAKRA_COUNT - 1) * CHAKRA_REST_MS;
    for (const uint32_t c : CHAKRA_MS) ms += c;
    return ms;
}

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
    char id[REMINDER_ID_LENGTH] = {};
    char label[REMINDER_LABEL_LENGTH] = {};
    uint8_t day_mask = 0;
    ReminderDate start_date = {};
    ReminderDate end_date = {};
    ReminderTime times[MAX_ABSOLUTE_TIMES] = {};
    std::size_t time_count = 0;

    // User sound: /mp3/NNNN.mp3 uploaded by the app (1000..9999), 0 = built-in tone.
    uint16_t sound = 0;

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
    uint16_t snooze_min = 0;   // FR-REM-05: 0 = off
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
    uint16_t snooze_min = 0;   // FR-REM-05: 0 = off
};

/*
 * Sadhana: a daily practice. At its time on its days (from start_date) a ready screen waits
 * for the user to lift the bottle and put it back; then the session screen shows the chosen
 * picture with the label, a progress ring over duration_min and an "n / repeat" counter, and
 * the mantra (an SD track) plays `repeat` times spread evenly over the session. Lifting the
 * bottle pauses it, docking resumes. A session that runs to the end counts the day; the
 * sadhana is finished when streak_days days are done (missed days are counted, not reset).
 * See docs/SADHANA.md.
 */
static constexpr std::size_t MAX_SADHANAS = 8;
/* Pictures, by config name. 0..6 are the chakra pictures (Muladhara .. Sahasrara), 7 the
 * intro picture (meditating figure). A new picture (e.g. from the Animation portal) needs a
 * name here and its asset in SADHANA_PICTURE_ASSETS (display.cpp), in the same place. */
constexpr int SADHANA_PICTURE_COUNT = 8;
constexpr const char* SADHANA_PICTURE_NAMES[SADHANA_PICTURE_COUNT] = {
    "muladhara", "svadhisthana", "manipura", "anahata", "vishuddha", "ajna", "sahasrara", "intro"};
constexpr int SADHANA_PICTURE_DEFAULT = 6;        // Sahasrara (OM): unknown picture names
constexpr uint32_t SADHANA_MIN_REPEAT_MS = 4000;  // one mantra clip; repeats closer than this are capped
constexpr uint32_t SADHANA_WAIT_MS = 30U * 60U * 1000U;      // ready screen waits this long for the bottle; then the day is missed
constexpr uint32_t SADHANA_PAUSE_MAX_MS = 10U * 60U * 1000U; // paused (bottle off) longer than this: the session ends early
constexpr uint32_t SADHANA_INTRO_MS = 3000;       // optional intro picture before the session ("intro": true)
constexpr uint32_t SADHANA_INTRO_FADE_MS = 300;   // its last part cross-fades into the session picture

struct SadhanaItem
{
    bool enabled = true;
    char id[REMINDER_ID_LENGTH] = {};
    char label[REMINDER_LABEL_LENGTH] = {};
    ReminderTime time = {6, 0};
    uint8_t day_mask = 0;                 // 0 = every day; bit 0 is Sunday
    ReminderDate start_date = {};
    ReminderDate end_date = {};           // optional (year 0 = none)
    uint16_t mantra_track = 86;           // /mp3/NNNN.mp3 on the SD card (1..9999), 0 = silent
    uint16_t duration_min = 10;           // 1..120
    uint8_t picture = SADHANA_PICTURE_DEFAULT;
    uint16_t repeat = 108;                // 1..1008 mantra repetitions in the session
    uint16_t streak_days = 21;            // days to complete it (missed days do not reset); 0 = keeps going
    bool intro = false;                   // show the intro picture for SADHANA_INTRO_MS first
};

struct SadhanaConfig
{
    bool enabled = false;
    SadhanaItem items[MAX_SADHANAS] = {};
    std::size_t count = 0;
};

/* The mantra session alone (the intro, if any, comes before it). */
inline uint32_t sadhana_session_ms(const SadhanaItem& s)
{
    return static_cast<uint32_t>(s.duration_min) * 60000U;
}

inline uint32_t sadhana_intro_ms(const SadhanaItem& s)
{
    return s.intro ? SADHANA_INTRO_MS : 0U;
}

/* Repetitions that fit: at most one per SADHANA_MIN_REPEAT_MS. */
inline uint16_t sadhana_repeats(const SadhanaItem& s)
{
    const uint32_t fit = sadhana_session_ms(s) / SADHANA_MIN_REPEAT_MS;
    const uint32_t want = s.repeat ? s.repeat : 1;
    return static_cast<uint16_t>(want < fit ? want : (fit ? fit : 1));
}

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
