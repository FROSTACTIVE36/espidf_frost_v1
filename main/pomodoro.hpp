#pragma once

#include <cstddef>
#include <cstdint>
#include "reminder_types.hpp"


static constexpr std::size_t MAX_POMODORO_LAPS = 12;

struct PomodoroLap
{
    uint8_t start_hour = 0;
    uint8_t start_minute = 0;
    uint8_t cycles = 1;
};


/*
 * Counter appearance and position.
 *
 * text_align:
 * 0 = left
 * 1 = center
 * 2 = right
 */
struct PomodoroCounterStyle
{
    int16_t x = 120;
    int16_t y = 150;

    uint8_t text_size = 3;
    uint16_t text_color = 0xFFFF;
    uint8_t text_align = 1;
};

struct PomodoroConfig
{
    bool enabled = false;

    uint16_t focus_min = 25;
    uint16_t break_min = 5;

    ReminderDate start_date = {};
    ReminderDate end_date = {};
    // 0 means every day; bit 0 is Sunday.
    uint8_t day_mask = 0;

    PomodoroLap laps[MAX_POMODORO_LAPS] = {};
    std::size_t lap_count = 0;

    PomodoroCounterStyle focus_counter = {};
    PomodoroCounterStyle break_counter = {};
};

enum class PomodoroState : uint8_t
{
    STOPPED,
    FOCUS,
    BREAK
};

void pomodoro_init();

void pomodoro_set_config(
    const PomodoroConfig& config
);

const PomodoroConfig& pomodoro_get_config();

bool pomodoro_start();

/*
 * FR-POM-03: start a session now from the app (BLE POMO:START[:cycles]).
 * cycles = focus+break rounds (1..12, 0 = 1). Stop with pomodoro_stop()
 * (BLE POMO:STOP). Works with scheduled laps switched off.
 */
static constexpr int POMODORO_INSTANT_LAP = -2;
bool pomodoro_start_instant(uint8_t cycles);
void pomodoro_stop();
void pomodoro_toggle();

void pomodoro_update();

/*
 * FR-POM-05 / FR-POM-06: call every loop with the dock state (known = the IR filter has a
 * stable reading). Each focus lap waits for a lift and return of the bottle, and the timer
 * pauses while the bottle is off the dock.
 */
void pomodoro_set_dock(bool known, bool docked);
bool pomodoro_is_waiting();   // a focus lap on its ready screen
bool pomodoro_is_paused();    // the bottle is off the dock

bool pomodoro_is_running();

PomodoroState pomodoro_get_state();

uint8_t pomodoro_get_current_cycle();

uint32_t pomodoro_get_remaining_seconds();

/*
 * Draws only when the second or state changes.
 */
void pomodoro_render_if_needed();

/*
 * Forces a redraw after a reminder has covered the screen.
 */
void pomodoro_force_redraw();

/*
 * Lap-mode status helpers.
 *
 * Active lap index is -1 when no lap session is running and
 * POMODORO_INSTANT_LAP (-2) for a session started from the app.
 */
bool pomodoro_is_lap_mode_enabled();
int pomodoro_get_active_lap_index();
std::size_t pomodoro_get_lap_count();
