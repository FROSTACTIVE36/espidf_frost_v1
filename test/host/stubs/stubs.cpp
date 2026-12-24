/*
 * ESP-IDF and hardware stubs for the host unit tests (NFR-QA-01).
 * Only what reminder_engine.cpp, pomodoro.cpp and config_parser.cpp link
 * against. Display and audio calls are counted, not drawn or played.
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "audio_manager.hpp"
#include "display.hpp"
#include "esp_err.h"
#include "frost_errors.hpp"
#include "esp_timer.h"
#include "nvs.h"
#include "sadhana.hpp"
#include "test_support.hpp"
#include "user_statistics.hpp"

namespace
{
std::time_t g_wall = 0;
uint64_t g_mono_ms = 0;
std::map<std::string, std::vector<uint8_t>> g_nvs;
AudioManagerConfig g_audio_config;
unsigned g_raised[64];
}

namespace fake
{
Counters counters;

std::time_t make_time(int year, int month, int day, int hour, int minute, int second)
{
    std::tm t = {};
    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = day;
    t.tm_hour = hour;
    t.tm_min = minute;
    t.tm_sec = second;
    t.tm_isdst = 0;
    return std::mktime(&t);
}

void set_wall_time(std::time_t t) { g_wall = t; }
std::time_t wall_time() { return g_wall; }
void set_monotonic_ms(uint64_t ms) { g_mono_ms = ms; }

void advance_ms(uint64_t ms)
{
    g_mono_ms += ms;
    g_wall += static_cast<std::time_t>(ms / 1000);
}

void reset()
{
    std::memset(&counters, 0, sizeof(counters));
    std::memset(g_raised, 0, sizeof(g_raised));
    g_nvs.clear();
    g_audio_config = AudioManagerConfig{};
    g_mono_ms = 1000000;
    g_wall = make_time(2026, 12, 21, 8, 0);   // a Monday
}
}

unsigned fake::raised(uint8_t code) { return code < 64 ? g_raised[code] : 0; }

void errors_raise(uint8_t code, const char*)
{
    if (code < 64) ++g_raised[code];
}

/* ---- clocks ---- */
extern "C" std::time_t __wrap_time(std::time_t* out)
{
    if (out != nullptr) *out = g_wall;
    return g_wall;
}

extern "C" int64_t esp_timer_get_time(void)
{
    return static_cast<int64_t>(g_mono_ms) * 1000;
}

extern "C" const char* esp_err_to_name(esp_err_t code)
{
    return code == ESP_OK ? "ESP_OK" : "ESP_ERR";
}

/* ---- NVS: one flat in-memory map, key = namespace/key ---- */
namespace
{
std::vector<std::string> g_namespaces;
std::string nvs_key(nvs_handle_t h, const char* key)
{
    return (h < g_namespaces.size() ? g_namespaces[h] : std::string("?")) + "/" + key;
}
}

extern "C" esp_err_t nvs_open(const char* name, nvs_open_mode_t, nvs_handle_t* out)
{
    g_namespaces.emplace_back(name);
    *out = static_cast<nvs_handle_t>(g_namespaces.size() - 1);
    return ESP_OK;
}
extern "C" void nvs_close(nvs_handle_t) {}
extern "C" esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
extern "C" esp_err_t nvs_get_blob(nvs_handle_t h, const char* key, void* out, size_t* length)
{
    const auto it = g_nvs.find(nvs_key(h, key));
    if (it == g_nvs.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (out == nullptr) { *length = it->second.size(); return ESP_OK; }
    if (*length < it->second.size()) return ESP_ERR_INVALID_SIZE;
    std::memcpy(out, it->second.data(), it->second.size());
    *length = it->second.size();
    return ESP_OK;
}
extern "C" esp_err_t nvs_set_blob(nvs_handle_t h, const char* key, const void* value, size_t length)
{
    const auto* p = static_cast<const uint8_t*>(value);
    g_nvs[nvs_key(h, key)] = std::vector<uint8_t>(p, p + length);
    return ESP_OK;
}

/* ---- statistics ---- */
esp_err_t user_statistics_init() { return ESP_OK; }
void user_statistics_update_day() {}
void user_statistics_record_ack(ReminderType type, const char*)
{
    ++fake::counters.stats_ack[static_cast<int>(type)];
}
void user_statistics_record_miss(ReminderType type, const char*)
{
    ++fake::counters.stats_miss[static_cast<int>(type)];
}
void user_statistics_record_medication_snooze(const char*) { ++fake::counters.stats_snooze; }
void user_statistics_undo_miss(ReminderType type, const char*)
{
    unsigned& m = fake::counters.stats_miss[static_cast<int>(type)];
    if (m > 0) --m;
}

/* ---- sadhana progress (not under test here) ---- */
void sadhana_progress_apply_config(const SadhanaConfig&) {}
SadhanaProgress sadhana_progress(int, std::time_t) { return SadhanaProgress{}; }

/* ---- audio ---- */
void audio_manager_set_config(const AudioManagerConfig& config)
{
    g_audio_config = config;
    fake::counters.audio_volume = config.volume;
    ++fake::counters.audio_config_set;
}
const AudioManagerConfig& audio_manager_get_config() { return g_audio_config; }
void audio_manager_start_pomodoro() { ++fake::counters.audio_resume; }
void audio_manager_play_cue_bell(const char*) { ++fake::counters.cue_bell; }
void audio_manager_start_pomodoro_focus() { ++fake::counters.audio_focus; }
void audio_manager_start_pomodoro_break() { ++fake::counters.audio_break; }
void audio_manager_stop_pomodoro() { ++fake::counters.audio_stop; }
uint8_t audio_manager_get_voice() { return fake::counters.voice; }
esp_err_t audio_manager_set_voice(uint8_t voice, bool)
{
    fake::counters.voice = voice;
    return ESP_OK;
}

/* ---- display ---- */
void display_show_pomodoro_focus(uint32_t, uint32_t, const PomodoroCounterStyle&, const char* island, const char* heading)
{
    ++fake::counters.display_focus;
    std::snprintf(fake::counters.island, sizeof(fake::counters.island), "%s", island ? island : "");
    std::snprintf(fake::counters.heading, sizeof(fake::counters.heading), "%s", heading ? heading : "");
}
void display_show_pomodoro_break(uint32_t, uint32_t, const PomodoroCounterStyle&, const char* island, const char* heading)
{
    ++fake::counters.display_break;
    std::snprintf(fake::counters.island, sizeof(fake::counters.island), "%s", island ? island : "");
    std::snprintf(fake::counters.heading, sizeof(fake::counters.heading), "%s", heading ? heading : "");
}
