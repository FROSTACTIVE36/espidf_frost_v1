#pragma once

#include <cstdint>
#include "esp_err.h"

esp_err_t dfplayer_init(uint8_t volume = 20);

esp_err_t dfplayer_set_volume(uint8_t volume);
esp_err_t dfplayer_play_track(uint16_t track);
esp_err_t dfplayer_play_advertisement(uint16_t track);
/* Plays /NN/NNN.mp3 (command 0x0F): folder 1..99, track 1..255. */
esp_err_t dfplayer_play_folder_track(uint8_t folder, uint8_t track);
esp_err_t dfplayer_pause();
esp_err_t dfplayer_resume();
esp_err_t dfplayer_stop();

/*
 * Shared SD card: while the ESP32 owns the card (audio upload) play commands are
 * refused, and after the card comes back the module is re-initialised.
 */
void dfplayer_set_card_available(bool available);
bool dfplayer_card_available();
esp_err_t dfplayer_reconnect(uint8_t volume);

bool dfplayer_is_playing();
void dfplayer_update();
bool dfplayer_is_healthy();

/* FR-ERR-06, from the frames the module sends and its status replies. */
bool dfplayer_card_fault();    // E08: SD card missing or files not found
bool dfplayer_busy_stuck();    // E15: BUSY pin does not follow the module
