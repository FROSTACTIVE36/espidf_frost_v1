#include "frost_tune.hpp"

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

#include "esp_log.h"
#include "nvs.h"

static const char* TAG = "FROST_TUNE";

struct TuneDef
{
    TuneId id;
    const char* key;   /* also the NVS key: at most 15 characters */
    const char* mod;   /* RTC, SCALE, AUDIO, DISPLAY, IR */
    float def, min, max;
    const char* unit;
    const char* desc;
};

/* Defaults are the values the firmware used as constants before 2026-12-08. */
static constexpr TuneDef DEFS[] = {
    {TuneId::RTC_I2C_TIMEOUT_MS, "rtc.i2c_ms", "RTC", 1000, 50, 5000, "ms", "I2C wait for each DS3231 read or write"},
    {TuneId::RTC_FAIL_LIMIT, "rtc.fail_n", "RTC", 3, 1, 20, "checks", "Failed health checks in a row before E02"},
    {TuneId::HEALTH_CHECK_MS, "sys.check_ms", "RTC", 5000, 1000, 60000, "ms", "Health check period for RTC, scale and audio (E01-E03)"},

    {TuneId::SCALE_SAMPLE_MS, "scl.sample_ms", "SCALE", 80, 20, 500, "ms", "Time between HX711 samples while measuring"},
    {TuneId::SCALE_STABLE_MS, "scl.stable_ms", "SCALE", 1400, 200, 10000, "ms", "Weight must stay steady this long to count"},
    {TuneId::SCALE_RANGE_G, "scl.range_g", "SCALE", 8.0f, 0.5f, 50, "g", "Max spread of the sample window (trimmed 10 %) to call it steady"},
    {TuneId::SCALE_DRIFT_G, "scl.drift_g", "SCALE", 2.5f, 0.2f, 20, "g", "Max change of the window mean over 1 s to call it steady"},
    {TuneId::SCALE_SETTLE_MS, "scl.settle_ms", "SCALE", 5000, 0, 30000, "ms", "Wait after the bottle is docked before measuring"},
    {TuneId::SCALE_MEASURE_TIMEOUT_MS, "scl.meas_ms", "SCALE", 15000, 2000, 60000, "ms", "Give up a drink measurement after this long"},
    {TuneId::SCALE_MIN_DRINK_ML, "scl.drink_ml", "SCALE", 10, 1, 200, "ml", "Smallest drop in weight counted as a drink"},
    {TuneId::SCALE_REFILL_ML, "scl.refill_ml", "SCALE", 20, 5, 500, "ml", "Rise in weight treated as a refill"},
    {TuneId::SCALE_ALMOST_EMPTY_PCT, "scl.empty_pct", "SCALE", 20, 0, 90, "%", "Bottle counts as almost empty below this share of capacity"},
    {TuneId::SCALE_CAL_STEP_TIMEOUT_MS, "cal.step_ms", "SCALE", 30000, 5000, 180000, "ms", "Bottle setup: a step fails after this long (E32)"},
    {TuneId::SCALE_CAL_MIN_EMPTY_G, "cal.empty_g", "SCALE", 5, 1, 500, "g", "Bottle setup: lightest accepted empty bottle (E33)"},
    {TuneId::SCALE_CAL_MIN_CAPACITY_G, "cal.cap_g", "SCALE", 50, 10, 3000, "g", "Bottle setup: smallest accepted full minus empty (E33)"},
    {TuneId::SCALE_FAIL_LIMIT, "scl.fail_n", "SCALE", 3, 1, 20, "checks", "Failed health checks in a row before E01"},
    {TuneId::SCALE_WINDOW_MS, "scl.window_ms", "SCALE", 1000, 300, 5000, "ms", "Length of the steady-weight sample window"},
    {TuneId::SCALE_NOISE_ML, "scl.noise_ml", "SCALE", 3, 0, 20, "ml", "Changes smaller than this re-zero the bottle level; larger sips add up"},
    {TuneId::SCALE_AZ_WAIT_MS, "scl.az_wait_ms", "SCALE", 10000, 2000, 120000, "ms", "Empty dock this long before the zero point is checked (0 drift)"},
    {TuneId::SCALE_AZ_MAX_G, "scl.az_max_g", "SCALE", 5, 0.5f, 50, "g", "Zero point may follow drift up to this much, beyond it E35"},
    {TuneId::SCALE_CAL_WAIT_TIMEOUT_MS, "cal.wait_ms", "SCALE", 180000, 30000, 900000, "ms", "Bottle setup: cancel when the user does not act this long"},
    {TuneId::SCALE_EOL_NOISE_G, "scl.eol_noise_g", "SCALE", 5, 0.5f, 50, "g", "EOL: max spread of 16 samples for SCALE CAL and CHECK"},

    {TuneId::AUDIO_REPLY_MS, "aud.reply_ms", "AUDIO", 350, 50, 2000, "ms", "Wait for the DFPlayer status reply (health check, E03)"},
    {TuneId::AUDIO_PROMPT_MAX_MS, "aud.prompt_ms", "AUDIO", 20000, 2000, 120000, "ms", "Longest a voice prompt may hold the player"},
    {TuneId::AUDIO_FAIL_LIMIT, "aud.fail_n", "AUDIO", 3, 1, 20, "checks", "Failed health checks in a row before E03"},

    {TuneId::DISPLAY_FADE_STEPS, "dsp.fade_n", "DISPLAY", 8, 1, 32, "steps", "Cross-fade steps between screens"},
    {TuneId::DISPLAY_FADE_STEP_MS, "dsp.fade_ms", "DISPLAY", 12, 0, 100, "ms", "Delay between cross-fade steps"},
    {TuneId::DISPLAY_IDLE_REFRESH_MS, "dsp.idle_ms", "DISPLAY", 250, 50, 2000, "ms", "Home screen redraw period"},
    {TuneId::DISPLAY_DRINK_SCREEN_MS, "dsp.drink_ms", "DISPLAY", 5000, 1000, 30000, "ms", "How long the drink result screen stays"},
    {TuneId::DISPLAY_CAL_DONE_MS, "dsp.caldone_ms", "DISPLAY", 10000, 1000, 60000, "ms", "How long the bottle setup done screen stays"},
    {TuneId::DISPLAY_CAL_RESULT_MS, "dsp.calres_ms", "DISPLAY", 3000, 500, 30000, "ms", "How long other bottle setup results stay"},
    {TuneId::DISPLAY_TOAST_MS, "dsp.toast_ms", "DISPLAY", 5000, 1000, 30000, "ms", "How long an error toast stays over the reminder pill"},
    {TuneId::DISPLAY_RING_WARN_H, "dsp.ring_warn_h", "DISPLAY", 2, 1, 12, "h", "Home ring turns orange this long after the last drink"},
    {TuneId::DISPLAY_RING_BAD_H, "dsp.ring_bad_h", "DISPLAY", 5, 1, 24, "h", "Home ring turns red this long after the last drink"},
    {TuneId::DISPLAY_RING_WARN_MISSED, "dsp.ring_warn_n", "DISPLAY", 1, 1, 9, "", "Missed water reminders that turn the ring orange"},
    {TuneId::DISPLAY_RING_BAD_MISSED, "dsp.ring_bad_n", "DISPLAY", 2, 1, 9, "", "Missed water reminders that turn the ring red"},

    {TuneId::IR_POLL_MS, "ir.poll_ms", "IR", 20, 5, 200, "ms", "IR sensor read period"},
    {TuneId::IR_DEBOUNCE_MS, "ir.debounce_ms", "IR", 50, 0, 500, "ms", "Reminder acknowledge debounce"},
    {TuneId::IR_DOCK_STABLE_MS, "ir.dock_ms", "IR", 1200, 100, 10000, "ms", "Dock state must hold this long to change"},
    {TuneId::IR_TAP_MIN_MS, "ir.tap_min_ms", "IR", 120, 20, 1000, "ms", "Shortest gap between taps (shorter is bounce)"},
    {TuneId::IR_TAP_GAP_MS, "ir.tap_gap_ms", "IR", 800, 200, 3000, "ms", "Longest gap between taps of one gesture"},
    {TuneId::IR_TAP_WINDOW_MS, "ir.tap_win_ms", "IR", 1800, 400, 6000, "ms", "Whole double or triple tap must fit in this window"},
};
static constexpr int N = sizeof(DEFS) / sizeof(DEFS[0]);
static_assert(N == static_cast<int>(TuneId::COUNT), "DEFS must list every TuneId in order");

