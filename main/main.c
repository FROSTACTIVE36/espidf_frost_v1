// FROST Aqua - minimal reminder firmware for ESP32-C3 (ESP-IDF v5.x)
//
// - 3 reminders: drink water (drop LED), clean bottle (bottle LED), bell (any custom reminder).
// - The app configures them over BLE with a JSON document (schema "frost-aqua-reminders/1").
// - A due reminder lights its LED green. If it is not acknowledged it turns yellow, then red.
// - An edge on the IR proximity sensor (bottle lifted / placed) acknowledges it: the LED turns
//   off and the reminder is scheduled again.
// - The same JSON lines can be typed on the serial console (idf.py monitor) for bench testing.
//
// BLE framing: newline-terminated UTF-8 JSON, split across as many writes/notifications as needed.

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <sys/time.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "driver/gpio.h"
#include "cJSON.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#else
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#endif

#include "ws2812.h"
#include "sound.h"

#define LED_GPIO   CONFIG_AQUA_LED_GPIO
#define IR_GPIO    CONFIG_AQUA_IR_GPIO
#define LED_COUNT  CONFIG_AQUA_LED_COUNT
#define SPK_GPIO   CONFIG_AQUA_SPK_GPIO

static const char *TAG = "aqua";
static const char *FW_VERSION = "0.3.1-idf";
static const char *CFG_SCHEMA = "frost-aqua-reminders/1";
static const char *STATUS_SCHEMA = "frost-aqua-status/1";

