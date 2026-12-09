#pragma once

/*
 * Steady-weight detector shared by drink tracking, bottle setup and
 * auto-zero. Samples are kept by time, not count, so the result does not
 * depend on the HX711 rate (10 or 80 SPS):
 *   - the window holds the samples of the last window_ms;
 *   - spread = trimmed (10 % each end) max - min within the window;
 *   - drift = change of the window mean over at least 1 s;
 *   - steady once spread <= max_range_g and drift <= max_drift_g have
 *     both held for required_ms.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>

struct StableWindow
{
    static constexpr std::size_t CAP = 128;   // 80 SPS x 1.6 s
    static constexpr uint32_t DRIFT_SPAN_MS = 1000;

    float value[CAP] = {};
    uint64_t at_ms[CAP] = {};
    std::size_t count = 0;
    std::size_t head = 0;   // next slot

    float ref_mean = 0.0f;
    uint64_t ref_ms = 0;
    bool ref_valid = false;
    bool drift_checked = false;
    bool drift_ok = false;
    uint64_t stable_since_ms = 0;

    float last_mean = 0.0f;
    float last_range = 0.0f;
    float last_drift = 0.0f;

    void reset()
    {
        count = 0;
        head = 0;
        ref_valid = false;
        drift_checked = false;
        drift_ok = false;
        stable_since_ms = 0;
        last_mean = last_range = last_drift = 0.0f;
    }

    /* Adds one sample; true (and mean in out) once the weight has been steady for required_ms. */
    bool add(float v, uint64_t now, uint32_t window_ms, float max_range_g, float max_drift_g,
             uint32_t required_ms, float& out)
    {
        value[head] = v;
        at_ms[head] = now;
        head = (head + 1) % CAP;
        if (count < CAP) ++count;

        // Drop samples older than the window.
        while (count > 1)
        {
            const std::size_t oldest = (head + CAP - count) % CAP;
            if (now - at_ms[oldest] <= window_ms) break;
            --count;
        }
        const std::size_t oldest = (head + CAP - count) % CAP;
        if (count < 5 || now - at_ms[oldest] < window_ms * 8 / 10)
        {
            return false;   // window not yet full in time
        }

        float sorted[CAP];
        for (std::size_t i = 0; i < count; ++i) sorted[i] = value[(oldest + i) % CAP];
        std::sort(sorted, sorted + count);
        const std::size_t trim = count / 10;
        double sum = 0.0;
        for (std::size_t i = trim; i < count - trim; ++i) sum += sorted[i];
        last_mean = static_cast<float>(sum / static_cast<double>(count - 2 * trim));
        last_range = sorted[count - trim - 1] - sorted[trim];

        if (!ref_valid)
        {
            ref_mean = last_mean;
            ref_ms = now;
            ref_valid = true;
        }
        else if (now - ref_ms >= DRIFT_SPAN_MS)
        {
            last_drift = last_mean > ref_mean ? last_mean - ref_mean : ref_mean - last_mean;
            drift_ok = last_drift <= max_drift_g;
            drift_checked = true;
            ref_mean = last_mean;
            ref_ms = now;
        }

        if (last_range > max_range_g || (drift_checked && !drift_ok))
        {
            stable_since_ms = 0;
            return false;
        }
        if (!drift_checked)
        {
            return false;
        }
        if (stable_since_ms == 0)
        {
            stable_since_ms = now;
        }
        if (now - stable_since_ms < required_ms)
        {
            return false;
        }
        out = last_mean;
        return true;
    }
};
