#include "demo_mode.hpp"
#include "frost_tune.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <vector>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#if CONFIG_ESP_CONSOLE_UART
#include "driver/uart.h"
#elif CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG || CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#endif

#include "audio_manager.hpp"
#include "bluetooth.hpp"
#include "aura_face.hpp"
#include "aura_live.hpp"
#include "display.hpp"
#include "display_mirror.hpp"
#include "factory_eol.hpp"
#include "morning_greeting.hpp"
#include "ota_manager.hpp"
#include "reminder_types.hpp"
#include "sys_monitor.hpp"
#include "frost_errors.hpp"
#include "dev_key.hpp"

namespace
{
static const char* TAG = "FROST_DEMO";

/*
 * Showroom demo of the FROST Aura emotive display:
 *   1. every static reminder card (10), with sample "today" numbers and
 *      the reminder audio where one exists,
 *   2. every eye expression (5 moods + 12 reactions), animated,
 * then repeat.
 *
 * Graphics gallery (demo_mode_start_gallery): the same cards and expressions,
 * once, without audio, logging "Gallery i/N: name" for each, then it stops.
 */
static constexpr uint32_t CARD_MS = 4000;
static constexpr uint32_t EXPRESSION_MIN_MS = 3000;
static constexpr uint32_t FACE_FRAME_MS = 40;   // ~25 fps

static constexpr uint8_t CARD_COUNT = static_cast<uint8_t>(AuraCard::COUNT);
static constexpr uint8_t EXPR_COUNT = static_cast<uint8_t>(AuraExpr::COUNT);
static constexpr uint8_t STEP_COUNT = CARD_COUNT + EXPR_COUNT;

/* Order the spec's gallery uses: moods first, then reactions. */
const AuraExpr EXPR_ORDER[EXPR_COUNT] = {
    AuraExpr::SETTLED, AuraExpr::REFROSTED, AuraExpr::SLEEPY, AuraExpr::SLUSHY, AuraExpr::ASLEEP,
    AuraExpr::ALERT, AuraExpr::ASK, AuraExpr::NUDGE, AuraExpr::JOY, AuraExpr::WINK, AuraExpr::DROOP,
    AuraExpr::GULP, AuraExpr::LOOKUP, AuraExpr::FOCUS, AuraExpr::PEEK, AuraExpr::CURIOUS, AuraExpr::WAKE};

struct DemoCard
{
    AuraCard card;
    uint16_t done;
    uint16_t plan;
    const char* time;
    bool has_audio;
    ReminderType audio;
};

/* Sample numbers so each card shows a realistic mid-day state. */
const DemoCard CARDS[CARD_COUNT] = {
    {AuraCard::HYDRATION, 3, 8, "10:30", true, ReminderType::HYDRATION},
    {AuraCard::MEDICATION, 1, 2, "13:00", true, ReminderType::MEDICATION},
    {AuraCard::EYE, 2, 6, "11:20", true, ReminderType::EYE},
    {AuraCard::STRETCH, 1, 4, "11:45", true, ReminderType::STRETCH},
    {AuraCard::WALK, 1, 3, "12:15", true, ReminderType::WALK},
    {AuraCard::MEDITATION, 0, 2, "07:00", true, ReminderType::MEDITATION},
    {AuraCard::BOTTLE, 0, 1, "20:00", true, ReminderType::BOTTLE_CLEAN},
    {AuraCard::HEALING, 1, 2, "18:30", false, ReminderType::HYDRATION},
    {AuraCard::POMODORO, 2, 4, "14:00", false, ReminderType::HYDRATION},
    {AuraCard::CUSTOM, 1, 3, "17:00", true, ReminderType::CUSTOM},
};

bool active = false;
uint8_t step = 0;
uint64_t step_started_ms = 0;
uint64_t last_face_frame_ms = 0;
bool gallery = false;

/* Live expression preview (FROST ANIM PLAY): loops one expression from the console. */
int live_index = -1;
uint32_t live_show_ms = 0;
bool live_loop = true;
static constexpr uint32_t LIVE_HOLD_MS = 800;   // pause after a one-shot reaction before it replays

/* EOL station display test (FROST EOL DISPLAY n): holds one pattern until STOP or timeout. */
int pattern_index = -1;
std::atomic<int> pending_pattern{0};
static constexpr uint32_t PATTERN_HOLD_MS = 120000;

/* Bundle built into the firmware from main/assets/aura_live.json (written by the console). */
extern "C" const char aura_live_json_start[] asm("_binary_aura_live_json_start");
extern "C" const char aura_live_json_end[] asm("_binary_aura_live_json_end");

void log_gallery_step(uint8_t s, const char* name)
{
    ESP_LOGI(TAG, "Gallery %u/%u: %s", static_cast<unsigned>(s + 1U),
             static_cast<unsigned>(STEP_COUNT), name);
}

uint64_t now_ms()
{
    return static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
}

bool step_is_card(uint8_t s)
{
    return s < CARD_COUNT;
}

AuraExpr step_expr(uint8_t s)
{
    return EXPR_ORDER[s - CARD_COUNT];
}

uint32_t step_duration_ms(uint8_t s)
{
    if (step_is_card(s)) return CARD_MS;
    const AuraExpr e = step_expr(s);
    // Show one full cycle (or the whole one-shot reaction plus a hold).
    const uint32_t d = aura_expr_duration_ms(e) + (aura_expr_loops(e) ? 0U : 800U);
    return std::max(EXPRESSION_MIN_MS, d);
}

void show_card(const DemoCard& c)
{
    AuraCardStats st{};
    st.done = c.done;
    st.plan = c.plan;
    st.ml = 1200;
    st.goal_ml = 2500;
    st.streak = 5;
    st.week_min = 35;
    st.focus_min = 50;
    st.rinse_days = 2;

    if (gallery)
    {
        log_gallery_step(step, aura_card_name(c.card));
    }
    else
    {
        ESP_LOGI(TAG, "Demo card: %s", aura_card_name(c.card));
    }
    display_show_aura_card(c.card, st, c.time);
    if (c.has_audio && !gallery) audio_manager_play_reminder(c.audio);
}

void start_step(uint8_t s)
{
    step = s;
    step_started_ms = now_ms();
    if (step_is_card(s))
    {
        show_card(CARDS[s]);
        return;
    }
    const AuraExpr e = step_expr(s);
    if (gallery)
    {
        log_gallery_step(s, aura_expr_label(e));
    }
    else
    {
        ESP_LOGI(TAG, "Demo expression: %s (%s, %u ms)", aura_expr_label(e), aura_expr_kind(e),
                 static_cast<unsigned>(step_duration_ms(s)));
    }
    display_show_aura_face(e, 0, true, false);
    last_face_frame_ms = now_ms();
}

/* ---- Full journey (FROST DEMO JOURNEY) --------------------------------
 * Smoke test of everything the screen shows, once, without audio:
 *   1. every bold reminder card, hydration at 0/25/50/75/100 % water,
 *   2. four reminders start to finish (alert, card, nudge, done / snoozed /
 *      missed), with the same faces the product uses,
 *   0. the Good morning greeting (8 s sunrise), then the home screen in
 *      five sample states (water, next reminder, medicine label,
 *      Do Not Disturb, all clear),
 *   3. every eye expression; the live (portal) version when loaded,
 *      then any extra live expressions (patient edition).
 * Logs "Journey i/N: <chapter>: <name>" for each screen.
 */
static constexpr uint32_t JOURNEY_CARD_MS = 3500;
static constexpr uint32_t JOURNEY_FACE_MAX_MS = 8000;
static constexpr uint32_t JOURNEY_MORNING_MS = 8000;

/* Built-in expression ids, same order as EXPR_ORDER (portal / aura_ui ids). */
const char* const EXPR_IDS[EXPR_COUNT] = {
    "settled", "refrosted", "sleepy", "slushy", "asleep", "alert", "ask", "nudge", "joy", "wink", "droop",
    "gulp", "lookup", "focus", "peek", "curious", "wake"};

struct JourneyStep
{
    bool is_card;
    AuraCard card;
    uint16_t done;
    uint16_t plan;
    uint32_t ml;
    const char* time;
    const char* message;   // card title override (medicine / custom label)
    AuraExpr expr;         // built-in face, used when no live expression has the id
    int live;              // live expression index, -1 = built-in
    const char* chapter;
    char name[32];
    int home;              // home screen sample index (drawn like a still card), -1 = not home
    bool morning;          // Good morning greeting (animated, 8 s)
};

std::vector<JourneyStep> journey;
bool journey_on = false;

JourneyStep jcard(const char* chapter, AuraCard card, uint16_t done, uint16_t plan, uint32_t ml,
                  const char* time, const char* message, const char* name)
{
    JourneyStep j{};
    j.is_card = true;
    j.card = card;
    j.done = done;
    j.plan = plan;
    j.ml = ml;
    j.time = time;
    j.message = message;
    j.live = -1;
    j.chapter = chapter;
    j.home = -1;
    snprintf(j.name, sizeof(j.name), "%s", name ? name : aura_card_name(card));
    return j;
}

/* Home screen samples on Sat 5 Dec 2026 (fixed, so the journey looks the same every run). */
struct HomeSample
{
    const char* name;
    int hour, minute;
    uint32_t ml;
    bool almost_empty, dnd;
    bool has_next;
    ReminderType type;
    int day_offset, due_hour, due_minute;
    const char* label;
};
const HomeSample HOME_SAMPLES[] = {
    {"Morning, nothing drunk yet", 8, 5, 0, false, false, true, ReminderType::HYDRATION, 0, 8, 30, nullptr},
    {"Afternoon, medicine next", 17, 16, 1200, false, false, true, ReminderType::MEDICATION, 0, 18, 0, "Vitamin D"},
    {"Evening, goal reached", 19, 40, 2500, false, false, true, ReminderType::STRETCH, 0, 21, 0, nullptr},
    {"Night, Do Not Disturb", 23, 40, 2600, false, true, true, ReminderType::MEDICATION, 1, 8, 0, "Metformin 500 mg"},
    {"All clear, bottle almost empty", 21, 30, 1800, true, false, false, ReminderType::HYDRATION, 0, 0, 0, nullptr},
};

time_t home_sample_time(int day_offset, int hour, int minute)
{
    std::tm t = {};
    t.tm_year = 2026 - 1900;
    t.tm_mon = 11;
    t.tm_mday = 5 + day_offset;
    t.tm_hour = hour;
    t.tm_min = minute;
    t.tm_isdst = -1;
    return std::mktime(&t);
}

void show_home_sample(int i)
{
    const HomeSample& h = HOME_SAMPLES[i];
    HomeScreenState s;
    s.now = home_sample_time(0, h.hour, h.minute);
    s.ml = h.ml;
    s.goal_ml = 2500;
    s.almost_empty = h.almost_empty;
    s.dnd = h.dnd;
    s.has_next = h.has_next;
    s.next_type = h.type;
    s.next_due = home_sample_time(h.day_offset, h.due_hour, h.due_minute);
    snprintf(s.next_label, sizeof(s.next_label), "%s", h.label ? h.label : "");
    display_show_home(s);
}

JourneyStep jhome(int i)
{
    JourneyStep j = jcard("Home screen", AuraCard::HYDRATION, 0, 0, 0, "", nullptr, HOME_SAMPLES[i].name);
    j.home = i;
    return j;
}

JourneyStep jmorning()
{
    JourneyStep j = jcard("Good morning", AuraCard::HYDRATION, 0, 0, 0, "", nullptr, "First lift, Sat 08:05");
    j.is_card = false;
    j.morning = true;
    return j;
}

JourneyStep jface(const char* chapter, const char* id, AuraExpr fallback)
{
    JourneyStep j{};
    j.is_card = false;
    j.expr = fallback;
    j.live = aura_live_find(id);
    j.chapter = chapter;
    j.home = -1;
    char label[24] = "";
    if (j.live >= 0 && aura_live_info(j.live, label, sizeof(label), nullptr, nullptr))
        snprintf(j.name, sizeof(j.name), "%s", label);
    else
        snprintf(j.name, sizeof(j.name), "%s", aura_expr_label(fallback));
    return j;
}

/* Runs under the live-set lock: only copy the id, look it up afterwards. */
void journey_live_id(const AuraLiveExpr* e, void* ctx)
{
    if (e) snprintf(static_cast<char*>(ctx), sizeof(e->id), "%s", e->id);
}

void build_journey()
{
    journey.clear();
    journey.reserve(72);
    journey.push_back(jmorning());
    for (int i = 0; i < static_cast<int>(sizeof(HOME_SAMPLES) / sizeof(HOME_SAMPLES[0])); ++i)
        journey.push_back(jhome(i));
    static const char* const CARDS_CH = "Reminder cards";
    journey.push_back(jcard(CARDS_CH, AuraCard::HYDRATION, 0, 8, 0, "08:00", nullptr, "Hydration, empty glass"));
    journey.push_back(jcard(CARDS_CH, AuraCard::HYDRATION, 2, 8, 625, "10:00", nullptr, "Hydration 25%"));
    journey.push_back(jcard(CARDS_CH, AuraCard::HYDRATION, 4, 8, 1250, "13:00", nullptr, "Hydration 50%"));
    journey.push_back(jcard(CARDS_CH, AuraCard::HYDRATION, 6, 8, 1875, "16:00", nullptr, "Hydration 75%"));
    journey.push_back(jcard(CARDS_CH, AuraCard::HYDRATION, 8, 8, 2500, "19:00", nullptr, "Hydration, full glass"));
    journey.push_back(jcard(CARDS_CH, AuraCard::MEDICATION, 1, 2, 0, "13:00", nullptr, nullptr));
    journey.push_back(jcard(CARDS_CH, AuraCard::MEDICATION, 0, 1, 0, "09:00", "Vitamin D", "Medication, with medicine name"));
    for (AuraCard c : {AuraCard::EYE, AuraCard::STRETCH, AuraCard::WALK, AuraCard::MEDITATION, AuraCard::BOTTLE,
                       AuraCard::HEALING, AuraCard::POMODORO, AuraCard::CUSTOM})
    {
        const DemoCard& d = CARDS[static_cast<size_t>(c)];
        journey.push_back(jcard(CARDS_CH, c, d.done, d.plan, 1200, d.time, nullptr, nullptr));
    }
    journey.push_back(jcard(CARDS_CH, AuraCard::CUSTOM, 1, 3, 0, "17:00", "Call mom", "Custom, with your label"));

    static const char* const DRINK = "Water reminder, drunk";
    journey.push_back(jface(DRINK, "alert", AuraExpr::ALERT));
    journey.push_back(jcard(DRINK, AuraCard::HYDRATION, 3, 8, 1250, "11:00", nullptr, "Card"));
    journey.push_back(jface(DRINK, "nudge", AuraExpr::NUDGE));
    journey.push_back(jface(DRINK, "gulp", AuraExpr::GULP));
    static const char* const MED = "Medicine reminder, taken";
    journey.push_back(jface(MED, "alert", AuraExpr::ALERT));
    journey.push_back(jcard(MED, AuraCard::MEDICATION, 0, 2, 0, "09:00", "Vitamin D", "Card"));
    journey.push_back(jface(MED, "pa_welldone", AuraExpr::JOY));
    static const char* const SNOOZE = "Stretch reminder, snoozed";
    journey.push_back(jface(SNOOZE, "alert", AuraExpr::ALERT));
    journey.push_back(jcard(SNOOZE, AuraCard::STRETCH, 1, 4, 0, "11:45", nullptr, "Card"));
    journey.push_back(jface(SNOOZE, "wink", AuraExpr::WINK));
    static const char* const MISSED = "Walk reminder, missed";
    journey.push_back(jface(MISSED, "alert", AuraExpr::ALERT));
    journey.push_back(jcard(MISSED, AuraCard::WALK, 1, 3, 0, "12:15", nullptr, "Card"));
    journey.push_back(jface(MISSED, "nudge", AuraExpr::NUDGE));
    journey.push_back(jface(MISSED, "droop", AuraExpr::DROOP));

    for (uint8_t i = 0; i < EXPR_COUNT; ++i) journey.push_back(jface("Expressions", EXPR_IDS[i], EXPR_ORDER[i]));
    // Then live expressions without a built-in twin (e.g. pa_checkin, pa_rest).
    for (size_t i = 0; i < aura_live_count(); ++i)
    {
        char id[sizeof(AuraLiveExpr::id)] = "";
        aura_live_with(static_cast<int>(i), journey_live_id, id);
        bool twin = !id[0];
        for (const char* b : EXPR_IDS) twin = twin || strcmp(b, id) == 0;
        if (!twin) journey.push_back(jface("Expressions", id, AuraExpr::SETTLED));
    }
}

uint32_t journey_duration_ms(const JourneyStep& j)
{
    if (j.morning) return JOURNEY_MORNING_MS;
    if (j.is_card) return JOURNEY_CARD_MS;
    uint32_t show = 0;
    bool loop = true;
    if (j.live >= 0 && aura_live_info(j.live, nullptr, 0, &show, &loop))
    {
        show += loop ? 0U : LIVE_HOLD_MS;
    }
    else
    {
        show = aura_expr_duration_ms(j.expr) + (aura_expr_loops(j.expr) ? 0U : LIVE_HOLD_MS);
    }
    return std::min(JOURNEY_FACE_MAX_MS, std::max(EXPRESSION_MIN_MS, show));
}

void journey_draw_face(const JourneyStep& j, uint32_t t, bool first)
{
    if (j.morning)
    {
        // Seconds tick with the step so the colon blinks like the real one.
        display_show_morning_greeting(home_sample_time(0, 8, 5) + static_cast<time_t>(t / 1000U), t);
        return;
    }
    if (j.live >= 0 && display_show_aura_live(j.live, t, first, false)) return;
    display_show_aura_face(j.expr, t, first, false);
}

void journey_start_step(uint8_t s)
{
    step = s;
    step_started_ms = now_ms();
    last_face_frame_ms = step_started_ms;
    const JourneyStep& j = journey[s];
    ESP_LOGI(TAG, "Journey %u/%u: %s: %s", static_cast<unsigned>(s + 1U), static_cast<unsigned>(journey.size()),
             j.chapter, j.name);
    if (j.home >= 0)
    {
        show_home_sample(j.home);
        return;
    }
    if (j.is_card)
    {
        AuraCardStats st{};
        st.done = j.done;
        st.plan = j.plan;
        st.ml = j.ml;
        st.goal_ml = 2500;
        st.streak = 5;
        st.week_min = 35;
        st.focus_min = 50;
        st.rinse_days = 2;
        display_show_aura_card(j.card, st, j.time, j.message);
        return;
    }
    journey_draw_face(j, 0, true);
}

/* ---- Requests from other tasks (serial console, BLE) ----------------- */

std::atomic<uint8_t> pending_request{0};
std::atomic<int> pending_live_index{-1};

void log_anim(const char* msg)
{
    ESP_LOGI("FROST_ANIM", "%s", msg);
}

void handle_console_line(const char* line)
{
    if (display_mirror_handle_line(line))
    {
        return;
    }
    int play = -1;
    const AuraLiveCmd anim = aura_live_handle_line(line, &play, log_anim);
    if (anim == AuraLiveCmd::PLAY)
    {
        demo_mode_request_live(play);
        return;
    }
    if (anim == AuraLiveCmd::STOP)
    {
        demo_mode_request(DemoRequest::STOP);
        return;
    }
    if (anim == AuraLiveCmd::INVALID) errors_raise(err::ANIM_INVALID, "uploaded faces refused");
    if (anim != AuraLiveCmd::NOT_MINE)
    {
        return;
    }

    /* FROST Console "EOL test" page: FROST EOL ... */
    if (factory_eol_handle_line(line))
    {
        return;
    }

    /* FROST Console "Memory & CPU" page: FROST SYS ON [s] | OFF | ONCE */
    if (sys_monitor_handle_line(line))
    {
        return;
    }

    /* NFR-SEC-03: FROST FACTORY DEVKEY SET <key> | STATUS | CLEAR (USB only) */
    if (dev_key_handle_line(line))
    {
        return;
    }

    /* Error codes: FROST ERR LIST | ACK | CLEARLOG | RAISE n | CLEAR n */
    if (errors_handle_line(line))
    {
        return;
    }

    /* Macros tab: FROST TUNE LIST | GET | SET | SAVE | RESET */
    if (tune_handle_line(line))
    {
        return;
    }

    /* Bench: play the Good morning greeting now (idle screen only). */
    if (strcmp(line, "FROST MORNING") == 0)
    {
        morning_greeting_request_test();
        ESP_LOGI(TAG, "FROST_MORNING: queued");
        return;
    }

    if (strncmp(line, "FROST BLE ", 10) == 0)
    {
        bluetooth_console_command(line + 10);
        return;
    }

    /* FROST Console "Voices" tab: VOICE:PLAY:<folder>:<track> | VOICE:SET:<n> | VOICE:GET */
    if (audio_manager_handle_console_line(line))
    {
        return;
    }

    /* FROST Console "Update firmware over Wi-Fi": FROST OTA RECV | CANCEL | STATUS */
    if (strcmp(line, "FROST OTA RECV") == 0)
    {
        const bool queued = ota_manager_request_receive();
        ESP_LOGI(TAG, "FROST_OTA: %s", queued ? "RECV queued" : "ERROR busy");
        return;
    }
    if (strcmp(line, "FROST OTA CANCEL") == 0)
    {
        const bool accepted = ota_manager_request_cancel();
        ESP_LOGI(TAG, "FROST_OTA: %s", accepted ? "CANCEL requested" : "ERROR not active");
        return;
    }
    if (strcmp(line, "FROST OTA STATUS") == 0)
    {
        char status[128] = {};
        ota_manager_get_status(status, sizeof(status));
        ESP_LOGI(TAG, "FROST_OTA: %s", status);
        return;
    }

    if (strcmp(line, "FROST DEMO GALLERY") == 0)
    {
        demo_mode_request(DemoRequest::START_GALLERY);
    }
    else if (strcmp(line, "FROST DEMO JOURNEY") == 0)
    {
        demo_mode_request(DemoRequest::START_JOURNEY);
    }
    else if (strcmp(line, "FROST DEMO START") == 0)
    {
        demo_mode_request(DemoRequest::START_REMINDERS);
    }
    else if (strcmp(line, "FROST DEMO STOP") == 0)
    {
        demo_mode_request(DemoRequest::STOP);
    }
    else
    {
        return;
    }
    ESP_LOGI(TAG, "Console command: %s", line);
}

void console_task(void*)
{
    char line[256];   // FROST ANIM DATA lines carry up to 200 characters
    size_t len = 0;

    for (;;)
    {
        uint8_t byte = 0;
        int got = 0;
#if CONFIG_ESP_CONSOLE_UART
        got = uart_read_bytes(
            static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM), &byte, 1, pdMS_TO_TICKS(100));
#elif CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG || CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG
        got = usb_serial_jtag_read_bytes(&byte, 1, pdMS_TO_TICKS(100));
#else
        vTaskDelay(pdMS_TO_TICKS(1000));
#endif
        if (got != 1)
        {
            continue;
        }
        if (byte == '\r' || byte == '\n')
        {
            line[len] = '\0';
            if (len > 0)
            {
                handle_console_line(line);
            }
            len = 0;
        }
        else if (len + 1 < sizeof(line))
        {
            line[len++] = static_cast<char>(byte);
        }
        else
        {
            len = 0;  // overlong line: drop it
        }
    }
}
}

