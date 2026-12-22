#pragma once

/*
 * FR-STA-03: timestamped action log for habit tracking.
 *
 * Every reminder outcome and every logged sip is kept with its time, so the
 * app can rebuild a day minute by minute (the statistics only hold per-day
 * counters). The newest HABIT_LOG_CAPACITY entries are kept in NVS
 * (namespace "frost_hlog"), saved at most once a minute and on export.
 *
 * BLE export (read-only, works on any link):
 *   LOG:GET   -> LOG_BEGIN:v1,n=<count>  then the first line
 *   LOG:NEXT  -> next line, "LOG_END" after the last one
 *   Line:      <unix time>,<type>,<outcome>,<value>;<...>   (up to 6 entries)
 *     type     HYD STR EYE WLK MDT MED CUS BOT SAD
 *     outcome  ACK MISS SNZ SIP LATE
 *     value    ml for SIP, else 0
 *   LOG:CLEAR -> OK:LOG_CLEAR (needs an encrypted link)
 */

#include <cstddef>
#include <cstdint>
#include <ctime>

#include "reminder_types.hpp"

constexpr std::size_t HABIT_LOG_CAPACITY = 256;

enum class HabitOutcome : uint8_t
{
    ACK,
    MISS,
    SNOOZE,
    SIP,
    LATE,    // answered by a sip within the grace period
};

void habit_log_add(ReminderType type, HabitOutcome outcome, uint16_t value = 0);
std::size_t habit_log_count();
void habit_log_clear();
/* Saves pending entries now (also done once a minute by habit_log_add). */
void habit_log_flush();

/* Export: line 0 is LOG_BEGIN, then data lines, then LOG_END. */
std::size_t habit_log_line_count();
bool habit_log_get_line(std::size_t index, char* out, std::size_t out_size);
