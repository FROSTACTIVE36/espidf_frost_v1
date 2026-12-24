/*
 * NFR-QA-01: Pomodoro unit tests (lap start at its minute, focus/break
 * cycles, lap end, day mask, disabled config, zero-minute guard, and the
 * bottle that starts and pauses the timer: FR-POM-05, FR-POM-06).
 */
#include <cstdlib>
#include <ctime>

#include "pomodoro.hpp"
#include "reminder_engine.hpp"
#include "test_support.hpp"
#include "unity.h"

namespace
{
PomodoroConfig lap_config(uint8_t hour, uint8_t minute, uint8_t cycles)
{
    PomodoroConfig c;
    c.enabled = true;
    c.focus_min = 25;
    c.break_min = 5;
    c.start_date = {2026, 1, 1};
    c.end_date = {2027, 12, 31};
    c.laps[0] = {hour, minute, cycles};
    c.lap_count = 1;
    return c;
}

void at(int hour, int minute)
{
    fake::set_wall_time(fake::make_time(2026, 12, 21, hour, minute));
    pomodoro_update();
}

void run_minutes(unsigned minutes)
{
    fake::advance_ms(static_cast<uint64_t>(minutes) * 60000ULL);
    pomodoro_update();
}

void dock(bool on)
{
    pomodoro_set_dock(true, on);
    pomodoro_update();
}

/* FR-POM-05: starts the focus lap that waits on its ready screen. */
void lift_and_return()
{
    TEST_ASSERT_TRUE(pomodoro_is_waiting());
    dock(false);
    TEST_ASSERT_TRUE(pomodoro_is_waiting());
    dock(true);
    TEST_ASSERT_FALSE(pomodoro_is_waiting());
}

void check_screen(const char* heading, const char* island)
{
    pomodoro_force_redraw();
    pomodoro_render_if_needed();
    TEST_ASSERT_EQUAL_STRING(heading, fake::counters.heading);
    TEST_ASSERT_EQUAL_STRING(island, fake::counters.island);
}
}

void setUp()
{
    fake::reset();
    reminder_engine_init();   // no active reminder, so breaks end on time
    pomodoro_init();
    pomodoro_set_dock(true, true);
}

void tearDown() {}

static void test_lap_starts_at_its_minute()
{
    pomodoro_set_config(lap_config(9, 0, 2));
    at(8, 59);
    TEST_ASSERT_FALSE(pomodoro_is_running());
    at(9, 0);
    TEST_ASSERT_TRUE(pomodoro_is_running());
    TEST_ASSERT_EQUAL(PomodoroState::FOCUS, pomodoro_get_state());
    TEST_ASSERT_EQUAL(1, pomodoro_get_current_cycle());
    TEST_ASSERT_EQUAL(0, pomodoro_get_active_lap_index());
    TEST_ASSERT_EQUAL_UINT32(25 * 60, pomodoro_get_remaining_seconds());
}

static void test_focus_break_cycles_then_stop()
{
    pomodoro_set_config(lap_config(9, 0, 2));
    at(9, 0);
    lift_and_return();

    run_minutes(25);
    TEST_ASSERT_EQUAL(PomodoroState::BREAK, pomodoro_get_state());

    run_minutes(5);
    TEST_ASSERT_EQUAL(PomodoroState::FOCUS, pomodoro_get_state());
    TEST_ASSERT_EQUAL(2, pomodoro_get_current_cycle());
    lift_and_return();

    run_minutes(25);
    TEST_ASSERT_EQUAL(PomodoroState::BREAK, pomodoro_get_state());

    run_minutes(5);
    TEST_ASSERT_FALSE(pomodoro_is_running());
    TEST_ASSERT_EQUAL(-1, pomodoro_get_active_lap_index());
}

static void test_remaining_seconds_counts_down()
{
    pomodoro_set_config(lap_config(9, 0, 1));
    at(9, 0);
    lift_and_return();
    fake::advance_ms(60500);
    pomodoro_update();
    // 25:00 - 1:00.5 = 23:59.5, rounded up to whole seconds.
    TEST_ASSERT_EQUAL_UINT32(24 * 60, pomodoro_get_remaining_seconds());
}

static void test_lap_does_not_restart_same_day()
{
    pomodoro_set_config(lap_config(9, 0, 1));
    at(9, 0);
    pomodoro_stop();
    at(9, 0);
    TEST_ASSERT_FALSE(pomodoro_is_running());
}

