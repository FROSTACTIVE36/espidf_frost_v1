#pragma once

#include <cstdint>
#include <ctime>

#include "reminder_types.hpp"

/*
 * FROST Aura product UI: drives the Aura eyes and reminder cards from the
 * real reminder engine (the schedule the web app sends over BLE JSON).
 *
 * Reminder flow:
 *   alert face -> reminder card with today's numbers
 *   -> after 30 s without a tap: nudge face and card take turns
 *   ack: joy (gulp for water, well done for medication)
 *   snooze: wink   missed (timed out): droop   cancel: no reaction
 *
 * Idle (home): clock 50 s, then a face for 10 s. The face follows the time
 * of day: settled by day, sleepy 22:00-23:00, asleep 23:00-06:00 or in DND,
 * wake once when the night ends, rest while healing plays. When the web
 * app connects, a check-in face plays once.
 *
 * Pomodoro focus: the focus face for 6 s every minute.
 *
 * Every face is taken from the live bundle (main/assets/aura_live.json, or
 * one sent from the console) by id, falling back to the built-in face.
 * All functions are main-loop only except aura_ui_app_connected().
 */

enum class AuraOutcome : uint8_t
{
    NONE = 0,
    ACK,
    SNOOZE,
    CANCEL
};

void aura_ui_init();

/* Reminder engine hooks (called from main.cpp's callbacks). */
void aura_ui_reminder_started(ReminderType type, int item_index, int schedule_index);
void aura_ui_reminder_finished(ReminderType type, int item_index, int schedule_index);

/* Call right before acknowledging, snoozing or cancelling the active reminder. */
void aura_ui_note_outcome(AuraOutcome outcome);

/* True outside the Aura wake..sleep window (FR-AUD-03 night volume uses it). */
bool aura_ui_is_night(std::time_t now);

/* REMINDER state: animate the current reminder. */
void aura_ui_reminder_update();

/*
 * IDLE state. Returns true while a face owns the screen this tick, so the
 * caller must not draw the home clock. When it returns false after a face,
 * the next clock frame cross-fades back by itself.
 */
bool aura_ui_idle_update(std::time_t now, bool dnd, bool action_log_visible);

/*
 * POMODORO state. Returns true while the focus face owns the screen. When it
 * stops, the caller must force a Pomodoro redraw (*needs_redraw is set once).
 */
bool aura_ui_pomodoro_update(bool focus_stage, bool* needs_redraw);

/*
 * Read the optional "aura" block of a config JSON:
 *   "aura": {"wake": {"h": 10, "m": 0}, "sleep": {"h": 22, "m": 0}}
 * Outside wake..sleep the idle face is asleep (sleepy in the last hour
 * before sleep), and the wake face plays when the day starts.
 * Default when missing: 10:00 to 22:00.
 */
void aura_ui_apply_json(const char* json_text);

/* Any task: the web app connected over BLE. */
void aura_ui_app_connected();

/* Bottle on the dock being weighed (calibrated bottles only): Curious loops until the weighing ends. */
void aura_ui_set_bottle_measuring(bool measuring);
/* A refill was detected: Re-frosted plays once. */
void aura_ui_bottle_refilled();

/* Forget the idle cycle so the clock shows now (e.g. after another screen). */
void aura_ui_reset_idle();

/* Temporary Chakra habit: true once, when every breath of the session is done. */
bool aura_ui_take_chakra_done();

/* Sadhana: true once, when the session has run to the end (*item = its config index). */
bool aura_ui_take_sadhana_done(int* item);
/* Caption of the Joy face after the session ("Day 3 done", "Sadhana done!"). */
void aura_ui_set_sadhana_caption(const char* text);
/* Every loop: the dock state (known = the IR filter has a stable reading). Sadhana starts on a
 * lift and return of the bottle and pauses while it is off the dock. */
void aura_ui_set_dock(bool known, bool docked);