void demo_mode_init()
{
    sys_monitor_init();  /* FROST Console "Memory & CPU" page (FROST SYS ...) */
    active = false;
    step = 0;
    step_started_ms = 0;

    // Load the bundle built into the firmware, if it has any expressions.
    const size_t len = strnlen(aura_live_json_start, static_cast<size_t>(aura_live_json_end - aura_live_json_start));
    char err[120] = "";
    if (len > 0 && aura_live_load_json(aura_live_json_start, len, err, sizeof(err)))
    {
        ESP_LOGI("FROST_ANIM", "BOOT %u live expressions from main/assets/aura_live.json",
                 static_cast<unsigned>(aura_live_count()));
    }
    else if (len > 0)
    {
        ESP_LOGW("FROST_ANIM", "ERROR built-in bundle: %s", err);
        errors_raise(err::ANIM_INVALID, "built-in faces file invalid");
    }
}

void demo_mode_start()
{
    if (active)
    {
        return;
    }

    active = true;
    gallery = false;
    journey_on = false;
    ESP_LOGI(TAG, "Demo mode started: %u reminder cards, then %u expressions", CARD_COUNT, EXPR_COUNT);
    start_step(0);
}

void demo_mode_stop()
{
    if (!active)
    {
        return;
    }

    active = false;
    gallery = false;
    journey_on = false;
    live_index = -1;
    pattern_index = -1;
    step_started_ms = 0;

    ESP_LOGI(TAG, "Demo mode stopped");
}

