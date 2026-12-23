#include "sadhana.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "nvs.h"

namespace
{
const char* TAG = "SADHANA";
constexpr char NVS_NAMESPACE[] = "sadhana";
constexpr int MISSED_LOOKBACK_DAYS = 730;   // missed days are counted at most this far back

/* Stored layout is unchanged from v1 (streak is kept equal to done_days). */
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
int missed_today_day[MAX_SADHANAS] = {};   // yyyymmdd whose wait timed out (RAM only)
std::atomic<uint8_t> live[MAX_SADHANAS];

/* Cache of the past missed count: it only changes with the day or the days done. */
struct MissedCache
{
    int day = 0;
    uint16_t done_before = 0xFFFF;
    uint16_t missed = 0;
};
MissedCache missed_cache[MAX_SADHANAS];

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

/* Noon today (noon keeps day steps clear of DST edges). */
std::time_t noon_today(std::time_t now)
{
    std::tm t{};
    localtime_r(&now, &t);
    t.tm_hour = 12;
    t.tm_min = 0;
    t.tm_sec = 0;
    t.tm_isdst = -1;
    return std::mktime(&t);
}

bool scheduled_on(const SadhanaItem& s, const std::tm& d)
{
    if (s.day_mask != 0 && (s.day_mask & (1U << d.tm_wday)) == 0) return false;
    if (s.start_date.year > 0 && ymd(d) < ymd_of(s.start_date)) return false;
    if (s.end_date.year > 0 && ymd(d) > ymd_of(s.end_date)) return false;
    return true;
}

/* Scheduled days from start_date up to yesterday. */
uint16_t scheduled_before_today(const SadhanaItem& s, std::time_t now)
{
    const std::time_t noon = noon_today(now);
    const int start = s.start_date.year > 0 ? ymd_of(s.start_date) : 0;
    uint16_t n = 0;
    for (int k = 1; k <= MISSED_LOOKBACK_DAYS; ++k)
    {
        const std::time_t x = noon - static_cast<std::time_t>(k) * 86400;
        std::tm d{};
        localtime_r(&x, &d);
        if (ymd(d) < start) break;
        if (scheduled_on(s, d)) ++n;
    }
    return n;
}

SadhanaProgress view(int i, std::time_t now)
{
    SadhanaProgress p;
    if (i < 0 || i >= static_cast<int>(config_copy.count)) return p;
    const SadhanaItem& s = config_copy.items[i];
    const Record& r = records[i];
    std::tm t{};
    localtime_r(&now, &t);
    const int today = ymd(t);
    p.done_days = r.done_days;
    p.streak = r.done_days;
    p.done_today = r.last_day == today;
    p.completed = s.streak_days > 0 && r.done_days >= s.streak_days;
    p.missed_today = !p.done_today && missed_today_day[i] == today;

    // Missed = scheduled days before today not done (manual sessions on other days make up for them).
    const uint16_t done_before = static_cast<uint16_t>(r.done_days - (p.done_today ? 1 : 0));
    MissedCache& c = missed_cache[i];
    if (c.day != today || c.done_before != done_before)
    {
        const uint16_t due = scheduled_before_today(s, now);
        c.day = today;
        c.done_before = done_before;
        c.missed = due > done_before ? static_cast<uint16_t>(due - done_before) : 0;
    }
    p.missed_days = static_cast<uint16_t>(c.missed + (p.missed_today ? 1 : 0));
    return p;
}

const char* today_word(int i, const SadhanaProgress& p)
{
    switch (static_cast<SadhanaLive>(live[i].load()))
    {
        case SadhanaLive::WAITING: return "waiting";
        case SadhanaLive::RUNNING: return "running";
        case SadhanaLive::PAUSED: return "paused";
        default: break;
    }
    if (p.done_today) return "done";
    if (p.missed_today) return "missed";
    return "pending";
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
    for (int i = 0; i < static_cast<int>(MAX_SADHANAS); ++i)
    {
        missed_cache[i] = MissedCache{};
        missed_today_day[i] = 0;
        live[i].store(static_cast<uint8_t>(SadhanaLive::NONE));
    }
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
        // Finished = days done reached the target; a longer target opens it again.
        records[i].streak = records[i].done_days;
        records[i].completed = (s.streak_days > 0 && records[i].done_days >= s.streak_days) ? 1 : 0;
        ESP_LOGI(TAG, "%s \"%s\": %02u:%02u, track %u, %u min, picture %u%s, x%u (%u fit), %u/%u days done%s",
                 s.id, s.label, s.time.hour, s.time.minute, s.mantra_track, s.duration_min, s.picture,
                 s.intro ? " + intro" : "", s.repeat, sadhana_repeats(s), records[i].done_days, s.streak_days,
                 records[i].completed ? ", finished" : "");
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
    if (r.done_days < 0xFFFF) ++r.done_days;
    r.streak = r.done_days;
    std::tm t{};
    localtime_r(&now, &t);
    r.last_day = ymd(t);
    if (s.streak_days > 0 && r.done_days >= s.streak_days) r.completed = 1;
    save_all();
    const SadhanaProgress after = view(index, now);
    ESP_LOGI(TAG, "%s day done: %u/%u days, %u missed%s", s.id, r.done_days, s.streak_days, after.missed_days,
             r.completed ? " - sadhana finished" : "");
    return after;
}

void sadhana_progress_record_missed_today(int index, std::time_t now)
{
    if (index < 0 || index >= static_cast<int>(config_copy.count)) return;
    std::tm t{};
    localtime_r(&now, &t);
    missed_today_day[index] = ymd(t);
    const SadhanaProgress p = view(index, now);
    ESP_LOGI(TAG, "%s missed today: %u/%u days, %u missed", config_copy.items[index].id, p.done_days,
             config_copy.items[index].streak_days, p.missed_days);
}

void sadhana_progress_reset()
{
    for (int i = 0; i < static_cast<int>(MAX_SADHANAS); ++i)
    {
        char id[REMINDER_ID_LENGTH];
        std::memcpy(id, records[i].id, sizeof(id));
        records[i] = Record{};
        std::memcpy(records[i].id, id, sizeof(id));
        missed_cache[i] = MissedCache{};
        missed_today_day[i] = 0;
    }
    save_all();
    ESP_LOGI(TAG, "Progress cleared");
}

void sadhana_set_live(int index, SadhanaLive state)
{
    if (index < 0 || index >= static_cast<int>(MAX_SADHANAS)) return;
    live[index].store(static_cast<uint8_t>(state));
}

bool sadhana_status_line(int index, std::time_t now, bool with_label, char* out, std::size_t size)
{
    if (index < 0 || index >= static_cast<int>(config_copy.count) || out == nullptr || size == 0) return false;
    const SadhanaItem& s = config_copy.items[index];
    const SadhanaProgress p = view(index, now);
    if (with_label)
        std::snprintf(out, size, "SADHANA:%d:%s:done=%u/%u:missed=%u:today=%s:finished=%d", index, s.label,
                      p.done_days, s.streak_days, p.missed_days, today_word(index, p), p.completed ? 1 : 0);
    else
        std::snprintf(out, size, "SADHANA:%d:done=%u/%u:missed=%u:today=%s:finished=%d", index, p.done_days,
                      s.streak_days, p.missed_days, today_word(index, p), p.completed ? 1 : 0);
    return true;
}

std::size_t sadhana_count()
{
    return config_copy.count;
}
