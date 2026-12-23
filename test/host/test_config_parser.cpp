/*
 * NFR-QA-01: configuration JSON parser unit tests (valid config, bad JSON,
 * missing sections, field limits, days, date ranges, Pomodoro laps, audio).
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "config_parser.hpp"
#include "audio_manager.hpp"
#include "frost_errors.hpp"
#include "pomodoro.hpp"
#include "reminder_engine.hpp"
#include "test_support.hpp"
#include "unity.h"

namespace
{
char error[160];

bool apply(const char* json)
{
    error[0] = '\0';
    return reminder_config_parse_and_apply(json, error, sizeof(error));
}
}

void setUp()
{
    fake::reset();
    reminder_engine_init();
    pomodoro_init();
    pomodoro_set_config(PomodoroConfig{});
}

void tearDown() {}

static void test_null_and_invalid_json_rejected()
{
    TEST_ASSERT_FALSE(reminder_config_parse_and_apply(nullptr, error, sizeof(error)));
    TEST_ASSERT_FALSE(apply("{not json"));
    TEST_ASSERT_EQUAL_STRING("Invalid JSON", error);
}

static void test_missing_reminders_object_rejected()
{
    TEST_ASSERT_FALSE(apply("{\"pomodoro\":{}}"));
    TEST_ASSERT_EQUAL_STRING("Missing reminders object", error);
}

static void test_standard_reminder_parsed()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{"hydration":{
        "enabled":true,"start_date":"2026-01-01","end_date":"2027-12-31",
        "days":["mon","wed"],"abs":{"times":[{"h":9,"m":0},{"h":15,"m":30}]},
        "display_ms":12000,"require_ack":false}}})"));
    TEST_ASSERT_EQUAL_STRING("", error);

    const ReminderConfig* c = reminder_engine_get_config(ReminderType::HYDRATION);
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_TRUE(c->enabled);
    TEST_ASSERT_EQUAL_UINT32(12000, c->display_ms);
    TEST_ASSERT_FALSE(c->require_ack);
    TEST_ASSERT_EQUAL_HEX8((1U << 1) | (1U << 3), c->day_mask);
    TEST_ASSERT_EQUAL(2, c->absolute_time_count);
    TEST_ASSERT_EQUAL_UINT8(15, c->absolute_times[1].hour);
    TEST_ASSERT_EQUAL_UINT8(30, c->absolute_times[1].minute);
    TEST_ASSERT_EQUAL(2026, c->start_date.year);
}

static void test_out_of_range_times_skipped()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{"eye":{
        "enabled":true,"start_date":"2026-01-01","end_date":"2027-12-31",
        "abs":{"times":[{"h":24,"m":0},{"h":10,"m":60},{"h":-1,"m":5},{"h":10,"m":5}]}}}})"));
    const ReminderConfig* c = reminder_engine_get_config(ReminderType::EYE);
    TEST_ASSERT_EQUAL(1, c->absolute_time_count);
    TEST_ASSERT_EQUAL_UINT8(10, c->absolute_times[0].hour);
    TEST_ASSERT_EQUAL_UINT8(5, c->absolute_times[0].minute);
}

static void test_times_capped_at_maximum()
{
    char json[4096];
    int n = std::snprintf(json, sizeof(json),
        R"({"reminders":{"walk":{"enabled":true,"start_date":"2026-01-01","end_date":"2027-12-31","abs":{"times":[)");
    for (int i = 0; i < 30; ++i)
        n += std::snprintf(json + n, sizeof(json) - n, "%s{\"h\":%d,\"m\":%d}", i ? "," : "", i % 24, i);
    std::snprintf(json + n, sizeof(json) - n, "]}}}}");
    TEST_ASSERT_TRUE(apply(json));
    TEST_ASSERT_EQUAL(MAX_ABSOLUTE_TIMES, reminder_engine_get_config(ReminderType::WALK)->absolute_time_count);
}

static void test_bad_date_range_disables_reminder()
{
    // End before start.
    TEST_ASSERT_TRUE(apply(R"({"reminders":{"stretch":{
        "enabled":true,"start_date":"2027-01-01","end_date":"2026-01-01",
        "abs":{"times":[{"h":9,"m":0}]}}}})"));
    TEST_ASSERT_FALSE(reminder_engine_get_config(ReminderType::STRETCH)->enabled);

    // 30 February does not exist.
    TEST_ASSERT_TRUE(apply(R"({"reminders":{"stretch":{
        "enabled":true,"start_date":"2026-02-30","end_date":"2027-01-01",
        "abs":{"times":[{"h":9,"m":0}]}}}})"));
    TEST_ASSERT_FALSE(reminder_engine_get_config(ReminderType::STRETCH)->enabled);
}

static void test_no_times_disables_reminder()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{"hydration":{
        "enabled":true,"start_date":"2026-01-01","end_date":"2027-12-31","abs":{"times":[]}}}})"));
    TEST_ASSERT_FALSE(reminder_engine_get_config(ReminderType::HYDRATION)->enabled);
}

static void test_missing_section_keeps_previous_config()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{"hydration":{
        "enabled":true,"start_date":"2026-01-01","end_date":"2027-12-31","abs":{"times":[{"h":9,"m":0}]}}}})"));
    TEST_ASSERT_TRUE(apply(R"({"reminders":{}})"));
    TEST_ASSERT_TRUE(reminder_engine_get_config(ReminderType::HYDRATION)->enabled);
}

static void test_unknown_day_names_ignored()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{"hydration":{
        "enabled":true,"start_date":"2026-01-01","end_date":"2027-12-31",
        "days":["sun","funday",5,"sat"],"abs":{"times":[{"h":9,"m":0}]}}}})"));
    TEST_ASSERT_EQUAL_HEX8((1U << 0) | (1U << 6), reminder_engine_get_config(ReminderType::HYDRATION)->day_mask);
}

static void test_medication_parsed()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{"medication":{
        "enabled":true,"require_ack":true,"snooze_min":15,"display_ms":20000,
        "medicines":[{"id":"med_001","label":"Vitamin D","enabled":true,
          "start":"2026-01-01","end":"2027-12-31","days":null,
          "doses":[{"h":8,"m":0},{"h":20,"m":0}]}]}}})"));
    const MedicationConfig* m = reminder_engine_get_medication_config();
    TEST_ASSERT_TRUE(m->enabled);
    TEST_ASSERT_EQUAL_UINT16(15, m->snooze_min);
    TEST_ASSERT_EQUAL(1, m->medicine_count);
    TEST_ASSERT_EQUAL_STRING("Vitamin D", m->medicines[0].label);
}

static void test_pomodoro_laps_parsed_and_invalid_laps_dropped()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{},"pomodoro":{
        "enabled":true,"focus_min":50,"break_min":10,
        "start_date":"2026-01-01","end_date":"2027-12-31",
        "laps":[{"start":{"h":9,"m":0},"cycles":3},
                {"start":{"h":25,"m":0},"cycles":2},
                {"start":{"h":14,"m":0},"cycles":0},
                {"start":{"h":14,"m":30},"cycles":1}]}})"));
    const PomodoroConfig& p = pomodoro_get_config();
    TEST_ASSERT_TRUE(p.enabled);
    TEST_ASSERT_EQUAL_UINT16(50, p.focus_min);
    TEST_ASSERT_EQUAL_UINT16(10, p.break_min);
    TEST_ASSERT_EQUAL(2, p.lap_count);
    TEST_ASSERT_EQUAL_UINT8(3, p.laps[0].cycles);
    TEST_ASSERT_EQUAL_UINT8(14, p.laps[1].start_hour);
    TEST_ASSERT_EQUAL_UINT8(30, p.laps[1].start_minute);
}

static void test_pomodoro_bad_dates_disable_it()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{},"pomodoro":{
        "enabled":true,"start_date":"bad","end_date":"2027-12-31",
        "laps":[{"start":{"h":9,"m":0},"cycles":1}]}})"));
    TEST_ASSERT_FALSE(pomodoro_get_config().enabled);
}

static void test_audio_voice_limits()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{},"audio":{"volume":15,"voice":3}})"));
    TEST_ASSERT_EQUAL_UINT8(3, fake::counters.voice);
    TEST_ASSERT_EQUAL_UINT8(15, fake::counters.audio_volume);

    TEST_ASSERT_TRUE(apply(R"({"reminders":{},"audio":{"voice":100}})"));
    TEST_ASSERT_EQUAL_UINT8(3, fake::counters.voice);   // out of range: kept

    TEST_ASSERT_TRUE(apply(R"({"reminders":{},"audio":{"voice":2.5}})"));
    TEST_ASSERT_EQUAL_UINT8(3, fake::counters.voice);   // not whole: kept
}

static void test_default_config_file_applies()
{
    // The JSON the firmware embeds as its factory default must always parse.
    FILE* f = std::fopen(FROST_DEFAULT_CONFIG_PATH, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(f, FROST_DEFAULT_CONFIG_PATH);
    static char json[65536];
    const size_t n = std::fread(json, 1, sizeof(json) - 1, f);
    std::fclose(f);
    json[n] = '\0';
    TEST_ASSERT_TRUE_MESSAGE(apply(json), error);
    TEST_ASSERT_TRUE(reminder_engine_get_config(ReminderType::HYDRATION)->enabled);
}

static void test_interval_expands_to_times()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{"hydration":{
        "enabled":true,"start_date":"2026-01-01","end_date":"2027-12-31",
        "interval":{"every_min":60,"start":{"h":8,"m":0},"end":{"h":20,"m":0}}}}})"));
    const ReminderConfig* c = reminder_engine_get_config(ReminderType::HYDRATION);
    TEST_ASSERT_TRUE(c->enabled);
    TEST_ASSERT_EQUAL(13, c->absolute_time_count);
    TEST_ASSERT_EQUAL_UINT8(8, c->absolute_times[0].hour);
    TEST_ASSERT_EQUAL_UINT8(20, c->absolute_times[12].hour);
    TEST_ASSERT_EQUAL_UINT16(60, c->interval_min);
}

static void test_interval_merges_with_fixed_times()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{"stretch":{
        "enabled":true,"start_date":"2026-01-01","end_date":"2027-12-31",
        "abs":{"times":[{"h":7,"m":15},{"h":10,"m":0}]},
        "interval":{"every_min":120,"start":{"h":8,"m":0},"end":{"h":12,"m":0}}}}})"));
    const ReminderConfig* c = reminder_engine_get_config(ReminderType::STRETCH);
    // 07:15, 08:00, 10:00 (once), 12:00
    TEST_ASSERT_EQUAL(4, c->absolute_time_count);
    TEST_ASSERT_EQUAL_UINT8(7, c->absolute_times[0].hour);
    TEST_ASSERT_EQUAL_UINT8(15, c->absolute_times[0].minute);
    TEST_ASSERT_EQUAL_UINT8(12, c->absolute_times[3].hour);
}

static void test_interval_capped_and_invalid_ignored()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{"eye":{
        "enabled":true,"start_date":"2026-01-01","end_date":"2027-12-31",
        "interval":{"every_min":15,"start":{"h":0,"m":0},"end":{"h":23,"m":45}}}}})"));
    TEST_ASSERT_EQUAL(MAX_STANDARD_TIMES, reminder_engine_get_config(ReminderType::EYE)->absolute_time_count);

    TEST_ASSERT_TRUE(apply(R"({"reminders":{"walk":{
        "enabled":true,"start_date":"2026-01-01","end_date":"2027-12-31",
        "interval":{"every_min":5,"start":{"h":8,"m":0},"end":{"h":9,"m":0}}}}})"));
    TEST_ASSERT_FALSE(reminder_engine_get_config(ReminderType::WALK)->enabled);   // no valid times

    TEST_ASSERT_TRUE(apply(R"({"reminders":{"walk":{
        "enabled":true,"start_date":"2026-01-01","end_date":"2027-12-31",
        "interval":{"every_min":60,"start":{"h":18,"m":0},"end":{"h":9,"m":0}}}}})"));
    TEST_ASSERT_FALSE(reminder_engine_get_config(ReminderType::WALK)->enabled);   // end before start
}

static void test_snooze_min_parsed_and_clamped()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{"stretch":{
        "enabled":true,"start_date":"2026-01-01","end_date":"2027-12-31",
        "abs":{"times":[{"h":9,"m":0}]},"snooze_min":500},
        "hydration":{"enabled":true,"start_date":"2026-01-01","end_date":"2027-12-31",
        "abs":{"times":[{"h":9,"m":0}]}}}})"));
    TEST_ASSERT_EQUAL_UINT16(120, reminder_engine_get_config(ReminderType::STRETCH)->snooze_min);
    TEST_ASSERT_EQUAL_UINT16(0, reminder_engine_get_config(ReminderType::HYDRATION)->snooze_min);
}

static void test_night_volume_parsed()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{},"audio":{"volume":20,"night_volume":6}})"));
    TEST_ASSERT_EQUAL_UINT8(6, audio_manager_get_config().night_volume);
    TEST_ASSERT_TRUE(apply(R"({"reminders":{},"audio":{"volume":20,"night_volume":-1}})"));
    TEST_ASSERT_EQUAL_UINT8(AUDIO_NIGHT_VOLUME_OFF, audio_manager_get_config().night_volume);
}

/* E25 (FR-ERR-06) */
static void test_newer_config_version_applied_and_reported()
{
    TEST_ASSERT_TRUE(apply(R"({"reminders":{}})"));
    TEST_ASSERT_TRUE(apply(R"({"config_version":1,"reminders":{}})"));
    TEST_ASSERT_EQUAL_UINT(0, fake::raised(err::CONFIG_TOO_NEW));

    TEST_ASSERT_TRUE(apply(R"({"config_version":2,"new_block":{},"reminders":{"eye":{"enabled":true,"display_ms":7000}}})"));
    TEST_ASSERT_EQUAL_UINT(1, fake::raised(err::CONFIG_TOO_NEW));
    TEST_ASSERT_EQUAL_UINT32(7000, reminder_engine_get_config(ReminderType::EYE)->display_ms);
}

