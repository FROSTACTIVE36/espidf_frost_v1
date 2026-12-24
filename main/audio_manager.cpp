#include "audio_manager.hpp"
#include "frost_tune.hpp"
#include "aura_ui.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "dfplayer.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

/* Play a reminder's own sound (user sound or built-in), after the cue bell (FR-AUD-08). */
static void play_reminder_sound_now(ReminderType type, uint16_t sound, bool restart_background);

namespace
{
const char* TAG = "AUDIO_MANAGER";

/* FR-AUD-03: volume last sent to the DFPlayer, and whether it is night now. */
uint8_t applied_volume = 255;
bool night_now = false;

/*
 * These defaults are used only when JSON has not supplied playlists.
 * JSON can replace both playlists at runtime.
 */
AudioManagerConfig audio_config = {
    .volume = 20,
    .pomodoro = {
        .enabled = true,
        .tracks = {50, 51, 52},
        .track_count = 3
    },
    .meditation = {
        .enabled = true,
        .tracks = {22},
        .track_count = 1
    },
    .healing = {
        .enabled = true,
        .tracks = {60, 61, 62},
        .track_count = 3
    },
    .healing_require_dock = false,
    .healing_schedules = {
        {
            .enabled = false,
            .day_mask = 0,
            .start_hour = 6,
            .start_minute = 0,
            .end_hour = 7,
            .end_minute = 0
        }
    },
    .healing_schedule_count = 1
};

/*
 * Reminder announcement tracks remain fixed for this phase.
 * We can move them into JSON in the next phase.
 */
constexpr uint16_t TONE_WELCOME      = 1;   // /mp3/0001.mp3
constexpr uint16_t TONE_HYDRATION_1  = 11;  // /mp3/0011.mp3
//constexpr uint16_t TONE_HYDRATION_2  = 12;  // /mp3/0012.mp3
constexpr uint16_t TONE_EYE          = 13;  // /mp3/0013.mp3
constexpr uint16_t TONE_STRETCH      = 14;  // /mp3/0014.mp3
constexpr uint16_t TONE_MEDICATION   = 15;  // /mp3/0015.mp3
constexpr uint16_t TONE_CLEAN_SOFT   = 16;  // /mp3/0016.mp3
constexpr uint16_t TONE_CLEAN_HARD   = 17;  // /mp3/0017.mp3
constexpr uint16_t TONE_HEALING      = 18;  // /mp3/0018.mp3
constexpr uint16_t TONE_WALK         = 19;  // /mp3/0019.mp3
constexpr uint16_t TONE_POMO_FOCUS   = 20;  // /mp3/0020.mp3
constexpr uint16_t TONE_POMO_BREAK   = 21;  // /mp3/0021.mp3
constexpr uint16_t TONE_MEDITATION   = 22;  // /mp3/0022.mp3
constexpr uint16_t TONE_CUSTOM       = 23;  // /mp3/0023.mp3
constexpr uint16_t TONE_PLACE_BOTTLE = 24;  // /mp3/0024.mp3
constexpr uint16_t TONE_LOW_WATER    = 30;  // /mp3/0030.mp3
/*
 * FR-AUD-08: one short bell whenever the screen asks the user to act (a reminder, the
 * bottle-away prompt, a Sadhana or Pomodoro ready or paused screen), so the cue is heard.
 * For now it reuses a sound already on every SD card: /mp3/0028.mp3 (the "setup complete"
 * tone, heard only at the end of bottle setup), cut to CUE_BELL_MAX_MS so it stays short.
 * A real bell can replace it later by changing the number. CUE_BELL_ENABLED false: off.
 */
constexpr uint16_t TONE_CUE_BELL = 28;   // /mp3/0028.mp3, same file as TONE_CAL_SUCCESS
constexpr bool CUE_BELL_ENABLED = true;
constexpr int64_t CUE_BELL_MAX_MS = 1500;
/* A bell played on its own is stopped at this time (ms, 0 = none) if it is still playing. */
int64_t cue_bell_stop_ms = 0;
constexpr uint16_t TONE_CAL_REMOVE_BOTTLE = 25; // /mp3/0025.mp3
constexpr uint16_t TONE_CAL_EMPTY_BOTTLE  = 26; // /mp3/0026.mp3
constexpr uint16_t TONE_CAL_FULL_BOTTLE   = 27; // /mp3/0027.mp3
constexpr uint16_t TONE_CAL_SUCCESS       = 28; // /mp3/0028.mp3
constexpr uint16_t TONE_CAL_FAILED        = 29; // /mp3/0029.mp3

/*
 * Voice prompts: with voice N > 0 these announcement tracks play from
 * /NN/NNN.mp3 (same numbers). Healing intro (18) and every music or
 * playlist track stay in /mp3.
 */
bool is_voice_prompt_track(uint16_t track)
{
    switch (track)
    {
        case TONE_WELCOME:
        case TONE_HYDRATION_1:
        case TONE_EYE:
        case TONE_STRETCH:
        case TONE_MEDICATION:
        case TONE_CLEAN_SOFT:
        case TONE_CLEAN_HARD:
        case TONE_WALK:
        case TONE_POMO_FOCUS:
        case TONE_POMO_BREAK:
        case TONE_MEDITATION:
        case TONE_CUSTOM:
        case TONE_PLACE_BOTTLE:
        case TONE_CAL_REMOVE_BOTTLE:
        case TONE_CAL_EMPTY_BOTTLE:
        case TONE_CAL_FULL_BOTTLE:
        case TONE_CAL_SUCCESS:
        case TONE_CAL_FAILED:
        case TONE_LOW_WATER:
            return true;

        default:
            return false;
    }
}

constexpr char VOICE_NVS_NAMESPACE[] = "frost_audio";  // shared with the saved volume
constexpr char VOICE_NVS_KEY[] = "voice";
constexpr uint8_t MAX_VOICE = 99;

/* Read from the main loop, written by the serial console task. */
std::atomic<uint8_t> voice_folder{0};

/* VOICE:PLAY request from the console task: folder << 8 | track, 0 = none. */
std::atomic<uint16_t> voice_test_request{0};

/* EOL station speaker test from the console task: play the welcome tone. */
std::atomic<bool> eol_tone_request{false};

/* Voice folder to use for this track, or 0 for the /mp3 tone. */
uint8_t voice_for_track(uint16_t track)
{
    const uint8_t voice = voice_folder.load();
    return (voice > 0 && is_voice_prompt_track(track)) ? voice : 0;
}

/*
 * A voice prompt that is playing. DFPlayer can only "advert" files from
 * /ADVERT, so a voice prompt cannot play over music: it replaces the music,
 * and the current background track restarts from its beginning when the
 * prompt ends (BUSY low, then high). If the voice file never starts (missing
 * on the card), the /mp3 tone plays instead.
 */
struct VoicePrompt
{
    bool active = false;
    bool saw_busy = false;
    bool fell_back = false;
    bool is_test = false;
    bool restart_background = false;
    uint8_t folder = 0;
    uint16_t track = 0;
    uint16_t user_track = 0;   // a user sound (/mp3/1000..9999); track is then the built-in fallback
    // The cue bell before a reminder: once it has played, the reminder's own sound follows.
    bool then_reminder = false;
    ReminderType then_type = ReminderType::HYDRATION;
    uint16_t then_sound = 0;
    int64_t command_ms = 0;
};

VoicePrompt prompt = {};

AudioBackgroundMode background_mode =
    AudioBackgroundMode::NONE;

/* Background mode temporarily paused by meditation. */
AudioBackgroundMode mode_before_meditation =
    AudioBackgroundMode::NONE;

std::size_t playlist_index = 0;
bool waiting_for_track_start = false;
bool saw_track_playing = false;
int64_t command_time_ms = 0;
int64_t idle_since_ms = 0;

/*
 * Pomodoro and healing first play a spoken announcement.
 * The configured background playlist starts only after BUSY has
 * gone LOW (announcement started) and then HIGH (announcement ended).
 */
bool background_announcement_pending = false;
bool announcement_saw_busy_low = false;
uint16_t pending_announcement_track = 0;
int64_t announcement_command_ms = 0;
uint8_t announcement_voice = 0;        // folder the announcement plays from, 0 = /mp3
bool announcement_fell_back = false;   // voice file did not start; /mp3 tone sent

bool dock_is_present = false;
bool healing_paused_for_undock = false;

void stop_background(AudioBackgroundMode mode);

int64_t now_ms()
{
    return esp_timer_get_time() / 1000;
}

const AudioPlaylistConfig* active_playlist()
{
    switch (background_mode)
    {
        case AudioBackgroundMode::POMODORO:
            return &audio_config.pomodoro;

        case AudioBackgroundMode::MEDITATION:
            return &audio_config.meditation;

        case AudioBackgroundMode::HEALING:
            return &audio_config.healing;

        case AudioBackgroundMode::NONE:
        default:
            return nullptr;
    }
}

uint16_t reminder_track(ReminderType type)
{
    switch (type)
    {
        case ReminderType::HYDRATION:
            return TONE_HYDRATION_1;

        case ReminderType::STRETCH:
            return TONE_STRETCH;

        case ReminderType::EYE:
            return TONE_EYE;

        case ReminderType::WALK:
            return TONE_WALK;

        case ReminderType::MEDITATION:
            return TONE_MEDITATION;

        case ReminderType::MEDICATION:
            return TONE_MEDICATION;

        case ReminderType::BOTTLE_CLEAN:
            return TONE_CLEAN_SOFT;

        default:
            return TONE_CUSTOM;
    }
}

uint16_t current_background_track()
{
    const AudioPlaylistConfig* playlist =
        active_playlist();

    if (
        playlist == nullptr ||
        !playlist->enabled ||
        playlist->track_count == 0
    )
    {
        return 0;
    }

    return playlist->tracks[
        playlist_index % playlist->track_count
    ];
}

void reset_track_detection()
{
    waiting_for_track_start = false;
    saw_track_playing = false;
    command_time_ms = 0;
    idle_since_ms = 0;
}

void reset_announcement_detection()
{
    background_announcement_pending = false;
    announcement_saw_busy_low = false;
    pending_announcement_track = 0;
    announcement_command_ms = 0;
    announcement_voice = 0;
    announcement_fell_back = false;
}

void play_current_background_track()
{
    const uint16_t track =
        current_background_track();

    if (track == 0)
    {
        ESP_LOGW(
            TAG,
            "No enabled/configured tracks for background mode=%u",
            static_cast<unsigned>(background_mode)
        );
        return;
    }

    ESP_LOGI(
        TAG,
        "Background mode=%u track=%u index=%u",
        static_cast<unsigned>(background_mode),
        static_cast<unsigned>(track),
        static_cast<unsigned>(playlist_index)
    );

    if (dfplayer_play_track(track) == ESP_OK)
    {
        waiting_for_track_start = true;
        saw_track_playing = false;
        command_time_ms = now_ms();
        idle_since_ms = 0;
    }
}

void start_voice_prompt(uint8_t folder, uint16_t track, bool is_test)
{
    const bool interrupts_music =
        background_mode != AudioBackgroundMode::NONE ||
        (prompt.active && prompt.restart_background);

    if (interrupts_music && !prompt.active)
    {
        ESP_LOGI(
            TAG,
            "Voice prompt replaces background mode=%u; its track restarts after the prompt",
            static_cast<unsigned>(background_mode)
        );
    }

    ESP_LOGI(
        TAG,
        "Voice prompt /%02u/%03u.mp3%s",
        static_cast<unsigned>(folder),
        static_cast<unsigned>(track),
        is_test ? " (test)" : ""
    );

    prompt = {};
    prompt.active = true;
    prompt.is_test = is_test;
    prompt.restart_background = interrupts_music;
    prompt.folder = folder;
    prompt.track = track;
    prompt.command_ms = now_ms();

    if (dfplayer_play_folder_track(folder, static_cast<uint8_t>(track)) != ESP_OK)
    {
        /* Let the watcher fall back to the tone at once. */
        prompt.command_ms -= 1500;
    }
}

/*
 * A user sound (audio upload) in place of a reminder tone. Plays like a voice
 * prompt: it replaces background music, which restarts after it, and when the
 * file does not start (not on the card) the built-in tone plays instead.
 */
void start_user_prompt(uint16_t user_track, uint16_t fallback_track)
{
    const bool interrupts_music =
        background_mode != AudioBackgroundMode::NONE ||
        (prompt.active && prompt.restart_background);

    ESP_LOGI(TAG, "User sound /mp3/%04u.mp3 (built-in fallback %u)", static_cast<unsigned>(user_track),
             static_cast<unsigned>(fallback_track));

    prompt = {};
    prompt.active = true;
    prompt.restart_background = interrupts_music;
    prompt.track = fallback_track;
    prompt.user_track = user_track;
    prompt.command_ms = now_ms();

    if (dfplayer_play_track(user_track) != ESP_OK)
    {
        prompt.command_ms -= 1500;
    }
}

/*
 * Every announcement and prompt goes through here.
 * voice 0: exactly the original behaviour (advert over music, else /mp3).
 */
void play_announcement(uint16_t track, bool allow_advert)
{
    const uint8_t folder = voice_for_track(track);

    if (folder != 0)
    {
        start_voice_prompt(folder, track, false);
        return;
    }

    if (allow_advert && background_mode != AudioBackgroundMode::NONE)
    {
        dfplayer_play_advertisement(track);
        return;
    }

    dfplayer_play_track(track);
}

/* Returns true while a voice prompt owns the player (background logic waits). */
bool update_voice_prompt()
{
    if (!prompt.active)
    {
        return false;
    }

    const int64_t current_ms = now_ms();
    const int64_t elapsed = current_ms - prompt.command_ms;

    /* The cue bell before a reminder: after CUE_BELL_MAX_MS (or at once if it ended) the reminder's own
     * sound replaces it. A bell file that never started also ends here, so the reminder still plays. */
    if (prompt.then_reminder && elapsed >= CUE_BELL_MAX_MS)
    {
        const bool restart_after = prompt.restart_background;
        const ReminderType then_type = prompt.then_type;
        const uint16_t then_sound = prompt.then_sound;
        prompt = {};
        play_reminder_sound_now(then_type, then_sound, restart_after);
        return true;
    }

    /* Prompts are a few seconds long; never let a stuck BUSY line hold the player. */
    const int64_t PROMPT_MAX_MS = tune_u(TuneId::AUDIO_PROMPT_MAX_MS);  /* Macros tab (frost_tune) */
    const bool timed_out = elapsed >= PROMPT_MAX_MS;

    if (dfplayer_is_playing())
    {
        prompt.saw_busy = true;

        if (!timed_out)
        {
            return true;
        }

        ESP_LOGW(TAG, "Voice prompt BUSY still low after %d s; releasing the player",
                 static_cast<int>(PROMPT_MAX_MS / 1000));
    }

    if (prompt.saw_busy)
    {
        if (elapsed < 200)
        {
            return true;
        }

        if (prompt.is_test)
        {
            ESP_LOGI(
                "FROST_VOICE",
                "FROST_VOICE: DONE:%u:%u",
                static_cast<unsigned>(prompt.folder),
                static_cast<unsigned>(prompt.track)
            );
        }
    }
    else
    {
        if (elapsed < 1500)
        {
            return true;
        }

        if (prompt.is_test)
        {
            ESP_LOGW(
                "FROST_VOICE",
                "FROST_VOICE: ERR:NOT_STARTED /%02u/%03u.mp3 (missing on the SD card?)",
                static_cast<unsigned>(prompt.folder),
                static_cast<unsigned>(prompt.track)
            );
        }
        else if (!prompt.fell_back)
        {
            if (prompt.user_track != 0)
            {
                ESP_LOGW(TAG, "User sound /mp3/%04u.mp3 did not start (not on the card?); playing tone %u instead",
                         static_cast<unsigned>(prompt.user_track), static_cast<unsigned>(prompt.track));
            }
            else
            {
                ESP_LOGW(
                    TAG,
                    "Voice file /%02u/%03u.mp3 did not start; playing /mp3/%04u.mp3 instead",
                    static_cast<unsigned>(prompt.folder),
                    static_cast<unsigned>(prompt.track),
                    static_cast<unsigned>(prompt.track)
                );
            }

            prompt.fell_back = true;
            prompt.command_ms = current_ms;
            dfplayer_play_track(prompt.track);
            return true;
        }
    }

    const bool restart = prompt.restart_background;
    const bool then_reminder = prompt.then_reminder;
    const ReminderType then_type = prompt.then_type;
    const uint16_t then_sound = prompt.then_sound;
    prompt = {};

    if (then_reminder)
    {
        // The bell played: now the reminder's own voice prompt or tone, which restarts any music after it.
        play_reminder_sound_now(then_type, then_sound, restart);
        return true;
    }

    if (restart && background_mode != AudioBackgroundMode::NONE)
    {
        ESP_LOGI(TAG, "Voice prompt finished; restarting background music");
        reset_announcement_detection();
        reset_track_detection();
        play_current_background_track();
    }

    return false;
}

void begin_background_after_announcement(
    AudioBackgroundMode mode,
    uint16_t announcement_track
)
{
    const AudioPlaylistConfig* requested = nullptr;

    switch (mode)
    {
        case AudioBackgroundMode::POMODORO:
            requested = &audio_config.pomodoro;
            break;

        case AudioBackgroundMode::MEDITATION:
            requested = &audio_config.meditation;
            break;

        case AudioBackgroundMode::HEALING:
            requested = &audio_config.healing;
            break;

        case AudioBackgroundMode::NONE:
        default:
            break;
    }

    if (
        requested == nullptr ||
        !requested->enabled ||
        requested->track_count == 0
    )
    {
        ESP_LOGW(
            TAG,
            "Announcement track=%u played, but background mode=%u has no configured music",
            static_cast<unsigned>(announcement_track),
            static_cast<unsigned>(mode)
        );

        play_announcement(announcement_track, false);
        return;
    }

    if (background_mode != AudioBackgroundMode::NONE)
    {
        dfplayer_stop();
    }

    /* This session's announcement now owns the player. */
    prompt = {};

    background_mode = mode;
    playlist_index = 0;
    reset_track_detection();
    reset_announcement_detection();

    announcement_voice = voice_for_track(announcement_track);

    ESP_LOGI(
        TAG,
        "Playing mode=%u announcement track=%u%s before background music",
        static_cast<unsigned>(mode),
        static_cast<unsigned>(announcement_track),
        announcement_voice != 0 ? " (voice folder)" : ""
    );

    esp_err_t result = ESP_FAIL;

    if (announcement_voice != 0)
    {
        result = dfplayer_play_folder_track(
            announcement_voice,
            static_cast<uint8_t>(announcement_track)
        );
    }

    if (result != ESP_OK)
    {
        announcement_voice = 0;
        result = dfplayer_play_track(announcement_track);
    }

    if (result == ESP_OK)
    {
        background_announcement_pending = true;
        pending_announcement_track = announcement_track;
        announcement_command_ms = now_ms();
    }
    else
    {
        ESP_LOGW(TAG, "Announcement command failed; starting background immediately");
        play_current_background_track();
    }
}

void start_background(AudioBackgroundMode mode)
{
    const AudioPlaylistConfig* requested = nullptr;

    switch (mode)
    {
        case AudioBackgroundMode::POMODORO:
            requested = &audio_config.pomodoro;
            break;

        case AudioBackgroundMode::MEDITATION:
            requested = &audio_config.meditation;
            break;

        case AudioBackgroundMode::HEALING:
            requested = &audio_config.healing;
            break;

        case AudioBackgroundMode::NONE:
        default:
            break;
    }

    if (
        requested == nullptr ||
        !requested->enabled ||
        requested->track_count == 0
    )
    {
        ESP_LOGW(
            TAG,
            "Background mode=%u is disabled or has no tracks",
            static_cast<unsigned>(mode)
        );
        return;
    }

    if (background_mode == mode)
    {
        return;
    }

    /*
     * Only one background owner is allowed. Starting a new mode
     * replaces the previous one.
     */
    if (background_mode != AudioBackgroundMode::NONE)
    {
        dfplayer_stop();
    }

    background_mode = mode;
    playlist_index = 0;
    reset_track_detection();
    prompt = {};  // the new music replaces any voice prompt
    play_current_background_track();
}


bool minute_is_inside_window(
    int current_minute,
    int start_minute,
    int end_minute
)
{
    if (start_minute == end_minute)
    {
        /*
         * Equal start/end is treated as a full-day window.
         */
        return true;
    }

    if (start_minute < end_minute)
    {
        return
            current_minute >= start_minute &&
            current_minute < end_minute;
    }

    /*
     * Overnight window, for example 22:00 to 06:00.
     */
    return
        current_minute >= start_minute ||
        current_minute < end_minute;
}

bool day_mask_allows(uint8_t mask, int weekday)
{
    if (mask == 0)
    {
        return true;
    }

    return
        weekday >= 0 &&
        weekday <= 6 &&
        (mask & static_cast<uint8_t>(1U << weekday)) != 0;
}

bool healing_schedule_matches(
    const HealingScheduleConfig& schedule,
    const struct tm& local_time
)
{
    const int current =
        local_time.tm_hour * 60 + local_time.tm_min;

    const int start =
        schedule.start_hour * 60 + schedule.start_minute;

    const int end =
        schedule.end_hour * 60 + schedule.end_minute;

    if (start == end)
    {
        return day_mask_allows(schedule.day_mask, local_time.tm_wday);
    }

    if (start < end)
    {
        return
            current >= start &&
            current < end &&
            day_mask_allows(schedule.day_mask, local_time.tm_wday);
    }

    // Overnight: after midnight belongs to the previous day's schedule.
    if (current >= start)
    {
        return day_mask_allows(schedule.day_mask, local_time.tm_wday);
    }

    if (current < end)
    {
        const int previous_day = (local_time.tm_wday + 6) % 7;
        return day_mask_allows(schedule.day_mask, previous_day);
    }

    return false;
}

int active_healing_schedule_index(time_t now)
{
    if (
        !audio_config.healing.enabled ||
        audio_config.healing.track_count == 0 ||
        audio_config.healing_schedule_count == 0
    )
    {
        return -1;
    }

    struct tm local_time = {};

    if (localtime_r(&now, &local_time) == nullptr)
    {
        return -1;
    }

    for (
        std::size_t index = 0;
        index < audio_config.healing_schedule_count;
        ++index
    )
    {
        const HealingScheduleConfig& schedule =
            audio_config.healing_schedules[index];

        if (!schedule.enabled)
        {
            continue;
        }

        if (healing_schedule_matches(schedule, local_time))
        {
            return static_cast<int>(index);
        }
    }

    return -1;
}

void update_healing_schedule(time_t now)
{
    const int schedule_index =
        active_healing_schedule_index(now);

    if (schedule_index < 0)
    {
        healing_paused_for_undock = false;

        if (background_mode == AudioBackgroundMode::HEALING)
        {
            stop_background(AudioBackgroundMode::HEALING);
        }

        return;
    }

    const bool dock_allowed =
        !audio_config.healing_require_dock ||
        dock_is_present;

    if (!dock_allowed)
    {
        if (
            background_mode == AudioBackgroundMode::HEALING &&
            !healing_paused_for_undock
        )
        {
            ESP_LOGI(TAG, "Healing paused: dock required and undocked");
            dfplayer_pause();
            healing_paused_for_undock = true;
        }

        return;
    }

    if (healing_paused_for_undock)
    {
        if (background_mode == AudioBackgroundMode::HEALING)
        {
            ESP_LOGI(TAG, "Healing resumed: dock detected");
            dfplayer_resume();
        }

        healing_paused_for_undock = false;
        return;
    }

    if (background_mode == AudioBackgroundMode::NONE)
    {
        ESP_LOGI(
            TAG,
            "Healing schedule %d active; day/dock gates passed",
            schedule_index
        );

        audio_manager_start_healing();
    }
}

void stop_background(AudioBackgroundMode mode)
{
    if (background_mode != mode)
    {
        return;
    }

    background_mode = AudioBackgroundMode::NONE;
    playlist_index = 0;
    reset_track_detection();
    reset_announcement_detection();
    healing_paused_for_undock = false;
    prompt = {};  // stop also ends a voice prompt, as it ended an advert

    dfplayer_stop();
    ESP_LOGI(TAG, "Background playback stopped");
}
}

