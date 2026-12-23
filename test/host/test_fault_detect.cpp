/*
 * FR-ERR-06: detection of E08 (SD card), E10 (dock sensor stuck), E15 (BUSY
 * line stuck), E29 (faces refused) and E34 (sensor and scale disagree).
 */
#include <cstdio>
#include <cstring>

#include "aura_live.hpp"
#include "fault_detect.hpp"
#include "unity.h"

void setUp() {}
void tearDown() {}

/* ---- DFPlayer frames ---- */

static void make_frame(uint8_t command, uint16_t parameter, uint8_t out[10])
{
    const uint8_t body[10] = {0x7E, 0xFF, 0x06, command, 0x00, static_cast<uint8_t>(parameter >> 8),
                              static_cast<uint8_t>(parameter & 0xFF), 0, 0, 0xEF};
    std::memcpy(out, body, 10);
    uint16_t sum = 0;
    for (int i = 1; i <= 6; ++i) sum = static_cast<uint16_t>(sum + out[i]);
    sum = static_cast<uint16_t>(0U - sum);
    out[7] = static_cast<uint8_t>(sum >> 8);
    out[8] = static_cast<uint8_t>(sum & 0xFF);
}

static void test_parser_known_frame()
{
    /* From the module's manual: "card online", TF card. */
    const uint8_t online[10] = {0x7E, 0xFF, 0x06, 0x3F, 0x00, 0x00, 0x02, 0xFE, 0xBA, 0xEF};
    DfFrameParser p;
    uint8_t c = 0;
    uint16_t v = 0;
    for (int i = 0; i < 9; ++i) TEST_ASSERT_FALSE(p.push(online[i], c, v));
    TEST_ASSERT_TRUE(p.push(online[9], c, v));
    TEST_ASSERT_EQUAL_HEX8(0x3F, c);
    TEST_ASSERT_EQUAL_UINT16(2, v);
}

static void test_parser_skips_noise_and_bad_checksum()
{
    uint8_t good[10], bad[10];
    make_frame(0x3B, 2, good);
    make_frame(0x40, 6, bad);
    bad[8] ^= 0x01;
    DfFrameParser p;
    uint8_t c = 0;
    uint16_t v = 0;
    TEST_ASSERT_FALSE(p.push(0x00, c, v));
    TEST_ASSERT_FALSE(p.push(0x55, c, v));
    for (uint8_t b : bad) TEST_ASSERT_FALSE(p.push(b, c, v));
    bool got = false;
    for (uint8_t b : good) got = p.push(b, c, v);
    TEST_ASSERT_TRUE(got);
    TEST_ASSERT_EQUAL_HEX8(0x3B, c);
}

/* ---- E08 ---- */

static void test_card_removed_and_inserted()
{
    SdCardCheck s;
    TEST_ASSERT_FALSE(s.fault());
    s.on_frame(0x3B, 2);
    TEST_ASSERT_TRUE(s.fault());
    s.on_frame(0x3A, 2);
    TEST_ASSERT_FALSE(s.fault());
    s.on_frame(0x3B, 1);   // a USB stick, not the card
    TEST_ASSERT_FALSE(s.fault());
}

static void test_one_missing_file_is_not_a_card_fault()
{
    SdCardCheck s;
    s.on_frame(0x40, 6);   // voice prompt missing
    TEST_ASSERT_FALSE(s.fault());
    s.on_playing();        // its tone plays instead
    s.on_frame(0x40, 6);
    TEST_ASSERT_FALSE(s.fault());
    s.on_frame(0x40, 6);   // the tone is missing as well
    TEST_ASSERT_TRUE(s.fault());
    s.on_playing();
    TEST_ASSERT_FALSE(s.fault());
}

static void test_other_player_errors_ignored()
{
    SdCardCheck s;
    for (int i = 0; i < 5; ++i)
    {
        s.on_frame(0x40, 3);   // serial error
        s.on_frame(0x40, 7);   // announcement cut in badly
    }
    TEST_ASSERT_FALSE(s.fault());
    s.on_frame(0x40, 8);       // card read failed
    TEST_ASSERT_TRUE(s.fault());
}

/* ---- E15 ---- */

static void test_busy_stuck_low()
{
    BusyLineCheck b;
    b.sample(true, true);
    for (int i = 0; i < 5; ++i) b.sample(false, true);
    TEST_ASSERT_FALSE(b.fault());
    b.sample(false, true);
    TEST_ASSERT_TRUE(b.fault());
    b.sample(false, false);
    TEST_ASSERT_FALSE(b.fault());
}

static void test_busy_module_that_never_changes_status_is_not_trusted()
{
    BusyLineCheck b;
    for (int i = 0; i < 50; ++i) b.sample(true, false);
    TEST_ASSERT_FALSE(b.fault());
}

/* ---- E10 and E34 ---- */

namespace
{
constexpr float EMPTY_G = 200.0f;
struct Bench
{
    DockCheck check;
    DockSample s;
    uint64_t now = 0;
    Bench() { s.empty_bottle_g = EMPTY_G; }
    void run(int samples)
    {
        for (int i = 0; i < samples; ++i)
        {
            now += 5000;
            check.sample(s, now);
        }
    }
    void sensor(bool docked)
    {
        s.ir_docked = docked;
        ++s.ir_edges;
    }
};
}

