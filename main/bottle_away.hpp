#pragma once

#include <cstdint>

/*
 * Bottle away from the dock (FR-HYD-15)
 *
 * Bottle off the dock for 45 min: a gentle island notification (no sound, no full-screen card) that
 * stays for 2 min. It shows again once every 15 min until the bottle is back; docking clears it.
 *
 * Another notification (volume, Bluetooth) may cover the prompt; it comes back for the rest of its
 * 2 min. While the screen is not free (a reminder card, calibration, OTA...) the prompt is hidden and
 * its 2 min are paused, so it never covers a card. A prompt that comes due then waits, and the next
 * one follows 15 min after it really showed.
 */

#ifdef FROST_BOTTLE_AWAY_FAST
// Bench builds only: seconds instead of minutes, to test the flow quickly.
inline constexpr uint64_t BOTTLE_AWAY_UNIT_MS = 1000ULL;
inline constexpr uint64_t BOTTLE_AWAY_SHOW_MS = 10 * 1000ULL;                 // long enough to read, shorter than the repeat
#else
inline constexpr uint64_t BOTTLE_AWAY_UNIT_MS = 60ULL * 1000ULL;
inline constexpr uint64_t BOTTLE_AWAY_SHOW_MS = 2 * BOTTLE_AWAY_UNIT_MS;      // each prompt stays this long
#endif
inline constexpr uint64_t BOTTLE_AWAY_PROMPT_MS = 45 * BOTTLE_AWAY_UNIT_MS;   // first prompt after this long off the dock
inline constexpr uint64_t BOTTLE_AWAY_REPEAT_MS = 15 * BOTTLE_AWAY_UNIT_MS;   // then once every this long while still away
inline constexpr const char* BOTTLE_AWAY_TEXT = "No bottle on dock";

/*
 * Call on every main loop pass once the dock state is known.
 * screen_free: the prompt may show now (home clock or Pomodoro).
 */
void bottle_away_update(uint64_t now_ms, bool docked, bool screen_free);