void demo_mode_update()
{
    if (!active)
    {
        return;
    }

    const uint64_t current_ms = now_ms();
    const uint64_t elapsed = current_ms - step_started_ms;

    if (pattern_index >= 0)
    {
        if (elapsed >= PATTERN_HOLD_MS)
        {
            ESP_LOGI(TAG, "FROST_EOL: DISPLAY timeout, back to normal screen");
            demo_mode_stop();
        }
        return;   // static picture, drawn once
    }

    if (live_index >= 0)
    {
        if (current_ms - last_face_frame_ms < FACE_FRAME_MS) return;
        last_face_frame_ms = current_ms;
        uint32_t t = static_cast<uint32_t>(elapsed);
        if (!live_loop)
        {
            t %= live_show_ms + LIVE_HOLD_MS;   // replay the reaction
        }
        if (!display_show_aura_live(live_index, t, false, false))
        {
            ESP_LOGW(TAG, "Live expression %d is gone (new upload?)", live_index);
            demo_mode_stop();
        }
        return;
    }

    if (journey_on)
    {
        if (step >= journey.size())
        {
            demo_mode_stop();
            return;
        }
        const JourneyStep& j = journey[step];
        if (elapsed >= journey_duration_ms(j))
        {
            if (step + 1U >= journey.size())
            {
                ESP_LOGI(TAG, "Journey finished");
                demo_mode_stop();
                return;
            }
            journey_start_step(static_cast<uint8_t>(step + 1U));
            return;
        }
        if (!j.is_card && current_ms - last_face_frame_ms >= FACE_FRAME_MS)
        {
            last_face_frame_ms = current_ms;
            journey_draw_face(j, static_cast<uint32_t>(elapsed), false);
        }
        return;
    }

    if (elapsed >= step_duration_ms(step))
    {
        if (gallery && step + 1U >= STEP_COUNT)
        {
            ESP_LOGI(TAG, "Gallery finished");
            demo_mode_stop();
            return;
        }
        start_step(static_cast<uint8_t>((step + 1U) % STEP_COUNT));
        return;
    }

    if (!step_is_card(step) && current_ms - last_face_frame_ms >= FACE_FRAME_MS)
    {
        last_face_frame_ms = current_ms;
        display_show_aura_face(step_expr(step), static_cast<uint32_t>(elapsed), false, false);
    }
}

