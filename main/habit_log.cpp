#include "habit_log.hpp"

#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

namespace
{
constexpr char TAG[] = "FROST_HLOG";
constexpr char NVS_NS[] = "frost_hlog";
constexpr char NVS_KEY[] = "v1";
constexpr std::size_t ENTRIES_PER_LINE = 6;
constexpr int64_t SAVE_INTERVAL_US = 60LL * 1000000LL;

struct Entry
{
    uint32_t time;
    uint8_t type;
    uint8_t outcome;
    uint16_t value;
};

struct Store
{
    uint16_t head;    // index of the oldest entry
    uint16_t count;
    Entry entries[HABIT_LOG_CAPACITY];
};

Store store = {};
bool loaded = false;
bool dirty = false;
int64_t last_save_us = 0;

void load()
{
    if (loaded) return;
    loaded = true;
    nvs_handle_t handle = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &handle) != ESP_OK) return;
    std::size_t size = sizeof(store);
    if (nvs_get_blob(handle, NVS_KEY, &store, &size) != ESP_OK || size != sizeof(store) ||
        store.count > HABIT_LOG_CAPACITY || store.head >= HABIT_LOG_CAPACITY)
    {
        store = {};
    }
    nvs_close(handle);
}

void save()
{
    nvs_handle_t handle = 0;
    if (nvs_open(NVS_NS, NVS_READWRITE, &handle) != ESP_OK) return;
    if (nvs_set_blob(handle, NVS_KEY, &store, sizeof(store)) == ESP_OK) nvs_commit(handle);
    nvs_close(handle);
    dirty = false;
    last_save_us = esp_timer_get_time();
}

const char* type_code(uint8_t type)
{
    switch (static_cast<ReminderType>(type))
    {
        case ReminderType::HYDRATION: return "HYD";
        case ReminderType::STRETCH: return "STR";
        case ReminderType::EYE: return "EYE";
        case ReminderType::WALK: return "WLK";
        case ReminderType::MEDITATION: return "MDT";
        case ReminderType::MEDICATION: return "MED";
        case ReminderType::CUSTOM: return "CUS";
        case ReminderType::BOTTLE_CLEAN: return "BOT";
        case ReminderType::SADHANA: return "SAD";
        default: return "UNK";
    }
}

const char* outcome_code(uint8_t outcome)
{
    static const char* const CODES[] = {"ACK", "MISS", "SNZ", "SIP", "LATE"};
    return outcome < sizeof(CODES) / sizeof(CODES[0]) ? CODES[outcome] : "UNK";
}

std::size_t data_lines()
{
    return (store.count + ENTRIES_PER_LINE - 1) / ENTRIES_PER_LINE;
}
}

void habit_log_add(ReminderType type, HabitOutcome outcome, uint16_t value)
{
    load();
    const std::time_t now = std::time(nullptr);
    Entry entry = {static_cast<uint32_t>(now > 0 ? now : 0), static_cast<uint8_t>(type),
                   static_cast<uint8_t>(outcome), value};
    /* A grace credit logs LATE and then the acknowledgement: keep only LATE. */
    if (outcome == HabitOutcome::ACK && store.count > 0)
    {
        const Entry& last = store.entries[(store.head + store.count - 1) % HABIT_LOG_CAPACITY];
        if (last.outcome == static_cast<uint8_t>(HabitOutcome::LATE) && last.type == entry.type &&
            entry.time - last.time <= 2)
        {
            return;
        }
    }
    if (store.count < HABIT_LOG_CAPACITY)
    {
        store.entries[(store.head + store.count) % HABIT_LOG_CAPACITY] = entry;
        ++store.count;
    }
    else
    {
        store.entries[store.head] = entry;   // overwrite the oldest
        store.head = static_cast<uint16_t>((store.head + 1) % HABIT_LOG_CAPACITY);
    }
    dirty = true;
    ESP_LOGI(TAG, "%s %s %u", type_code(entry.type), outcome_code(entry.outcome), static_cast<unsigned>(value));
    if (esp_timer_get_time() - last_save_us >= SAVE_INTERVAL_US) save();
}

std::size_t habit_log_count()
{
    load();
    return store.count;
}

void habit_log_clear()
{
    load();
    store = {};
    save();
}

void habit_log_flush()
{
    if (loaded && dirty) save();
}

std::size_t habit_log_line_count()
{
    load();
    return data_lines() + 2;
}

bool habit_log_get_line(std::size_t index, char* out, std::size_t out_size)
{
    load();
    if (out == nullptr || out_size == 0) return false;
    if (index == 0)
    {
        habit_log_flush();
        std::snprintf(out, out_size, "LOG_BEGIN:v1,n=%u", static_cast<unsigned>(store.count));
        return true;
    }
    if (index > data_lines())
    {
        std::snprintf(out, out_size, "LOG_END");
        return index == data_lines() + 1;
    }
    out[0] = '\0';
    std::size_t used = 0;
    const std::size_t first = (index - 1) * ENTRIES_PER_LINE;
    for (std::size_t i = first; i < first + ENTRIES_PER_LINE && i < store.count; ++i)
    {
        const Entry& e = store.entries[(store.head + i) % HABIT_LOG_CAPACITY];
        const int n = std::snprintf(out + used, out_size - used, "%s%lu,%s,%s,%u", i == first ? "" : ";",
                                    static_cast<unsigned long>(e.time), type_code(e.type),
                                    outcome_code(e.outcome), static_cast<unsigned>(e.value));
        if (n < 0 || static_cast<std::size_t>(n) >= out_size - used) return false;
        used += static_cast<std::size_t>(n);
    }
    return true;
}
