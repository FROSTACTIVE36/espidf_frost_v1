#pragma once
/*
 * Host-test helpers: a fake clock and counters recorded by the hardware stubs
 * in stubs.cpp. Firmware code calls time() and esp_timer_get_time(); the
 * build redirects both to the fake clock (-Wl,--wrap=time).
 */
#include <cstdint>
#include <ctime>

#include "reminder_types.hpp"

namespace fake
{
/* Wall clock in UTC (tests run with TZ=UTC0). */
std::time_t make_time(int year, int month, int day, int hour, int minute, int second = 0);
void set_wall_time(std::time_t t);
std::time_t wall_time();
/* Monotonic esp_timer clock, in milliseconds. */
void set_monotonic_ms(uint64_t ms);
/* Moves both clocks forward together. */
void advance_ms(uint64_t ms);

struct Counters
{
    unsigned stats_ack[static_cast<int>(ReminderType::COUNT)];
    unsigned stats_miss[static_cast<int>(ReminderType::COUNT)];
    unsigned stats_snooze;
    unsigned audio_focus;
    unsigned audio_break;
    unsigned audio_resume;
    unsigned cue_bell;      // FR-AUD-08 cue bells
    unsigned audio_stop;
    unsigned display_focus;
    unsigned display_break;
    char island[24];    // last Pomodoro screen
    char heading[24];
    unsigned audio_config_set;
    uint8_t audio_volume;
    uint8_t voice;
};
extern Counters counters;

/* Times an error code was raised since reset(). */
unsigned raised(uint8_t code);

/* Clears counters, the in-memory NVS and sets both clocks to a fixed start. */
void reset();
}