int main()
{
    setenv("TZ", "UTC0", 1);
    tzset();
    UNITY_BEGIN();
    RUN_TEST(test_null_and_invalid_json_rejected);
    RUN_TEST(test_missing_reminders_object_rejected);
    RUN_TEST(test_standard_reminder_parsed);
    RUN_TEST(test_out_of_range_times_skipped);
    RUN_TEST(test_times_capped_at_maximum);
    RUN_TEST(test_bad_date_range_disables_reminder);
    RUN_TEST(test_no_times_disables_reminder);
    RUN_TEST(test_missing_section_keeps_previous_config);
    RUN_TEST(test_unknown_day_names_ignored);
    RUN_TEST(test_medication_parsed);
    RUN_TEST(test_pomodoro_laps_parsed_and_invalid_laps_dropped);
    RUN_TEST(test_pomodoro_bad_dates_disable_it);
    RUN_TEST(test_audio_voice_limits);
    RUN_TEST(test_default_config_file_applies);
    RUN_TEST(test_interval_expands_to_times);
    RUN_TEST(test_interval_merges_with_fixed_times);
    RUN_TEST(test_interval_capped_and_invalid_ignored);
    RUN_TEST(test_snooze_min_parsed_and_clamped);
    RUN_TEST(test_night_volume_parsed);
    RUN_TEST(test_newer_config_version_applied_and_reported);
    return UNITY_END();
}
