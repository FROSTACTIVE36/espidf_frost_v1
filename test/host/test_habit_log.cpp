/*
 * FR-STA-03: timestamped action log and its BLE export lines.
 */
#include "unity.h"

#include <cstdio>
#include <cstring>

#include "habit_log.hpp"
#include "test_support.hpp"

void setUp()
{
    fake::reset();
    habit_log_clear();
    fake::set_wall_time(fake::make_time(2026, 12, 22, 9, 0));
}
void tearDown() {}

static void test_empty_log_exports_begin_and_end()
{
    char line[160];
    TEST_ASSERT_EQUAL(2, habit_log_line_count());
    TEST_ASSERT_TRUE(habit_log_get_line(0, line, sizeof(line)));
    TEST_ASSERT_EQUAL_STRING("LOG_BEGIN:v1,n=0", line);
    TEST_ASSERT_TRUE(habit_log_get_line(1, line, sizeof(line)));
    TEST_ASSERT_EQUAL_STRING("LOG_END", line);
}

static void test_entries_have_time_type_outcome_value()
{
    habit_log_add(ReminderType::HYDRATION, HabitOutcome::SIP, 120);
    habit_log_add(ReminderType::MEDICATION, HabitOutcome::MISS);
    char line[160];
    TEST_ASSERT_TRUE(habit_log_get_line(1, line, sizeof(line)));
    char expected[96];
    const unsigned long t = static_cast<unsigned long>(fake::make_time(2026, 12, 22, 9, 0));
    std::snprintf(expected, sizeof(expected), "%lu,HYD,SIP,120;%lu,MED,MISS,0", t, t);
    TEST_ASSERT_EQUAL_STRING(expected, line);
}

static void test_six_entries_per_line()
{
    for (int i = 0; i < 7; ++i) habit_log_add(ReminderType::STRETCH, HabitOutcome::ACK);
    TEST_ASSERT_EQUAL(4, habit_log_line_count());   // begin, 6, 1, end
}

static void test_oldest_dropped_when_full()
{
    for (std::size_t i = 0; i < HABIT_LOG_CAPACITY + 10; ++i)
        habit_log_add(ReminderType::EYE, HabitOutcome::MISS);
    TEST_ASSERT_EQUAL(HABIT_LOG_CAPACITY, habit_log_count());
}

static void test_grace_logs_late_once()
{
    habit_log_add(ReminderType::HYDRATION, HabitOutcome::MISS);
    habit_log_add(ReminderType::HYDRATION, HabitOutcome::LATE);
    habit_log_add(ReminderType::HYDRATION, HabitOutcome::ACK);
    TEST_ASSERT_EQUAL(2, habit_log_count());
}

int main()
{
    UNITY_BEGIN();
    RUN_TEST(test_empty_log_exports_begin_and_end);
    RUN_TEST(test_entries_have_time_type_outcome_value);
    RUN_TEST(test_six_entries_per_line);
    RUN_TEST(test_oldest_dropped_when_full);
    RUN_TEST(test_grace_logs_late_once);
    return UNITY_END();
}
