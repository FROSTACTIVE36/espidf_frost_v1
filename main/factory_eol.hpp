#pragma once

/*
 * End-of-line (EOL) production test commands, used by the FROST Console
 * "EOL test" page over the USB serial console. Every reply is one log line
 * starting with "FROST_EOL: ".
 *
 *   FROST EOL INFO                 identity: MACs, BLE name, firmware, chip, flash, PSRAM,
 *                                  factory scale factor, last stored EOL result
 *   FROST EOL HEALTH               scale / RTC / audio / BLE health flags
 *   FROST EOL DISPLAY <0..5>|OFF   0 red 1 green 2 blue 3 white 4 black 5 grid; OFF = normal screen
 *   FROST EOL AUDIO                play the welcome tone on the speaker
 *   FROST EOL IR                   raw dock/IR level
 *   FROST EOL RTC                  RTC time and health
 *   FROST EOL SCALE RAW            mean + spread of 16 raw HX711 samples
 *   FROST EOL SCALE TARE           remember the empty-dock raw value
 *   FROST EOL SCALE CAL <grams>    known weight on the dock: compute + save grams/raw-unit
 *                                  (refused when not steady, or when the load cell is reversed)
 *   FROST EOL SCALE CHECK <grams>  second known weight: grams read and error % (linearity)
 *   FROST EOL SCALE READ           grams on the dock with the current factor and tare
 *   FROST EOL RESULT <PASS|FAIL> <note>   stamp the result in NVS (frost_factory/eol)
 *   FROST EOL RESULT CLEAR         erase the stamped result
 *
 * SCALE TARE / CAL / READ answer "ERR SCALE stuck" when the HX711 value does
 * not move at all (not connected); SCALE RAW reports it as stuck=1.
 *
 * The device name is set with the existing BLE command over serial:
 *   FROST BLE DEVICE:NAME:SET:<name>   and read back with   FROST BLE DEVICE:GET
 */

/* Returns true when the line was an EOL command (handled or rejected). */
bool factory_eol_handle_line(const char* line);
