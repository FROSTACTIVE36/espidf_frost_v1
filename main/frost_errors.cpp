#include "frost_errors.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <ctime>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

static const char* TAG = "FROST_ERR";

/* ---------------------------------------------------------------------------
 * Catalogue. Keep in step with docs/ERROR_CODES.md and the Console table.
 * ------------------------------------------------------------------------- */
static const ErrInfo CATALOGUE[] = {
    /* Hardware */
    {err::SCALE_FAIL,         ErrClass::STOP,  "Scale fault",       "Service needed"},
    {err::RTC_MISSING,        ErrClass::STOP,  "Clock fault",       "Service needed"},
    {err::AUDIO_NO_REPLY,     ErrClass::STOP,  "Speaker fault",     "Service needed"},
    {err::WIFI_RADIO,         ErrClass::STOP,  "Wi-Fi fault",       "Restart, then service"},
    {err::BT_RADIO,           ErrClass::STOP,  "Bluetooth fault",   "Restart, then service"},
    {err::RTC_TIME_INVALID,   ErrClass::BADGE, "Time not set",      "Open the app"},
    {err::RTC_POWER_LOST,     ErrClass::BADGE, "Clock battery",     "Replace coin cell"},
    {err::SD_CARD,            ErrClass::BADGE, "SD card",           "Reinsert SD card"},
    {err::DISPLAY_FAIL,       ErrClass::APP,   "Display fault",     "Service needed"},
    {err::IR_STUCK,           ErrClass::BADGE, "Dock sensor",       "Clean sensor window"},
    {err::PSRAM_FAIL,         ErrClass::STOP,  "Memory fault",      "Service needed"},
    {err::NVS_ERASED,         ErrClass::TOAST, "Settings reset",    "Set up in the app"},
    {err::BROWNOUT,           ErrClass::BADGE, "Power dips",        "Check USB power"},
    {err::SCALE_OVERLOAD,     ErrClass::TOAST, "Too heavy",         "Remove the weight"},
    {err::AUDIO_BUSY_STUCK,   ErrClass::BADGE, "Speaker busy",      "Service needed"},
    /* Software */
    {err::CRASH_RECOVERED,    ErrClass::TOAST, "Restarted",         "Report if it repeats"},
    {err::CRASH_LOOP,         ErrClass::STOP,  "Keeps restarting",  "Update or reflash"},
    {err::LOW_MEMORY,         ErrClass::BADGE, "Low memory",        "Restarts when idle"},
    {err::STACK_LOW,          ErrClass::APP,   "Stack low",         "Developer fix"},
    {err::CONFIG_CORRUPT,     ErrClass::BADGE, "Settings lost",     "Sync from the app"},
    {err::CONFIG_TOO_NEW,     ErrClass::APP,   "Update firmware",   "Update the firmware"},
    {err::STATS_STORAGE,      ErrClass::BADGE, "History not saved", "Service if repeats"},
    {err::OTA_FAILED,         ErrClass::TOAST, "Update failed",     "Try again"},
    {err::OTA_ROLLED_BACK,    ErrClass::TOAST, "Update undone",     "Try again"},
    {err::ANIM_INVALID,       ErrClass::APP,   "Faces reset",       "Upload again"},
    /* Mechanical */
    {err::BOTTLE_NOT_CALIBRATED, ErrClass::BADGE, "Calibrate bottle", "Run bottle setup"},
    {err::CALIBRATION_FAILED, ErrClass::TOAST, "Setup failed",      "Try again, level"},
    {err::WEIGHT_NOT_SETTLED, ErrClass::TOAST, "Not steady",        "Place on level surface"},
    {err::BOTTLE_OUT_OF_RANGE, ErrClass::TOAST, "Check bottle",     "Calibrate again"},
    {err::DOCK_MISMATCH,      ErrClass::BADGE, "Dock blocked",      "Clear the dock"},
    {err::TARE_DRIFT,         ErrClass::BADGE, "Scale drift",       "Re-tare scale"},
    {err::WEIGHT_MOVING,      ErrClass::TOAST, "Bottle moving",     "Keep bottle still"},
    /* App and connection */
    {err::NOT_PAIRED,         ErrClass::APP,   "Not paired",        "Scan QR with the app"},
    {err::SYNC_FAILED,        ErrClass::TOAST, "Sync failed",       "Sync again"},
    {err::WIFI_JOIN,          ErrClass::TOAST, "Wi-Fi failed",      "Check Wi-Fi in app"},
    {err::OTA_SERVER,         ErrClass::APP,   "Update server",     "Try later"},
    {err::PROTOCOL_MISMATCH,  ErrClass::APP,   "App mismatch",      "Update app/firmware"},
    {err::DEV_REFUSED,        ErrClass::APP,   "Dev refused",       "Wrong key"},
    {err::STATS_NOT_READY,    ErrClass::APP,   "Stats not ready",   "Retry"},
    {err::TIME_SYNC,          ErrClass::TOAST, "Time sync failed",  "Sync again"},
};
static constexpr int N_CODES = sizeof(CATALOGUE) / sizeof(CATALOGUE[0]);

