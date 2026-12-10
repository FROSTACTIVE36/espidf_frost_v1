// FROST Aqua - simple speaker driver (LEDC square-wave PWM on one GPIO)
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    SND_NONE = 0,
    SND_CHIME,      // ding-dong
    SND_BUBBLE,     // rising water bloops
    SND_BEEP,       // two plain beeps
    SND_MELODY,     // short rising tune
    SND_ROBOT,      // random robot babble
    SND_ALARM,      // urgent two-tone
    SND_HAPPY,      // acknowledge chirp
    SND_STARTUP,    // boot sweep
    SND_COUNT
} sound_t;

esp_err_t sound_init(int gpio);
void sound_set_volume(uint8_t percent);        // 0..100, 0 = silent
void sound_play(sound_t s);                    // queued, returns at once
void sound_stop(void);                         // stop current and queued sounds
const char *sound_name(sound_t s);
sound_t sound_from_name(const char *name);     // SND_COUNT if unknown
