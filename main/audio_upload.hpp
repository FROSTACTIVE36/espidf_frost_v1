#pragma once

/*
 * Audio upload: the app sends MP3 files over Wi-Fi to the shared SD card, and the
 * DFPlayer plays them by number (/mp3/NNNN.mp3, command 0x12).
 *
 * Flow (docs: "Requirements for App Developer - Wireless Audio Upload"):
 *   BLE AUDIO:UPLOAD_START -> sound stops, card goes to the ESP32 (sd_share),
 *   Wi-Fi access point FROST_Audio starts, HTTP server on 192.168.4.1.
 *   The app POSTs multipart/form-data, field "audio", file named NNNN.mp3,
 *   to http://192.168.4.1/upload (one file per request, one request at a time).
 *   BLE AUDIO:UPLOAD_STOP, or 2 minutes without an upload, ends it: the card goes
 *   back to the DFPlayer and sound works again.
 *
 * The device keeps no user or track bookkeeping; the app owns track numbers.
 * Status replies are read with AUDIO:UPLOAD_STATUS (BLE status characteristic).
 */

#include <cstddef>
#include <cstdint>

enum class AudioUploadMode : uint8_t
{
    AUTO,          // home Wi-Fi when it connects, else the FROST_Audio access point
    HOME,          // home Wi-Fi only (same network as the phone)
    ACCESS_POINT,  // FROST_Audio access point only
};

/* From BLE (any task): queue a start / stop. False when not possible right now. */
bool audio_upload_request_start(AudioUploadMode mode = AudioUploadMode::AUTO);
bool audio_upload_request_stop();

/* From app_main's loop: performs queued starts/stops and the idle timeout. */
void audio_upload_service();

/* True from start until the card is back on the DFPlayer. */
bool audio_upload_is_active();

/* Upload mode or a track scan is running (the card is away from the DFPlayer): the display and reminders wait. */
bool audio_upload_is_busy();

/* Upload mode or a track scan is running (the card is away from the DFPlayer): the display and reminders wait. */
bool audio_upload_is_busy();

/*
 * Status line for BLE, one of:
 *   AUDIO_UPLOAD_IDLE, AUDIO_UPLOAD_STARTED, AUDIO_UPLOAD_READY ssid=.. ip=..,
 *   AUDIO_UPLOAD_BUSY, AUDIO_UPLOAD_OK:NNNN.mp3, AUDIO_UPLOAD_STOPPING,
 *   AUDIO_UPLOAD_STOPPED, AUDIO_UPLOAD_ERROR:<reason>
 */
void audio_upload_get_status(char* out, size_t out_size);

/* Delete /mp3/NNNN.mp3 (1000..9999) while the upload mode has the card.
 * 0 = deleted, 1 = not found, 2 = outside the user range, 3 = upload mode not active / busy. */
int audio_upload_delete_track(int n);

/* AUDIO:LIST_TRACKS reply: "TRACKS_MAX:<highest user track 1000..9999, 0 = none> count=<n> next=<n>",
 * or AUDIO_TRACKS_SCANNING while the card is being read. */
void audio_upload_track_summary(char* out, size_t out_size);

/* Comma-separated track numbers on the card (AUDIO:LIST_TRACKS_ALL, used by the PC Console). */
void audio_upload_list_tracks(char* out, size_t out_size, int first = 1);
