#pragma once

/*
 * Shared SD card (FROST HW rev with the SD mux, schematic "Project_Frost").
 *
 * One micro-SD card is used by both the DFPlayer (audio playback) and the ESP32
 * (writing uploaded MP3 files). A relay mux (RL2, GPIO40) connects the card's
 * lines to one side at a time, and a relay (TR2, GPIO38) switches the card and
 * DFPlayer supply. Every switch follows the sequence of the hardware team's
 * transfer sketch: mux -> wait 500 ms -> power off 1 s -> power on.
 *
 * Only one side can use the card at a time: while the ESP32 owns it there is no
 * audio, and the DFPlayer must be re-initialised after the card comes back.
 */

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

enum class SdOwner : uint8_t
{
    DFPLAYER,  // card lines on the DFPlayer (default, needed for any sound)
    ESP32,     // card lines on the ESP32 SPI bus, mounted at SD_SHARE_MOUNT
};

constexpr const char* SD_SHARE_MOUNT = "/sdcard";

/* Early in app_main, before the audio player starts: power on, card on the DFPlayer. */
void sd_share_board_init();

/* Current owner of the card. */
SdOwner sd_share_owner();

/*
 * Give the card to the ESP32 and mount it (FAT) at SD_SHARE_MOUNT.
 * Stops playback first. Blocks for about 2 s. ESP_OK when mounted.
 */
esp_err_t sd_share_take_for_esp32();

/*
 * Unmount and give the card back to the DFPlayer (power cycled). The caller
 * re-initialises the player afterwards (audio_manager_resume_after_sd()).
 */
esp_err_t sd_share_return_to_dfplayer();

/*
 * SD card mutex (recursive). Every user of the mounted card (mount/unmount,
 * file writes, deletes, directory scans) holds it, so two tasks never talk to
 * the card at the same time. take/return/list lock it themselves.
 */
bool sd_share_lock(uint32_t timeout_ms);
void sd_share_unlock();

/* RAII guard: `SdLock lock(2000); if (!lock) ...` */
struct SdLock
{
    explicit SdLock(uint32_t timeout_ms) : held(sd_share_lock(timeout_ms)) {}
    ~SdLock() { if (held) sd_share_unlock(); }
    SdLock(const SdLock&) = delete;
    SdLock& operator=(const SdLock&) = delete;
    explicit operator bool() const { return held; }
    bool held;
};

/*
 * Non-blocking hand-over (millisecond deadlines, one step per call):
 *   mux switch -> 500 ms -> supply off -> 1000 ms -> supply on -> 500 ms ->
 *   mount (ESP32 side; up to 5 tries, 500 ms apart) -> done.
 * Call begin once, then poll from the owning task (every ~20 ms) until it
 * returns DONE or FAILED. The SD mutex is held from begin to the end.
 */
enum class SdHandover : uint8_t { BUSY, DONE, FAILED };
void sd_share_handover_begin(SdOwner to, uint64_t now_ms);
SdHandover sd_share_handover_poll(uint64_t now_ms);

/* Track numbers 1..9999 found as /mp3/NNNN.mp3 on the mounted card, comma separated. */
size_t sd_share_list_tracks(char* out, size_t out_size);
