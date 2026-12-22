#pragma once

#include <cstdint>

#include <cstddef>
#include "esp_err.h"

#define FROST_FIRMWARE_VERSION "1.1.6"
#define FROST_VERSION_JSON_URL "https://raw.githubusercontent.com/Jeevuppendra/frost-ota/refs/heads/main/version.json"
#define FROST_FIRMWARE_BIN_URL "https://github.com/Jeevuppendra/frost-ota/raw/refs/heads/main/firmware.bin"

esp_err_t ota_manager_init();
bool ota_manager_request_check();
bool ota_manager_request_start();
/** Join Wi-Fi and wait for the PC (FROST Console) to push a new image. */
bool ota_manager_request_receive();
bool ota_manager_request_cancel();
bool ota_manager_is_busy();

/*
 * FR-OTA-03: call every main-loop pass. A freshly updated image is confirmed
 * (rollback cancelled) after 60 s of continuous healthy running; if it crashes
 * or resets before that, the bootloader boots the previous image and E28 shows.
 */
void ota_manager_health_tick(uint64_t now_ms, bool healthy);
bool ota_manager_on_trial();
void ota_manager_get_status(char* output, std::size_t output_size);