/* Codes are < 64, so one bit each. */
static std::atomic<uint64_t> active_bits{0};
static std::atomic<uint64_t> acked_bits{0};
static std::atomic<uint8_t> pending_toast{0};
static uint32_t last_logged_s[64] = {};
static portMUX_TYPE log_mux = portMUX_INITIALIZER_UNLOCKED;

/* Survive software resets (not power-off): crash / brown-out counters. */
static constexpr uint32_t NOINIT_MAGIC = 0xF5E77E11;
RTC_NOINIT_ATTR static uint32_t noinit_magic;
RTC_NOINIT_ATTR static uint32_t noinit_crashes;
RTC_NOINIT_ATTR static uint32_t noinit_brownouts;
static esp_timer_handle_t stable_timer = nullptr;

/* NVS ring log. */
static constexpr char NVS_NS[] = "frost_err";
static constexpr int LOG_LEN = 20;
struct LogEntry
{
    uint32_t unix_s;
    uint32_t uptime_s;
    uint8_t code;
    // cppcheck-suppress unusedStructMember ; keeps the NVS blob layout explicit (12 bytes per entry)
    uint8_t pad[3];
};

/* ------------------------------------------------------------------ module switches */

struct ModuleDef
{
    const char* name;
    const uint8_t* codes;
    uint8_t count;
};
static constexpr uint8_t MOD_SCALE[] = {err::SCALE_FAIL, err::SCALE_OVERLOAD, err::BOTTLE_NOT_CALIBRATED,
                                        err::CALIBRATION_FAILED, err::WEIGHT_NOT_SETTLED, err::BOTTLE_OUT_OF_RANGE,
                                        err::DOCK_MISMATCH, err::TARE_DRIFT, err::WEIGHT_MOVING};
static constexpr uint8_t MOD_RTC[] = {err::RTC_MISSING, err::RTC_TIME_INVALID, err::RTC_POWER_LOST, err::TIME_SYNC};
static constexpr uint8_t MOD_AUDIO[] = {err::AUDIO_NO_REPLY, err::AUDIO_BUSY_STUCK};   // DFPlayer and speaker
static constexpr uint8_t MOD_SD[] = {err::SD_CARD};
static constexpr uint8_t MOD_WIFI[] = {err::WIFI_RADIO, err::WIFI_JOIN};
static constexpr uint8_t MOD_BLE[] = {err::BT_RADIO, err::NOT_PAIRED, err::SYNC_FAILED, err::PROTOCOL_MISMATCH,
                                      err::DEV_REFUSED, err::STATS_NOT_READY};
static constexpr uint8_t MOD_IR[] = {err::IR_STUCK, err::DOCK_MISMATCH};
static constexpr uint8_t MOD_DISPLAY[] = {err::DISPLAY_FAIL, err::ANIM_INVALID};
static constexpr uint8_t MOD_OTA[] = {err::OTA_FAILED, err::OTA_ROLLED_BACK, err::OTA_SERVER};
#define MOD(n, a) {n, a, static_cast<uint8_t>(sizeof(a))}
static constexpr ModuleDef MODULES[] = {
    MOD("SCALE", MOD_SCALE), MOD("RTC", MOD_RTC), MOD("AUDIO", MOD_AUDIO), MOD("SD", MOD_SD),
    MOD("WIFI", MOD_WIFI), MOD("BLE", MOD_BLE), MOD("IR", MOD_IR), MOD("DISPLAY", MOD_DISPLAY),
    MOD("OTA", MOD_OTA),
    {"USB", nullptr, 0},      // no error codes today; kept so the switch exists when codes are added
    {"SERIAL", nullptr, 0},
};
#undef MOD
static constexpr int N_MODULES = sizeof(MODULES) / sizeof(MODULES[0]);
static std::atomic<uint32_t> modules_off{0};   // bit i = MODULES[i] off
static std::atomic<uint64_t> ignored_codes{0};