static void test_day_mask_blocks_lap()
{
    PomodoroConfig c = lap_config(9, 0, 1);
    c.day_mask = 1U << 0;   // Sunday only; 21 Dec 2026 is a Monday
    pomodoro_set_config(c);
    at(9, 0);
    TEST_ASSERT_FALSE(pomodoro_is_running());
}

static void test_disabled_config_stops_running_session()
{
    pomodoro_set_config(lap_config(9, 0, 1));
    at(9, 0);
    TEST_ASSERT_TRUE(pomodoro_is_running());

    PomodoroConfig off = lap_config(9, 0, 1);
    off.enabled = false;
    pomodoro_set_config(off);
    pomodoro_update();
    TEST_ASSERT_FALSE(pomodoro_is_running());
}

static void test_manual_start_needs_active_lap()
{
    pomodoro_set_config(lap_config(9, 0, 1));
    TEST_ASSERT_FALSE(pomodoro_start());
    TEST_ASSERT_FALSE(pomodoro_is_running());
}

static void test_zero_minutes_become_one()
{
    PomodoroConfig c = lap_config(9, 0, 1);
    c.focus_min = 0;
    c.break_min = 0;
    pomodoro_set_config(c);
    TEST_ASSERT_EQUAL_UINT16(1, pomodoro_get_config().focus_min);
    TEST_ASSERT_EQUAL_UINT16(1, pomodoro_get_config().break_min);
}

static void test_instant_runs_cycles_then_stops()
{
    PomodoroConfig c = lap_config(9, 0, 1);
    c.enabled = false;   // schedule off: an instant session still runs
    pomodoro_set_config(c);
    TEST_ASSERT_TRUE(pomodoro_start_instant(2));
    TEST_ASSERT_TRUE(pomodoro_is_running());
    TEST_ASSERT_EQUAL(POMODORO_INSTANT_LAP, pomodoro_get_active_lap_index());

    pomodoro_update();   // disabled schedule must not stop it
    TEST_ASSERT_TRUE(pomodoro_is_running());

    lift_and_return();
    run_minutes(25);
    run_minutes(5);
    TEST_ASSERT_EQUAL(2, pomodoro_get_current_cycle());
    lift_and_return();
    run_minutes(25);
    run_minutes(5);
    TEST_ASSERT_FALSE(pomodoro_is_running());
}

static void test_instant_stop_and_zero_cycles()
{
    pomodoro_set_config(lap_config(9, 0, 1));
    TEST_ASSERT_TRUE(pomodoro_start_instant(0));   // 0 means one round
    lift_and_return();
    run_minutes(25);
    run_minutes(5);
    TEST_ASSERT_FALSE(pomodoro_is_running());

    pomodoro_start_instant(3);
    pomodoro_stop();
    TEST_ASSERT_FALSE(pomodoro_is_running());
    TEST_ASSERT_EQUAL(-1, pomodoro_get_active_lap_index());
}

static void test_scheduled_lap_does_not_start_when_disabled()
{
    PomodoroConfig c = lap_config(9, 0, 1);
    c.enabled = false;
    pomodoro_set_config(c);
    at(9, 0);
    TEST_ASSERT_FALSE(pomodoro_is_running());
}

/* ---- FR-POM-05: the bottle starts each focus lap ---- */

static void test_ready_screen_waits_for_lift_and_return()
{
    pomodoro_set_config(lap_config(9, 0, 1));
    at(9, 0);
    run_minutes(10);
    TEST_ASSERT_TRUE(pomodoro_is_waiting());
    TEST_ASSERT_EQUAL_UINT32(25 * 60, pomodoro_get_remaining_seconds());
    TEST_ASSERT_EQUAL_UINT(0, fake::counters.audio_focus);
    check_screen("", "Lift to start");

    dock(false);
    TEST_ASSERT_TRUE(pomodoro_is_waiting());
    check_screen("", "Dock to start");

    dock(true);
    TEST_ASSERT_FALSE(pomodoro_is_waiting());
    TEST_ASSERT_EQUAL_UINT(1, fake::counters.audio_focus);
    check_screen("", "");
    run_minutes(1);
    TEST_ASSERT_EQUAL_UINT32(24 * 60, pomodoro_get_remaining_seconds());
}

