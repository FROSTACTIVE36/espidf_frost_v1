#include "fault_detect.hpp"

#include <algorithm>
#include <cmath>

/* ------------------------------------------------------------------ DFPlayer frames */

bool DfFrameParser::push(uint8_t byte, uint8_t& command, uint16_t& parameter)
{
    if (used_ == 0 && byte != 0x7E) return false;
    frame_[used_++] = byte;
    if (used_ < sizeof(frame_)) return false;
    used_ = 0;

    uint16_t sum = 0;
    for (int i = 1; i <= 6; ++i) sum = static_cast<uint16_t>(sum + frame_[i]);
    const uint16_t expected = static_cast<uint16_t>(0U - sum);
    const uint16_t received = static_cast<uint16_t>((frame_[7] << 8) | frame_[8]);
    if (frame_[1] != 0xFF || frame_[2] != 0x06 || frame_[9] != 0xEF || received != expected)
    {
        if (byte == 0x7E)   // the last byte may start the next frame
        {
            frame_[0] = byte;
            used_ = 1;
        }
        return false;
    }
    command = frame_[3];
    parameter = static_cast<uint16_t>((frame_[5] << 8) | frame_[6]);
    return true;
}

/* ------------------------------------------------------------------ E08 */

namespace
{
constexpr uint8_t DF_CARD_INSERTED = 0x3A;
constexpr uint8_t DF_CARD_REMOVED = 0x3B;
constexpr uint8_t DF_TRACK_FINISHED = 0x3D;
constexpr uint8_t DF_ONLINE = 0x3F;
constexpr uint8_t DF_ERROR = 0x40;
constexpr uint16_t DEVICE_TF = 0x02;           // bit in the 0x3A, 0x3B and 0x3F parameters
constexpr uint16_t DF_ERR_NO_CARD = 1;         // busy, or no card to play from
constexpr uint16_t DF_ERR_OUT_OF_RANGE = 5;    // track number not on the card
constexpr uint16_t DF_ERR_NOT_FOUND = 6;
constexpr uint16_t DF_ERR_CARD_READ = 8;
/* One error can be a voice prompt that falls back to its tone; two in a row is a fault. */
constexpr uint8_t NOT_FOUND_LIMIT = 2;
}

void SdCardCheck::on_frame(uint8_t command, uint16_t parameter)
{
    switch (command)
    {
        case DF_CARD_REMOVED:
            if (parameter & DEVICE_TF) fault_ = true;
            break;
        case DF_CARD_INSERTED:
            if (parameter & DEVICE_TF) reset();
            break;
        case DF_TRACK_FINISHED:
            reset();
            break;
        case DF_ONLINE:
            if (parameter & DEVICE_TF) reset();
            else if (parameter != 0) fault_ = true;   // started from another device: no SD card
            break;
        case DF_ERROR:
            if (parameter == DF_ERR_CARD_READ) fault_ = true;
            else if (parameter == DF_ERR_NOT_FOUND || parameter == DF_ERR_OUT_OF_RANGE || parameter == DF_ERR_NO_CARD)
            {
                if (not_found_ < NOT_FOUND_LIMIT) ++not_found_;
                if (not_found_ >= NOT_FOUND_LIMIT) fault_ = true;
            }
            break;
        default:
            break;
    }
}

void SdCardCheck::on_playing()
{
    reset();
}

void SdCardCheck::reset()
{
    fault_ = false;
    not_found_ = 0;
}

/* ------------------------------------------------------------------ E15 */

namespace
{
constexpr uint8_t BUSY_DISAGREE_LIMIT = 6;   // 30 s at one health check every 5 s
}

void BusyLineCheck::sample(bool status_playing, bool busy_playing)
{
    if (status_playing) seen_playing_ = true;
    else seen_idle_ = true;

    if (status_playing == busy_playing)
    {
        disagree_ = 0;
        fault_ = false;
        return;
    }
    if (disagree_ < BUSY_DISAGREE_LIMIT) ++disagree_;
    /* Some modules always report the same status; trust it only once it has changed. */
    if (disagree_ >= BUSY_DISAGREE_LIMIT && seen_playing_ && seen_idle_) fault_ = true;
}

void BusyLineCheck::reset()
{
    disagree_ = 0;
    fault_ = false;
}

/* ------------------------------------------------------------------ E10 and E34 */

namespace
{
constexpr float PRESENT_PART = 0.7f;            // of the empty bottle: a bottle is on the dock
constexpr float ABSENT_PART = 0.3f;             // below this: no bottle on the dock
constexpr float STEADY_MIN_G = 5.0f;            // two samples closer than this are steady
constexpr uint64_t MISMATCH_MS = 60 * 1000;
constexpr uint8_t STUCK_LOAD_CHANGES = 4;       // two full lifts and returns
}

void DockCheck::sample(const DockSample& s, uint64_t now_ms)
{
    if (s.empty_bottle_g <= 0.0f)
    {
        reset();
        return;
    }

    if (s.ir_edges != edges_)
    {
        edges_ = s.ir_edges;   // the sensor moved: it is not stuck
        load_changes_ = 0;
        stuck_ = false;
    }

    const bool steady = have_previous_ &&
        std::fabs(s.weight_g - previous_g_) <= std::max(STEADY_MIN_G, s.empty_bottle_g * 0.03f);
    previous_g_ = s.weight_g;
    have_previous_ = true;
    if (!steady) return;

    Load now = Load::UNKNOWN;
    if (s.weight_g >= s.empty_bottle_g * PRESENT_PART) now = Load::PRESENT;
    else if (s.weight_g <= s.empty_bottle_g * ABSENT_PART) now = Load::ABSENT;

    if (now != Load::UNKNOWN)
    {
        if (load_ != Load::UNKNOWN && now != load_ && load_changes_ < STUCK_LOAD_CHANGES) ++load_changes_;
        load_ = now;
        if (load_changes_ >= STUCK_LOAD_CHANGES) stuck_ = true;
    }

    const bool disagree = (now == Load::PRESENT && !s.ir_docked) || (now == Load::ABSENT && s.ir_docked);
    if (!disagree)
    {
        disagreeing_ = false;
        mismatch_ = false;
        return;
    }
    if (!disagreeing_)
    {
        disagreeing_ = true;
        disagree_since_ms_ = now_ms;
    }
    /* A stuck sensor explains the disagreement: show that code only. */
    mismatch_ = !stuck_ && now_ms - disagree_since_ms_ >= MISMATCH_MS;
}

void DockCheck::reset()
{
    const uint32_t edges = edges_;
    *this = DockCheck{};
    edges_ = edges;
}
