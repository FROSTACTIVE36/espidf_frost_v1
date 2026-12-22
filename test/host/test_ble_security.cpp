/*
 * NFR-SEC-01: which BLE commands may run on a link that is not encrypted.
 */
#include "unity.h"

#include "ble_security.hpp"

void setUp() {}
void tearDown() {}

static void test_reads_allowed_without_encryption()
{
    TEST_ASSERT_TRUE(ble_command_is_read_only("STATS:GET"));
    TEST_ASSERT_TRUE(ble_command_is_read_only("STATS:TODAY"));
    TEST_ASSERT_TRUE(ble_command_is_read_only("GET_TIME"));
    TEST_ASSERT_TRUE(ble_command_is_read_only("ERRORS:GET"));
    TEST_ASSERT_TRUE(ble_command_is_read_only("BOTTLE:STATUS"));
    TEST_ASSERT_TRUE(ble_command_is_read_only("POMO:LAP_STATUS"));
    TEST_ASSERT_TRUE(ble_command_is_read_only("AUDIO:LIST_TRACKS_ALL:2"));
}

static void test_settings_need_encryption()
{
    const char* writes[] = {"JSON_BEGIN", "WIFI:SET:x:y", "STATS:RESET", "STATS:HISTORY_CLEAR",
                            "POMO:START", "PAUSE:30", "DND:ON", "BIND:RESET", "OTA:START",
                            "CONSUMPTION_RESET", "REMINDER:ACK", "ERRORS:CLEAR_LOG",
                            "MODULES:OFF:SCALE", "DEV:ERRORS:OFF:key", "STATS"};
    for (const char* w : writes)
    {
        TEST_ASSERT_FALSE_MESSAGE(ble_command_is_read_only(w), w);
    }
}

int main()
{
    UNITY_BEGIN();
    RUN_TEST(test_reads_allowed_without_encryption);
    RUN_TEST(test_settings_need_encryption);
    return UNITY_END();
}