static void test_no_bottle_docking_starts()
{
    pomodoro_set_dock(true, false);
    pomodoro_start_instant(1);
    pomodoro_update();
    TEST_ASSERT_TRUE(pomodoro_is_waiting());
    check_screen("", "Dock to start");
    dock(true);
    TEST_ASSERT_FALSE(pomodoro_is_waiting());
    TEST_ASSERT_TRUE(pomodoro_is_running());
}

static void test_no_start_in_30_min_cancels()
{
    pomodoro_start_instant(1);
    run_minutes(29);
    TEST_ASSERT_TRUE(pomodoro_is_waiting());
    run_minutes(1);
    TEST_ASSERT_FALSE(pomodoro_is_running());
}

/* ---- FR-POM-06: the timer pauses while the bottle is off the dock ---- */

static void test_lift_pauses_focus_and_break()
{
    pomodoro_start_instant(1);
    lift_and_return();
    run_minutes(5);

    dock(false);
    TEST_ASSERT_TRUE(pomodoro_is_paused());
    check_screen("PAUSED", "Dock bottle");
    run_minutes(20);
    TEST_ASSERT_EQUAL_UINT32(20 * 60, pomodoro_get_remaining_seconds());
    dock(true);
    TEST_ASSERT_FALSE(pomodoro_is_paused());
    TEST_ASSERT_EQUAL_UINT(1, fake::counters.audio_resume);

    run_minutes(20);
    TEST_ASSERT_EQUAL(PomodoroState::BREAK, pomodoro_get_state());
    TEST_ASSERT_FALSE(pomodoro_is_waiting());   // breaks start by themselves
    run_minutes(2);
    dock(false);
    run_minutes(10);
    TEST_ASSERT_EQUAL_UINT32(3 * 60, pomodoro_get_remaining_seconds());
    dock(true);
    run_minutes(3);
    TEST_ASSERT_FALSE(pomodoro_is_running());
}

/* FR-AUD-08: one cue bell when the ready screen opens, and one after a minute paused (a quick lift stays quiet). */
static void test_cue_bell_on_ready_and_long_pause()
{
    pomodoro_start_instant(1);
    TEST_ASSERT_EQUAL_UINT(1, fake::counters.cue_bell);
    run_minutes(5);
    TEST_ASSERT_EQUAL_UINT(1, fake::counters.cue_bell);   // no repeat while it waits
    lift_and_return();
    dock(false);
    dock(true);   // quick lift to drink
    TEST_ASSERT_EQUAL_UINT(1, fake::counters.cue_bell);
    dock(false);
    run_minutes(1);
    TEST_ASSERT_EQUAL_UINT(2, fake::counters.cue_bell);
    run_minutes(5);
    TEST_ASSERT_EQUAL_UINT(2, fake::counters.cue_bell);   // once per pause
}

static void test_paused_over_30_min_cancels()
{
    pomodoro_start_instant(1);
    lift_and_return();
    dock(false);
    run_minutes(29);
    TEST_ASSERT_TRUE(pomodoro_is_paused());
    run_minutes(1);
    TEST_ASSERT_FALSE(pomodoro_is_running());
}

int main()
{
    setenv("TZ", "UTC0", 1);
    tzset();
    UNITY_BEGIN();
    RUN_TEST(test_lap_starts_at_its_minute);
    RUN_TEST(test_focus_break_cycles_then_stop);
    RUN_TEST(test_remaining_seconds_counts_down);
    RUN_TEST(test_lap_does_not_restart_same_day);
    RUN_TEST(test_day_mask_blocks_lap);
    RUN_TEST(test_disabled_config_stops_running_session);
    RUN_TEST(test_manual_start_needs_active_lap);
    RUN_TEST(test_zero_minutes_become_one);
    RUN_TEST(test_instant_runs_cycles_then_stops);
    RUN_TEST(test_instant_stop_and_zero_cycles);
    RUN_TEST(test_scheduled_lap_does_not_start_when_disabled);
    RUN_TEST(test_ready_screen_waits_for_lift_and_return);
    RUN_TEST(test_no_bottle_docking_starts);
    RUN_TEST(test_no_start_in_30_min_cancels);
    RUN_TEST(test_lift_pauses_focus_and_break);
    RUN_TEST(test_paused_over_30_min_cancels);
    RUN_TEST(test_cue_bell_on_ready_and_long_pause);
    return UNITY_END();
}
