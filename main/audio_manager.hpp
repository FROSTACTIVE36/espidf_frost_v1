#pragma once

#include <cstddef>
#include <cstdint>
#include <ctime>

#include "esp_err.h"
#include "reminder_types.hpp"

static constexpr std::size_t MAX_AUDIO_PLAYLIST_TRACKS = 16;
static constexpr std::size_t MAX_HEALING_SCHEDULES = 12;

struct AudioPlaylistConfig
{
    bool enabled = true;
    uint16_t tracks[MAX_AUDIO_PLAYLIST_TRACKS] = {};
    std::size_t track_count = 0;
};

struct HealingScheduleConfig
{
    bool enabled = false;

    // Bit 0=Sun ... bit 6=Sat. Zero means every day.
    uint8_t day_mask = 0;

    uint8_t start_hour = 0;
    uint8_t start_minute = 0;

    uint8_t end_hour = 0;
    uint8_t end_minute = 0;
};

struct AudioManagerConfig
{
    uint8_t volume = 20;
    AudioPlaylistConfig pomodoro = {};
    AudioPlaylistConfig meditation = {};
    AudioPlaylistConfig healing = {};

    // When true, healing runs only while the IR sensor reports docked.
    bool healing_require_dock = false;

    HealingScheduleConfig healing_schedules[MAX_HEALING_SCHEDULES] = {};
    std::size_t healing_schedule_count = 0;

    // FR-AUD-03: volume during the night (outside the Aura wake..sleep window),
    // 0..30; AUDIO_NIGHT_VOLUME_OFF = same as the day volume.
    uint8_t night_volume = 255;
};

constexpr uint8_t AUDIO_NIGHT_VOLUME_OFF = 255;

enum class AudioBackgroundMode : uint8_t
{
    NONE,
    POMODORO,
    MEDITATION,
    HEALING
};

esp_err_t audio_manager_init();
void audio_manager_update(time_t now);

void audio_manager_set_config(
    const AudioManagerConfig& config
);

const AudioManagerConfig& audio_manager_get_config();

bool audio_manager_set_volume(uint8_t volume);
uint8_t audio_manager_get_volume();

/* FR-AUD-03: night volume 0..30, or AUDIO_NIGHT_VOLUME_OFF. Applied by audio_manager_update(). */
bool audio_manager_set_night_volume(uint8_t volume);
uint8_t audio_manager_get_night_volume();
/* Volume the speaker is set to right now (day or night). */
uint8_t audio_manager_get_effective_volume();

void audio_manager_start_pomodoro();
void audio_manager_start_pomodoro_focus();
void audio_manager_start_pomodoro_break();
/* Shared SD card (audio upload): stop all sound and refuse play commands until resumed. */
void audio_manager_suspend_for_sd();
/* Card is back on the DFPlayer: re-initialise the module and allow sound again. */
void audio_manager_resume_after_sd();

void audio_manager_stop_pomodoro();

void audio_manager_start_meditation();
void audio_manager_stop_meditation();

void audio_manager_start_healing();
void audio_manager_stop_healing();
void audio_manager_set_dock_state(bool docked);
bool audio_manager_is_docked();
void audio_manager_play_welcome();

/* Safe from any task: the welcome tone plays on the next audio_manager_update(). */
void audio_manager_request_test_tone();
void audio_manager_play_low_water_announcement();
void audio_manager_play_reminder(ReminderType type);
/*
 * Chakra habit mantra, said at the start of each exhale: /mp3/0081.mp3 LAM, 0082 VAM, 0083 RAM,
 * 0084 YAM, 0085 HAM, 0086 OM (Ajna and Sahasrara). chakra = 0 Muladhara .. 6 Sahasrara.
 * Silent while the SD card is with the ESP32, and when the file is not on the card.
 */
void audio_manager_play_chakra_mantra(int chakra);
/* Sadhana: one repetition of its mantra, /mp3/NNNN.mp3 (silent if 0 or not on the card). */
void audio_manager_play_sadhana_mantra(uint16_t track);
/* Sadhana paused (bottle lifted): stop the mantra clip that is playing. */
void audio_manager_stop_sadhana_mantra();
/* FR-AUD-08: one soft bell (/mp3/0090.mp3) for a screen that asks the user to act. Skipped while a
 * voice prompt plays; over background music it plays as an advert. */
void audio_manager_play_cue_bell(const char* why);
/* The reminder's user sound (1000..9999, from the config "sound" field), or the built-in tone when 0. */
void audio_manager_play_reminder_sound(ReminderType type, uint16_t sound);

/*
 * Voice prompts (DFPlayer folders /01 .. /99).
 *
 * voice 0 = the original tones in /mp3/NNNN.mp3 (default).
 * voice N = announcements and prompts play /NN/NNN.mp3 with the same track
 * numbers as the tones (welcome 1, hydration 11, ... low water 30). Music
 * and playlists always stay in /mp3. Saved in NVS, so a config without
 * "audio.voice" keeps the voice chosen on the board.
 */
uint8_t audio_manager_get_voice();
esp_err_t audio_manager_set_voice(uint8_t voice, bool persist);

/*
 * Serial console commands, same listener as FROST DEMO GALLERY:
 *   VOICE:PLAY:<folder>:<track>   test-play /NN/NNN.mp3
 *   VOICE:SET:<n>                 set and save the voice (0 = tones)
 *   VOICE:GET
 * Replies are logged as "FROST_VOICE: OK:..." or "FROST_VOICE: ERR:...".
 * Returns true when the line was a VOICE command.
 */
bool audio_manager_handle_console_line(const char* line);

/* Calibration voice prompts stored as /mp3/0025.mp3 to /mp3/0029.mp3. */
enum class CalibrationAnnouncement : uint8_t
{
    REMOVE_BOTTLE,
    PLACE_EMPTY_BOTTLE,
    PLACE_FULL_BOTTLE,
    CALIBRATION_SUCCESS,
    CALIBRATION_FAILED
};

void audio_manager_play_calibration_announcement(
    CalibrationAnnouncement announcement
);

AudioBackgroundMode audio_manager_get_background_mode();