static constexpr bool defs_in_id_order()
{
    for (int i = 0; i < N; ++i)
    {
        if (static_cast<int>(DEFS[i].id) != i) return false;
    }
    return true;
}
static_assert(defs_in_id_order(), "DEFS rows must be in TuneId order: values[] is indexed by TuneId");

static constexpr char NVS_NS[] = "frost_tune";
static float values[N];
static bool saved_flag[N];
static bool loaded = false;

static void ensure_defaults()
{
    if (loaded) return;
    for (int i = 0; i < N; ++i) values[i] = DEFS[i].def;
    loaded = true;
}

float tune_f(TuneId id)
{
    const int i = static_cast<int>(id);
    if (i < 0 || i >= N) return 0.0f;
    if (!loaded) return DEFS[i].def;   /* before tune_init(): defaults */
    return values[i];
}

uint32_t tune_u(TuneId id)
{
    const float v = tune_f(id);
    return v <= 0.0f ? 0u : static_cast<uint32_t>(std::lround(v));
}

static int find_key(const char* key)
{
    for (int i = 0; i < N; ++i)
        if (std::strcmp(DEFS[i].key, key) == 0) return i;
    return -1;
}

static float clampv(int i, float v)
{
    if (v < DEFS[i].min) return DEFS[i].min;
    if (v > DEFS[i].max) return DEFS[i].max;
    return v;
}