static void rebuild_ignored()
{
    uint64_t bits = 0;
    const uint32_t off = modules_off.load();
    for (int i = 0; i < N_MODULES; ++i)
        if (off & (1U << i))
            for (int k = 0; k < MODULES[i].count; ++k) bits |= 1ULL << MODULES[i].codes[k];
    ignored_codes.store(bits);
    /* Drop what is showing now for those modules. */
    active_bits.fetch_and(~bits);
    acked_bits.fetch_and(~bits);
    const uint8_t toast = pending_toast.load();
    if (toast && (bits & (1ULL << toast))) pending_toast.store(0);
}

bool errors_module_ignored_for(uint8_t code)
{
    return code < 64 && (ignored_codes.load() & (1ULL << code));
}

static int module_index(const char* name)
{
    for (int i = 0; i < N_MODULES; ++i)
        if (strcasecmp(name, MODULES[i].name) == 0) return i;
    if (strcasecmp(name, "DFPLAYER") == 0 || strcasecmp(name, "DFMINI") == 0) return 2;   // aliases of AUDIO
    if (strcasecmp(name, "BT") == 0) return 5;
    return -1;
}

static void save_modules()
{
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u32(h, "mod_off", modules_off.load());
    nvs_commit(h);
    nvs_close(h);
}

static void set_module(int index, bool on)
{
    const uint32_t bit = 1U << index;
    if (on) modules_off.fetch_and(~bit);
    else modules_off.fetch_or(bit);
    rebuild_ignored();
    save_modules();
    ESP_LOGW(TAG, "Module %s %s: its errors are %s", MODULES[index].name, on ? "ON" : "OFF",
             on ? "reported again" : "ignored");
}

void errors_format_modules(char* out, std::size_t out_size)
{
    std::size_t used = static_cast<std::size_t>(std::snprintf(out, out_size, "MODULES off="));
    const uint32_t off = modules_off.load();
    bool any = false;
    for (int i = 0; i < N_MODULES && used < out_size; ++i)
    {
        if (!(off & (1U << i))) continue;
        used += static_cast<std::size_t>(std::snprintf(out + used, out_size - used, "%s%s", any ? "," : "", MODULES[i].name));
        any = true;
    }
    if (!any && used < out_size) used += static_cast<std::size_t>(std::snprintf(out + used, out_size - used, "none"));
    if (used < out_size) used += static_cast<std::size_t>(std::snprintf(out + used, out_size - used, " all="));
    for (int i = 0; i < N_MODULES && used < out_size; ++i)
        used += static_cast<std::size_t>(std::snprintf(out + used, out_size - used, "%s%s", i ? "," : "", MODULES[i].name));
}

const ErrInfo* errors_info(uint8_t code)
{
    for (int i = 0; i < N_CODES; ++i)
        if (CATALOGUE[i].code == code) return &CATALOGUE[i];
    return nullptr;
}

static void log_to_nvs(uint8_t code)
{
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    LogEntry entries[LOG_LEN] = {};
    size_t len = sizeof(entries);
    if (nvs_get_blob(h, "log", entries, &len) != ESP_OK) std::memset(entries, 0, sizeof(entries));
    uint8_t next = 0;
    nvs_get_u8(h, "next", &next);
    if (next >= LOG_LEN) next = 0;
    entries[next].code = code;
    entries[next].unix_s = static_cast<uint32_t>(time(nullptr));
    entries[next].uptime_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000);
    next = static_cast<uint8_t>((next + 1) % LOG_LEN);
    nvs_set_blob(h, "log", entries, sizeof(entries));
    nvs_set_u8(h, "next", next);
    nvs_commit(h);
    nvs_close(h);
}

