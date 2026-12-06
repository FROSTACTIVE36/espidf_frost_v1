#pragma once

#include <cstdint>

/*
 * FROST development/demo mode.
 *
 * The feature is intentionally self-contained. Production builds can disable
 * all entry points from main.cpp with:
 *
 *     #define FROST_ENABLE_DEMO_MODE 0
 */

void demo_mode_init();

/*
 * Graphics gallery: shows every screen the display can draw, one after the
 * other, once, without audio. Logs "FROST_DEMO: Gallery i/N: <name>".
 */
void demo_mode_start_gallery();
bool demo_mode_gallery_active();

/*
 * Full journey smoke test: every reminder card (hydration at each water
 * level), four reminders start to finish, then every eye expression (live
 * versions when loaded). Once, no audio. Logs "FROST_DEMO: Journey i/N: ...".
 */
void demo_mode_start_journey();

/*
 * Demo requests from other tasks (serial console, BLE). They only set a flag;
 * the main loop applies them with demo_mode_take_request(), so the display is
 * only ever drawn from the main loop.
 */
enum class DemoRequest : uint8_t
{
    NONE = 0,
    START_REMINDERS,
    START_GALLERY,
    STOP,
    START_JOURNEY,
    PLAY_LIVE,  // play the live expression chosen with demo_mode_request_live()
    EOL_PATTERN // hold the EOL test pattern chosen with demo_mode_request_pattern()
};

void demo_mode_request(DemoRequest request);
DemoRequest demo_mode_take_request();

/* Ask the main loop to loop one live expression (aura_live.hpp index). */
void demo_mode_request_live(int index);
/* Main loop only: start the requested live expression. */
void demo_mode_play_live();
void demo_mode_request_pattern(int pattern);
void demo_mode_show_pattern();

/*
 * Reads lines from the serial console and turns these into requests:
 *   FROST DEMO GALLERY   FROST DEMO JOURNEY   FROST DEMO START   FROST DEMO STOP
 * and the FROST ANIM transfer/play commands (aura_live.hpp).
 */
void demo_mode_start_console_listener();
void demo_mode_start();
void demo_mode_stop();
void demo_mode_update();
bool demo_mode_is_active();
