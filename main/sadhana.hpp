#pragma once

/*
 * Sadhana progress (Frost_Spiritual): streak and completed days per sadhana, kept in NVS
 * (namespace "sadhana", one record per config slot, matched to the config by id).
 *
 * A day counts when its session runs to the end. The streak is the number of scheduled days
 * done in a row: missing a scheduled day (its days / start date) starts it again from 0.
 * When the streak reaches streak_days the sadhana is complete and is not scheduled any more.
 */

#include <cstdint>
#include <ctime>

#include "reminder_types.hpp"

struct SadhanaProgress
{
    uint16_t streak = 0;        // scheduled days in a row, up to today (0 if one was missed)
    uint16_t done_days = 0;     // days completed in all
    bool done_today = false;
    bool completed = false;     // streak reached streak_days
};

/* After a config is applied: keep each sadhana's record (by id), start new ones at 0. */
void sadhana_progress_apply_config(const SadhanaConfig& config);

/* Progress of config item `index` as of `now` (local time). */
SadhanaProgress sadhana_progress(int index, std::time_t now);

/* The session of item `index` ran to the end today: count the day (once a day). */
SadhanaProgress sadhana_progress_record_done(int index, std::time_t now);

/* Clear every record (SADHANA:RESET, for testing). */
void sadhana_progress_reset();
