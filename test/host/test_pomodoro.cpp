/*
 * NFR-QA-01: Pomodoro unit tests (lap start at its minute, focus/break
 * cycles, lap end, day mask, disabled config, zero-minute guard).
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
}

void setUp()
{
    fake::reset();
    reminder_engine_init();   // no active reminder, so breaks end on time
    pomodoro_init();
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

    run_minutes(25);
    TEST_ASSERT_EQUAL(PomodoroState::BREAK, pomodoro_get_state());

    run_minutes(5);
    TEST_ASSERT_EQUAL(PomodoroState::FOCUS, pomodoro_get_state());
    TEST_ASSERT_EQUAL(2, pomodoro_get_current_cycle());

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

    run_minutes(25);
    run_minutes(5);
    TEST_ASSERT_EQUAL(2, pomodoro_get_current_cycle());
    run_minutes(25);
    run_minutes(5);
    TEST_ASSERT_FALSE(pomodoro_is_running());
}

static void test_instant_stop_and_zero_cycles()
{
    pomodoro_set_config(lap_config(9, 0, 1));
    TEST_ASSERT_TRUE(pomodoro_start_instant(0));   // 0 means one round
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
    return UNITY_END();
}