void errors_raise(uint8_t code, const char* detail)
{
    const ErrInfo* info = errors_info(code);
    if (!info || code >= 64) return;
    const uint64_t bit = 1ULL << code;
    if (ignored_codes.load() & bit)
    {
        /* Module switched off in the Console: say so once a minute at most. */
        const uint32_t t = static_cast<uint32_t>(esp_timer_get_time() / 1000000);
        bool say = false;
        taskENTER_CRITICAL(&log_mux);
        if (last_logged_s[code] == 0 || t - last_logged_s[code] >= 60) { last_logged_s[code] = t ? t : 1; say = true; }
        taskEXIT_CRITICAL(&log_mux);
        if (say) ESP_LOGI(TAG, "IGNORED E%02u %s (module off)%s%s", code, info->title, detail ? " | " : "", detail ? detail : "");
        return;
    }
    const uint64_t before = active_bits.fetch_or(bit);
    const bool fresh = !(before & bit);
    const uint32_t now_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000);

    /* Toast/App codes are events: each raise counts, but log one per minute at most. */
    bool log_it = fresh;
    if (info->cls == ErrClass::TOAST || info->cls == ErrClass::APP)
    {
        taskENTER_CRITICAL(&log_mux);
        log_it = last_logged_s[code] == 0 || now_s - last_logged_s[code] >= 60;
        if (log_it) last_logged_s[code] = now_s ? now_s : 1;
        taskEXIT_CRITICAL(&log_mux);
        if (info->cls == ErrClass::TOAST) pending_toast.store(code);
        active_bits.fetch_and(~bit);   /* events do not stay active */
    }
    if (fresh) acked_bits.fetch_and(~bit);
    if (!log_it) return;

    ESP_LOGW(TAG, "RAISE E%02u %s%s%s", code, info->title, detail ? " | " : "", detail ? detail : "");
    log_to_nvs(code);
}

void errors_clear(uint8_t code)
{
    if (code >= 64) return;
    const uint64_t bit = 1ULL << code;
    if (active_bits.fetch_and(~bit) & bit)
    {
        const ErrInfo* info = errors_info(code);
        ESP_LOGI(TAG, "CLEAR E%02u %s", code, info ? info->title : "");
    }
    acked_bits.fetch_and(~bit);
}

void errors_set(uint8_t code, bool cond, const char* detail)
{
    if (cond) errors_raise(code, detail);
    else errors_clear(code);
}

bool errors_is_active(uint8_t code)
{
    return code < 64 && (active_bits.load() & (1ULL << code));
}

uint8_t errors_top_stop()
{
    const uint64_t bits = active_bits.load();
    for (int i = 0; i < N_CODES; ++i)
        if (CATALOGUE[i].cls == ErrClass::STOP && (bits & (1ULL << CATALOGUE[i].code))) return CATALOGUE[i].code;
    return 0;
}

uint8_t errors_top_badge()
{
    const uint64_t bits = active_bits.load() & ~acked_bits.load();
    for (int i = 0; i < N_CODES; ++i)
        if (CATALOGUE[i].cls == ErrClass::BADGE && (bits & (1ULL << CATALOGUE[i].code))) return CATALOGUE[i].code;
    return 0;
}

uint8_t errors_take_toast()
{
    return pending_toast.exchange(0);
}

void errors_ack()
{
    acked_bits.store(active_bits.load());
    pending_toast.store(0);
    ESP_LOGI(TAG, "ACK");
}

void errors_format_active(char* out, std::size_t out_size)
{
    if (!out || out_size == 0) return;
    std::size_t used = static_cast<std::size_t>(std::snprintf(out, out_size, "active="));
    const uint64_t bits = active_bits.load();
    bool first = true;
    for (int i = 0; i < N_CODES && used < out_size; ++i)
    {
        if (!(bits & (1ULL << CATALOGUE[i].code))) continue;
        used += static_cast<std::size_t>(std::snprintf(out + used, out_size - used, "%s%02u", first ? "" : ",", CATALOGUE[i].code));
        first = false;
    }
}

static void format_log(char* out, std::size_t out_size)
{
    std::size_t used = static_cast<std::size_t>(std::snprintf(out, out_size, "log="));
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    LogEntry entries[LOG_LEN] = {};
    size_t len = sizeof(entries);
    uint8_t next = 0;
    const bool ok = nvs_get_blob(h, "log", entries, &len) == ESP_OK;
    nvs_get_u8(h, "next", &next);
    nvs_close(h);
    if (!ok) return;
    bool first = true;
    for (int k = 0; k < LOG_LEN && used < out_size; ++k)   /* newest first */
    {
        const LogEntry& e = entries[(next + LOG_LEN - 1 - k) % LOG_LEN];
        if (e.code == 0) continue;
        char item[24];
        const int n = std::snprintf(item, sizeof(item), "%s%02u@%lu", first ? "" : ",", e.code,
                                    static_cast<unsigned long>(e.unix_s > 1600000000 ? e.unix_s : e.uptime_s));
        if (n <= 0 || used + static_cast<std::size_t>(n) >= out_size) break;   /* whole entries only */
        std::memcpy(out + used, item, static_cast<std::size_t>(n) + 1);
        used += static_cast<std::size_t>(n);
        first = false;
    }
}

