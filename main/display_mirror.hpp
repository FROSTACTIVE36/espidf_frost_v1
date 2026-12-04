#pragma once

#include <cstdint>

/*
 * Live mirror of the round display for the FROST console.
 *
 * The console asks for it over the serial console:
 *   FROST MIRROR ON [fps] [scale]   start (or renew) streaming; fps 1-8 (default 4),
 *                                   scale 1 = 240x240, 2 = 120x120 (default), 3 = 80x80.
 *                                   A stream stops on its own 30 s after the last ON.
 *   FROST MIRROR OFF                stop
 *   FROST MIRROR SNAP               send one frame now
 *
 * Each frame goes out as short lines (PackBits RLE of RGB565, base64):
 *   FMIR F <seq> <w> <h> <bytes> <crc32>
 *   FMIR D <seq> <offset> <base64 of up to 144 bytes>
 *   FMIR E <seq>
 */

/* Called once by display_init with the full-screen sprite (raw, byte-swapped RGB565). */
void display_mirror_attach(const uint16_t* frame, int width, int height);

/* Called by the display right after each frame is pushed to the panel. */
void display_mirror_frame_presented();

/* Serial console line handler. Returns false if the line is not a mirror command. */
bool display_mirror_handle_line(const char* line);