static inline uint32_t millis(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

// ---------------------------------------------------------------- config model
typedef enum { MODE_INTERVAL, MODE_DAILY } mode_t_;
typedef enum { ST_IDLE, ST_GREEN, ST_YELLOW, ST_RED } stage_t;
typedef enum { EDGE_LIFT, EDGE_PLACE, EDGE_ANY } edge_t;

#define MAX_TIMES 8
#define N_REM 3

typedef struct {
    const char *id;
    char label[24];
    bool enabled;
    uint8_t led;
    mode_t_ mode;
    uint32_t interval_min;
    int16_t win_start, win_end;      // minutes of day, -1 = none
    int16_t times[MAX_TIMES];
    uint8_t n_times;
    uint32_t yellow_after_min, red_after_min;
    sound_t snd;
    // runtime
    stage_t stage;
    uint32_t fired_ms, next_due_ms;
    int32_t last_daily_slot;
    uint32_t ack_count, reached_red, last_ack_s;
    uint32_t last_nag_ms;
} reminder_t;

static reminder_t rem[N_REM] = {
    {.id = "drink", .label = "Drink water", .enabled = true, .led = 0, .mode = MODE_INTERVAL, .interval_min = 45,
     .win_start = 8 * 60, .win_end = 20 * 60, .n_times = 0, .yellow_after_min = 10, .red_after_min = 20, .snd = SND_BUBBLE},
    {.id = "clean", .label = "Clean bottle", .enabled = true, .led = 2, .mode = MODE_DAILY,
     .win_start = -1, .win_end = -1, .times = {9 * 60}, .n_times = 1, .yellow_after_min = 60, .red_after_min = 180, .snd = SND_CHIME},
    {.id = "bell", .label = "Reminder", .enabled = false, .led = 1, .mode = MODE_DAILY,
     .win_start = -1, .win_end = -1, .times = {13 * 60}, .n_times = 1, .yellow_after_min = 5, .red_after_min = 15, .snd = SND_ROBOT},
};

static struct {
    uint8_t brightness;
    uint32_t green, yellow, red;
    edge_t ack_edge;
    bool ir_active_low;
    uint16_t debounce_ms;
    bool ack_all;
    int16_t tz_offset_min;
    // sound
    bool snd_on;
    uint8_t volume;
    int16_t quiet_start, quiet_end;   // minutes of day, -1 = no quiet hours
    uint16_t red_repeat_min;          // 0 = play once when it turns red
    bool ack_sound;
    // daily drink goal -> trophy LED
    bool goal_on;
    uint16_t goal_count;          // drink acknowledgements per day
    uint16_t celebrate_s;         // fast rainbow time when the goal is reached
    uint8_t goal_led;
    // bottle LED shows the dock
    bool dock_on;
    uint32_t dock_present, dock_lifted;
    uint8_t dock_level;           // % of brightness, so the steady dock light is softer
    // clean-bottle reminder
    uint32_t clean_color;
    uint16_t clean_off_s;         // bottle must be off the dock this long to count as cleaned (0 = any lift)
} g = {120, 0x00FF40, 0xFFB000, 0xFF1000, EDGE_LIFT, true, 80, true, 330,
       true, 70, 22 * 60, 7 * 60, 10, true,
       true, 8, 30, 3,
       true, 0x00FF40, 0xFF1000, 40,
       0xA000FF, 60};

static int ir_stable = -1, ir_last_raw = -1;
static uint32_t ir_changed_ms = 0;
// LED order: symbol index (0 drop, 1 bell, 2 bottle, 3 trophy) -> position in the WS2812 chain.
// Default matches the Aqua board as tested by Raj on 2026-12-10. Changeable with "led_map" in the config.
static uint8_t led_map[4] = {3, 2, 0, 1};
static int identify_led = -1;
static uint32_t identify_until = 0;
// goal runtime
static uint16_t goal_today = 0;
static int32_t goal_day = INT32_MIN;
static bool goal_reached = false;
static uint32_t celebrate_until = 0;
static uint32_t lifted_since = 0;   // millis when the bottle left the dock, 0 = on the dock

static bool clock_valid = false;

// ---------------------------------------------------------------- line input (BLE + console)
#define RX_MAX 4096
static char ble_rx[RX_MAX];
static size_t ble_rx_len = 0;
static SemaphoreHandle_t rx_lock;
static QueueHandle_t line_q;            // char* lines from console + BLE, freed by consumer

// ---------------------------------------------------------------- BLE state
static uint16_t conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t tx_val_handle;
static char ble_name[24];
static char last_status[512];
static uint8_t own_addr_type;

// ---------------------------------------------------------------- helpers
static int16_t parse_hhmm(const char *s)
{
    int h, m;
    if (!s || sscanf(s, "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) return -1;
    return h * 60 + m;
}
static void fmt_hhmm(int16_t v, char *out) { if (v < 0) out[0] = 0; else sprintf(out, "%02d:%02d", v / 60, v % 60); }
static uint32_t parse_color(const char *s, uint32_t def)
{
    if (!s || s[0] != '#' || strlen(s) != 7) return def;
    return strtoul(s + 1, NULL, 16);
}
static bool local_now(int *minute, int32_t *day)
{
    if (!clock_valid) return false;
    time_t t = time(NULL) + (time_t)g.tz_offset_min * 60;
    *day = (int32_t)(t / 86400);
    *minute = (int)((t % 86400) / 60);
    return true;
}
static bool in_window(const reminder_t *r)
{
    if (r->win_start < 0 || r->win_end < 0) return true;
    int m; int32_t d;
    if (!local_now(&m, &d)) return true;
    if (r->win_start <= r->win_end) return m >= r->win_start && m < r->win_end;
    return m >= r->win_start || m < r->win_end;
}
static bool quiet_now(void)
{
    if (g.quiet_start < 0 || g.quiet_end < 0) return false;
    int m; int32_t d;
    if (!local_now(&m, &d)) return false;
    if (g.quiet_start <= g.quiet_end) return m >= g.quiet_start && m < g.quiet_end;
    return m >= g.quiet_start || m < g.quiet_end;
}
static bool sound_allowed(void)
{
    if (!g.snd_on || !g.volume || quiet_now()) return false;
    sound_set_volume(g.volume);   // undo any test volume
    return true;
}
static const char *stage_name(stage_t s)
{
    switch (s) { case ST_GREEN: return "green"; case ST_YELLOW: return "yellow"; case ST_RED: return "red"; default: return "off"; }
}
static bool is_clean(const reminder_t *r) { return !strcmp(r->id, "clean"); }
static bool is_drink(const reminder_t *r) { return !strcmp(r->id, "drink"); }
static reminder_t *find_rem(const char *id)
{
    if (!id) return NULL;
    for (int i = 0; i < N_REM; i++) if (!strcmp(rem[i].id, id)) return &rem[i];
    return NULL;
}
static cJSON *jget(const cJSON *o, const char *k) { return o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL; }
static const char *jstr(const cJSON *o, const char *k) { cJSON *v = jget(o, k); return cJSON_IsString(v) ? v->valuestring : NULL; }
static bool jnum(const cJSON *o, const char *k, double *out) { cJSON *v = jget(o, k); if (!cJSON_IsNumber(v)) return false; *out = v->valuedouble; return true; }
static bool jbool(const cJSON *o, const char *k, bool *out) { cJSON *v = jget(o, k); if (!cJSON_IsBool(v)) return false; *out = cJSON_IsTrue(v); return true; }
static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// ---------------------------------------------------------------- output (BLE notify + console)
static void send_line(const char *json)
{
    printf("%s\n", json);
    if (conn_handle == BLE_HS_CONN_HANDLE_NONE) return;
    uint16_t mtu = ble_att_mtu(conn_handle);
    size_t chunk = mtu > 3 ? mtu - 3 : 20;
    size_t n = strlen(json);
    char *s = malloc(n + 2);
    if (!s) return;
    memcpy(s, json, n); s[n] = '\n'; s[n + 1] = 0;
    for (size_t i = 0; i < n + 1; i += chunk) {
        size_t len = (n + 1 - i) < chunk ? (n + 1 - i) : chunk;
        struct os_mbuf *om = ble_hs_mbuf_from_flat(s + i, len);
        if (!om || ble_gatts_notify_custom(conn_handle, tx_val_handle, om) != 0) break;
        vTaskDelay(pdMS_TO_TICKS(8));
    }
    free(s);
}
static void send_json(cJSON *d)
{
    char *s = cJSON_PrintUnformatted(d);
    if (s) { send_line(s); cJSON_free(s); }
    cJSON_Delete(d);
}
static void reply(bool ok, const char *msg)
{
    cJSON *d = cJSON_CreateObject();
    cJSON_AddBoolToObject(d, "ok", ok);
    if (msg) cJSON_AddStringToObject(d, ok ? "info" : "error", msg);
    send_json(d);
}

static cJSON *config_json(void)
{
    char buf[12];
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "schema", CFG_SCHEMA);
    cJSON_AddNumberToObject(d, "brightness", g.brightness);
    cJSON *col = cJSON_AddObjectToObject(d, "colors");
    sprintf(buf, "#%06lX", (unsigned long)g.green);  cJSON_AddStringToObject(col, "green", buf);
    sprintf(buf, "#%06lX", (unsigned long)g.yellow); cJSON_AddStringToObject(col, "yellow", buf);
    sprintf(buf, "#%06lX", (unsigned long)g.red);    cJSON_AddStringToObject(col, "red", buf);
    cJSON *ack = cJSON_AddObjectToObject(d, "ack");
    cJSON_AddStringToObject(ack, "edge", g.ack_edge == EDGE_LIFT ? "lift" : g.ack_edge == EDGE_PLACE ? "place" : "any");
    cJSON_AddBoolToObject(ack, "ir_active_low", g.ir_active_low);
    cJSON_AddNumberToObject(ack, "debounce_ms", g.debounce_ms);
    cJSON_AddStringToObject(ack, "clears", g.ack_all ? "all" : "oldest");
    cJSON_AddNumberToObject(d, "tz_offset_min", g.tz_offset_min);
    cJSON *snd = cJSON_AddObjectToObject(d, "sound");
    cJSON_AddBoolToObject(snd, "enabled", g.snd_on);
    cJSON_AddNumberToObject(snd, "volume", g.volume);
    if (g.quiet_start >= 0) {
        cJSON *qh = cJSON_AddObjectToObject(snd, "quiet");
        fmt_hhmm(g.quiet_start, buf); cJSON_AddStringToObject(qh, "start", buf);
        fmt_hhmm(g.quiet_end, buf);   cJSON_AddStringToObject(qh, "end", buf);
    } else cJSON_AddFalseToObject(snd, "quiet");
    cJSON_AddNumberToObject(snd, "red_repeat_min", g.red_repeat_min);
    cJSON_AddBoolToObject(snd, "ack_sound", g.ack_sound);
    cJSON *lm = cJSON_AddArrayToObject(d, "led_map");
    for (int i = 0; i < 4; i++) cJSON_AddItemToArray(lm, cJSON_CreateNumber(led_map[i]));
    cJSON *go = cJSON_AddObjectToObject(d, "goal");
    cJSON_AddBoolToObject(go, "enabled", g.goal_on);
    cJSON_AddNumberToObject(go, "count", g.goal_count);
    cJSON_AddNumberToObject(go, "celebrate_s", g.celebrate_s);
    cJSON_AddNumberToObject(go, "led", g.goal_led);
    cJSON *dk = cJSON_AddObjectToObject(d, "dock");
    cJSON_AddBoolToObject(dk, "enabled", g.dock_on);
    sprintf(buf, "#%06lX", (unsigned long)g.dock_present); cJSON_AddStringToObject(dk, "present", buf);
    sprintf(buf, "#%06lX", (unsigned long)g.dock_lifted);  cJSON_AddStringToObject(dk, "lifted", buf);
    cJSON_AddNumberToObject(dk, "level_pct", g.dock_level);
    cJSON *cl = cJSON_AddObjectToObject(d, "clean");
    sprintf(buf, "#%06lX", (unsigned long)g.clean_color); cJSON_AddStringToObject(cl, "color", buf);
    cJSON_AddNumberToObject(cl, "off_dock_s", g.clean_off_s);
    cJSON *arr = cJSON_AddArrayToObject(d, "reminders");
    for (int i = 0; i < N_REM; i++) {
        reminder_t *r = &rem[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", r->id);
        cJSON_AddStringToObject(o, "label", r->label);
        cJSON_AddBoolToObject(o, "enabled", r->enabled);
        cJSON_AddNumberToObject(o, "led", r->led);
        cJSON_AddStringToObject(o, "mode", r->mode == MODE_INTERVAL ? "interval" : "daily");
        if (r->mode == MODE_INTERVAL) cJSON_AddNumberToObject(o, "interval_min", r->interval_min);
        cJSON *tt = cJSON_AddArrayToObject(o, "times");
        for (int k = 0; k < r->n_times; k++) { fmt_hhmm(r->times[k], buf); cJSON_AddItemToArray(tt, cJSON_CreateString(buf)); }
        if (r->win_start >= 0) {
            cJSON *w = cJSON_AddObjectToObject(o, "window");
            fmt_hhmm(r->win_start, buf); cJSON_AddStringToObject(w, "start", buf);
            fmt_hhmm(r->win_end, buf);   cJSON_AddStringToObject(w, "end", buf);
        }
        cJSON_AddNumberToObject(o, "yellow_after_min", r->yellow_after_min);
        cJSON_AddNumberToObject(o, "red_after_min", r->red_after_min);
        cJSON_AddStringToObject(o, "sound", sound_name(r->snd));
        cJSON_AddItemToArray(arr, o);
    }
    return d;
}

static bool bottle_present(void)
{
    int ir = gpio_get_level(IR_GPIO);
    return g.ir_active_low ? (ir == 0) : (ir == 1);
}

static void send_status(void)
{
    uint32_t now = millis();
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "schema", STATUS_SCHEMA);
    cJSON_AddStringToObject(d, "fw", FW_VERSION);
    cJSON_AddNumberToObject(d, "uptime_s", now / 1000);
    cJSON_AddBoolToObject(d, "clock_set", clock_valid);
    if (clock_valid) cJSON_AddNumberToObject(d, "time", (double)time(NULL));
    cJSON_AddBoolToObject(d, "bottle_present", bottle_present());
    cJSON *go = cJSON_AddObjectToObject(d, "goal");
    cJSON_AddNumberToObject(go, "today", goal_today);
    cJSON_AddNumberToObject(go, "target", g.goal_count);
    cJSON_AddBoolToObject(go, "reached", goal_reached);
    cJSON_AddBoolToObject(go, "celebrating", goal_reached && (int32_t)(celebrate_until - now) > 0);
    cJSON *arr = cJSON_AddArrayToObject(d, "reminders");
    for (int i = 0; i < N_REM; i++) {
        reminder_t *r = &rem[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", r->id);
        cJSON_AddStringToObject(o, "state", r->enabled ? stage_name(r->stage) : "disabled");
        if (r->stage != ST_IDLE) cJSON_AddNumberToObject(o, "active_s", (now - r->fired_ms) / 1000);
        else if (r->enabled && r->mode == MODE_INTERVAL) cJSON_AddNumberToObject(o, "next_in_s", (int32_t)(r->next_due_ms - now) / 1000);
        cJSON_AddNumberToObject(o, "acks", r->ack_count);
        cJSON_AddNumberToObject(o, "reached_red", r->reached_red);
        cJSON_AddNumberToObject(o, "last_ack_s", r->last_ack_s);
        cJSON_AddItemToArray(arr, o);
    }
    char *s = cJSON_PrintUnformatted(d);
    if (s) { strlcpy(last_status, s, sizeof(last_status)); send_line(s); cJSON_free(s); }
    cJSON_Delete(d);
}

// ---------------------------------------------------------------- persistence
static void save_config(void)
{
    cJSON *d = config_json();
    char *s = cJSON_PrintUnformatted(d);
    cJSON_Delete(d);
    if (!s) return;
    nvs_handle_t h;
    if (nvs_open("aqua", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "cfg", s);
        nvs_commit(h);
        nvs_close(h);
    }
    cJSON_free(s);
}

// ---------------------------------------------------------------- reminder engine
static void schedule_next(reminder_t *r, uint32_t now)
{
    if (r->mode == MODE_INTERVAL) r->next_due_ms = now + r->interval_min * 60000UL;
}
// green: sound once, yellow: twice, red: alarm + sound (repeated every red_repeat_min)
static void stage_sound(reminder_t *r, stage_t st)
{
    if (!sound_allowed()) return;
    if (st == ST_RED) sound_play(SND_ALARM);
    sound_play(r->snd);
    if (st == ST_YELLOW) sound_play(r->snd);
    r->last_nag_ms = millis();
}
static void fire(reminder_t *r, uint32_t now)
{
    r->stage = ST_GREEN;
    r->fired_ms = now;
    stage_sound(r, ST_GREEN);
    ESP_LOGI(TAG, "%s due", r->id);
    send_status();
}
static int32_t today_index(void)
{
    int m; int32_t day;
    if (local_now(&m, &day)) return day;
    return -1 - (int32_t)(millis() / 86400000UL);     // no clock: count 24 h from boot
}
static void goal_save(void)
{
    nvs_handle_t h;
    if (nvs_open("aqua", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "gday", goal_day); nvs_set_u16(h, "gcnt", goal_today);
        nvs_commit(h); nvs_close(h);
    }
}
static void goal_check_day(void)
{
    int32_t d = today_index();
    if (d == goal_day) return;
    if (goal_day != INT32_MIN && d < 0 && goal_day >= 0) return;   // clock lost after reboot: keep today's count
    goal_day = d; goal_today = 0; goal_reached = false; celebrate_until = 0;
    goal_save();
}
static void goal_count_drink(void)
{
    goal_check_day();
    goal_today++;
    if (g.goal_on && !goal_reached && goal_today >= g.goal_count) {
        goal_reached = true;
        celebrate_until = millis() + g.celebrate_s * 1000UL;
        ESP_LOGI(TAG, "daily goal reached (%u)", goal_today);
        if (sound_allowed()) sound_play(SND_MELODY);
    }
    goal_save();
}
static void acknowledge(reminder_t *r, uint32_t now)
{
    if (r->stage == ST_IDLE) return;
    if (is_drink(r)) goal_count_drink();
    r->last_ack_s = (now - r->fired_ms) / 1000;
    r->ack_count++;
    r->stage = ST_IDLE;
    schedule_next(r, now);
    ESP_LOGI(TAG, "%s acknowledged after %lus", r->id, (unsigned long)r->last_ack_s);
}
static void on_ack_edge(void)
{
    uint32_t now = millis();
    // the clean reminder is not cleared by a quick lift (see clean.off_dock_s), unless off_dock_s is 0
    #define ACKABLE(r) ((r)->stage != ST_IDLE && (!is_clean(r) || g.clean_off_s == 0))
    int active = 0;
    for (int i = 0; i < N_REM; i++) if (ACKABLE(&rem[i])) active++;
    if (active) {
        sound_stop();
        if (g.ack_sound && sound_allowed()) sound_play(SND_HAPPY);
    }
    if (g.ack_all) {
        for (int i = 0; i < N_REM; i++) if (ACKABLE(&rem[i])) acknowledge(&rem[i], now);
    } else {
        reminder_t *oldest = NULL;
        for (int i = 0; i < N_REM; i++)
            if (ACKABLE(&rem[i]) && (!oldest || rem[i].fired_ms < oldest->fired_ms)) oldest = &rem[i];
        if (oldest) acknowledge(oldest, now);
    }
    send_status();
}
static void tick_reminders(void)
{
    uint32_t now = millis();
    int m = 0; int32_t day = 0;
    bool have_clock = local_now(&m, &day);
    goal_check_day();
    reminder_t *cr = find_rem("clean");
    if (cr->stage != ST_IDLE && g.clean_off_s && lifted_since && now - lifted_since >= g.clean_off_s * 1000UL) {
        ESP_LOGI(TAG, "bottle off the dock %us: clean done", g.clean_off_s);
        sound_stop();
        if (g.ack_sound && sound_allowed()) sound_play(SND_HAPPY);
        acknowledge(cr, now);
        send_status();
    }
    for (int i = 0; i < N_REM; i++) {
        reminder_t *r = &rem[i];
        if (!r->enabled) { r->stage = ST_IDLE; continue; }
        if (r->stage == ST_IDLE) {
            if (r->mode == MODE_INTERVAL) {
                if ((int32_t)(now - r->next_due_ms) >= 0) {
                    if (in_window(r)) fire(r, now);
                    else r->next_due_ms = now + 60000UL;   // outside window: look again in a minute
                }
            } else if (have_clock) {
                for (int k = 0; k < r->n_times; k++) {
                    int32_t slot = day * 1440 + r->times[k];
                    if (r->times[k] == m && r->last_daily_slot != slot) { r->last_daily_slot = slot; fire(r, now); break; }
                }
            }
        } else if (!is_clean(r)) {         // clean just blinks purple until done; no yellow/red
            uint32_t mins = (now - r->fired_ms) / 60000UL;
            stage_t want = mins >= r->red_after_min ? ST_RED : mins >= r->yellow_after_min ? ST_YELLOW : ST_GREEN;
            if (want != r->stage) {
                if (want == ST_RED) r->reached_red++;
                r->stage = want;
                ESP_LOGI(TAG, "%s -> %s", r->id, stage_name(want));
                stage_sound(r, want);
                send_status();
            } else if (r->stage == ST_RED && g.red_repeat_min && now - r->last_nag_ms >= g.red_repeat_min * 60000UL) {
                stage_sound(r, ST_RED);
                r->last_nag_ms = now;
            }
        }
    }
}

// ---------------------------------------------------------------- LEDs
static void put_led(int idx, uint32_t c, float k)
{
    float b = k * g.brightness / 255.0f;
    if (idx >= 0 && idx < 4) idx = led_map[idx];
    if (idx >= LED_COUNT) return;
    ws2812_set(idx, ((c >> 16) & 0xFF) * b, ((c >> 8) & 0xFF) * b, (c & 0xFF) * b);
}
static uint32_t hue_rgb(float h)          // h 0..1 -> fully saturated colour
{
    float r = fabsf(h * 6 - 3) - 1, gg = 2 - fabsf(h * 6 - 2), b = 2 - fabsf(h * 6 - 4);
    #define C01(x) ((x) < 0 ? 0 : (x) > 1 ? 1 : (x))
    return ((uint32_t)(C01(r) * 255) << 16) | ((uint32_t)(C01(gg) * 255) << 8) | (uint32_t)(C01(b) * 255);
}
static bool dock_present(void)
{
    if (ir_stable < 0) return bottle_present();
    return g.ir_active_low ? (ir_stable == 0) : (ir_stable == 1);
}
static void render_leds(void)
{
    uint32_t now = millis();
    ws2812_clear();
    reminder_t *cr = find_rem("clean");
    // bottle LED: purple blink for the clean reminder, otherwise the dock state
    if (cr->led < LED_COUNT) {
        if (cr->enabled && cr->stage != ST_IDLE) put_led(cr->led, g.clean_color, (now % 1000) < 500 ? 1.0f : 0.0f);
        else if (g.dock_on) put_led(cr->led, dock_present() ? g.dock_present : g.dock_lifted, g.dock_level / 100.0f);
    }
    // trophy LED: fast rainbow while celebrating, then a slow soft rainbow for the rest of the day
    if (g.goal_on && goal_reached && g.goal_led < LED_COUNT) {
        if ((int32_t)(celebrate_until - now) > 0) {
            float k = 0.6f + 0.4f * ((now % 300) < 150);                 // sparkle
            put_led(g.goal_led, hue_rgb((now % 1200) / 1200.0f), k);
        } else {
            put_led(g.goal_led, hue_rgb((now % 8000) / 8000.0f), 0.35f);
        }
    }
    for (int i = 0; i < N_REM; i++) {
        reminder_t *r = &rem[i];
        if (is_clean(r) || r->stage == ST_IDLE || r->led >= LED_COUNT) continue;
        float k = 1.0f; uint32_t c = g.green;
        if (r->stage == ST_YELLOW) {          // slow pulse, 2 s
            c = g.yellow;
            float p = (now % 2000) / 2000.0f;
            k = 0.15f + 0.85f * (0.5f - 0.5f * cosf(2 * (float)M_PI * p));
        } else if (r->stage == ST_RED) {      // blink, 0.8 s
            c = g.red;
            k = (now % 800) < 400 ? 1.0f : 0.0f;
        }
        put_led(r->led, c, k);
    }
    if (identify_led >= 0) {                       // "flash this LED" from the app
        if ((int32_t)(identify_until - now) > 0) put_led(identify_led, 0xFFFFFF, (now % 400) < 200 ? 1.0f : 0.15f);
        else identify_led = -1;
    }
    ws2812_show();
}
static void boot_chase(void)
{
    const uint8_t order[4] = {0, 1, 3, 2};   // clockwise from top-left
    for (int lap = 0; lap < 2; lap++)
        for (int i = 0; i < 4; i++) {
            ws2812_clear();
            put_led(order[i], 0xFFFFFF, 1.0f);
            ws2812_show();
            vTaskDelay(pdMS_TO_TICKS(150));
        }
    ws2812_clear();
    ws2812_show();
}

// ---------------------------------------------------------------- IR acknowledge (edge detect)
static void poll_ir(void)
{
    int raw = gpio_get_level(IR_GPIO);
    uint32_t now = millis();
    if (raw != ir_last_raw) { ir_last_raw = raw; ir_changed_ms = now; return; }
    if (raw == ir_stable || now - ir_changed_ms < g.debounce_ms) return;
    int prev = ir_stable; ir_stable = raw;
    bool present = g.ir_active_low ? (raw == 0) : (raw == 1);
    lifted_since = present ? 0 : (now ? now : 1);
    if (prev < 0) return;                    // first stable reading after boot
    ESP_LOGI(TAG, "bottle %s", present ? "placed" : "lifted");
    send_status();
    if (g.ack_edge == EDGE_ANY || (g.ack_edge == EDGE_LIFT && !present) || (g.ack_edge == EDGE_PLACE && present)) on_ack_edge();
}

// ---------------------------------------------------------------- config apply
static bool apply_time(const cJSON *d)
{
    double v;
    if (jnum(d, "tz_offset_min", &v)) g.tz_offset_min = clampi((int)v, -720, 840);
    if (jnum(d, "time", &v) && v > 0) {
        struct timeval tv = {.tv_sec = (time_t)v, .tv_usec = 0};
        settimeofday(&tv, NULL);
        clock_valid = true;
        return true;
    }
    return false;
}

static bool apply_config(const cJSON *d, char *err, size_t errlen)
{
    const char *sch = jstr(d, "schema");
    if (sch && strcmp(sch, CFG_SCHEMA)) { snprintf(err, errlen, "unknown schema"); return false; }
    const cJSON *arr = jget(d, "reminders");
    const cJSON *o;
    double v;
    // validate first, so a bad document changes nothing
    cJSON_ArrayForEach(o, arr) {
        reminder_t *r = find_rem(jstr(o, "id"));
        if (!r) { snprintf(err, errlen, "unknown reminder id: %s", jstr(o, "id") ? jstr(o, "id") : "?"); return false; }
        const char *mode = jstr(o, "mode");
        if (mode && strcmp(mode, "interval") && strcmp(mode, "daily")) { snprintf(err, errlen, "%s: mode must be interval or daily", r->id); return false; }
        bool interval = mode ? !strcmp(mode, "interval") : r->mode == MODE_INTERVAL;
        if (interval && jnum(o, "interval_min", &v) && v < 1) { snprintf(err, errlen, "%s: interval_min must be >= 1", r->id); return false; }
        const cJSON *t;
        cJSON_ArrayForEach(t, jget(o, "times"))
            if (!cJSON_IsString(t) || parse_hhmm(t->valuestring) < 0) { snprintf(err, errlen, "%s: times must be HH:MM", r->id); return false; }
        if (jnum(o, "led", &v) && (v < 0 || v >= LED_COUNT)) { snprintf(err, errlen, "%s: led out of range", r->id); return false; }
        if (jget(o, "sound") && sound_from_name(jstr(o, "sound")) == SND_COUNT) { snprintf(err, errlen, "%s: unknown sound", r->id); return false; }
    }
    const cJSON *lmj = jget(d, "led_map");
    uint8_t new_map[4];
    if (lmj) {
        int n = 0, seen = 0;
        const cJSON *e;
        cJSON_ArrayForEach(e, lmj) {
            if (!cJSON_IsNumber(e) || n >= 4 || e->valueint < 0 || e->valueint >= LED_COUNT || (seen & (1 << e->valueint))) {
                snprintf(err, errlen, "led_map must list 4 different LED positions 0-%d", LED_COUNT - 1); return false;
            }
            seen |= 1 << e->valueint; new_map[n++] = (uint8_t)e->valueint;
        }
        if (n != 4) { snprintf(err, errlen, "led_map must have 4 entries (drop, bell, bottle, trophy)"); return false; }
    }
    const cJSON *go = jget(d, "goal"), *dk = jget(d, "dock"), *cl = jget(d, "clean");
    if (go && jnum(go, "count", &v) && (v < 1 || v > 50)) { snprintf(err, errlen, "goal.count must be 1-50"); return false; }
    if (go && jnum(go, "led", &v) && (v < 0 || v >= LED_COUNT)) { snprintf(err, errlen, "goal.led out of range"); return false; }
    const cJSON *snd = jget(d, "sound");
    if (snd) {
        if (!cJSON_IsObject(snd)) { snprintf(err, errlen, "sound must be an object"); return false; }
        if (jnum(snd, "volume", &v) && (v < 0 || v > 100)) { snprintf(err, errlen, "sound.volume must be 0-100"); return false; }
        const cJSON *qh = jget(snd, "quiet");
        if (cJSON_IsObject(qh) && (parse_hhmm(jstr(qh, "start")) < 0 || parse_hhmm(jstr(qh, "end")) < 0)) {
            snprintf(err, errlen, "sound.quiet times must be HH:MM"); return false;
        }
    }

    if (jnum(d, "brightness", &v)) g.brightness = clampi((int)v, 0, 255);
    const cJSON *col = jget(d, "colors");
    if (col) {
        g.green = parse_color(jstr(col, "green"), g.green);
        g.yellow = parse_color(jstr(col, "yellow"), g.yellow);
        g.red = parse_color(jstr(col, "red"), g.red);
    }
    const cJSON *ack = jget(d, "ack");
    if (ack) {
        const char *e = jstr(ack, "edge");
        if (e && !strcmp(e, "lift")) g.ack_edge = EDGE_LIFT;
        else if (e && !strcmp(e, "place")) g.ack_edge = EDGE_PLACE;
        else if (e && !strcmp(e, "any")) g.ack_edge = EDGE_ANY;
        jbool(ack, "ir_active_low", &g.ir_active_low);
        if (jnum(ack, "debounce_ms", &v)) g.debounce_ms = clampi((int)v, 10, 2000);
        const char *cl = jstr(ack, "clears");
        if (cl && !strcmp(cl, "all")) g.ack_all = true;
        else if (cl && !strcmp(cl, "oldest")) g.ack_all = false;
    }
    if (snd) {
        jbool(snd, "enabled", &g.snd_on);
        if (jnum(snd, "volume", &v)) g.volume = (uint8_t)v;
        const cJSON *qh = jget(snd, "quiet");
        if (cJSON_IsObject(qh)) { g.quiet_start = parse_hhmm(jstr(qh, "start")); g.quiet_end = parse_hhmm(jstr(qh, "end")); }
        else if (cJSON_IsFalse(qh)) g.quiet_start = g.quiet_end = -1;
        if (jnum(snd, "red_repeat_min", &v)) g.red_repeat_min = clampi((int)v, 0, 1440);
        jbool(snd, "ack_sound", &g.ack_sound);
        sound_set_volume(g.volume);
    }
    if (lmj) memcpy(led_map, new_map, sizeof(led_map));
    if (go) {
        jbool(go, "enabled", &g.goal_on);
        if (jnum(go, "count", &v)) { g.goal_count = (uint16_t)v; goal_reached = g.goal_on && goal_today >= g.goal_count; }
        if (jnum(go, "celebrate_s", &v)) g.celebrate_s = clampi((int)v, 0, 3600);
        if (jnum(go, "led", &v)) g.goal_led = (uint8_t)v;
    }
    if (dk) {
        jbool(dk, "enabled", &g.dock_on);
        g.dock_present = parse_color(jstr(dk, "present"), g.dock_present);
        g.dock_lifted = parse_color(jstr(dk, "lifted"), g.dock_lifted);
        if (jnum(dk, "level_pct", &v)) g.dock_level = clampi((int)v, 0, 100);
    }
    if (cl) {
        g.clean_color = parse_color(jstr(cl, "color"), g.clean_color);
        if (jnum(cl, "off_dock_s", &v)) g.clean_off_s = clampi((int)v, 0, 3600);
    }
    apply_time(d);

    uint32_t now = millis();
    cJSON_ArrayForEach(o, arr) {
        reminder_t *r = find_rem(jstr(o, "id"));
        const char *s;
        if ((s = jstr(o, "label"))) strlcpy(r->label, s, sizeof(r->label));
        jbool(o, "enabled", &r->enabled);
        if (jnum(o, "led", &v)) r->led = (uint8_t)v;
        if ((s = jstr(o, "mode"))) r->mode = !strcmp(s, "interval") ? MODE_INTERVAL : MODE_DAILY;
        if (jnum(o, "interval_min", &v)) r->interval_min = (uint32_t)v;
        const cJSON *tt = jget(o, "times");
        if (cJSON_IsArray(tt)) {
            r->n_times = 0;
            const cJSON *t;
            cJSON_ArrayForEach(t, tt) if (r->n_times < MAX_TIMES) r->times[r->n_times++] = parse_hhmm(t->valuestring);
        }
        const cJSON *w = jget(o, "window");
        if (cJSON_IsObject(w)) { r->win_start = parse_hhmm(jstr(w, "start")); r->win_end = parse_hhmm(jstr(w, "end")); }
        else if (cJSON_IsFalse(w)) { r->win_start = r->win_end = -1; }
        if (jnum(o, "yellow_after_min", &v)) r->yellow_after_min = (uint32_t)v;
        if (jnum(o, "red_after_min", &v)) r->red_after_min = (uint32_t)v;
        if (r->red_after_min < r->yellow_after_min) r->red_after_min = r->yellow_after_min;
        if ((s = jstr(o, "sound"))) r->snd = sound_from_name(s);
        // a reconfigured reminder starts fresh
        r->stage = ST_IDLE;
        r->last_daily_slot = -1;
        schedule_next(r, now);
    }
    return true;
}

static void load_config(void)
{
    nvs_handle_t h;
    if (nvs_open("aqua", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = 0;
    if (nvs_get_str(h, "cfg", NULL, &len) == ESP_OK && len > 1) {
        char *s = malloc(len);
        if (s && nvs_get_str(h, "cfg", s, &len) == ESP_OK) {
            cJSON *d = cJSON_Parse(s);
            char err[64];
            if (d && apply_config(d, err, sizeof(err))) ESP_LOGI(TAG, "config loaded from flash");
            else ESP_LOGW(TAG, "stored config invalid, using defaults");
            cJSON_Delete(d);
        }
        free(s);
    }
    nvs_close(h);
}

// ---------------------------------------------------------------- command handling
static void handle_line(char *line)
{
    while (*line == ' ' || *line == '\t') line++;
    if (!*line) return;
    cJSON *d = cJSON_Parse(line);
    if (!d) { reply(false, "invalid JSON"); return; }
    const char *cmd = jstr(d, "cmd");
    if (!cmd) {                                // a configuration document
        char err[80];
        if (apply_config(d, err, sizeof(err))) { save_config(); reply(true, "config saved"); send_status(); }
        else reply(false, err);
    } else if (!strcmp(cmd, "get_config")) send_json(config_json());
    else if (!strcmp(cmd, "get_status")) send_status();
    else if (!strcmp(cmd, "set_time")) {
        if (apply_time(d)) { save_config(); reply(true, "time set"); } else reply(false, "time (unix seconds) missing");
    } else if (!strcmp(cmd, "ack")) {
        const char *id = jstr(d, "id");
        if (!id) on_ack_edge();                  // same as an IR edge
        else {                                   // acknowledge one reminder (e.g. clean from the app)
            reminder_t *r = find_rem(id);
            if (!r) reply(false, "unknown id"); else { sound_stop(); acknowledge(r, millis()); send_status(); }
        }
    } else if (!strcmp(cmd, "identify")) {      // flash one symbol's LED white for 3 s
        double v;
        if (!jnum(d, "led", &v) || v < 0 || v > 3) reply(false, "led must be 0-3 (drop, bell, bottle, trophy)");
        else { identify_led = (int)v; identify_until = millis() + 3000; reply(true, "flashing"); }
    } else if (!strcmp(cmd, "goal_reset")) {
        goal_day = today_index(); goal_today = 0; goal_reached = false; celebrate_until = 0; goal_save();
        reply(true, "goal count reset"); send_status();
    } else if (!strcmp(cmd, "celebrate")) {      // preview the trophy animation
        goal_reached = true; celebrate_until = millis() + g.celebrate_s * 1000UL;
        if (sound_allowed()) sound_play(SND_MELODY);
        reply(true, "celebrating"); send_status();
    } else if (!strcmp(cmd, "trigger")) {          // fire a reminder now, for testing
        reminder_t *r = find_rem(jstr(d, "id"));
        if (!r) reply(false, "unknown id"); else fire(r, millis());
    } else if (!strcmp(cmd, "play")) {          // test a sound (ignores mute and quiet hours)
        sound_t sn = sound_from_name(jstr(d, "sound"));
        if (sn == SND_COUNT) reply(false, "unknown sound");
        else {
            double vol;
            sound_stop();
            if (jnum(d, "volume", &vol)) sound_set_volume(clampi((int)vol, 0, 100));
            else sound_set_volume(g.volume ? g.volume : 50);
            sound_play(sn);
            reply(true, sn == SND_NONE ? "sound stopped" : "playing");
        }
    } else if (!strcmp(cmd, "factory_reset")) {
        nvs_handle_t h;
        if (nvs_open("aqua", NVS_READWRITE, &h) == ESP_OK) { nvs_erase_all(h); nvs_commit(h); nvs_close(h); }
        reply(true, "reset, restarting");
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    } else reply(false, "unknown cmd");
    cJSON_Delete(d);
}

static void push_line(const char *s, size_t n)
{
    char *l = malloc(n + 1);
    if (!l) return;
    memcpy(l, s, n); l[n] = 0;
    if (xQueueSend(line_q, &l, 0) != pdTRUE) free(l);
}

// split buffered BLE bytes into lines
static void ble_rx_append(const uint8_t *data, size_t n)
{
    xSemaphoreTake(rx_lock, portMAX_DELAY);
    for (size_t i = 0; i < n; i++) {
        char c = (char)data[i];
        if (c == '\n' || c == '\r') {
            if (ble_rx_len) push_line(ble_rx, ble_rx_len);
            ble_rx_len = 0;
        } else if (ble_rx_len < RX_MAX - 1) {
            ble_rx[ble_rx_len++] = c;
        } else {
            ble_rx_len = 0;                       // runaway input without newline
        }
    }
    xSemaphoreGive(rx_lock);
}

static void console_task(void *arg)
{
    static char buf[RX_MAX];
    while (1) {
        if (fgets(buf, sizeof(buf), stdin)) {
            size_t n = strcspn(buf, "\r\n");
            if (n) push_line(buf, n);
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}

static void console_init(void)
{
    setvbuf(stdin, NULL, _IONBF, 0);
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    usb_serial_jtag_driver_install(&cfg);
    usb_serial_jtag_vfs_use_driver();
#else
    uart_driver_install(CONFIG_ESP_CONSOLE_UART_NUM, 1024, 0, 0, NULL, 0);
    uart_vfs_dev_use_driver(CONFIG_ESP_CONSOLE_UART_NUM);
#endif
}

// ---------------------------------------------------------------- BLE GATT server
// UUIDs f7a0a00X-6c1e-4f0a-9b1e-a9ad0c0a0001, little-endian byte order
static const ble_uuid128_t svc_uuid = BLE_UUID128_INIT(0x01, 0x00, 0x0a, 0x0c, 0xad, 0xa9, 0x1e, 0x9b, 0x0a, 0x4f, 0x1e, 0x6c, 0x01, 0xa0, 0xa0, 0xf7);
static const ble_uuid128_t rx_uuid  = BLE_UUID128_INIT(0x01, 0x00, 0x0a, 0x0c, 0xad, 0xa9, 0x1e, 0x9b, 0x0a, 0x4f, 0x1e, 0x6c, 0x02, 0xa0, 0xa0, 0xf7);
static const ble_uuid128_t tx_uuid  = BLE_UUID128_INIT(0x01, 0x00, 0x0a, 0x0c, 0xad, 0xa9, 0x1e, 0x9b, 0x0a, 0x4f, 0x1e, 0x6c, 0x03, 0xa0, 0xa0, 0xf7);

static int gatt_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint8_t buf[512];
        uint16_t len = 0;
        if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), &len) != 0) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        ble_rx_append(buf, len);
        return 0;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        return os_mbuf_append(ctxt->om, last_status, strlen(last_status)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {.uuid = &rx_uuid.u, .access_cb = gatt_access, .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP},
            {.uuid = &tx_uuid.u, .access_cb = gatt_access, .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY, .val_handle = &tx_val_handle},
            {0},
        },
    },
    {0},
};

static void advertise(void);

static int gap_event(struct ble_gap_event *ev, void *arg)
{
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (ev->connect.status == 0) { conn_handle = ev->connect.conn_handle; ESP_LOGI(TAG, "BLE connected"); }
        else advertise();
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        conn_handle = BLE_HS_CONN_HANDLE_NONE;
        ESP_LOGI(TAG, "BLE disconnected");
        advertise();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        break;
    default:
        break;
    }
    return 0;
}

static void advertise(void)
{
    struct ble_hs_adv_fields f = {0};
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    f.uuids128 = &svc_uuid;
    f.num_uuids128 = 1;
    f.uuids128_is_complete = 1;
    ble_gap_adv_set_fields(&f);

    struct ble_hs_adv_fields rsp = {0};
    rsp.name = (const uint8_t *)ble_name;
    rsp.name_len = strlen(ble_name);
    rsp.name_is_complete = 1;
    ble_gap_adv_rsp_set_fields(&rsp);

    struct ble_gap_adv_params p = {0};
    p.conn_mode = BLE_GAP_CONN_MODE_UND;
    p.disc_mode = BLE_GAP_DISC_MODE_GEN;
    int rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &p, gap_event, NULL);
    if (rc && rc != BLE_HS_EALREADY) ESP_LOGE(TAG, "adv start failed: %d", rc);
}