static void clear_log()
{
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_key(h, "log");
    nvs_erase_key(h, "next");
    nvs_commit(h);
    nvs_close(h);
}

bool errors_handle_ble(const char* cmd, char* reply, std::size_t reply_size)
{
    if (std::strcmp(cmd, "ERRORS:GET") == 0)
    {
        /* Newest log entries first, as many whole entries as fit in reply (BLE status is 128 bytes). */
        char act[160] = "";
        errors_format_active(act, sizeof(act));
        const int head = std::snprintf(reply, reply_size, "OK:ERRORS:%s;", act);
        if (head > 0 && static_cast<std::size_t>(head) < reply_size)
            format_log(reply + head, reply_size - static_cast<std::size_t>(head));
        return true;
    }
    if (std::strncmp(cmd, "MODULES:", 8) == 0)
    {
        const char* a = cmd + 8;
        if (std::strcmp(a, "GET") != 0)
        {
            const bool on = std::strncmp(a, "ON:", 3) == 0;
            const bool off = std::strncmp(a, "OFF:", 4) == 0;
            const int i = on ? module_index(a + 3) : off ? module_index(a + 4) : -1;
            if (i < 0)
            {
                std::snprintf(reply, reply_size, "ERROR:MODULES_UNKNOWN");
                return true;
            }
            set_module(i, on);
        }
        char m[200] = "";
        errors_format_modules(m, sizeof(m));
        std::snprintf(reply, reply_size, "OK:%s", m);
        return true;
    }
    if (std::strcmp(cmd, "ERRORS:ACK") == 0)
    {
        errors_ack();
        std::snprintf(reply, reply_size, "OK:ERRORS_ACK");
        return true;
    }
    if (std::strcmp(cmd, "ERRORS:CLEAR_LOG") == 0)
    {
        clear_log();
        std::snprintf(reply, reply_size, "OK:ERRORS_LOG_CLEARED");
        return true;
    }
    return false;
}

static bool handle_mod_line(const char* line)
{
    static const char PREFIX[] = "FROST MOD";
    if (std::strncmp(line, PREFIX, sizeof(PREFIX) - 1) != 0) return false;
    const char* arg = line + sizeof(PREFIX) - 1;
    while (*arg == ' ') ++arg;
    char out[240] = "";
    if (std::strcmp(arg, "ALL ON") == 0)
    {
        modules_off.store(0);
        rebuild_ignored();
        save_modules();
    }
    else if (std::strncmp(arg, "OFF ", 4) == 0 || std::strncmp(arg, "ON ", 3) == 0)
    {
        const bool on = arg[1] == 'N';
        const int i = module_index(arg + (on ? 3 : 4));
        if (i < 0)
        {
            ESP_LOGW(TAG, "MODULES ERR unknown module '%s'", arg + (on ? 3 : 4));
            return true;
        }
        set_module(i, on);
    }
    else if (std::strcmp(arg, "LIST") != 0 && *arg)
    {
        ESP_LOGW(TAG, "MODULES ERR usage: FROST MOD LIST | OFF <module> | ON <module> | ALL ON");
        return true;
    }
    errors_format_modules(out, sizeof(out));
    ESP_LOGI(TAG, "%s", out);
    return true;
}

bool errors_handle_line(const char* line)
{
    if (handle_mod_line(line)) return true;
    static const char PREFIX[] = "FROST ERR";
    if (std::strncmp(line, PREFIX, sizeof(PREFIX) - 1) != 0) return false;
    const char* arg = line + sizeof(PREFIX) - 1;
    while (*arg == ' ') ++arg;
    char reply[600] = "";
    if (std::strcmp(arg, "LIST") == 0) errors_handle_ble("ERRORS:GET", reply, sizeof(reply));
    else if (std::strcmp(arg, "ACK") == 0) errors_handle_ble("ERRORS:ACK", reply, sizeof(reply));
    else if (std::strcmp(arg, "CLEARLOG") == 0) errors_handle_ble("ERRORS:CLEAR_LOG", reply, sizeof(reply));
    else if (std::strncmp(arg, "RAISE ", 6) == 0 || std::strncmp(arg, "CLEAR ", 6) == 0)
    {
        const int n = std::atoi(arg + 6);
        if (!errors_info(static_cast<uint8_t>(n))) std::snprintf(reply, sizeof(reply), "ERR unknown code %d", n);
        else
        {
            if (arg[0] == 'R') errors_raise(static_cast<uint8_t>(n), "bench test");
            else errors_clear(static_cast<uint8_t>(n));
            std::snprintf(reply, sizeof(reply), "OK %s E%02d", arg[0] == 'R' ? "RAISED" : "CLEARED", n);
        }
    }
    else std::snprintf(reply, sizeof(reply), "ERR usage: FROST ERR LIST|ACK|CLEARLOG|RAISE n|CLEAR n");
    ESP_LOGI(TAG, "%s", reply);
    return true;
}

