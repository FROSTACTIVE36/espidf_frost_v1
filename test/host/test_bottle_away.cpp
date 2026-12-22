/*
 * FR-HYD-15: bottle-away island prompt (first after 45 min, stays 2 min, again
 * every 15 min, cleared by docking), run through the real action log.
 */
#include <cstring>

#include "action_log.hpp"
#include "bottle_away.hpp"
#include "test_support.hpp"
#include "unity.h"

extern "C" int64_t esp_timer_get_time(void);

namespace
{
constexpr uint64_t STEP_MS = 100;
constexpr uint64_t SEC = 1000;
constexpr uint64_t MIN = 60 * SEC;

bool docked = true;
bool screen_free = true;

void tick()
{
    fake::advance_ms(STEP_MS);
    action_log_update();
    bottle_away_update(static_cast<uint64_t>(esp_timer_get_time() / 1000), docked, screen_free);
}

bool prompt_visible()
{
    ActionLogSnapshot s;
    return action_log_get_snapshot(s) && s.source == ActionLogSource::BOTTLE &&
           std::strcmp(s.message, BOTTLE_AWAY_TEXT) == 0;
}

/* Runs for ms and returns how long the prompt was on the island. */
uint64_t run(uint64_t ms)
{
    uint64_t shown = 0;
    for (uint64_t t = 0; t < ms; t += STEP_MS)
    {
        tick();
        if (prompt_visible()) shown += STEP_MS;
    }
    return shown;
}

/* As main.cpp does on a dock change. */
void set_docked(bool on)
{
    docked = on;
    action_log_show_bottle(on ? "Docked" : "Undocked");
    tick();
}
}

void setUp()
{
    fake::reset();
    action_log_init();
    docked = true;
    screen_free = true;
    tick();
}

void tearDown() {}

static void test_first_prompt_after_45_min_stays_2_min()
{
    set_docked(false);
    TEST_ASSERT_EQUAL_UINT64(0, run(45 * MIN - STEP_MS));
    tick();
    TEST_ASSERT_TRUE(prompt_visible());
    TEST_ASSERT_EQUAL_UINT64(2 * MIN - STEP_MS, run(2 * MIN - STEP_MS));
    tick();
    TEST_ASSERT_FALSE(action_log_is_visible());
}

static void test_repeats_every_15_min_for_2_min()
{
    set_docked(false);
    run(45 * MIN - STEP_MS);
    for (int i = 0; i < 4; ++i)
    {
        TEST_ASSERT_FALSE(prompt_visible());
        tick();
        TEST_ASSERT_TRUE(prompt_visible());
        TEST_ASSERT_EQUAL_UINT64(2 * MIN - STEP_MS, run(15 * MIN - STEP_MS));
    }
}

static void test_docking_clears_prompt_and_restarts_45_min()
{
    set_docked(false);
    run(45 * MIN + 30 * SEC);
    TEST_ASSERT_TRUE(prompt_visible());
    set_docked(true);
    TEST_ASSERT_FALSE(prompt_visible());
    TEST_ASSERT_EQUAL_UINT64(0, run(60 * MIN));
    set_docked(false);
    TEST_ASSERT_EQUAL_UINT64(0, run(45 * MIN - STEP_MS));
    tick();
    TEST_ASSERT_TRUE(prompt_visible());
}

static void test_no_prompt_when_docked_again_in_time()
{
    set_docked(false);
    TEST_ASSERT_EQUAL_UINT64(0, run(44 * MIN));
    set_docked(true);
    TEST_ASSERT_EQUAL_UINT64(0, run(30 * MIN));
}

static void test_prompt_returns_after_volume_change()
{
    set_docked(false);
    run(45 * MIN + 30 * SEC);
    action_log_show_volume(12);   // 3 s
    TEST_ASSERT_FALSE(prompt_visible());
    run(4 * SEC);
    TEST_ASSERT_TRUE(prompt_visible());
    run(85 * SEC);
    TEST_ASSERT_TRUE(prompt_visible());
    run(1 * SEC);   // 2 min after it first appeared
    TEST_ASSERT_FALSE(action_log_is_visible());
}

static void test_hidden_over_a_card_then_shows_the_rest()
{
    set_docked(false);
    run(45 * MIN);
    TEST_ASSERT_TRUE(prompt_visible());
    run(30 * SEC);
    screen_free = false;
    tick();
    TEST_ASSERT_FALSE(prompt_visible());
    TEST_ASSERT_EQUAL_UINT64(0, run(5 * MIN));
    screen_free = true;
    const uint64_t rest = run(5 * MIN);
    TEST_ASSERT_UINT64_WITHIN(2 * STEP_MS, 90 * SEC, rest);
}

static void test_due_during_a_card_waits_and_does_not_pile_up()
{
    set_docked(false);
    screen_free = false;
    TEST_ASSERT_EQUAL_UINT64(0, run(100 * MIN));
    screen_free = true;
    tick();
    TEST_ASSERT_TRUE(prompt_visible());
    // One prompt only, then the next 15 min later.
    TEST_ASSERT_EQUAL_UINT64(2 * MIN - STEP_MS, run(15 * MIN - STEP_MS));
    tick();
    TEST_ASSERT_TRUE(prompt_visible());
}

static void test_waiting_prompt_is_dropped_by_docking_during_ota()
{
    set_docked(false);
    run(45 * MIN - STEP_MS);
    action_log_show_volume(5);   // the prompt has to queue behind this
    tick();
    action_log_show_ota("Checking update...");
    screen_free = false;
    set_docked(true);            // "Docked" is not shown during OTA
    action_log_clear_ota();
    screen_free = true;
    TEST_ASSERT_EQUAL_UINT64(0, run(5 * MIN));
}

static void test_hide_leaves_other_messages()
{
    action_log_show_bottle("Docked");
    action_log_hide_bottle(BOTTLE_AWAY_TEXT);
    TEST_ASSERT_TRUE(action_log_is_visible());
}

int main()
{
    UNITY_BEGIN();
    RUN_TEST(test_first_prompt_after_45_min_stays_2_min);
    RUN_TEST(test_repeats_every_15_min_for_2_min);
    RUN_TEST(test_docking_clears_prompt_and_restarts_45_min);
    RUN_TEST(test_no_prompt_when_docked_again_in_time);
    RUN_TEST(test_prompt_returns_after_volume_change);
    RUN_TEST(test_hidden_over_a_card_then_shows_the_rest);
    RUN_TEST(test_due_during_a_card_waits_and_does_not_pile_up);
    RUN_TEST(test_waiting_prompt_is_dropped_by_docking_during_ota);
    RUN_TEST(test_hide_leaves_other_messages);
    return UNITY_END();
}