bool demo_mode_is_active()
{
    return active;
}

void demo_mode_start_gallery()
{
    if (active)
    {
        demo_mode_stop();
    }
    active = true;
    gallery = true;
    journey_on = false;
    ESP_LOGI(TAG, "Gallery started: %u cards + %u expressions, no audio", CARD_COUNT, EXPR_COUNT);
    start_step(0);
}

void demo_mode_start_journey()
{
    if (active)
    {
        demo_mode_stop();
    }
    build_journey();
    active = true;
    gallery = false;
    journey_on = true;
    ESP_LOGI(TAG, "Journey started: %u screens (%u live expressions loaded), no audio",
             static_cast<unsigned>(journey.size()), static_cast<unsigned>(aura_live_count()));
    journey_start_step(0);
}

bool demo_mode_gallery_active()
{
    return active && gallery;
}

void demo_mode_request(DemoRequest request)
{
    pending_request.store(static_cast<uint8_t>(request));
}

DemoRequest demo_mode_take_request()
{
    return static_cast<DemoRequest>(pending_request.exchange(0));
}

void demo_mode_request_live(int index)
{
    pending_live_index.store(index);
    demo_mode_request(DemoRequest::PLAY_LIVE);
}

void demo_mode_play_live()
{
    const int index = pending_live_index.load();
    char label[24] = "";
    if (!aura_live_info(index, label, sizeof(label), &live_show_ms, &live_loop))
    {
        ESP_LOGW(TAG, "Live expression %d not loaded", index);
        return;
    }
    if (active)
    {
        demo_mode_stop();
    }
    active = true;
    gallery = false;
    journey_on = false;
    live_index = index;
    step_started_ms = now_ms();
    last_face_frame_ms = step_started_ms;
    ESP_LOGI(TAG, "Live expression: %s (%s, %u ms)", label, live_loop ? "loop" : "reaction",
             static_cast<unsigned>(live_show_ms));
    display_show_aura_live(live_index, 0, true, false);
}