void errors_from_ble_status(const char* status)
{
    if (!status || std::strncmp(status, "ERROR:", 6) != 0) return;
    const char* s = status + 6;
    auto is = [s](const char* p) { return std::strncmp(s, p, std::strlen(p)) == 0; };
    if (is("JSON_") || is("EMPTY_JSON") || is("NULL_JSON") || is("NO_JSON")) errors_raise(err::SYNC_FAILED, s);
    else if (is("WIFI")) errors_raise(err::WIFI_JOIN, s);
    else if (is("UNKNOWN_COMMAND") || is("COMMAND_TOO_LONG") || is("TIME_RESPONSE")) errors_raise(err::PROTOCOL_MISMATCH, s);
    else if (is("DEV_")) errors_raise(err::DEV_REFUSED, s);
    else if (is("STATS_NOT_READY") || is("HISTORY_NOT_READY")) errors_raise(err::STATS_NOT_READY, s);
    else if (is("TIME_SET_FAILED") || is("RTC_READ_FAILED")) errors_raise(err::TIME_SYNC, s);
}

/* After 10 min of running, the unit counts as stable again: crash / brown-out counters reset. */
static void stable_cb(void*)
{
    errors_clear(err::CRASH_LOOP);   /* ran 10 min without a crash */
    noinit_crashes = 0;
    noinit_brownouts = 0;
}

void errors_init()
{
    {
        nvs_handle_t h = 0;
        uint32_t off = 0;
        if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK)
        {
            nvs_get_u32(h, "mod_off", &off);
            nvs_close(h);
        }
        modules_off.store(off & ((1U << N_MODULES) - 1));
        rebuild_ignored();
        if (off)
        {
            char m[200] = "";
            errors_format_modules(m, sizeof(m));
            ESP_LOGW(TAG, "Bench setting: %s (errors from these are ignored)", m);
        }
    }

    if (noinit_magic != NOINIT_MAGIC)
    {
        noinit_magic = NOINIT_MAGIC;
        noinit_crashes = 0;
        noinit_brownouts = 0;
    }
    const esp_reset_reason_t why = esp_reset_reason();
    switch (why)
    {
        case ESP_RST_PANIC:
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:
            ++noinit_crashes;
            if (noinit_crashes >= 3) errors_raise(err::CRASH_LOOP, "3 crashes within 10 min");
            else errors_raise(err::CRASH_RECOVERED, why == ESP_RST_PANIC ? "panic" : "watchdog");
            break;
        case ESP_RST_BROWNOUT:
            ++noinit_brownouts;
            if (noinit_brownouts >= 2) errors_raise(err::BROWNOUT, "2 brown-outs within 10 min");
            break;
        default:
            break;
    }

    /* A firmware update that did not confirm itself was rolled back by the bootloader. */
    const esp_partition_t* bad = esp_ota_get_last_invalid_partition();
    if (bad)
    {
        nvs_handle_t h = 0;
        if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK)
        {
            uint32_t seen = 0;
            nvs_get_u32(h, "rb_seen", &seen);
            const uint32_t mark = bad->address;
            if (seen != mark)
            {
                errors_raise(err::OTA_ROLLED_BACK, bad->label);
                nvs_set_u32(h, "rb_seen", mark);
                nvs_commit(h);
            }
            nvs_close(h);
        }
    }

    const esp_timer_create_args_t args = {.callback = stable_cb, .arg = nullptr, .dispatch_method = ESP_TIMER_TASK,
                                          .name = "err_stable", .skip_unhandled_events = true};
    if (esp_timer_create(&args, &stable_timer) == ESP_OK)
        esp_timer_start_once(stable_timer, 10ULL * 60 * 1000 * 1000);
}
