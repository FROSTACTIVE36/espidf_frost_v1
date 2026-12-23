#pragma once

#include <cstddef>
#include <cstdint>
#include <ctime>
#include "reminder_types.hpp"

using ReminderTriggerCallback = void (*)(ReminderType type, int item_index, int schedule_index);
using ReminderFinishedCallback = void (*)(ReminderType type, int item_index, int schedule_index);

void reminder_engine_init();
void reminder_engine_set_trigger_callback(ReminderTriggerCallback callback);
void reminder_engine_set_finished_callback(ReminderFinishedCallback callback);
bool reminder_engine_set_config(ReminderType type, const ReminderConfig& config);
const ReminderConfig* reminder_engine_get_config(ReminderType type);
void reminder_engine_set_meditation_config(const MeditationConfig& config);
const MeditationConfig* reminder_engine_get_meditation_config();
void reminder_engine_set_medication_config(const MedicationConfig& config);
const MedicationConfig* reminder_engine_get_medication_config();
void reminder_engine_set_custom_config(const CustomReminderConfig& config);
const CustomReminderConfig* reminder_engine_get_custom_config();
void reminder_engine_set_bottle_clean_config(const BottleCleanConfig& config);
const BottleCleanConfig* reminder_engine_get_bottle_clean_config();
void reminder_engine_set_medication_only_activation(bool enabled);

/*
 * Global Do Not Disturb.
 *
 * enabled = true:
 *   medication reminders continue normally;
 *   every other reminder is skipped and is not queued for later.
 *
 * enabled = false:
 *   normal reminder scheduling resumes.
 */
void reminder_engine_set_dnd(bool enabled);
bool reminder_engine_is_dnd_enabled();

void reminder_engine_update(std::time_t current_time);
bool reminder_engine_has_active_reminder();
const ActiveReminder* reminder_engine_get_active_reminder();
ReminderType reminder_engine_get_active_type();
void reminder_engine_acknowledge_active();
std::size_t reminder_engine_get_queue_count();
bool reminder_engine_is_ack_preview_active();
void reminder_engine_snooze_active();
void reminder_engine_cancel_active();

/*
 * Hold during OTA and audio upload: due reminders are still queued (nothing is
 * lost), but none is shown until the hold ends. A reminder on screen when the
 * hold starts goes back to the front of the queue and is shown again afterwards.
 */
void reminder_engine_set_hold(bool hold);
bool reminder_engine_is_held();

/*
 * Next scheduled reminder after now (home screen pill). Searches the rest of
 * today, then tomorrow, with the same rules the engine fires by (days, date
 * range, every-N-days; DND skips all but medication). label is the medicine
 * or custom-event name, empty for the other types.
 */
struct NextReminder
{
    ReminderType type = ReminderType::HYDRATION;
    std::time_t due = 0;
    char label[REMINDER_LABEL_LENGTH] = {};
};
bool reminder_engine_next(std::time_t now, NextReminder& out);

/*
 * Home dots: every reminder scheduled today (all habits, same rules as
 * reminder_engine_next), sorted by time. done = acknowledged today (app,
 * button/IR, or cleared by the acknowledge-all preview). Returns the count
 * written (at most max). Done marks are saved in NVS ("frost_dots") and restored after a reboot the same day.
 */
struct DayDot
{
    ReminderType type;
    int16_t minute;
    bool done;
};
std::size_t reminder_engine_today_dots(std::time_t now, DayDot* out, std::size_t max);

/*
 * Hydration status for the home ring. A drink (scale) or an acknowledged
 * water reminder calls reminder_engine_note_drink(): it stores the time and
 * clears the missed count. A water reminder that times out adds one miss.
 * Both read as "none" on a new day. last_drink is 0 before the first drink
 * of the day.
 */
void reminder_engine_note_drink(std::time_t now);
std::time_t reminder_engine_last_drink_today(std::time_t now);
unsigned reminder_engine_hydration_missed_today(std::time_t now);
/* Reminders of this type that timed out since its last acknowledge, today (card status ring). */
unsigned reminder_engine_missed_since_ack(ReminderType type, std::time_t now);

/* Temporary Chakra habit: start a session now (queued like a meditation reminder), whether the
 * meditation reminder on screen runs as a Chakra session, and end of a hand-started session. */
bool reminder_engine_start_chakra_now();

/* Sadhana (docs/SADHANA.md): config, and a session started by hand (SADHANA:START[:n], testing).
 * index -1 = the first enabled one. Returns the index queued, or -1 (none configured / queue full). */
void reminder_engine_set_sadhana_config(const SadhanaConfig& config);
const SadhanaConfig* reminder_engine_get_sadhana_config();
int reminder_engine_start_sadhana_now(int index);
/* True once for the item a command started: its session skips the ready screen. */
bool reminder_engine_take_sadhana_direct(int index);
/* End the reminder on screen as unanswered (missed) at the next update: Sadhana wait or pause timed out. */
void reminder_engine_expire_active();
bool reminder_engine_meditation_is_chakra();
void reminder_engine_chakra_finished();

/*
 * FR-REM-04 grace period: call when a sip is logged and no reminder is on
 * screen. If a reminder ended unanswered at most 10 minutes ago, it counts as
 * done instead of missed. Returns true when one was credited.
 */
bool reminder_engine_answer_recent_miss();

/*
 * FR-REM-04 pause from the app: for `minutes` only medication reminders are
 * queued; others due meanwhile are skipped (like DND). 0 ends the pause.
 */
void reminder_engine_pause(uint32_t minutes);
uint32_t reminder_engine_pause_remaining_s();
