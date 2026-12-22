/*
 * NFR-QA-01: reminder engine unit tests (schedule, day mask, date range,
 * queue priority, acknowledge, timeout/miss, medication snooze, DND, hold).
 */
#include <cstdio>
#include <cstdlib>
#include <ctime>

#include "reminder_engine.hpp"
#include "test_support.hpp"
#include "unity.h"

namespace
{
int triggers = 0;
ReminderType last_trigger = ReminderType::COUNT;
int finishes = 0;

void on_trigger(ReminderType type, int, int)
{
    ++triggers;
    last_trigger = type;
}

void on_finished(ReminderType, int, int) { ++finishes; }

ReminderConfig standard(uint8_t hour, uint8_t minute, uint8_t day_mask = 0)
{
    ReminderConfig c;
    c.enabled = true;
    c.display_ms = 10000;
    c.require_ack = true;
    c.day_mask = day_mask;
    c.start_date = {2026, 1, 1};
    c.end_date = {2027, 12, 31};
    c.absolute_times[0] = {hour, minute};
    c.absolute_time_count = 1;
    return c;
}

MedicationConfig medication(uint8_t hour, uint8_t minute)
{
    MedicationConfig m;
    m.enabled = true;
    m.require_ack = true;
    m.snooze_min = 10;
    m.display_ms = 60000;
    MedicationItem& item = m.medicines[0];
    item.enabled = true;
    std::snprintf(item.id, sizeof(item.id), "med_001");
    std::snprintf(item.label, sizeof(item.label), "Vitamin D");
    item.start_date = {2026, 1, 1};
    item.end_date = {2027, 12, 31};
    item.doses[0] = {hour, minute};
    item.dose_count = 1;
    m.medicine_count = 1;
    return m;
}

void tick_at(int hour, int minute)
{
    fake::set_wall_time(fake::make_time(2026, 12, 21, hour, minute));
    reminder_engine_update(fake::wall_time());
}
}

void setUp()
{
    fake::reset();
    reminder_engine_init();
    reminder_engine_set_hold(false);
    reminder_engine_set_trigger_callback(on_trigger);
    reminder_engine_set_finished_callback(on_finished);
    triggers = 0;
    finishes = 0;
    last_trigger = ReminderType::COUNT;
}

void tearDown() {}

static void test_fires_at_scheduled_minute_only_once()
{
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));

    tick_at(8, 59);
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());

    tick_at(9, 0);
    TEST_ASSERT_TRUE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(ReminderType::HYDRATION, reminder_engine_get_active_type());
    TEST_ASSERT_EQUAL(1, triggers);

    reminder_engine_acknowledge_active();
    tick_at(9, 0);   // same minute again: no second trigger
    TEST_ASSERT_EQUAL(1, triggers);
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());
}

static void test_disabled_reminder_never_fires()
{
    ReminderConfig c = standard(9, 0);
    c.enabled = false;
    reminder_engine_set_config(ReminderType::STRETCH, c);
    tick_at(9, 0);
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());
}

static void test_day_mask_skips_other_days()
{
    // 21 Dec 2026 is a Monday (bit 1). Allow only Tuesday (bit 2).
    reminder_engine_set_config(ReminderType::EYE, standard(10, 0, 1U << 2));
    tick_at(10, 0);
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());

    // Allow Monday.
    reminder_engine_init();
    reminder_engine_set_config(ReminderType::EYE, standard(10, 0, 1U << 1));
    tick_at(10, 0);
    TEST_ASSERT_TRUE(reminder_engine_has_active_reminder());
}

static void test_date_range_limits_reminder()
{
    ReminderConfig c = standard(9, 0);
    c.start_date = {2027, 1, 1};
    c.end_date = {2027, 12, 31};
    reminder_engine_set_config(ReminderType::WALK, c);
    tick_at(9, 0);
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());
}

