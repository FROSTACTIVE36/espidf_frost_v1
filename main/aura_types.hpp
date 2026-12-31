#pragma once

#include <cstdint>

/*
 * FROST Aura emotive display: shared ids and card data.
 *
 * Ported from the "FROST Aura - Eyes & Reminder Expression Flow" design
 * spec: 17 eye expressions (5 moods + 12 reactions) and 10 static
 * reminder cards with today's numbers.
 */

enum class AuraExpr : uint8_t
{
    SETTLED = 0,
    REFROSTED,
    SLEEPY,
    SLUSHY,
    ASLEEP,
    ALERT,
    ASK,
    NUDGE,
    JOY,
    WINK,
    DROOP,
    GULP,
    LOOKUP,
    FOCUS,
    PEEK,
    CURIOUS,
    WAKE,
    COUNT
};

enum class AuraCard : uint8_t
{
    HYDRATION = 0,
    MEDICATION,
    EYE,
    STRETCH,
    WALK,
    MEDITATION,
    BOTTLE,
    HEALING,
    POMODORO,
    CUSTOM,
    COUNT
};

/* Title line of a card, from the config's text_* options. The defaults are the standard look. */
struct AuraTitleStyle
{
    uint16_t color = 0xFFFF;   // RGB565; 0xFFFF = the card's own title colour
    uint8_t align = 1;         // 0 left, 1 centre, 2 right
    uint16_t width = 0;        // px, 0 or too wide = as wide as the round screen allows
};

/* Numbers shown on a reminder card (today's progress). */
struct AuraCardStats
{
    uint16_t done;        // completed today for this habit
    uint16_t plan;        // planned today for this habit
    uint32_t ml;          // water today
    uint32_t goal_ml;     // daily water goal
    uint16_t streak;      // days in a row
    uint16_t week_min;    // meditation minutes this week
    uint16_t focus_min;   // focused minutes today
    uint16_t rinse_days;  // days since last bottle rinse
    uint8_t missed;       // reminders of this habit missed since its last acknowledge (status ring)
    int16_t hours_since;  // water: whole hours since the last drink today, -1 = none yet
};
