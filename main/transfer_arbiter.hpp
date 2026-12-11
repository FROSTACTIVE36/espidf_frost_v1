#pragma once

/*
 * OTA and audio upload never run at the same time: both need Wi-Fi, the
 * display's progress arc and most of the CPU. One owner at a time.
 *
 * Priority: OTA (1) before audio upload (2). An OTA request that finds an
 * audio upload running asks it to stop (a file being received may finish
 * first) and starts once the upload has handed the SD card back. An audio
 * upload request during OTA is refused (AUDIO_UPLOAD_ERROR:OTA_BUSY).
 */

#include <atomic>
#include <cstdint>

enum class TransferOwner : uint8_t
{
    NONE,
    OTA,
    AUDIO,
};

inline std::atomic<uint8_t> transfer_owner_value{static_cast<uint8_t>(TransferOwner::NONE)};

/* Takes ownership if nobody holds it (or `who` already does). */
inline bool transfer_claim(TransferOwner who)
{
    uint8_t expected = static_cast<uint8_t>(TransferOwner::NONE);
    if (transfer_owner_value.compare_exchange_strong(expected, static_cast<uint8_t>(who))) return true;
    return expected == static_cast<uint8_t>(who);
}

inline void transfer_release(TransferOwner who)
{
    uint8_t expected = static_cast<uint8_t>(who);
    transfer_owner_value.compare_exchange_strong(expected, static_cast<uint8_t>(TransferOwner::NONE));
}

inline TransferOwner transfer_owner()
{
    return static_cast<TransferOwner>(transfer_owner_value.load());
}
