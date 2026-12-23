#pragma once

#include <cstdint>
#include <ctime>
#include "pomodoro.hpp"
#include "aura_types.hpp"
#include "reminder_types.hpp"

bool display_init();
/* Main loop, every pass: keeps the action log island animating over any screen, and removes it when it
 * closes. allowed=false (onboarding) keeps it off. */
void display_island_tick(bool allowed);

void display_clear(
    uint16_t color
);

void display_show_frost_logo();
void display_show_service_error(uint8_t error_number);

/* EOL station: 0 red, 1 green, 2 blue, 3 white, 4 black, 5 grid. */
void display_show_test_pattern(uint8_t pattern);

void display_show_hydration_reminder();
void display_show_stretch_reminder();
void display_show_eye_reminder();
void display_show_walk_reminder();
void display_show_bottle_clean_reminder();

void display_show_meditation_reminder();

/* Temporary Chakra habit: chakra screen (0 Muladhara .. 6 Sahasrara) with the breathing ring.
 * breath = breaths done on this chakra, total = 7 or 21, p = 0..1 through the inhale / exhale. */
void display_show_chakra(int chakra, int breath, int total, bool inhale, float p);
/* Chakra session intro picture, full screen; fade 0..1 cross-fades into the Muladhara picture. */
void display_show_chakra_intro(float fade);
/* 30 s rest between two chakras: "Rest", a countdown and the next chakra's name; the ring empties. */
void display_show_chakra_rest(int next_chakra, uint32_t left_ms, uint32_t rest_ms);
/* Sadhana screen: picture (SADHANA_PICTURE_NAMES index), label, "DAY day/streak_days" at the top,
 * the session ring at p (0..1), and a bottom island with "count / total", or with note1 (and note2)
 * instead: the short ready / paused text. Keep notes to the lengths tools/text_fit_check.py allows. */
void display_show_sadhana(int picture, const char* label, int day, int streak_days, int count, int total, float p,
                          const char* note1 = nullptr, const char* note2 = nullptr);
/* Sadhana intro picture ("intro": true): fade > 0 cross-fades it into the session picture. */
void display_show_sadhana_intro(int picture, float fade);
/* Free the chakra pictures after a session. */
void display_chakra_end();

void display_show_medication_reminder(
    const char* label,
    int16_t text_x,
    int16_t text_y,
    uint8_t text_size,
    uint16_t text_color,
    uint8_t text_align,
    uint16_t text_width
);

void display_show_custom_reminder(
    const char* label,
    int16_t text_x,
    int16_t text_y,
    uint8_t text_size,
    uint16_t text_color,
    uint8_t text_align,
    uint16_t text_width
);

void display_show_home_clock(
    time_t current_time
);

/*
 * Home screen (portal "Home screen"): time, water today as dots and ring,
 * next reminder pill, DND moon. display_show_home_clock() fills this from the
 * live clock, consumption tracker and reminder engine; the demo journey
 * passes sample states.
 */
struct HomeScreenState
{
    time_t now = 0;
    uint32_t ml = 0;
    uint32_t goal_ml = 0;
    bool almost_empty = false;
    bool water_known = false;        // bottle calibrated and a goal set: the pill may show water today
    static constexpr int MAX_DOTS = 24;
    uint8_t dot_count = 0;           // reminders scheduled today, by time (0 = dots from the water goal)
    ReminderType dot_type[MAX_DOTS] = {};
    bool dot_done[MAX_DOTS] = {};    // acknowledged today
    bool dnd = false;
    std::time_t last_drink = 0;      // 0 = no drink yet today
    unsigned missed = 0;             // water reminders missed since the last drink
    bool has_next = false;
    ReminderType next_type = ReminderType::HYDRATION;
    time_t next_due = 0;
    char next_label[REMINDER_LABEL_LENGTH] = {};
};
void display_show_home(const HomeScreenState& state);

/*
 * Good morning greeting (portal "Home screen" -> Good morning): sunrise,
 * clouds, "Good morning", the live time and a line for the weekday.
 * t_ms = ms since the greeting started; call every ~40 ms for 8 s.
 */
void display_show_morning_greeting(time_t now, uint32_t t_ms);
/* FR-POM-05/06: island = one short line for the bottom island ("Lift to start"), heading = a
 * heading in place of FOCUS / BREAK ("PAUSED"); nullptr for neither. */
void display_show_pomodoro_focus(
    uint32_t remaining_seconds,
    uint32_t total_seconds,
    const PomodoroCounterStyle& style,
    const char* island = nullptr,
    const char* heading = nullptr
);

void display_show_pomodoro_break(
    uint32_t remaining_seconds,
    uint32_t total_seconds,
    const PomodoroCounterStyle& style,
    const char* island = nullptr,
    const char* heading = nullptr
);

/* Full-screen bottle calibration wizard. */
void display_show_calibration_remove_bottle();
void display_show_calibration_place_empty();
void display_show_calibration_fill_bottle();
void display_show_calibration_place_full();

void display_show_calibration_measuring(
    const char* title,
    const char* subtitle
);

void display_show_calibration_complete(
    float capacity_ml
);

void display_show_calibration_error(
    const char* message
);

/* Separate hydration consumption result screen. */
void display_show_consumption_screen(
    uint32_t consumed_ml,
    uint32_t daily_consumed_ml,
    uint32_t daily_goal_ml
);
bool display_show_onboarding_qr();

// Show/hide the Home-screen DND crescent indicator.
void display_set_dnd_indicator(bool enabled);

/*
 * FROST Aura emotive display (aura_face.cpp).
 * Face: one animation frame t_ms into the expression; cross-fades in when
 * first_frame is true, otherwise pushes directly for smooth animation.
 */
void display_show_aura_face(AuraExpr expr, uint32_t t_ms, bool first_frame, bool show_label);

/* One-line caption drawn under the face (bottom band, clear of the eyes), or nullptr for none.
 * Kept until changed; applies to display_show_aura_face and display_show_aura_live. */
void display_set_face_caption(const char* text);
/* Live expression from the console (aura_live.hpp); false if not loaded. */
bool display_show_aura_live(int index, uint32_t t_ms, bool first_frame, bool show_label);
/* message replaces the card's main line when not null (medicine / custom label). */
void display_show_aura_card(AuraCard card, const AuraCardStats& stats, const char* time_text,
                            const char* message = nullptr);
