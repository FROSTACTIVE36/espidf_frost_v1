#pragma once

/*
 * Sadhana progress (Frost_Spiritual): days done per sadhana, kept in NVS (namespace
 * "sadhana", one record per config slot, matched to the config by id).
 *
 * A day counts when its session runs to the end. Missed days do not reset anything: the
 * board counts them (scheduled days from start_date that were not done) and shows the
 * number. When days done reaches streak_days the sadhana is finished and is not scheduled
 * any more.
 */

#include <cstddef>
#include <cstdint>
#include <ctime>

#include "reminder_types.hpp"

struct SadhanaProgress
{
    uint16_t streak = 0;        // days done in all (kept under its old name: "Day n of N")
    uint16_t done_days = 0;     // days done in all
    uint16_t missed_days = 0;   // scheduled days since start_date not done (today once its wait timed out)
    bool done_today = false;
    bool missed_today = false;  // today's ready screen timed out
    bool completed = false;     // done_days reached streak_days
};

/* What the screen is doing with a sadhana right now, for SADHANA:STATUS. */
enum class SadhanaLive : uint8_t
{
    NONE,
    WAITING,   // ready screen: lift the bottle and put it back
    RUNNING,
    PAUSED,    // bottle lifted during the session
};

/* After a config is applied: keep each sadhana's record (by id), start new ones at 0. */
void sadhana_progress_apply_config(const SadhanaConfig& config);

/* Progress of config item `index` as of `now` (local time). */
SadhanaProgress sadhana_progress(int index, std::time_t now);

/* The session of item `index` ran to the end today: count the day (once a day). */
SadhanaProgress sadhana_progress_record_done(int index, std::time_t now);

/* Item `index`'s ready screen timed out today: today counts as missed (RAM only, until midnight). */
void sadhana_progress_record_missed_today(int index, std::time_t now);

/* Clear every record (SADHANA:RESET, for testing). */
void sadhana_progress_reset();

/* The screen's state for item `index` (NONE when it ends). */
void sadhana_set_live(int index, SadhanaLive state);

/* SADHANA:STATUS line for item `index`; with_label adds its label. Returns false if no such item. */
bool sadhana_status_line(int index, std::time_t now, bool with_label, char* out, std::size_t size);

/* Number of configured items. */
std::size_t sadhana_count();
