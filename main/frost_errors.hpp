#pragma once

/*
 * FROST Aura error codes (catalogue approved by Raj 2026-12-08).
 * Full table with cause / acknowledge / clear: docs/ERROR_CODES.md
 *
 *   E01-E15 hardware, E20-E29 software, E30-E36 mechanical, E40-E47 app & connection.
 *
 * How a code is shown:
 *   STOP   full red screen, normal use stops until the cause is gone (or restart/service)
 *   BADGE  small amber code on the home screen; reminders keep working
 *   TOAST  code shown for 5 s, then the device carries on
 *   APP    reported to the app / Console only (BLE ERRORS:GET, serial FROST ERR LIST)
 *
 * Every raise is logged on serial as "FROST_ERR: RAISE Exx ..." and kept in a
 * 20-entry log in NVS (namespace frost_err) that survives reboots.
 *
 * Commands
 *   BLE (also USB serial as FROST BLE ...):
 *     ERRORS:GET        active codes + last log entries   -> OK:ERRORS:active=03,30;log=...
 *     ERRORS:ACK        acknowledge badges/toasts (hide until raised again)
 *     ERRORS:CLEAR_LOG  erase the NVS log
 *   USB serial (bench / Console):
 *     FROST ERR LIST | ACK | CLEARLOG | RAISE <n> | CLEAR <n>
 *
 * Module switches (bench boards without every part fitted): an "off" module's
 * errors are ignored: not raised, not shown, not logged. Saved in NVS.
 *   USB serial: FROST MOD LIST | OFF <module> | ON <module> | ALL ON
 *   BLE:        MODULES:GET | MODULES:OFF:<module> | MODULES:ON:<module>
 *   Reply:      FROST_ERR: MODULES off=SCALE,RTC (or off=none)
 *   Modules: SCALE RTC AUDIO SD WIFI BLE IR DISPLAY OTA USB SERIAL
 */

#include <cstddef>
#include <cstdint>

enum class ErrClass : uint8_t { STOP, BADGE, TOAST, APP };

namespace err
{
/* Hardware */
constexpr uint8_t SCALE_FAIL = 1;
constexpr uint8_t RTC_MISSING = 2;
constexpr uint8_t AUDIO_NO_REPLY = 3;
constexpr uint8_t WIFI_RADIO = 4;
constexpr uint8_t BT_RADIO = 5;
constexpr uint8_t RTC_TIME_INVALID = 6;
constexpr uint8_t RTC_POWER_LOST = 7;
constexpr uint8_t SD_CARD = 8;
constexpr uint8_t DISPLAY_FAIL = 9;
constexpr uint8_t IR_STUCK = 10;
constexpr uint8_t PSRAM_FAIL = 11;
constexpr uint8_t NVS_ERASED = 12;
constexpr uint8_t BROWNOUT = 13;
constexpr uint8_t SCALE_OVERLOAD = 14;
constexpr uint8_t AUDIO_BUSY_STUCK = 15;
/* Software */
constexpr uint8_t CRASH_RECOVERED = 20;
constexpr uint8_t CRASH_LOOP = 21;
constexpr uint8_t LOW_MEMORY = 22;
constexpr uint8_t STACK_LOW = 23;
constexpr uint8_t CONFIG_CORRUPT = 24;
constexpr uint8_t CONFIG_TOO_NEW = 25;
constexpr uint8_t STATS_STORAGE = 26;
constexpr uint8_t OTA_FAILED = 27;
constexpr uint8_t OTA_ROLLED_BACK = 28;
constexpr uint8_t ANIM_INVALID = 29;
/* Mechanical */
constexpr uint8_t BOTTLE_NOT_CALIBRATED = 30;
constexpr uint8_t CALIBRATION_FAILED = 31;
constexpr uint8_t WEIGHT_NOT_SETTLED = 32;
constexpr uint8_t BOTTLE_OUT_OF_RANGE = 33;
constexpr uint8_t DOCK_MISMATCH = 34;
constexpr uint8_t TARE_DRIFT = 35;
constexpr uint8_t WEIGHT_MOVING = 36;
/* App and connection */
constexpr uint8_t NOT_PAIRED = 40;
constexpr uint8_t SYNC_FAILED = 41;
constexpr uint8_t WIFI_JOIN = 42;
constexpr uint8_t OTA_SERVER = 43;
constexpr uint8_t PROTOCOL_MISMATCH = 44;
constexpr uint8_t DEV_REFUSED = 45;
constexpr uint8_t STATS_NOT_READY = 46;
constexpr uint8_t TIME_SYNC = 47;
}

struct ErrInfo
{
    uint8_t code;
    ErrClass cls;
    const char* title;    /* <= 16 chars, shown under the code on the display */
    const char* action;   /* <= 22 chars, what to do, shown on STOP screens */
};

/* Call once after nvs_flash_init(). Reads the reset reason (E13/E20/E21/E28). */
void errors_init();

/* Raise / clear an error. Safe from any task. detail may be nullptr. */
void errors_raise(uint8_t code, const char* detail = nullptr);
void errors_clear(uint8_t code);
/* Raise when cond is true, clear when false. */
void errors_set(uint8_t code, bool cond, const char* detail = nullptr);
bool errors_is_active(uint8_t code);

const ErrInfo* errors_info(uint8_t code);

/* Highest-priority (lowest code) active STOP error, 0 if none. */
uint8_t errors_top_stop();
/* Lowest active, un-acknowledged BADGE code, 0 if none. */
uint8_t errors_top_badge();
/* A TOAST raised since the last call, 0 if none. */
uint8_t errors_take_toast();
/* Hide current badges/toasts until they are raised again. */
void errors_ack();

/* Module switches (see above). */
bool errors_module_ignored_for(uint8_t code);
void errors_format_modules(char* out, std::size_t out_size);

/* "active=03,30" style list into out. */
void errors_format_active(char* out, std::size_t out_size);

/* ERRORS:GET / ACK / CLEAR_LOG from BLE. Returns true if cmd was one of them; reply filled. */
bool errors_handle_ble(const char* cmd, char* reply, std::size_t reply_size);
/* FROST ERR ... from USB serial. Returns true if the line was one. */
bool errors_handle_line(const char* line);

/* Map a BLE "ERROR:..." status to an app/connection code and raise it (bluetooth.cpp hook). */
void errors_from_ble_status(const char* status);