void tune_init()
{
    ensure_defaults();
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    int changed = 0;
    for (int i = 0; i < N; ++i)
    {
        uint32_t bits = 0;
        if (nvs_get_u32(h, DEFS[i].key, &bits) != ESP_OK) continue;
        float v = 0.0f;
        std::memcpy(&v, &bits, sizeof(v));
        if (!std::isfinite(v)) continue;
        values[i] = clampv(i, v);
        saved_flag[i] = true;
        ++changed;
    }
    nvs_close(h);
    if (changed) ESP_LOGW(TAG, "LOADED %d saved macro value(s) from NVS (FROST TUNE LIST to see them)", changed);
}

static void print_item(int i)
{
    const TuneDef& d = DEFS[i];
    ESP_LOGI(TAG, "ITEM key=%s val=%g def=%g min=%g max=%g unit=%s mod=%s saved=%d | %s", d.key, values[i], d.def, d.min,
             d.max, d.unit, d.mod, saved_flag[i] ? 1 : 0, d.desc);
}

static void save_all()
{
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK)
    {
        ESP_LOGE(TAG, "ERR SAVE could not open NVS");
        return;
    }
    int kept = 0;
    for (int i = 0; i < N; ++i)
    {
        if (values[i] == DEFS[i].def)
        {
            nvs_erase_key(h, DEFS[i].key);
            saved_flag[i] = false;
            continue;
        }
        uint32_t bits = 0;
        std::memcpy(&bits, &values[i], sizeof(bits));
        if (nvs_set_u32(h, DEFS[i].key, bits) == ESP_OK)
        {
            saved_flag[i] = true;
            ++kept;
        }
    }
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "SAVED n=%d (values different from default)", kept);
}

static void reset_where(const char* which)
{
    nvs_handle_t h = 0;
    const bool nvs_ok = nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK;
    int n = 0;
    for (int i = 0; i < N; ++i)
    {
        if (which[0] && std::strcmp(which, DEFS[i].key) != 0 && strcasecmp(which, DEFS[i].mod) != 0) continue;
        values[i] = DEFS[i].def;
        saved_flag[i] = false;
        if (nvs_ok) nvs_erase_key(h, DEFS[i].key);
        ++n;
    }
    if (nvs_ok)
    {
        nvs_commit(h);
        nvs_close(h);
    }
    if (n == 0) ESP_LOGW(TAG, "ERR RESET unknown key or module '%s'", which);
    else ESP_LOGI(TAG, "RESET n=%d %s", n, which[0] ? which : "all");
}

bool tune_handle_line(const char* line)
{
    static const char PREFIX[] = "FROST TUNE";
    if (std::strncmp(line, PREFIX, sizeof(PREFIX) - 1) != 0) return false;
    ensure_defaults();
    const char* arg = line + sizeof(PREFIX) - 1;
    while (*arg == ' ') ++arg;

    if (std::strcmp(arg, "LIST") == 0 || arg[0] == '\0')
    {
        for (int i = 0; i < N; ++i) print_item(i);
        ESP_LOGI(TAG, "END n=%d", N);
        return true;
    }
    if (std::strncmp(arg, "GET ", 4) == 0)
    {
        const int i = find_key(arg + 4);
        if (i < 0) ESP_LOGW(TAG, "ERR unknown key '%s'", arg + 4);
        else print_item(i);
        return true;
    }
    if (std::strncmp(arg, "SET ", 4) == 0)
    {
        char key[24] = {};
        const char* p = arg + 4;
        std::size_t k = 0;
        while (*p && *p != ' ' && k < sizeof(key) - 1) key[k++] = *p++;
        while (*p == ' ') ++p;
        const int i = find_key(key);
        char* end = nullptr;
        const float v = std::strtof(p, &end);
        if (i < 0) ESP_LOGW(TAG, "ERR unknown key '%s'", key);
        else if (end == p || !std::isfinite(v)) ESP_LOGW(TAG, "ERR SET %s needs a number", key);
        else
        {
            const float c = clampv(i, v);
            values[i] = c;
            if (c != v) ESP_LOGW(TAG, "SET key=%s val=%g (clamped to %g..%g)", key, c, DEFS[i].min, DEFS[i].max);
            else ESP_LOGI(TAG, "SET key=%s val=%g (live, FROST TUNE SAVE to keep)", key, c);
        }
        return true;
    }
    if (std::strcmp(arg, "SAVE") == 0)
    {
        save_all();
        return true;
    }
    if (std::strncmp(arg, "RESET", 5) == 0)
    {
        const char* w = arg + 5;
        while (*w == ' ') ++w;
        reset_where(w);
        return true;
    }
    ESP_LOGW(TAG, "ERR usage: FROST TUNE LIST | GET k | SET k v | SAVE | RESET [k|module]");
    return true;
}
