#pragma once

#include <ctime>

/*
 * Good morning greeting (portal "Home screen" -> Good morning).
 *
 * Shown once a day, the first time the bottle is lifted between 04:00 and
 * 11:59 by the live clock, for 8 s. Not shown before the clock is set. A
 * reminder or the drink result takes over the screen (main.cpp only calls
 * morning_greeting_update() in the idle state).
 *
 * The day it was last shown is kept in NVS (frost_ui/morning_day), so a
 * reboot later in the morning does not greet again.
 *
 * Serial "FROST MORNING" plays it now on the board (bench test; ignores the
 * hour and the once-a-day rule, and does not mark the day as shown).
 */

/* Call on a stable docked -> lifted edge while the screen is idle. */
void morning_greeting_note_lift(time_t now);

/* Bench test from the serial console (any task). */
void morning_greeting_request_test();

/* Idle loop: draws the greeting while it plays. true = it owns the screen. */
bool morning_greeting_update(time_t now);

/* Another screen took over: stop. */
void morning_greeting_cancel();

/* The once-a-day / time-window rule, for logs and tests. */
bool morning_greeting_would_show(time_t now);
