#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/**
 * Function called when a complete JSON configuration
 * has been received.
 *
 * Return true when the JSON was parsed and applied.
 */
using bluetooth_json_handler_t =
    bool (*)(
        const char *json_text,
        size_t json_length
    );

/**
 * Initialize NimBLE and start advertising.
 *
 * json_handler will be called after:
 *
 * JSON_BEGIN
 * JSON_CHUNK:...
 * JSON_END
 */
esp_err_t bluetooth_init(
    bluetooth_json_handler_t json_handler
);

/**
 * Returns true after BLE initialization succeeds.
 */
bool bluetooth_is_initialized(void);

/** Apply the volume saved by SET VOLUME, if one exists. */
void bluetooth_restore_saved_volume(void);

/**
 * Returns true once when BLE has queued a bottle-calibration start request.
 * Call from the main application task; do not draw from the NimBLE host task.
 */
bool bluetooth_take_bottle_calibration_start_request(void);

/**
 * Returns true once when BLE has queued a bottle-calibration cancel request.
 * Call from the main application task.
 */
bool bluetooth_take_bottle_calibration_cancel_request(void);

/**
 * Returns the active BLE advertising name.
 *
 * The returned pointer remains owned by the Bluetooth module.
 */
const char *bluetooth_get_device_name(void);
bool bluetooth_take_bind_ok_request(void);
bool bluetooth_take_bind_reset_request(void);

/** REMINDER:ACK / REMINDER:SNOOZE, queued like a tap; consumed by app_main. */
bool bluetooth_take_reminder_ack_request(void);
bool bluetooth_take_reminder_snooze_request(void);
bool bluetooth_take_chakra_start_request(void);
/* FR-POM-03: cycles of an instant Pomodoro asked for by the app (0 = none), and a stop. */
int bluetooth_take_pomodoro_start_request(void);
bool bluetooth_take_pomodoro_stop_request(void);
/* FR-REM-04: a pause from the app (minutes 1..240, 0 = end it). */
bool bluetooth_take_pause_request(uint32_t* minutes);
/* Sadhana: SADHANA:START[:n] (*index = n, or -1 for the first enabled) and SADHANA:RESET. */
bool bluetooth_take_sadhana_start_request(int* index);
bool bluetooth_take_sadhana_reset_request(void);

/** Serial console bench path into the BLE command handler (logs "FROST_BLE: <status>"). */
void bluetooth_console_command(const char *command);

/** DND commands are queued by NimBLE and consumed by app_main. */
bool bluetooth_take_dnd_on_request(void);
bool bluetooth_take_dnd_off_request(void);

/** Authorized developer commands, consumed by app_main. */
bool bluetooth_take_service_bypass_on_request(void);
bool bluetooth_take_service_bypass_off_request(void);

/** Audio upload on: slow BLE link and slow advertising, so the Wi-Fi access point gets airtime. Off: normal. */
void bluetooth_set_upload_mode(bool on);

/** True only if NimBLE/controller initialization failed at boot. */
bool bluetooth_controller_init_failed(void);
