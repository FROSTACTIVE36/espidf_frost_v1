#pragma once

/*
 * NFR-SEC-03: per-device developer key for the service bypass
 * (BLE DEV:ERRORS:OFF:<key> / DEV:ERRORS:ON:<key>).
 *
 * The key is no longer in the source or the build. It is written once per
 * board at the factory, over the USB cable only:
 *   FROST FACTORY DEVKEY SET <key>     16..64 letters/digits
 *   FROST FACTORY DEVKEY STATUS        -> FROST_DEVKEY: set | none
 *   FROST FACTORY DEVKEY CLEAR
 * Only a salted SHA-256 (device MAC + key) is kept, in NVS namespace
 * "frost_fact", so the key cannot be read back from the board. A board with
 * no key refuses every developer command (ERROR:DEV_DISABLED).
 */

bool dev_key_is_provisioned();
/* Constant-time check of a key typed in the app. */
bool dev_key_matches(const char* key);
/* FROST FACTORY DEVKEY ... from USB serial. True if the line was one. */
bool dev_key_handle_line(const char* line);