static void test_timeout_counts_a_miss()
{
    reminder_engine_set_config(ReminderType::STRETCH, standard(12, 0));
    tick_at(12, 0);
    TEST_ASSERT_TRUE(reminder_engine_has_active_reminder());

    fake::advance_ms(10000);   // display_ms
    reminder_engine_update(fake::wall_time());

    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(1, fake::counters.stats_miss[static_cast<int>(ReminderType::STRETCH)]);
    TEST_ASSERT_EQUAL(0, fake::counters.stats_ack[static_cast<int>(ReminderType::STRETCH)]);
    TEST_ASSERT_EQUAL(1, finishes);
}

static void test_acknowledge_records_ack()
{
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    tick_at(9, 0);
    reminder_engine_acknowledge_active();
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(1, fake::counters.stats_ack[static_cast<int>(ReminderType::HYDRATION)]);
    TEST_ASSERT_NOT_EQUAL(0, reminder_engine_last_drink_today(fake::wall_time()));
}

static void test_medication_jumps_the_queue()
{
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    reminder_engine_set_config(ReminderType::STRETCH, standard(9, 1));
    reminder_engine_set_medication_config(medication(9, 2));

    tick_at(9, 0);   // hydration shows
    tick_at(9, 1);   // stretch queued
    tick_at(9, 2);   // medication queued
    TEST_ASSERT_EQUAL(ReminderType::HYDRATION, reminder_engine_get_active_type());
    TEST_ASSERT_EQUAL(2, reminder_engine_get_queue_count());

    // Let hydration time out: medication must come next, ahead of stretch.
    fake::advance_ms(10000);
    reminder_engine_update(fake::wall_time());
    TEST_ASSERT_EQUAL(ReminderType::MEDICATION, reminder_engine_get_active_type());
}

static void test_medication_snooze_requeues_after_delay()
{
    reminder_engine_set_medication_config(medication(8, 30));
    tick_at(8, 30);
    TEST_ASSERT_EQUAL(ReminderType::MEDICATION, reminder_engine_get_active_type());

    reminder_engine_snooze_active();
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(1, fake::counters.stats_snooze);

    fake::advance_ms(9ULL * 60ULL * 1000ULL);
    reminder_engine_update(fake::wall_time());
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());

    fake::advance_ms(60ULL * 1000ULL);
    reminder_engine_update(fake::wall_time());
    TEST_ASSERT_TRUE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(ReminderType::MEDICATION, reminder_engine_get_active_type());
}

static void test_snooze_ignored_when_snooze_off()
{
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    tick_at(9, 0);
    reminder_engine_snooze_active();
    TEST_ASSERT_TRUE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(0, fake::counters.stats_snooze);
}

static void test_dnd_skips_all_but_medication()
{
    reminder_engine_set_dnd(true);
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    reminder_engine_set_medication_config(medication(9, 1));

    tick_at(9, 0);
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());

    tick_at(9, 1);
    TEST_ASSERT_TRUE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(ReminderType::MEDICATION, reminder_engine_get_active_type());
    reminder_engine_set_dnd(false);
}

static void test_hold_queues_until_released()
{
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    reminder_engine_set_hold(true);
    tick_at(9, 0);
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(1, reminder_engine_get_queue_count());

    reminder_engine_set_hold(false);
    reminder_engine_update(fake::wall_time());
    TEST_ASSERT_TRUE(reminder_engine_has_active_reminder());
}

static void test_ack_shows_queued_reminders_as_previews()
{
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    reminder_engine_set_config(ReminderType::STRETCH, standard(9, 1));
    tick_at(9, 0);
    tick_at(9, 1);
    TEST_ASSERT_EQUAL(1, reminder_engine_get_queue_count());

    reminder_engine_acknowledge_active();
    TEST_ASSERT_TRUE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(ReminderType::STRETCH, reminder_engine_get_active_type());
    TEST_ASSERT_TRUE(reminder_engine_is_ack_preview_active());
    TEST_ASSERT_FALSE(reminder_engine_get_active_reminder()->require_ack);
}

static void test_next_reminder_finds_upcoming()
{
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    reminder_engine_set_config(ReminderType::EYE, standard(16, 0));
    NextReminder next;
    TEST_ASSERT_TRUE(reminder_engine_next(fake::make_time(2026, 12, 21, 10, 0), next));
    TEST_ASSERT_EQUAL(ReminderType::EYE, next.type);
    TEST_ASSERT_EQUAL(fake::make_time(2026, 12, 21, 16, 0), next.due);
}

