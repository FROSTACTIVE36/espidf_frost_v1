#include "sadhana.hpp"

#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "nvs.h"

namespace
{
const char* TAG = "SADHANA";
constexpr char NVS_NAMESPACE[] = "sadhana";

struct Record
{
    char id[REMINDER_ID_LENGTH] = {};
    uint16_t streak = 0;
    uint16_t done_days = 0;
    int32_t last_day = 0;      // yyyymmdd of the last completed day, 0 = never
    uint8_t completed = 0;
    uint8_t reserved[3] = {};
};

SadhanaConfig config_copy;
Record records[MAX_SADHANAS];

void slot_key(int i, char* key, std::size_t n)
{
    std::snprintf(key, n, "p%d", i);
}

bool load_slot(nvs_handle_t h, int i, Record& r)
{
    char key[8];
    slot_key(i, key, sizeof(key));
    std::size_t size = sizeof(Record);
    return nvs_get_blob(h, key, &r, &size) == ESP_OK && size == sizeof(Record);
}

void save_all()
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK)
    {
        ESP_LOGW(TAG, "Cannot open NVS to save progress");
        return;
    }
    for (int i = 0; i < static_cast<int>(MAX_SADHANAS); ++i)
    {
        char key[8];
        slot_key(i, key, sizeof(key));
        if (i < static_cast<int>(config_copy.count)) nvs_set_blob(h, key, &records[i], sizeof(Record));
        else nvs_erase_key(h, key);
    }
    nvs_commit(h);
    nvs_close(h);
}

int ymd(const std::tm& t)
{
    return (t.tm_year + 1900) * 10000 + (t.tm_mon + 1) * 100 + t.tm_mday;
}

int ymd_of(const ReminderDate& d)
{
    return d.year * 10000 + d.month * 100 + d.day;
}

/* Noon of the day `offset` days from `now` (noon keeps mktime clear of DST edges). */
std::tm day_at(std::time_t now, int offset)
{
    std::tm t{};
    localtime_r(&now, &t);
    t.tm_mday += offset;
    t.tm_hour = 12;
    t.tm_min = 0;
    t.tm_sec = 0;
    t.tm_isdst = -1;
    const std::time_t x = std::mktime(&t);
    localtime_r(&x, &t);
    return t;
}

bool scheduled_on(const SadhanaItem& s, const std::tm& d)
{
    if (s.day_mask != 0 && (s.day_mask & (1U << d.tm_wday)) == 0) return false;
    if (s.start_date.year > 0 && ymd(d) < ymd_of(s.start_date)) return false;
    if (s.end_date.year > 0 && ymd(d) > ymd_of(s.end_date)) return false;
    return true;
}

/* The last scheduled day before today, as yyyymmdd; 0 if none in the past 8 days or before the start. */
int previous_scheduled(const SadhanaItem& s, std::time_t now)
{
    for (int k = 1; k <= 8; ++k)
    {
        const std::tm d = day_at(now, -k);
        if (s.start_date.year > 0 && ymd(d) < ymd_of(s.start_date)) return 0;
        if (scheduled_on(s, d)) return ymd(d);
    }
    return 0;
}

SadhanaProgress view(int i, std::time_t now)
{
    SadhanaProgress p;
    if (i < 0 || i >= static_cast<int>(config_copy.count)) return p;
    const SadhanaItem& s = config_copy.items[i];
    const Record& r = records[i];
    const int today = ymd(day_at(now, 0));
    p.done_days = r.done_days;
    p.completed = r.completed != 0;
    p.done_today = r.last_day == today;
    // The streak still stands if the last completed day is today or the last scheduled day before it.
    p.streak = (p.done_today || (r.last_day != 0 && r.last_day == previous_scheduled(s, now))) ? r.streak : 0;
    if (p.completed) p.streak = r.streak;
    return p;
}
}  // namespace

void sadhana_progress_apply_config(const SadhanaConfig& config)
{
    Record old[MAX_SADHANAS] = {};
    bool have[MAX_SADHANAS] = {};
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK)
    {
        for (int i = 0; i < static_cast<int>(MAX_SADHANAS); ++i) have[i] = load_slot(h, i, old[i]);
        nvs_close(h);
    }
    config_copy = config;
    for (int i = 0; i < static_cast<int>(config.count); ++i)
    {
        records[i] = Record{};
        std::snprintf(records[i].id, sizeof(records[i].id), "%s", config.items[i].id);
        for (int j = 0; j < static_cast<int>(MAX_SADHANAS); ++j)
        {
            if (have[j] && std::strncmp(old[j].id, config.items[i].id, sizeof(old[j].id)) == 0)
            {
                records[i] = old[j];
                break;
            }
        }
        const SadhanaItem& s = config.items[i];
        // A longer target than before reopens a completed sadhana.
        if (records[i].completed && s.streak_days > records[i].streak) records[i].completed = 0;
        ESP_LOGI(TAG, "%s \"%s\": %02u:%02u, track %u, %u min, picture %u, x%u (%u fit), streak %u/%u, %u days done%s",
                 s.id, s.label, s.time.hour, s.time.minute, s.mantra_track, s.duration_min, s.picture, s.repeat,
                 sadhana_repeats(s), records[i].streak, s.streak_days, records[i].done_days,
                 records[i].completed ? ", complete" : "");
    }
    save_all();
}

SadhanaProgress sadhana_progress(int index, std::time_t now)
{
    return view(index, now);
}

SadhanaProgress sadhana_progress_record_done(int index, std::time_t now)
{
    if (index < 0 || index >= static_cast<int>(config_copy.count)) return SadhanaProgress{};
    const SadhanaProgress before = view(index, now);
    if (before.done_today) return before;
    const SadhanaItem& s = config_copy.items[index];
    Record& r = records[index];
    r.streak = static_cast<uint16_t>(before.streak + 1);
    if (r.done_days < 0xFFFF) ++r.done_days;
    r.last_day = ymd(day_at(now, 0));
    if (s.streak_days > 0 && r.streak >= s.streak_days) r.completed = 1;
    save_all();
    ESP_LOGI(TAG, "%s day done: streak %u/%u, %u days in all%s", s.id, r.streak, s.streak_days, r.done_days,
             r.completed ? " - sadhana complete" : "");
    return view(index, now);
}

void sadhana_progress_reset()
{
    for (Record& r : records)
    {
        char id[REMINDER_ID_LENGTH];
        std::memcpy(id, r.id, sizeof(id));
        r = Record{};
        std::memcpy(r.id, id, sizeof(id));
    }
    save_all();
    ESP_LOGI(TAG, "Progress cleared");
}
