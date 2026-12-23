#pragma once

/*
 * FR-ERR-06: decides when the parts Aura cannot test directly are at fault.
 * Pure logic, no ESP-IDF or hardware calls, so the host tests cover it
 * (test/host/test_fault_detect.cpp). The callers raise the codes.
 *
 *   DfFrameParser + SdCardCheck   E08  audio SD card missing or files not found
 *   BusyLineCheck                 E15  DFPlayer BUSY line stuck
 *   DockCheck                     E10  dock sensor stuck, E34 sensor and scale disagree
 */

#include <cstdint>

/* Finds valid 10-byte DFPlayer frames in the bytes from the module. */
class DfFrameParser
{
public:
    /* True when this byte completed a valid frame; command and parameter are set. */
    bool push(uint8_t byte, uint8_t& command, uint16_t& parameter);

private:
    uint8_t frame_[10] = {};
    uint8_t used_ = 0;
};

class SdCardCheck
{
public:
    /* Every frame from the module except our own status query replies. */
    void on_frame(uint8_t command, uint16_t parameter);
    /* Something is playing from the card, so the card works. */
    void on_playing();
    /* The card went to the ESP32 or came back: start again. */
    void reset();
    bool fault() const { return fault_; }

private:
    bool fault_ = false;
    uint8_t not_found_ = 0;   // files not found in a row
};

class BusyLineCheck
{
public:
    /* One health check: what the module says it does, and what its BUSY pin says. */
    void sample(bool status_playing, bool busy_playing);
    void reset();
    bool fault() const { return fault_; }

private:
    bool seen_playing_ = false;
    bool seen_idle_ = false;
    uint8_t disagree_ = 0;
    bool fault_ = false;
};

struct DockSample
{
    bool ir_docked = false;    // dock sensor, filtered
    uint32_t ir_edges = 0;     // changes of the raw sensor level since boot
    float weight_g = 0.0f;     // weight on the dock now
    float empty_bottle_g = 0.0f;   // from the bottle setup
};

class DockCheck
{
public:
    /* One sample every few seconds, only with a learned bottle and a healthy scale. */
    void sample(const DockSample& s, uint64_t now_ms);
    /* No usable weight (bottle setup, scale fault, no bottle learned). */
    void reset();
    bool sensor_stuck() const { return stuck_; }     // E10
    bool mismatch() const { return mismatch_; }      // E34

private:
    enum class Load : uint8_t { UNKNOWN, ABSENT, PRESENT };
    bool have_previous_ = false;
    float previous_g_ = 0.0f;
    uint32_t edges_ = 0;
    Load load_ = Load::UNKNOWN;
    uint8_t load_changes_ = 0;       // bottle lifts and returns the sensor did not see
    bool disagreeing_ = false;
    uint64_t disagree_since_ms_ = 0;
    bool stuck_ = false;
    bool mismatch_ = false;
};