void demo_mode_request_pattern(int pattern)
{
    pending_pattern.store(pattern);
    demo_mode_request(DemoRequest::EOL_PATTERN);
}

void demo_mode_show_pattern()
{
    const int pattern = pending_pattern.load();
    if (active)
    {
        demo_mode_stop();
    }
    active = true;
    gallery = false;
    journey_on = false;
    live_index = -1;
    pattern_index = pattern;
    step_started_ms = now_ms();
    display_show_test_pattern(static_cast<uint8_t>(pattern));
    ESP_LOGI(TAG, "FROST_EOL: DISPLAY %d shown", pattern);
}

void demo_mode_start_console_listener()
{
#if CONFIG_ESP_CONSOLE_UART
    const uart_port_t port = static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM);
    if (!uart_is_driver_installed(port) &&
        uart_driver_install(port, 256, 0, 0, nullptr, 0) != ESP_OK)
    {
        ESP_LOGW(TAG, "Console listener not started: UART driver install failed");
        return;
    }
#elif CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG || CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG
    if (!usb_serial_jtag_is_driver_installed())
    {
        usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
        if (usb_serial_jtag_driver_install(&cfg) != ESP_OK)
        {
            ESP_LOGW(TAG, "Console listener not started: USB serial driver install failed");
            return;
        }
    }
#else
    ESP_LOGW(TAG, "Console listener not started: no serial console configured");
    return;
#endif
    xTaskCreate(console_task, "frost_console", 6144, nullptr, 2, nullptr);  // 6 KB: VOICE:SET / FROST EOL write NVS and log floats here
    ESP_LOGI(TAG, "Console listener ready: FROST DEMO GALLERY | JOURNEY | START | STOP, FROST ANIM ..., FROST MIRROR ..., VOICE:PLAY|SET|GET, FROST EOL ...");
}
