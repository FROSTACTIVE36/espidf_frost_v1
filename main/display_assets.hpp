#pragma once

/*
 * Full-screen RGB565 pictures, kept zlib-compressed in flash (images/display_assets_z.h,
 * made by tools/compress_display_assets.py) and inflated once into PSRAM on first use.
 *
 * display_asset() returns the RGB565 pixels exactly as the old uncompressed arrays held them
 * (same byte order, drawn with setSwapBytes(true)), or nullptr if PSRAM or the data fails.
 * Every inflate is checked against the CRC-32 of the original array.
 */
#include <cstdint>

#include "images/display_assets_z.h"

const uint16_t* display_asset(DisplayAsset asset);

/* Free a picture that is not needed again soon (the boot logo). */
void display_asset_release(DisplayAsset asset);
