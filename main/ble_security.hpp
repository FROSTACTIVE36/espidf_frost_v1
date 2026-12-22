#pragma once

/*
 * NFR-SEC-01: BLE link security.
 *
 * The board bonds with "Just Works" pairing (no code to type; LE Secure
 * Connections, keys kept in NVS). Commands that only read are accepted on
 * any link. Every command that changes settings or state needs an encrypted
 * link: on a plain link the board replies ERROR:NOT_ENCRYPTED and asks the
 * phone to pair; the app sends the command again once pairing is done.
 *
 * USB serial (FROST BLE <cmd>) is a local cable and is not checked.
 */

/* True for commands that only read state (allowed without encryption). */
bool ble_command_is_read_only(const char* command);
