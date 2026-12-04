#include "demo_mode.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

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
#include "ota_manager.hpp"
#include "reminder_types.hpp"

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
    display_show_aura_face(e, 0, true, true);
    last_face_frame_ms = now_ms();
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
    if (anim != AuraLiveCmd::NOT_MINE)
    {
        return;
    }

    if (strncmp(line, "FROST BLE ", 10) == 0)
    {
        bluetooth_console_command(line + 10);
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
    live_index = -1;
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

    if (live_index >= 0)
    {
        if (current_ms - last_face_frame_ms < FACE_FRAME_MS) return;
        last_face_frame_ms = current_ms;
        uint32_t t = static_cast<uint32_t>(elapsed);
        if (!live_loop)
        {
            t %= live_show_ms + LIVE_HOLD_MS;   // replay the reaction
        }
        if (!display_show_aura_live(live_index, t, false, true))
        {
            ESP_LOGW(TAG, "Live expression %d is gone (new upload?)", live_index);
            demo_mode_stop();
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
        display_show_aura_face(step_expr(step), static_cast<uint32_t>(elapsed), false, true);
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
    ESP_LOGI(TAG, "Gallery started: %u cards + %u expressions, no audio", CARD_COUNT, EXPR_COUNT);
    start_step(0);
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
    live_index = index;
    step_started_ms = now_ms();
    last_face_frame_ms = step_started_ms;
    ESP_LOGI(TAG, "Live expression: %s (%s, %u ms)", label, live_loop ? "loop" : "reaction",
             static_cast<unsigned>(live_show_ms));
    display_show_aura_live(live_index, 0, true, true);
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
    xTaskCreate(console_task, "frost_console", 3072, nullptr, 2, nullptr);
    ESP_LOGI(TAG, "Console listener ready: FROST DEMO GALLERY | START | STOP, FROST ANIM ..., FROST MIRROR ...");
}
