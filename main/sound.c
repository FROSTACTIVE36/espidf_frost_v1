// FROST Aqua - simple speaker driver.
// A square wave from the LEDC peripheral; pitch = PWM frequency, loudness = duty (max 50 %).
// Sounds are lists of tones; a tone can glide from one pitch to another.
// Played by a low-priority task so the main loop never blocks.

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/ledc.h"
#include "esp_random.h"
#include "esp_log.h"
#include "sound.h"

#define SPK_MODE   LEDC_LOW_SPEED_MODE
#define SPK_TIMER  LEDC_TIMER_1
#define SPK_CHAN   LEDC_CHANNEL_0
#define SPK_RES    LEDC_TIMER_10_BIT
#define DUTY_MAX   512                 // 50 % of 1024 = loudest square wave
#define GLIDE_STEP_MS 5

static const char *TAG = "sound";
static QueueHandle_t q;
static volatile bool abort_flag;
static volatile uint8_t volume = 70;
static bool ready;

typedef struct { uint16_t f0, f1, ms; } tone_t;   // f0 == 0 means a rest

static const tone_t T_CHIME[]   = {{1319, 1319, 170}, {0, 0, 30}, {1047, 1047, 330}};
static const tone_t T_BUBBLE[]  = {{420, 1300, 70}, {0, 0, 45}, {520, 1500, 70}, {0, 0, 45}, {650, 1800, 90}};
static const tone_t T_BEEP[]    = {{2000, 2000, 110}, {0, 0, 90}, {2000, 2000, 110}};
static const tone_t T_MELODY[]  = {{1047, 1047, 120}, {0, 0, 20}, {1319, 1319, 120}, {0, 0, 20},
                                   {1568, 1568, 120}, {0, 0, 20}, {2093, 2093, 260}};
static const tone_t T_ALARM[]   = {{1800, 1800, 140}, {1200, 1200, 140}, {1800, 1800, 140}, {1200, 1200, 140},
                                   {1800, 1800, 140}, {1200, 1200, 140}};
static const tone_t T_HAPPY[]   = {{800, 1600, 90}, {0, 0, 30}, {1600, 2400, 110}};
static const tone_t T_STARTUP[] = {{600, 1800, 160}, {0, 0, 40}, {1800, 1800, 60}};

static const char *NAMES[SND_COUNT] = {"none", "chime", "bubble", "beep", "melody", "robot", "alarm", "happy", "startup"};

const char *sound_name(sound_t s) { return s < SND_COUNT ? NAMES[s] : "none"; }
sound_t sound_from_name(const char *n)
{
    if (!n) return SND_COUNT;
    for (int i = 0; i < SND_COUNT; i++) if (!strcmp(n, NAMES[i])) return (sound_t)i;
    return SND_COUNT;
}

static void out(uint32_t freq)
{
    if (!freq || !volume) {
        ledc_set_duty(SPK_MODE, SPK_CHAN, 0);
    } else {
        ledc_set_freq(SPK_MODE, SPK_TIMER, freq);
        ledc_set_duty(SPK_MODE, SPK_CHAN, (uint32_t)DUTY_MAX * volume / 100);
    }
    ledc_update_duty(SPK_MODE, SPK_CHAN);
}

// play one tone; returns false if aborted
static bool tone(uint16_t f0, uint16_t f1, uint16_t ms)
{
    if (f0 == 0 || f0 == f1) {
        out(f0);
        for (uint16_t t = 0; t < ms; t += GLIDE_STEP_MS) {
            if (abort_flag) return false;
            vTaskDelay(pdMS_TO_TICKS(GLIDE_STEP_MS));
        }
        return true;
    }
    for (uint16_t t = 0; t < ms; t += GLIDE_STEP_MS) {
        if (abort_flag) return false;
        out(f0 + (int32_t)(f1 - f0) * t / ms);
        vTaskDelay(pdMS_TO_TICKS(GLIDE_STEP_MS));
    }
    return true;
}

static void play_list(const tone_t *t, int n)
{
    for (int i = 0; i < n; i++) if (!tone(t[i].f0, t[i].f1, t[i].ms)) return;
}

static uint32_t rnd(uint32_t lo, uint32_t hi) { return lo + esp_random() % (hi - lo + 1); }

// robot babble: 5-9 "syllables" of beeps, glides and warbles
static void play_robot(void)
{
    int n = rnd(5, 9);
    for (int i = 0; i < n; i++) {
        uint16_t f = rnd(500, 2200);
        switch (esp_random() % 4) {
        case 0: if (!tone(f, f, rnd(40, 90))) return; break;                       // blip
        case 1: if (!tone(f, f * 3 / 2, rnd(60, 120))) return; break;              // question up
        case 2: if (!tone(f * 3 / 2, f, rnd(60, 120))) return; break;              // answer down
        default:                                                                   // warble
            for (int k = 0; k < 4; k++) if (!tone(k & 1 ? f * 13 / 10 : f, k & 1 ? f * 13 / 10 : f, 18)) return;
        }
        if (!tone(0, 0, rnd(15, 45))) return;
    }
}

#define PLAY(arr) play_list(arr, sizeof(arr) / sizeof(arr[0]))

static void sound_task(void *arg)
{
    uint8_t s;
    while (1) {
        if (xQueueReceive(q, &s, portMAX_DELAY) != pdTRUE) continue;
        abort_flag = false;
        switch ((sound_t)s) {
        case SND_CHIME:   PLAY(T_CHIME); break;
        case SND_BUBBLE:  PLAY(T_BUBBLE); break;
        case SND_BEEP:    PLAY(T_BEEP); break;
        case SND_MELODY:  PLAY(T_MELODY); break;
        case SND_ROBOT:   play_robot(); break;
        case SND_ALARM:   PLAY(T_ALARM); break;
        case SND_HAPPY:   PLAY(T_HAPPY); break;
        case SND_STARTUP: PLAY(T_STARTUP); break;
        default: break;
        }
        out(0);
        vTaskDelay(pdMS_TO_TICKS(120));   // small gap between queued sounds
    }
}

esp_err_t sound_init(int gpio)
{
    ledc_timer_config_t tc = {
        .speed_mode = SPK_MODE, .duty_resolution = SPK_RES, .timer_num = SPK_TIMER,
        .freq_hz = 2000, .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t e = ledc_timer_config(&tc);
    if (e != ESP_OK) return e;
    ledc_channel_config_t cc = {
        .gpio_num = gpio, .speed_mode = SPK_MODE, .channel = SPK_CHAN,
        .timer_sel = SPK_TIMER, .duty = 0, .hpoint = 0,
    };
    e = ledc_channel_config(&cc);
    if (e != ESP_OK) return e;
    q = xQueueCreate(6, sizeof(uint8_t));
    xTaskCreate(sound_task, "sound", 3072, NULL, 2, NULL);
    ready = true;
    ESP_LOGI(TAG, "speaker on GPIO %d", gpio);
    return ESP_OK;
}

void sound_set_volume(uint8_t p) { volume = p > 100 ? 100 : p; }

void sound_play(sound_t s)
{
    if (!ready || s == SND_NONE || s >= SND_COUNT) return;
    uint8_t v = s;
    xQueueSend(q, &v, 0);   // drop if the queue is full
}

void sound_stop(void)
{
    if (!ready) return;
    xQueueReset(q);
    abort_flag = true;
}