static void test_missed_minute_caught_up_within_30_min()
{
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    tick_at(9, 20);   // the 09:00 minute was never seen (reboot, stall)
    TEST_ASSERT_TRUE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(9 * 60, reminder_engine_get_active_reminder()->sched_minute);
}

static void test_missed_minute_not_caught_up_after_30_min()
{
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    tick_at(9, 31);
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());
}

static void test_fired_time_survives_reboot()
{
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    tick_at(9, 0);
    reminder_engine_acknowledge_active();

    // Reboot: engine state is lost, NVS is kept; the saved config is applied again.
    reminder_engine_init();
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    tick_at(9, 5);
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(1, triggers);
}

static void test_config_push_does_not_refire()
{
    reminder_engine_set_config(ReminderType::STRETCH, standard(12, 0));
    tick_at(12, 0);
    reminder_engine_acknowledge_active();
    reminder_engine_set_config(ReminderType::STRETCH, standard(12, 0));
    tick_at(12, 2);
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());
}

static void test_new_day_fires_again()
{
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    tick_at(9, 0);
    reminder_engine_acknowledge_active();
    fake::set_wall_time(fake::make_time(2026, 12, 22, 9, 0));
    reminder_engine_update(fake::wall_time());
    TEST_ASSERT_TRUE(reminder_engine_has_active_reminder());
}

static void test_new_config_does_not_fire_past_times()
{
    tick_at(9, 15);   // engine running (ledger loaded); config arrives at 09:15
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 10));
    tick_at(9, 20);   // 09:10 is in the past for this new config
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());
}

static void test_two_missed_times_both_queued()
{
    ReminderConfig c = standard(9, 0);
    c.absolute_times[1] = {9, 10};
    c.absolute_time_count = 2;
    reminder_engine_set_config(ReminderType::EYE, c);
    tick_at(9, 15);
    TEST_ASSERT_TRUE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(1, reminder_engine_get_queue_count());
}

static void test_interval_times_fire()
{
    ReminderConfig c = standard(8, 0);
    for (int i = 0; i < 40; ++i) c.absolute_times[i] = {static_cast<uint8_t>(8 + i / 4), static_cast<uint8_t>((i % 4) * 15)};
    c.absolute_time_count = 40;   // more than the 24 fixed-time limit
    reminder_engine_set_config(ReminderType::HYDRATION, c);
    tick_at(17, 44);
    TEST_ASSERT_TRUE(reminder_engine_has_active_reminder());   // 17:15 and 17:30 caught up at boot
    reminder_engine_acknowledge_active();
    reminder_engine_acknowledge_active();
    tick_at(17, 45);   // index 39, beyond the 24 fixed-time limit
    TEST_ASSERT_TRUE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(39, reminder_engine_get_active_reminder()->schedule_index);
}

static void test_snooze_works_for_any_type_with_snooze_on()
{
    ReminderConfig c = standard(9, 0);
    c.snooze_min = 5;
    reminder_engine_set_config(ReminderType::STRETCH, c);
    tick_at(9, 0);
    reminder_engine_snooze_active();
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(0, fake::counters.stats_snooze);   // stats only for medication

    fake::advance_ms(5ULL * 60ULL * 1000ULL);
    reminder_engine_update(fake::wall_time());
    TEST_ASSERT_TRUE(reminder_engine_has_active_reminder());
    TEST_ASSERT_EQUAL(ReminderType::STRETCH, reminder_engine_get_active_type());
}

static void test_late_sip_within_grace_counts_as_done()
{
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    tick_at(9, 0);
    fake::advance_ms(10000);
    reminder_engine_update(fake::wall_time());
    TEST_ASSERT_EQUAL(1, fake::counters.stats_miss[static_cast<int>(ReminderType::HYDRATION)]);

    fake::advance_ms(9ULL * 60ULL * 1000ULL);
    TEST_ASSERT_TRUE(reminder_engine_answer_recent_miss());
    TEST_ASSERT_EQUAL(0, fake::counters.stats_miss[static_cast<int>(ReminderType::HYDRATION)]);
    TEST_ASSERT_EQUAL(1, fake::counters.stats_ack[static_cast<int>(ReminderType::HYDRATION)]);
    TEST_ASSERT_FALSE(reminder_engine_answer_recent_miss());   // only once
}

