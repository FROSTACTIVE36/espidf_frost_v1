#include "morning_greeting.hpp"

#include <atomic>
#include <cstdint>

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

#include "display.hpp"

namespace
{
const char* TAG = "MORNING";

constexpr int MORNING_START_HOUR = 4;
constexpr int MORNING_END_HOUR = 12;           // exclusive: 04:00 to 11:59
constexpr uint32_t MORNING_SHOW_MS = 8000;
constexpr uint32_t MORNING_FRAME_MS = 40;      // ~25 fps
constexpr int MIN_CLOCK_YEAR = 2025;           // before this the clock is not set
constexpr const char* NVS_NAMESPACE = "frost_ui";
constexpr const char* NVS_KEY_DAY = "morning_day";

bool active = false;
uint64_t started_ms = 0;
uint64_t last_frame_ms = 0;
int32_t shown_day = -1;                        // year * 1000 + day of year, -1 = not loaded
bool shown_day_loaded = false;
std::atomic<bool> test_requested{false};

uint64_t now_ms()
{
    return static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
}

int32_t day_key(const std::tm& t)
{
    return (t.tm_year + 1900) * 1000 + t.tm_yday;
}

void load_shown_day()
{
    if (shown_day_loaded) return;
    shown_day_loaded = true;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK)
    {
        int32_t v = -1;
        if (nvs_get_i32(h, NVS_KEY_DAY, &v) == ESP_OK) shown_day = v;
        nvs_close(h);
    }
}

void save_shown_day(int32_t day)
{
    shown_day = day;
    shown_day_loaded = true;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK)
    {
        nvs_set_i32(h, NVS_KEY_DAY, day);
        nvs_commit(h);
        nvs_close(h);
    }
}

void start(const char* why)
{
    active = true;
    started_ms = now_ms();
    last_frame_ms = 0;
    ESP_LOGI(TAG, "Good morning: start (%s)", why);
}
}  // namespace

bool morning_greeting_would_show(time_t now)
{
    std::tm t = {};
    localtime_r(&now, &t);
    if (t.tm_year + 1900 < MIN_CLOCK_YEAR) return false;
    if (t.tm_hour < MORNING_START_HOUR || t.tm_hour >= MORNING_END_HOUR) return false;
    load_shown_day();
    return shown_day != day_key(t);
}

void morning_greeting_note_lift(time_t now)
{
    if (active || !morning_greeting_would_show(now)) return;
    std::tm t = {};
    localtime_r(&now, &t);
    save_shown_day(day_key(t));
    start("first lift today");
}

void morning_greeting_request_test()
{
    test_requested.store(true);
}

bool morning_greeting_update(time_t now)
{
    if (test_requested.exchange(false)) start("FROST MORNING");
    if (!active) return false;

    const uint64_t ms = now_ms();
    const uint64_t elapsed = ms - started_ms;
    if (elapsed >= MORNING_SHOW_MS)
    {
        active = false;
        ESP_LOGI(TAG, "Good morning: done");
        return false;
    }
    if (last_frame_ms == 0 || ms - last_frame_ms >= MORNING_FRAME_MS)
    {
        last_frame_ms = ms;
        display_show_morning_greeting(now, static_cast<uint32_t>(elapsed));
    }
    return true;
}

void morning_greeting_cancel()
{
    if (!active) return;
    active = false;
    ESP_LOGI(TAG, "Good morning: cancelled (another screen took over)");
}