static void on_sync(void)
{
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &own_addr_type);
    advertise();
    ESP_LOGI(TAG, "advertising as %s", ble_name);
}
static void host_task(void *param)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void ble_init(void)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_BT);
    snprintf(ble_name, sizeof(ble_name), "FROST Aqua-%02X%02X", mac[4], mac[5]);
    ESP_ERROR_CHECK(nimble_port_init());
    ble_hs_cfg.sync_cb = on_sync;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ESP_ERROR_CHECK(ble_gatts_count_cfg(gatt_svcs));
    ESP_ERROR_CHECK(ble_gatts_add_svcs(gatt_svcs));
    ble_svc_gap_device_name_set(ble_name);
    nimble_port_freertos_init(host_task);
}

// ---------------------------------------------------------------- main
void app_main(void)
{
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) { nvs_flash_erase(); nvs_flash_init(); }

    ESP_LOGI(TAG, "FROST Aqua fw %s (LED GPIO %d, IR GPIO %d, speaker GPIO %d)", FW_VERSION, LED_GPIO, IR_GPIO, SPK_GPIO);
    rx_lock = xSemaphoreCreateMutex();
    line_q = xQueueCreate(8, sizeof(char *));

    gpio_config_t io = {.pin_bit_mask = 1ULL << IR_GPIO, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&io);
    ESP_ERROR_CHECK(ws2812_init(LED_GPIO, LED_COUNT));
    ESP_ERROR_CHECK(sound_init(SPK_GPIO));

    for (int i = 0; i < N_REM; i++) { rem[i].stage = ST_IDLE; rem[i].last_daily_slot = -1; }
    load_config();
    {
        nvs_handle_t h;
        if (nvs_open("aqua", NVS_READONLY, &h) == ESP_OK) {
            nvs_get_i32(h, "gday", &goal_day); nvs_get_u16(h, "gcnt", &goal_today); nvs_close(h);
            goal_reached = g.goal_on && goal_today >= g.goal_count;
        }
    }
    uint32_t now = millis();
    for (int i = 0; i < N_REM; i++) schedule_next(&rem[i], now);

    sound_set_volume(g.volume);
    if (g.snd_on && g.volume) sound_play(SND_STARTUP);
    boot_chase();
    console_init();
    xTaskCreate(console_task, "console", 6144, NULL, 3, NULL);
    ble_init();

    uint32_t last_tick = 0;
    while (1) {
        char *line;
        while (xQueueReceive(line_q, &line, 0) == pdTRUE) { handle_line(line); free(line); }
        poll_ir();
        if (millis() - last_tick >= 500) { last_tick = millis(); tick_reminders(); }
        render_leds();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