static void test_late_sip_after_grace_stays_missed()
{
    reminder_engine_set_config(ReminderType::STRETCH, standard(9, 0));
    tick_at(9, 0);
    fake::advance_ms(10000);
    reminder_engine_update(fake::wall_time());
    fake::advance_ms(11ULL * 60ULL * 1000ULL);
    TEST_ASSERT_FALSE(reminder_engine_answer_recent_miss());
    TEST_ASSERT_EQUAL(1, fake::counters.stats_miss[static_cast<int>(ReminderType::STRETCH)]);
}

static void test_pause_skips_all_but_medication()
{
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    reminder_engine_set_medication_config(medication(9, 1));
    reminder_engine_pause(30);
    TEST_ASSERT_TRUE(reminder_engine_pause_remaining_s() > 29U * 60U);

    tick_at(9, 0);
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());
    tick_at(9, 1);
    TEST_ASSERT_EQUAL(ReminderType::MEDICATION, reminder_engine_get_active_type());
}

static void test_pause_ends_and_off_resumes()
{
    reminder_engine_set_config(ReminderType::HYDRATION, standard(9, 0));
    reminder_engine_set_config(ReminderType::STRETCH, standard(9, 40));
    reminder_engine_pause(30);
    tick_at(9, 0);
    TEST_ASSERT_FALSE(reminder_engine_has_active_reminder());

    fake::advance_ms(31ULL * 60ULL * 1000ULL);
    TEST_ASSERT_EQUAL(0, reminder_engine_pause_remaining_s());
    tick_at(9, 40);
    TEST_ASSERT_EQUAL(ReminderType::STRETCH, reminder_engine_get_active_type());

    reminder_engine_pause(60);
    reminder_engine_pause(0);
    TEST_ASSERT_EQUAL(0, reminder_engine_pause_remaining_s());
}

int main()
{
    setenv("TZ", "UTC0", 1);
    tzset();
    UNITY_BEGIN();
    RUN_TEST(test_fires_at_scheduled_minute_only_once);
    RUN_TEST(test_disabled_reminder_never_fires);
    RUN_TEST(test_day_mask_skips_other_days);
    RUN_TEST(test_date_range_limits_reminder);
    RUN_TEST(test_timeout_counts_a_miss);
    RUN_TEST(test_acknowledge_records_ack);
    RUN_TEST(test_medication_jumps_the_queue);
    RUN_TEST(test_medication_snooze_requeues_after_delay);
    RUN_TEST(test_snooze_ignored_when_snooze_off);
    RUN_TEST(test_snooze_works_for_any_type_with_snooze_on);
    RUN_TEST(test_late_sip_within_grace_counts_as_done);
    RUN_TEST(test_late_sip_after_grace_stays_missed);
    RUN_TEST(test_pause_skips_all_but_medication);
    RUN_TEST(test_pause_ends_and_off_resumes);
    RUN_TEST(test_dnd_skips_all_but_medication);
    RUN_TEST(test_hold_queues_until_released);
    RUN_TEST(test_ack_shows_queued_reminders_as_previews);
    RUN_TEST(test_next_reminder_finds_upcoming);
    RUN_TEST(test_missed_minute_caught_up_within_30_min);
    RUN_TEST(test_missed_minute_not_caught_up_after_30_min);
    RUN_TEST(test_fired_time_survives_reboot);
    RUN_TEST(test_config_push_does_not_refire);
    RUN_TEST(test_new_day_fires_again);
    RUN_TEST(test_two_missed_times_both_queued);
    RUN_TEST(test_new_config_does_not_fire_past_times);
    RUN_TEST(test_interval_times_fire);
    return UNITY_END();
}