void audio_manager_suspend_for_sd()
{
    background_mode = AudioBackgroundMode::NONE;
    mode_before_meditation = AudioBackgroundMode::NONE;
    playlist_index = 0;
    reset_track_detection();
    reset_announcement_detection();
    healing_paused_for_undock = false;
    prompt = {};
    /* Check the DFPlayer BUSY pin (LOW = playing) before the card leaves it. Only a playing module
     * gets STOP, and the card is switched only once BUSY reads HIGH (or after 1.2 s with a second STOP). */
    if (dfplayer_is_playing())
    {
        ESP_LOGI(TAG, "DFPlayer is playing (BUSY low): sending STOP before the SD card switch");
        dfplayer_stop();
        int waited_ms = 0;
        for (; dfplayer_is_playing() && waited_ms < 1200; waited_ms += 20)
        {
            if (waited_ms == 600) dfplayer_stop();   // one more STOP if the first was missed
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (dfplayer_is_playing()) ESP_LOGW(TAG, "DFPlayer BUSY still low after %d ms; switching the card anyway", waited_ms);
        else ESP_LOGI(TAG, "DFPlayer stopped (BUSY high after %d ms)", waited_ms);
    }
    else
    {
        ESP_LOGI(TAG, "DFPlayer idle (BUSY high): no STOP needed");
    }
    vTaskDelay(pdMS_TO_TICKS(100));   // let the module release the card
    dfplayer_set_card_available(false);
    ESP_LOGI(TAG, "Audio suspended: SD card goes to the ESP32");
}

void audio_manager_resume_after_sd()
{
    dfplayer_reconnect(audio_config.volume);
    ESP_LOGI(TAG, "Audio resumed: SD card is back on the DFPlayer");
}

esp_err_t audio_manager_init()
{
    {
        nvs_handle_t handle = 0;
        uint8_t saved = 0;

        if (nvs_open(VOICE_NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK)
        {
            if (nvs_get_u8(handle, VOICE_NVS_KEY, &saved) != ESP_OK || saved > MAX_VOICE)
            {
                saved = 0;
            }
            nvs_close(handle);
        }

        voice_folder.store(saved);
        ESP_LOGI(TAG, "Voice prompts: voice=%u (%s)", static_cast<unsigned>(saved),
                 saved == 0 ? "tones from /mp3" : "spoken prompts from the voice folder");
    }

    prompt = {};
    background_mode = AudioBackgroundMode::NONE;
    mode_before_meditation = AudioBackgroundMode::NONE;
    playlist_index = 0;
    reset_track_detection();
    reset_announcement_detection();
    healing_paused_for_undock = false;

    return dfplayer_init(audio_config.volume);
}

void audio_manager_set_config(
    const AudioManagerConfig& config
)
{
    const AudioBackgroundMode previous_mode =
        background_mode;

    const bool was_running =
        previous_mode != AudioBackgroundMode::NONE;

    if (was_running)
    {
        dfplayer_stop();
    }

    audio_config = config;
    audio_config.volume =
        std::min<uint8_t>(audio_config.volume, 30);

    applied_volume = 255;   // audio_manager_update() applies day or night volume

    background_mode = AudioBackgroundMode::NONE;
    playlist_index = 0;
    reset_track_detection();
    reset_announcement_detection();
    healing_paused_for_undock = false;

    ESP_LOGI(
        TAG,
        "Audio JSON applied: volume=%u, pomodoro_tracks=%u, meditation_tracks=%u, healing_tracks=%u, require_dock=%d, healing_schedules=%u",
        static_cast<unsigned>(audio_config.volume),
        static_cast<unsigned>(audio_config.pomodoro.track_count),
        static_cast<unsigned>(audio_config.meditation.track_count),
        static_cast<unsigned>(audio_config.healing.track_count),
        audio_config.healing_require_dock,
        static_cast<unsigned>(audio_config.healing_schedule_count)
    );

    /*
     * If JSON changes while a session is active, restart that same
     * session using the newly configured playlist.
     */
    if (was_running)
    {
        start_background(previous_mode);
    }
}

const AudioManagerConfig& audio_manager_get_config()
{
    return audio_config;
}

bool audio_manager_set_volume(uint8_t volume)
{
    if (volume > 30)
    {
        ESP_LOGW(
            TAG,
            "Rejected volume=%u; valid range is 0..30",
            static_cast<unsigned>(volume)
        );

        return false;
    }

    audio_config.volume = volume;

    if (night_now && audio_config.night_volume <= 30)
    {
        ESP_LOGI(TAG, "Day volume saved as %u; night volume %u stays until morning",
                 static_cast<unsigned>(volume), static_cast<unsigned>(audio_config.night_volume));
        return true;
    }

    const esp_err_t result =
        dfplayer_set_volume(volume);
    if (result == ESP_OK) applied_volume = volume;

    if (result != ESP_OK)
    {
        ESP_LOGE(
            TAG,
            "DFPlayer volume command failed for volume=%u: %s",
            static_cast<unsigned>(volume),
            esp_err_to_name(result)
        );

        return false;
    }

    ESP_LOGI(
        TAG,
        "Volume set to %u%s",
        static_cast<unsigned>(volume),
        volume == 0 ? " (muted)" : ""
    );

    return true;
}

uint8_t audio_manager_get_volume()
{
    return audio_config.volume;
}

bool audio_manager_set_night_volume(uint8_t volume)
{
    if (volume > 30 && volume != AUDIO_NIGHT_VOLUME_OFF) return false;
    audio_config.night_volume = volume;
    applied_volume = 255;   // re-applied on the next update
    return true;
}

uint8_t audio_manager_get_night_volume()
{
    return audio_config.night_volume;
}

uint8_t audio_manager_get_effective_volume()
{
    return (night_now && audio_config.night_volume <= 30) ? audio_config.night_volume : audio_config.volume;
}

void audio_manager_update(time_t now)
{
    /* FR-AUD-08: a bell played on its own stops after CUE_BELL_MAX_MS, unless something else took over. */
    if (cue_bell_stop_ms != 0 && now_ms() >= cue_bell_stop_ms)
    {
        cue_bell_stop_ms = 0;
        if (!prompt.active && background_mode == AudioBackgroundMode::NONE && dfplayer_is_playing())
        {
            dfplayer_stop();
        }
    }

    /* FR-AUD-03: switch between day and night volume at the window edges. */
    night_now = aura_ui_is_night(now);
    {
        static int64_t last_attempt_us = 0;
        const uint8_t wanted = audio_manager_get_effective_volume();
        const int64_t now_us = esp_timer_get_time();
        if (wanted != applied_volume && now_us - last_attempt_us >= 5000000 &&
            (last_attempt_us = now_us, dfplayer_set_volume(wanted) == ESP_OK))
        {
            if (applied_volume != 255)
            {
                ESP_LOGI(TAG, "%s volume %u", night_now ? "Night" : "Day", static_cast<unsigned>(wanted));
            }
            applied_volume = wanted;
        }
    }

    if (eol_tone_request.exchange(false))
    {
        ESP_LOGI(TAG, "EOL speaker test");
        audio_manager_play_welcome();
    }

    const uint16_t test = voice_test_request.exchange(0);

    if (test != 0)
    {
        start_voice_prompt(
            static_cast<uint8_t>(test >> 8U),
            static_cast<uint16_t>(test & 0xFFU),
            true
        );
    }

    /* A voice prompt owns the player until it ends (see VoicePrompt). */
    if (update_voice_prompt())
    {
        dfplayer_update();
        return;
    }

    update_healing_schedule(now);
    dfplayer_update();

    /*
     * BUSY is LOW while DFPlayer is playing.
     * Wait for announcement start (LOW), then completion (HIGH),
     * before starting the configured background playlist.
     */
    if (background_announcement_pending)
    {
        const int64_t current_ms = now_ms();
        const bool playing = dfplayer_is_playing();

        if (playing)
        {
            announcement_saw_busy_low = true;
            return;
        }

        /* Voice announcement missing on the card: play the /mp3 tone instead. */
        if (
            announcement_voice != 0 &&
            !announcement_saw_busy_low &&
            !announcement_fell_back &&
            current_ms - announcement_command_ms >= 1500
        )
        {
            ESP_LOGW(
                TAG,
                "Voice file /%02u/%03u.mp3 did not start; playing /mp3/%04u.mp3 instead",
                static_cast<unsigned>(announcement_voice),
                static_cast<unsigned>(pending_announcement_track),
                static_cast<unsigned>(pending_announcement_track)
            );

            announcement_fell_back = true;
            announcement_command_ms = current_ms;
            dfplayer_play_track(pending_announcement_track);
            return;
        }

        if (
            announcement_saw_busy_low &&
            current_ms - announcement_command_ms >= 200
        )
        {
            ESP_LOGI(
                TAG,
                "Announcement track=%u finished; starting background music",
                static_cast<unsigned>(pending_announcement_track)
            );

            reset_announcement_detection();
            play_current_background_track();
            return;
        }

        /*
         * If BUSY wiring is wrong or the track cannot start, avoid
         * blocking the session forever.
         */
        if (current_ms - announcement_command_ms >= 10000)
        {
            ESP_LOGW(
                TAG,
                "Announcement BUSY timeout; starting background music"
            );

            reset_announcement_detection();
            play_current_background_track();
        }

        return;
    }

    const AudioPlaylistConfig* playlist =
        active_playlist();

    if (
        background_mode == AudioBackgroundMode::NONE ||
        playlist == nullptr ||
        !playlist->enabled ||
        playlist->track_count == 0
    )
    {
        return;
    }

    const int64_t current_ms = now_ms();
    const bool playing = dfplayer_is_playing();

    if (playing)
    {
        saw_track_playing = true;
        waiting_for_track_start = false;
        idle_since_ms = 0;
        return;
    }

    if (
        waiting_for_track_start &&
        current_ms - command_time_ms < 1500
    )
    {
        return;
    }

    if (!saw_track_playing)
    {
        if (current_ms - command_time_ms >= 1500)
        {
            ESP_LOGW(TAG, "Track did not start; retrying");
            play_current_background_track();
        }

        return;
    }

    if (idle_since_ms == 0)
    {
        idle_since_ms = current_ms;
        return;
    }

    if (current_ms - idle_since_ms < 500)
    {
        return;
    }

    playlist_index =
        (playlist_index + 1) %
        playlist->track_count;

    play_current_background_track();
}

void audio_manager_start_pomodoro()
{
    audio_manager_start_pomodoro_focus();
}

void audio_manager_start_pomodoro_focus()
{
    begin_background_after_announcement(
        AudioBackgroundMode::POMODORO,
        TONE_POMO_FOCUS
    );
}

void audio_manager_start_pomodoro_break()
{
    begin_background_after_announcement(
        AudioBackgroundMode::POMODORO,
        TONE_POMO_BREAK
    );
}

void audio_manager_stop_pomodoro()
{
    stop_background(AudioBackgroundMode::POMODORO);
}


void audio_manager_start_meditation()
{
    ESP_LOGI(TAG, "Starting meditation background music");

    if (background_mode == AudioBackgroundMode::MEDITATION)
    {
        return;
    }

    mode_before_meditation = background_mode;

    /* With a voice, say the meditation prompt (/NN/022.mp3) before the music. */
    if (voice_for_track(TONE_MEDITATION) != 0)
    {
        begin_background_after_announcement(
            AudioBackgroundMode::MEDITATION,
            TONE_MEDITATION
        );
        return;
    }

    start_background(AudioBackgroundMode::MEDITATION);
}

void audio_manager_stop_meditation()
{
    if (background_mode != AudioBackgroundMode::MEDITATION)
    {
        mode_before_meditation = AudioBackgroundMode::NONE;
        return;
    }

    const AudioBackgroundMode restore_mode =
        mode_before_meditation;

    mode_before_meditation = AudioBackgroundMode::NONE;
    stop_background(AudioBackgroundMode::MEDITATION);

    if (restore_mode != AudioBackgroundMode::NONE)
    {
        ESP_LOGI(
            TAG,
            "Restoring background mode=%u after meditation",
            static_cast<unsigned>(restore_mode)
        );

        start_background(restore_mode);
    }
}

void audio_manager_start_healing()
{
    begin_background_after_announcement(
        AudioBackgroundMode::HEALING,
        TONE_HEALING
    );
}

void audio_manager_stop_healing()
{
    stop_background(AudioBackgroundMode::HEALING);
}

void audio_manager_play_reminder(ReminderType type)
{
    const uint16_t track =
        reminder_track(type);

        ESP_LOGI(
        TAG,
        "REMINDER AUDIO: type=%u, selected track=%u",
        static_cast<unsigned>(type),
        static_cast<unsigned>(track)
    );


    if (voice_for_track(track) == 0)
    {
        ESP_LOGI(
            TAG,
            "%s announcement track=%u",
            background_mode != AudioBackgroundMode::NONE ? "Advertisement" : "Standalone",
            static_cast<unsigned>(track)
        );
    }

    play_announcement(track, true);
}

void audio_manager_play_chakra_mantra(int chakra)
{
    static constexpr uint16_t TRACKS[7] = {81, 82, 83, 84, 85, 86, 87};   // LAM VAM RAM YAM HAM OM(Ajna) OM(Sahasrara)
    if (chakra < 0 || chakra > 6 || !dfplayer_card_available()) return;
    cue_bell_stop_ms = 0;   // the mantra replaces a bell; never cut it
    if (prompt.active) return;   // a voice prompt owns the player
    dfplayer_play_track(TRACKS[chakra]);   // a missing file just stays silent (DFPlayer error frame)
}

void audio_manager_play_sadhana_mantra(uint16_t track)
{
    if (track == 0 || !dfplayer_card_available()) return;
    if (prompt.active) return;   // a voice prompt owns the player
    cue_bell_stop_ms = 0;   // the mantra replaces a bell; never cut it
    dfplayer_play_track(track);   // a missing file just stays silent (DFPlayer error frame)
}

void audio_manager_stop_sadhana_mantra()
{
    if (prompt.active || !dfplayer_card_available()) return;   // never cut a voice prompt
    dfplayer_stop();
}

static void play_reminder_sound_now(ReminderType type, uint16_t sound, bool restart_background)
{
    if (sound >= 1000 && sound <= 9999)
    {
        start_user_prompt(sound, reminder_track(type));
    }
    else
    {
        audio_manager_play_reminder(type);
    }
    if (restart_background && prompt.active) prompt.restart_background = true;
}

void audio_manager_play_reminder_sound(ReminderType type, uint16_t sound)
{
    if (CUE_BELL_ENABLED && dfplayer_card_available())
    {
        // FR-AUD-08: the bell first; the reminder's own sound follows once the bell has played,
        // or after CUE_BELL_MAX_MS (update_voice_prompt), so the bell stays short.
        const bool interrupts_music =
            background_mode != AudioBackgroundMode::NONE || (prompt.active && prompt.restart_background);
        ESP_LOGI(TAG, "Cue bell /mp3/%04u.mp3, then the reminder sound", static_cast<unsigned>(TONE_CUE_BELL));
        prompt = {};
        prompt.active = true;
        prompt.restart_background = interrupts_music;
        prompt.user_track = TONE_CUE_BELL;
        prompt.track = reminder_track(type);
        prompt.then_reminder = true;
        prompt.then_type = type;
        prompt.then_sound = sound;
        prompt.command_ms = now_ms();
        if (dfplayer_play_track(TONE_CUE_BELL) != ESP_OK) prompt.command_ms -= 1500;
        return;
    }
    play_reminder_sound_now(type, sound, false);
}

void audio_manager_play_cue_bell(const char* why)
{
    // FR-AUD-08: one bell for a screen that asks the user to act. It never cuts a voice prompt
    // or a reminder sound, and over background music it plays as an advert (the music resumes).
    if (!CUE_BELL_ENABLED || !dfplayer_card_available()) return;
    if (prompt.active)
    {
        ESP_LOGI(TAG, "Cue bell skipped (%s): a voice prompt is playing", why ? why : "");
        return;
    }
    ESP_LOGI(TAG, "Cue bell (%s)", why ? why : "");
    play_announcement(TONE_CUE_BELL, true);
    // On its own (no music under it) the bell is cut short by audio_manager_update.
    cue_bell_stop_ms = background_mode == AudioBackgroundMode::NONE ? now_ms() + CUE_BELL_MAX_MS : 0;
}

void audio_manager_set_dock_state(bool docked)
{
    if (dock_is_present == docked)
    {
        return;
    }

    dock_is_present = docked;

    ESP_LOGI(
        TAG,
        "Dock state changed: %s",
        docked ? "DOCKED" : "UNDOCKED"
    );
}

bool audio_manager_is_docked()
{
    return dock_is_present;
}

void audio_manager_play_calibration_announcement(
    CalibrationAnnouncement announcement
)
{
    uint16_t track = 0;

    switch (announcement)
    {
        case CalibrationAnnouncement::REMOVE_BOTTLE:
            track = TONE_CAL_REMOVE_BOTTLE;
            break;

        case CalibrationAnnouncement::PLACE_EMPTY_BOTTLE:
            track = TONE_CAL_EMPTY_BOTTLE;
            break;

        case CalibrationAnnouncement::PLACE_FULL_BOTTLE:
            track = TONE_CAL_FULL_BOTTLE;
            break;

        case CalibrationAnnouncement::CALIBRATION_SUCCESS:
            track = TONE_CAL_SUCCESS;
            break;

        case CalibrationAnnouncement::CALIBRATION_FAILED:
            track = TONE_CAL_FAILED;
            break;

        default:
            return;
    }

    ESP_LOGI(
        TAG,
        "Calibration announcement track=%u",
        static_cast<unsigned>(track)
    );

    /* Tones: advert over background music. Voice: see VoicePrompt. */
    play_announcement(track, true);
}

void audio_manager_play_low_water_announcement()
{
    ESP_LOGI(TAG, "Low water announcement track=%u", static_cast<unsigned>(TONE_LOW_WATER));
    play_announcement(TONE_LOW_WATER, true);
}

void audio_manager_play_welcome()
{
    ESP_LOGI(
        TAG,
        "Playing welcome announcement track=%u",
        static_cast<unsigned>(TONE_WELCOME)
    );

    play_announcement(TONE_WELCOME, false);
}

void audio_manager_request_test_tone()
{
    eol_tone_request.store(true);
}

AudioBackgroundMode audio_manager_get_background_mode()
{
    return background_mode;
}

uint8_t audio_manager_get_voice()
{
    return voice_folder.load();
}

esp_err_t audio_manager_set_voice(uint8_t voice, bool persist)
{
    if (voice > MAX_VOICE)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (persist)
    {
        nvs_handle_t handle = 0;
        esp_err_t err = nvs_open(VOICE_NVS_NAMESPACE, NVS_READWRITE, &handle);

        if (err == ESP_OK)
        {
            err = nvs_set_u8(handle, VOICE_NVS_KEY, voice);
            if (err == ESP_OK)
            {
                err = nvs_commit(handle);
            }
            nvs_close(handle);
        }

        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Could not save voice=%u: %s", static_cast<unsigned>(voice), esp_err_to_name(err));
            return err;
        }
    }

    const uint8_t previous = voice_folder.exchange(voice);

    if (previous != voice)
    {
        ESP_LOGI(TAG, "Voice prompts: voice=%u (%s)", static_cast<unsigned>(voice),
                 voice == 0 ? "tones from /mp3" : "spoken prompts from the voice folder");
    }

    return ESP_OK;
}

/* Parses an unsigned decimal of 1..3 digits that ends the string or at ':'. */
static bool parse_small_number(const char* text, const char** end, unsigned* value)
{
    unsigned result = 0;
    int digits = 0;

    while (*text >= '0' && *text <= '9' && digits < 4)
    {
        result = result * 10U + static_cast<unsigned>(*text - '0');
        ++text;
        ++digits;
    }

    if (digits == 0 || digits > 3)
    {
        return false;
    }

    *end = text;
    *value = result;
    return true;
}

bool audio_manager_handle_console_line(const char* line)
{
    /* Also accept the console's usual "FROST " prefix. */
    if (strncmp(line, "FROST ", 6) == 0)
    {
        line += 6;
    }

    if (strncmp(line, "VOICE:", 6) != 0)
    {
        return false;
    }

    const char* args = line + 6;
    const char* end = nullptr;
    unsigned folder = 0;
    unsigned track = 0;

    if (strcmp(args, "GET") == 0)
    {
        ESP_LOGI("FROST_VOICE", "FROST_VOICE: OK:VOICE:%u", static_cast<unsigned>(voice_folder.load()));
        return true;
    }

    if (strncmp(args, "SET:", 4) == 0)
    {
        if (!parse_small_number(args + 4, &end, &folder) || *end != '\0' || folder > MAX_VOICE)
        {
            ESP_LOGW("FROST_VOICE", "FROST_VOICE: ERR:SET:RANGE (use VOICE:SET:0..99)");
            return true;
        }

        const esp_err_t err = audio_manager_set_voice(static_cast<uint8_t>(folder), true);

        if (err != ESP_OK)
        {
            ESP_LOGW("FROST_VOICE", "FROST_VOICE: ERR:SET:SAVE %s", esp_err_to_name(err));
            return true;
        }

        ESP_LOGI("FROST_VOICE", "FROST_VOICE: OK:SET:%u", folder);
        return true;
    }

    if (strncmp(args, "PLAY:", 5) == 0)
    {
        if (
            !parse_small_number(args + 5, &end, &folder) || *end != ':' ||
            !parse_small_number(end + 1, &end, &track) || *end != '\0' ||
            folder < 1 || folder > MAX_VOICE || track < 1 || track > 255
        )
        {
            ESP_LOGW("FROST_VOICE", "FROST_VOICE: ERR:PLAY:RANGE (use VOICE:PLAY:1..99:1..255)");
            return true;
        }

        /* The main loop owns the player; it starts this on its next pass. */
        voice_test_request.store(static_cast<uint16_t>((folder << 8U) | track));
        ESP_LOGI("FROST_VOICE", "FROST_VOICE: OK:PLAY:%u:%u /%02u/%03u.mp3", folder, track, folder, track);
        return true;
    }

    ESP_LOGW("FROST_VOICE", "FROST_VOICE: ERR:UNKNOWN (VOICE:PLAY:f:t | VOICE:SET:n | VOICE:GET)");
    return true;
}