static void test_normal_use_raises_nothing()
{
    Bench b;
    for (int day = 0; day < 20; ++day)
    {
        b.sensor(true);
        b.s.weight_g = 700.0f - day * 20.0f;
        b.run(30);
        b.sensor(false);
        b.s.weight_g = 1.0f;
        b.run(30);
        TEST_ASSERT_FALSE(b.check.mismatch());
        TEST_ASSERT_FALSE(b.check.sensor_stuck());
    }
}

static void test_mismatch_after_a_minute_and_clears()
{
    Bench b;
    b.sensor(true);          // something light covers the sensor
    b.s.weight_g = 10.0f;
    b.run(12);
    TEST_ASSERT_FALSE(b.check.mismatch());
    b.run(3);
    TEST_ASSERT_TRUE(b.check.mismatch());
    b.sensor(false);
    b.run(1);
    TEST_ASSERT_FALSE(b.check.mismatch());

    b.s.weight_g = 500.0f;   // a bottle the sensor does not see
    b.run(15);
    TEST_ASSERT_TRUE(b.check.mismatch());
}

static void test_sensor_stuck_replaces_mismatch()
{
    Bench b;
    b.sensor(true);
    for (int i = 0; i < 2; ++i)
    {
        b.s.weight_g = 500.0f;
        b.run(4);
        TEST_ASSERT_FALSE(b.check.sensor_stuck());
        b.s.weight_g = 0.0f;
        b.run(4);
    }
    b.s.weight_g = 500.0f;
    b.run(4);
    TEST_ASSERT_TRUE(b.check.sensor_stuck());
    b.s.weight_g = 0.0f;
    b.run(20);
    TEST_ASSERT_FALSE(b.check.mismatch());
    b.sensor(false);         // it works again
    b.run(1);
    TEST_ASSERT_FALSE(b.check.sensor_stuck());
}

static void test_moving_weight_and_no_bottle_do_nothing()
{
    Bench b;
    b.sensor(false);
    for (int i = 0; i < 40; ++i)
    {
        b.s.weight_g = (i % 2) ? 500.0f : 300.0f;
        b.run(1);
    }
    TEST_ASSERT_FALSE(b.check.mismatch());

    b.s.weight_g = 500.0f;
    b.s.empty_bottle_g = 0.0f;
    b.run(40);
    TEST_ASSERT_FALSE(b.check.mismatch());
    TEST_ASSERT_FALSE(b.check.sensor_stuck());
}

/* ---- E29 ---- */

static AuraLiveCmd send_bundle(const char* b64, size_t size, uint32_t crc)
{
    char line[256];
    std::snprintf(line, sizeof(line), "FROST ANIM BEGIN %u", static_cast<unsigned>(size));
    TEST_ASSERT_TRUE(aura_live_handle_line(line, nullptr, nullptr) == AuraLiveCmd::HANDLED);
    std::snprintf(line, sizeof(line), "FROST ANIM DATA 0 %s", b64);
    TEST_ASSERT_TRUE(aura_live_handle_line(line, nullptr, nullptr) == AuraLiveCmd::HANDLED);
    std::snprintf(line, sizeof(line), "FROST ANIM END %08lX", static_cast<unsigned long>(crc));
    return aura_live_handle_line(line, nullptr, nullptr);
}

static void test_refused_faces_are_reported()
{
    const char good[] = "{\"schema\":\"frost.aura.anim\",\"version\":1,\"expressions\":[]}";
    const char good_b64[] = "eyJzY2hlbWEiOiJmcm9zdC5hdXJhLmFuaW0iLCJ2ZXJzaW9uIjoxLCJleHByZXNzaW9ucyI6W119";
    const size_t n = sizeof(good) - 1;
    const uint32_t crc = aura_live_crc32(reinterpret_cast<const uint8_t*>(good), n);
    TEST_ASSERT_TRUE(send_bundle(good_b64, n, crc) == AuraLiveCmd::HANDLED);
    TEST_ASSERT_TRUE(send_bundle(good_b64, n, crc ^ 1U) == AuraLiveCmd::INVALID);

    const char bad[] = "{}";
    TEST_ASSERT_TRUE(send_bundle("e30=", 2, aura_live_crc32(reinterpret_cast<const uint8_t*>(bad), 2)) ==
                     AuraLiveCmd::INVALID);
}

int main()
{
    UNITY_BEGIN();
    RUN_TEST(test_parser_known_frame);
    RUN_TEST(test_parser_skips_noise_and_bad_checksum);
    RUN_TEST(test_card_removed_and_inserted);
    RUN_TEST(test_one_missing_file_is_not_a_card_fault);
    RUN_TEST(test_other_player_errors_ignored);
    RUN_TEST(test_busy_stuck_low);
    RUN_TEST(test_busy_module_that_never_changes_status_is_not_trusted);
    RUN_TEST(test_normal_use_raises_nothing);
    RUN_TEST(test_mismatch_after_a_minute_and_clears);
    RUN_TEST(test_sensor_stuck_replaces_mismatch);
    RUN_TEST(test_moving_weight_and_no_bottle_do_nothing);
    RUN_TEST(test_refused_faces_are_reported);
    return UNITY_END();
}
