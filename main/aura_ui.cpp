#include "aura_ui.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "audio_manager.hpp"
#include "aura_face.hpp"
#include "aura_live.hpp"
#include "aura_types.hpp"
#include "consumption_tracker.hpp"
#include "display.hpp"
#include "reminder_engine.hpp"
#include "sadhana.hpp"
#include "user_statistics.hpp"

namespace
{
const char* TAG = "AURA_UI";

constexpr uint32_t FRAME_MS = 40;              // ~25 fps face animation
constexpr uint32_t ALERT_HOLD_MS = 250;        // pause on the alert pose before the card
constexpr uint32_t NUDGE_AFTER_MS = 30000;     // no tap for this long -> nudge
constexpr uint32_t NUDGE_SHOW_MS = 3000;
constexpr uint32_t CARD_BETWEEN_NUDGES_MS = 7000;
constexpr uint32_t REACTION_HOLD_MS = 600;
constexpr uint32_t IDLE_CYCLE_MS = 60000;      // clock 50 s + face 10 s
constexpr uint32_t IDLE_FACE_MS = 10000;
constexpr uint32_t FOCUS_CYCLE_MS = 60000;     // Pomodoro: focus face 6 s per minute
constexpr uint32_t FOCUS_FACE_MS = 6000;
constexpr bool FOCUS_FACE_ENABLED = false;      // FR-POM-04: timer shown continuously
constexpr int SLUSHY_FROM_MIN = 14 * 60;        // Slushy idle face possible from 2 PM

uint64_t now_ms()
{
    return static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
}

/* ---------------------------------------------------------------- faces */

struct Face
{
    int live;          // index in the live bundle, -1 if not loaded
    AuraExpr builtin;  // fallback
    const char* id;
    const char* caption = nullptr;   // one line under the eyes, what the face means
};

/* What each face means, in a few words (at most 14 characters). */
const char* caption_for(const char* id)
{
    static const struct { const char* id; const char* text; } CAPTIONS[] = {
        {"settled", "On track!"},     {"slushy", "Sip time?"},          {"sleepy", "Winding down"},
        {"asleep", "Resting..."},     {"pa_rest", "Breathe easy"},      {"wake", "Good morning!"},
        {"curious", "Weighing..."},   {"refrosted", "Fresh refill!"},   {"alert", "Habit time!"},
        {"nudge", "Still waiting..."},{"gulp", "Sip logged!"},          {"pa_welldone", "Medicine taken"},
        {"joy", "Habit done!"},       {"wink", "Snoozed"},              {"droop", "Missed one"},
    };
    for (const auto& c : CAPTIONS)
        if (std::strcmp(c.id, id) == 0) return c.text;
    return nullptr;
}

Face face(const char* id, AuraExpr fallback, const char* caption = nullptr)
{
    return Face{aura_live_find(id), fallback, id, caption ? caption : caption_for(id)};
}

uint32_t face_length_ms(const Face& f)
{
    uint32_t show = 0;
    bool loop = false;
    if (f.live >= 0 && aura_live_info(f.live, nullptr, 0, &show, &loop) && show > 0) return show;
    return aura_expr_duration_ms(f.builtin);
}

void draw_face(const Face& f, uint32_t t, bool first)
{
    display_set_face_caption(f.caption);
    if (!(f.live >= 0 && display_show_aura_live(f.live, t, first, false))) display_show_aura_face(f.builtin, t, first, false);
    display_set_face_caption(nullptr);   // other screens (demo, gallery) draw faces without one
}

/* Plays one face, either once (plus a hold) or looping until stopped. */
struct Player
{
    bool active = false;
    bool loop = false;
    Face f{-1, AuraExpr::SETTLED, "", nullptr};
    uint64_t started = 0;
    uint64_t last_frame = 0;
    uint32_t length = 0;

    void start(const Face& face_to_play, bool looping, uint32_t hold_ms = REACTION_HOLD_MS)
    {
        f = face_to_play;
        loop = looping;
        active = true;
        started = now_ms();
        length = looping ? 0 : face_length_ms(f) + hold_ms;
        ESP_LOGI(TAG, "face %s (%s%s)", f.id, f.live >= 0 ? "live" : "built-in", looping ? ", loop" : "");
        draw_face(f, 0, true);
        last_frame = started;
    }

    /* Returns true while it owns the screen. */
    bool update()
    {
        if (!active) return false;
        const uint64_t n = now_ms();
        const uint32_t t = static_cast<uint32_t>(n - started);
        if (!loop && t >= length)
        {
            active = false;
            return false;
        }
        if (n - last_frame >= FRAME_MS)
        {
            last_frame = n;
            draw_face(f, t, false);
        }
        return true;
    }

    void stop() { active = false; }
};

Player reaction;   // one-shot reaction after a reminder, or a check-in/wake
Player mood;       // idle / focus looping face

/* -------------------------------------------------------------- reminder */

enum class Phase : uint8_t
{
    WAIT_REACTION,  // a reaction to the previous reminder plays first
    ALERT,
    CARD,
    NUDGE,
    CHAKRA,         // temporary Chakra habit: chakra screens with the breathing ring
    SADHANA_WAIT,   // sadhana ready screen: waits for the bottle to be lifted and put back
    SADHANA         // sadhana session: picture, repetitions, session ring (lifting the bottle pauses it)
};

struct Reminder
{
    bool active = false;
    ReminderType type = ReminderType::HYDRATION;
    int item = -1;
    int schedule = -1;
    bool require_ack = false;
    bool preview = false;   // queued reminder shown briefly after one tap
    uint64_t started = 0;
    uint64_t phase_started = 0;
    Phase phase = Phase::CARD;
    Player face;
    AuraCard card = AuraCard::HYDRATION;
    AuraCardStats stats{};
    char time_text[8] = "";
    char message[REMINDER_LABEL_LENGTH] = "";
    bool chakra = false;
    bool sadhana = false;
    uint64_t last_frame = 0;
};

Reminder rem;
bool chakra_done = false;   // all breaths done; main acknowledges the reminder
int chakra_mantra_key = -1;  // chakra * 32 + breath whose exhale mantra has played
bool sadhana_done = false;   // the session ran to the end; main counts the day and acknowledges
int sadhana_rep = -1;        // repetition whose mantra has played
int sadhana_day = 1;         // "DAY n" for this session (streak so far + 1)
char sadhana_caption[24] = "";   // reaction caption after a session (the face keeps a pointer to it)
bool sadhana_counted = false;    // the session that just ended counted its day
// Island text on the Sadhana screens. Short by rule (docs/DISPLAY_TEXT_RULES.md); tools/text_fit_check.py
// reads these and fails if one would not fit the island at the bottom of the round screen.
constexpr const char* SADHANA_TEXT_LIFT = "Lift to begin";     // ready, bottle on the dock
constexpr const char* SADHANA_TEXT_DOCK = "Dock to begin";     // ready, bottle lifted
constexpr const char* SADHANA_TEXT_PAUSED = "Paused";
constexpr const char* SADHANA_TEXT_RESUME = "Dock to resume";
// Sadhana v2: the ready screen waits for a lift and return of the bottle; a lift pauses the session.
enum class SadhanaEnd : uint8_t
{
    NONE,
    WAIT_TIMEOUT,    // nobody lifted the bottle within SADHANA_WAIT_MS: the day is missed
    PAUSE_TIMEOUT,   // paused longer than SADHANA_PAUSE_MAX_MS: ended early
};
SadhanaEnd sadhana_end = SadhanaEnd::NONE;
int sadhana_missed = 0;              // missed days shown on the screens
bool sadhana_lifted = false;         // ready screen: the bottle has been off the dock
bool sadhana_paused = false;
bool sadhana_drawn_off = false;      // ready screen last drawn with the bottle off
uint64_t sadhana_pause_started = 0;
bool sadhana_pause_bell = false;           // FR-AUD-08: rung once a pause has lasted a minute
constexpr uint64_t SADHANA_PAUSE_BELL_MS = 60000;
bool dock_known = false;             // aura_ui_set_dock: until known, the bottle counts as docked
bool dock_on = true;
AuraOutcome pending_outcome = AuraOutcome::NONE;

AuraCard card_for(ReminderType type)
{
    switch (type)
    {
        case ReminderType::HYDRATION: return AuraCard::HYDRATION;
        case ReminderType::STRETCH: return AuraCard::STRETCH;
        case ReminderType::EYE: return AuraCard::EYE;
        case ReminderType::WALK: return AuraCard::WALK;
        case ReminderType::MEDITATION:
        case ReminderType::SADHANA: return AuraCard::MEDITATION;
        case ReminderType::MEDICATION: return AuraCard::MEDICATION;
        case ReminderType::BOTTLE_CLEAN: return AuraCard::BOTTLE;
        case ReminderType::CUSTOM:
        default: return AuraCard::CUSTOM;
    }
}

uint16_t clamp16(uint32_t v)
{
    return static_cast<uint16_t>(std::min<uint32_t>(v, 0xFFFF));
}

/* Today's numbers for the card, read from the live config and statistics. */
void fill_card(Reminder& r)
{
    AuraCardStats& st = r.stats;
    st = AuraCardStats{};
    st.ml = consumption_tracker_daily_consumed_ml();
    st.goal_ml = consumption_tracker_daily_goal_ml();
    r.message[0] = '\0';

    uint32_t ack = 0, miss = 0;
    switch (r.type)
    {
        case ReminderType::HYDRATION:
        case ReminderType::STRETCH:
        case ReminderType::EYE:
        case ReminderType::WALK:
        {
            const ReminderConfig* c = reminder_engine_get_config(r.type);
            st.plan = c ? clamp16(c->absolute_time_count) : 0;
            user_statistics_get_today(r.type, nullptr, &ack, &miss);
            break;
        }
        case ReminderType::MEDITATION:
        {
            const MeditationConfig* c = reminder_engine_get_meditation_config();
            st.plan = c ? clamp16(c->time_count) : 0;
            user_statistics_get_today(r.type, nullptr, &ack, &miss);
            if (c) st.week_min = clamp16(ack * (c->display_ms / 60000U));
            break;
        }
        case ReminderType::MEDICATION:
        {
            const MedicationConfig* c = reminder_engine_get_medication_config();
            if (c && r.item >= 0 && r.item < static_cast<int>(c->medicine_count))
            {
                const MedicationItem& m = c->medicines[r.item];
                st.plan = clamp16(m.dose_count);
                snprintf(r.message, sizeof(r.message), "%s", m.label);
                user_statistics_get_today(r.type, m.id, &ack, &miss);
            }
            break;
        }
        case ReminderType::CUSTOM:
        {
            const CustomReminderConfig* c = reminder_engine_get_custom_config();
            if (c && r.item >= 0 && r.item < static_cast<int>(c->event_count))
            {
                const CustomEvent& e = c->events[r.item];
                st.plan = clamp16(e.time_count);
                snprintf(r.message, sizeof(r.message), "%s", e.label);
                user_statistics_get_today(r.type, e.id, &ack, &miss);
            }
            break;
        }
        case ReminderType::SADHANA:
        {
            const SadhanaConfig* c = reminder_engine_get_sadhana_config();
            st.plan = 1;
            if (c && r.item >= 0 && r.item < static_cast<int>(c->count))
            {
                snprintf(r.message, sizeof(r.message), "%s", c->items[r.item].label);
                ack = sadhana_progress(r.item, std::time(nullptr)).done_today ? 1 : 0;
            }
            break;
        }
        case ReminderType::BOTTLE_CLEAN:
        {
            const BottleCleanConfig* c = reminder_engine_get_bottle_clean_config();
            st.plan = 1;
            st.rinse_days = c ? c->interval_days : 1;
            break;
        }
        default:
            break;
    }
    st.done = clamp16(ack);
    if (st.plan < st.done + 1U) st.plan = clamp16(st.done + 1U);

    const std::time_t t = std::time(nullptr);
    st.missed = static_cast<uint8_t>(std::min(9U, reminder_engine_missed_since_ack(r.type, t)));
    st.hours_since = -1;
    if (r.type == ReminderType::HYDRATION)
    {
        const std::time_t last = reminder_engine_last_drink_today(t);
        if (last > 0) st.hours_since = static_cast<int16_t>((t - last) / 3600);
    }
    std::tm lt{};
    localtime_r(&t, &lt);
    snprintf(r.time_text, sizeof(r.time_text), "%02d:%02d", lt.tm_hour, lt.tm_min);
}

void show_card(Reminder& r)
{
    r.face.stop();
    r.phase = Phase::CARD;
    r.phase_started = now_ms();
    display_show_aura_card(r.card, r.stats, r.time_text, r.message[0] ? r.message : nullptr);
    ESP_LOGI(TAG, "card %s %u/%u %s%s%s", aura_card_name(r.card), r.stats.done, r.stats.plan, r.time_text,
             r.message[0] ? " " : "", r.message);
}

void begin_reminder_screens(Reminder& r)
{
    if (r.preview)
    {
        show_card(r);
        return;
    }
    if (r.chakra)
    {
        r.face.stop();
        r.phase = Phase::CHAKRA;
        chakra_mantra_key = -1;
        r.phase_started = now_ms();
        r.last_frame = 0;
        ESP_LOGI(TAG, "chakra session: %u ms (intro, 7 chakras at their recording length, 6 rests)",
                 static_cast<unsigned>(chakra_session_ms()));
        return;
    }
    if (r.sadhana)
    {
        r.face.stop();
        sadhana_rep = -1;
        sadhana_paused = false;
        sadhana_end = SadhanaEnd::NONE;
        r.phase_started = now_ms();
        r.last_frame = 0;
        const SadhanaProgress pr = sadhana_progress(r.item, std::time(nullptr));
        sadhana_day = pr.done_days + 1;
        sadhana_missed = pr.missed_days;
        if (reminder_engine_take_sadhana_direct(r.item))
        {
            // Started by a command (SADHANA:START): no ready screen.
            r.phase = Phase::SADHANA;
            sadhana_set_live(r.item, SadhanaLive::RUNNING);
            ESP_LOGI(TAG, "sadhana session (started now): item %d, day %d, %d missed", r.item, sadhana_day,
                     sadhana_missed);
        }
        else
        {
            r.phase = Phase::SADHANA_WAIT;
            sadhana_lifted = dock_known && !dock_on;   // already off: putting it back starts it
            sadhana_drawn_off = !sadhana_lifted;       // forces the first draw
            sadhana_set_live(r.item, SadhanaLive::WAITING);
            audio_manager_play_cue_bell("Sadhana ready");   // FR-AUD-08
            ESP_LOGI(TAG, "sadhana ready: item %d, day %d, %d missed; waiting for the bottle (%s)", r.item,
                     sadhana_day, sadhana_missed, sadhana_lifted ? "off the dock" : "on the dock");
        }
        return;
    }
    r.phase = Phase::ALERT;
    r.phase_started = now_ms();
    r.face.start(face("alert", AuraExpr::ALERT), false, ALERT_HOLD_MS);
}

Face reaction_for(ReminderType type, AuraOutcome outcome, bool missed)
{
    if (type == ReminderType::SADHANA && missed)   // the screen ended it: no bottle lift, or paused too long
        return sadhana_end == SadhanaEnd::PAUSE_TIMEOUT ? face("pa_rest", AuraExpr::SLEEPY, "Ended early")
                                                        : face("droop", AuraExpr::DROOP, "Missed today");
    if (missed) return face("droop", AuraExpr::DROOP);
    if (outcome == AuraOutcome::SNOOZE) return face("wink", AuraExpr::WINK);
    if (type == ReminderType::HYDRATION) return face("gulp", AuraExpr::GULP);
    if (type == ReminderType::SADHANA)   // a day counts only when the session ran to the end
        return sadhana_counted ? face("joy", AuraExpr::JOY, sadhana_caption) : face("pa_rest", AuraExpr::SLEEPY, "Ended early");
    if (type == ReminderType::MEDICATION) return face("pa_welldone", AuraExpr::JOY);
    return face("joy", AuraExpr::JOY);
}

/* ------------------------------------------------------------------ idle */

uint64_t idle_anchor = 0;
bool idle_face_on = false;
bool was_night = false;
bool night_known = false;
std::atomic<bool> checkin_pending{false};
bool bottle_measuring = false;
bool refill_pending = false;
bool curious_on = false;
Player curious;    // loops while the docked bottle is weighed

uint64_t focus_anchor = 0;
bool focus_face_on = false;

int wake_min = 10 * 60;    // day starts (minutes after midnight)
int sleep_min = 22 * 60;   // night starts

int minute_of_day(std::time_t now, bool* valid)
{
    std::tm lt{};
    localtime_r(&now, &lt);
    *valid = lt.tm_year + 1900 >= 2025;
    return lt.tm_hour * 60 + lt.tm_min;
}

bool inside(int m, int from, int to)   // [from, to) on a 24 h clock
{
    return from <= to ? (m >= from && m < to) : (m >= from || m < to);
}

Face mood_face(std::time_t now, bool dnd)
{
    if (dnd) return face("asleep", AuraExpr::ASLEEP, "Do not disturb");
    if (audio_manager_get_background_mode() == AudioBackgroundMode::HEALING) return face("pa_rest", AuraExpr::SLEEPY);
    bool valid = false;
    const int m = minute_of_day(now, &valid);
    if (!valid) return face("settled", AuraExpr::SETTLED);
    if (!inside(m, wake_min, sleep_min)) return face("asleep", AuraExpr::ASLEEP);
    if (inside(m, (sleep_min + 1440 - 60) % 1440, sleep_min)) return face("sleepy", AuraExpr::SLEEPY);
    // Behind on water: from 2 PM, under half the day's goal (calibrated bottle only). On track: Settled.
    const uint32_t goal = consumption_tracker_daily_goal_ml();
    if (m >= SLUSHY_FROM_MIN && goal > 0 && consumption_tracker_bottle_learned() &&
        consumption_tracker_daily_consumed_ml() * 2 < goal)
    {
        return face("slushy", AuraExpr::SLUSHY);
    }
    return face("settled", AuraExpr::SETTLED);
}

bool is_night(std::time_t now)
{
    bool valid = false;
    const int m = minute_of_day(now, &valid);
    return valid && !inside(m, wake_min, sleep_min);
}

} // namespace

/* ================================================================ public */

bool aura_ui_is_night(std::time_t now)
{
    return is_night(now);
}

void aura_ui_init()
{
    rem = Reminder{};
    reaction.stop();
    mood.stop();
    idle_anchor = now_ms();
    ESP_LOGI(TAG, "ready: %u live expressions", static_cast<unsigned>(aura_live_count()));
}

void aura_ui_note_outcome(AuraOutcome outcome)
{
    pending_outcome = outcome;
}

void aura_ui_reminder_started(ReminderType type, int item_index, int schedule_index)
{
    mood.stop();
    idle_face_on = false;
    rem = Reminder{};
    rem.active = true;
    rem.type = type;
    rem.item = item_index;
    rem.schedule = schedule_index;
    rem.card = card_for(type);
    rem.started = now_ms();
    if (const ActiveReminder* a = reminder_engine_get_active_reminder())
    {
        rem.require_ack = a->require_ack;
        rem.preview = reminder_engine_is_ack_preview_active() && !a->require_ack;
    }
    fill_card(rem);
    rem.chakra = type == ReminderType::MEDITATION && reminder_engine_meditation_is_chakra();
    chakra_done = false;
    rem.sadhana = type == ReminderType::SADHANA && !rem.preview;
    sadhana_done = false;
    ESP_LOGI(TAG, "reminder start %s item=%d dose=%d ack=%d preview=%d", aura_card_name(rem.card), item_index,
             schedule_index, rem.require_ack, rem.preview);

    if (reaction.active)
    {
        rem.phase = Phase::WAIT_REACTION;
        return;
    }
    begin_reminder_screens(rem);
}

void aura_ui_reminder_finished(ReminderType type, int, int)
{
    const AuraOutcome outcome = pending_outcome;
    pending_outcome = AuraOutcome::NONE;
    const bool was_preview = rem.preview;
    const bool needed_ack = rem.require_ack;
    rem.active = false;
    rem.face.stop();
    idle_anchor = now_ms();   // home starts with the clock
    if (rem.chakra)
    {
        rem.chakra = false;
        chakra_done = false;
        display_chakra_end();
        reminder_engine_chakra_finished();
    }
    if (rem.sadhana)
    {
        rem.sadhana = false;
        sadhana_done = false;
        sadhana_paused = false;
        sadhana_set_live(rem.item, SadhanaLive::NONE);
        display_chakra_end();   // frees the picture
    }

    if (outcome == AuraOutcome::CANCEL) return;
    const bool missed = outcome == AuraOutcome::NONE && needed_ack && !was_preview;
    if (outcome == AuraOutcome::NONE && !missed) return;   // ended on its own, nothing to react to
    ESP_LOGI(TAG, "reminder end: %s", missed ? "missed" : outcome == AuraOutcome::SNOOZE ? "snoozed" : "done");
    reaction.start(reaction_for(type, outcome, missed), false);
    sadhana_counted = false;
    sadhana_end = SadhanaEnd::NONE;
}

void aura_ui_reminder_update()
{
    if (!rem.active)
    {
        reaction.update();
        return;
    }
    if (rem.phase == Phase::WAIT_REACTION)
    {
        if (reaction.update()) return;
        begin_reminder_screens(rem);
        return;
    }

    const uint64_t n = now_ms();
    switch (rem.phase)
    {
        case Phase::ALERT:
            if (!rem.face.update()) show_card(rem);
            break;
        case Phase::CARD:
            if (rem.require_ack && !rem.preview && n - rem.started >= NUDGE_AFTER_MS &&
                n - rem.phase_started >= CARD_BETWEEN_NUDGES_MS)
            {
                rem.phase = Phase::NUDGE;
                rem.phase_started = n;
                const Face f = rem.type == ReminderType::MEDITATION ? face("pa_rest", AuraExpr::SLEEPY)
                                                                    : face("nudge", AuraExpr::NUDGE);
                rem.face.start(f, true);
            }
            break;
        case Phase::NUDGE:
            if (n - rem.phase_started >= NUDGE_SHOW_MS) show_card(rem);
            else rem.face.update();
            break;
        case Phase::CHAKRA:
        {
            if (n - rem.last_frame < FRAME_MS) break;
            rem.last_frame = n;
            const MeditationConfig* c = reminder_engine_get_meditation_config();
            const uint32_t in_ms = (c ? c->inhale_s : 4) * 1000U;
            const uint32_t out_ms = (c ? c->exhale_s : 4) * 1000U;
            const uint32_t breath_ms = in_ms + out_ms;
            const uint64_t t = n - rem.phase_started;
            if (t >= chakra_session_ms(c ? c->inhale_s : 4, c ? c->exhale_s : 4))
            {
                if (!chakra_done) ESP_LOGI(TAG, "chakra session complete");
                chakra_done = true;
                break;
            }
            // Intro picture first, its last moments fading into Muladhara; the breaths start after it.
            if (t < CHAKRA_INTRO_MS)
            {
                const uint32_t fade_from = CHAKRA_INTRO_MS - CHAKRA_INTRO_FADE_MS;
                const float fade = t > fade_from ? static_cast<float>(t - fade_from) / CHAKRA_INTRO_FADE_MS : 0.0f;
                display_show_chakra_intro(fade);
                break;
            }
            // Walk the timeline: chakra 0 (7 breaths), rest 30 s, chakra 1, ... rest, chakra 6 (21 breaths).
            uint64_t left = t - CHAKRA_INTRO_MS;
            int chakra = 0;
            bool resting = false;
            for (; chakra < CHAKRA_COUNT; ++chakra)
            {
                const uint64_t seg = chakra_ms(chakra);
                if (left < seg) break;
                left -= seg;
                if (chakra < CHAKRA_COUNT - 1 && left < CHAKRA_REST_MS)
                {
                    display_show_chakra_rest(chakra + 1, static_cast<uint32_t>(CHAKRA_REST_MS - left), CHAKRA_REST_MS);
                    resting = true;
                    break;
                }
                if (chakra < CHAKRA_COUNT - 1) left -= CHAKRA_REST_MS;
            }
            if (resting || chakra >= CHAKRA_COUNT) break;
            // The breathing ring keeps its own pace; the chakra's last breath may be cut short.
            const uint32_t in_breath = static_cast<uint32_t>(left % breath_ms);
            const bool inhale = in_breath < in_ms;
            const float p = inhale ? static_cast<float>(in_breath) / in_ms
                                   : static_cast<float>(in_breath - in_ms) / out_ms;
            // The chakra's recording plays once, as its screen opens; silent when the file is not on the card.
            if (chakra != chakra_mantra_key)
            {
                chakra_mantra_key = chakra;
                ESP_LOGI(TAG, "chakra %d of %d: mantra track %d, %u ms", chakra + 1, CHAKRA_COUNT, 81 + chakra,
                         static_cast<unsigned>(chakra_ms(chakra)));
                audio_manager_play_chakra_mantra(chakra);
            }
            display_show_chakra(chakra, chakra, CHAKRA_COUNT, inhale, p);   // dots: chakra k of 7
            break;
        }
        case Phase::SADHANA_WAIT:
        {
            if (sadhana_end != SadhanaEnd::NONE) break;   // ending: the engine times it out next
            const SadhanaConfig* c = reminder_engine_get_sadhana_config();
            if (!c || rem.item < 0 || rem.item >= static_cast<int>(c->count))
            {
                sadhana_end = SadhanaEnd::WAIT_TIMEOUT;
                reminder_engine_expire_active();
                break;
            }
            const SadhanaItem& s = c->items[rem.item];
            const bool off = dock_known && !dock_on;
            if (off) sadhana_lifted = true;
            if (!off && sadhana_lifted)
            {
                // Lifted and put back: the session starts.
                rem.phase = Phase::SADHANA;
                rem.phase_started = n;
                rem.last_frame = 0;
                sadhana_rep = -1;
                sadhana_set_live(rem.item, SadhanaLive::RUNNING);
                ESP_LOGI(TAG, "sadhana: bottle back on the dock after %u s, session starts",
                         static_cast<unsigned>((n - rem.started) / 1000));
                break;
            }
            if (n - rem.phase_started >= SADHANA_WAIT_MS)
            {
                ESP_LOGI(TAG, "sadhana: no bottle lift in %u min, today missed",
                         static_cast<unsigned>(SADHANA_WAIT_MS / 60000));
                sadhana_progress_record_missed_today(rem.item, std::time(nullptr));
                sadhana_end = SadhanaEnd::WAIT_TIMEOUT;
                sadhana_set_live(rem.item, SadhanaLive::NONE);
                reminder_engine_expire_active();
                break;
            }
            // The ready screen is still: redraw when the bottle moves, else once a second.
            if (off == sadhana_drawn_off && n - rem.last_frame < 1000) break;
            rem.last_frame = n;
            sadhana_drawn_off = off;
            // Short island text (docs/DISPLAY_TEXT_RULES.md): lift, then dock; the missed days below.
            char missed_text[16];
            std::snprintf(missed_text, sizeof(missed_text), "%d missed", sadhana_missed);
            display_show_sadhana(s.picture, s.label, sadhana_day, s.streak_days, 0, sadhana_repeats(s), 0.0f,
                                 off ? SADHANA_TEXT_DOCK : SADHANA_TEXT_LIFT, sadhana_missed > 0 ? missed_text : nullptr);
            break;
        }
        case Phase::SADHANA:
        {
            if (sadhana_end != SadhanaEnd::NONE) break;   // ending: the engine times it out next
            const SadhanaConfig* c = reminder_engine_get_sadhana_config();
            if (!c || rem.item < 0 || rem.item >= static_cast<int>(c->count))
            {
                sadhana_end = SadhanaEnd::PAUSE_TIMEOUT;
                reminder_engine_expire_active();
                break;
            }
            const SadhanaItem& s = c->items[rem.item];
            // Lifting the bottle pauses the session; docking resumes it from the same point.
            const bool off = dock_known && !dock_on;
            if (off && !sadhana_paused)
            {
                sadhana_paused = true;
                sadhana_pause_started = n;
                sadhana_pause_bell = false;
                rem.last_frame = 0;
                audio_manager_stop_sadhana_mantra();
                sadhana_set_live(rem.item, SadhanaLive::PAUSED);
                ESP_LOGI(TAG, "sadhana paused (bottle lifted) at %u s",
                         static_cast<unsigned>((n - rem.phase_started) / 1000));
            }
            else if (!off && sadhana_paused)
            {
                rem.phase_started += n - sadhana_pause_started;
                sadhana_paused = false;
                rem.last_frame = 0;
                sadhana_set_live(rem.item, SadhanaLive::RUNNING);
                ESP_LOGI(TAG, "sadhana resumed after %u s paused",
                         static_cast<unsigned>((n - sadhana_pause_started) / 1000));
            }
            if (sadhana_paused && !sadhana_pause_bell && n - sadhana_pause_started >= SADHANA_PAUSE_BELL_MS)
            {
                sadhana_pause_bell = true;
                audio_manager_play_cue_bell("Sadhana paused");
            }
            if (sadhana_paused && n - sadhana_pause_started >= SADHANA_PAUSE_MAX_MS)
            {
                ESP_LOGI(TAG, "sadhana: paused over %u min, ended early",
                         static_cast<unsigned>(SADHANA_PAUSE_MAX_MS / 60000));
                sadhana_end = SadhanaEnd::PAUSE_TIMEOUT;
                sadhana_set_live(rem.item, SadhanaLive::NONE);
                reminder_engine_expire_active();
                break;
            }
            if (n - rem.last_frame < (sadhana_paused ? 1000U : FRAME_MS)) break;
            rem.last_frame = n;
            const uint64_t t = (sadhana_paused ? sadhana_pause_started : n) - rem.phase_started;
            const uint32_t intro_ms = sadhana_intro_ms(s);
            const uint32_t total_ms = sadhana_session_ms(s);
            if (t >= intro_ms + total_ms)
            {
                if (!sadhana_done) ESP_LOGI(TAG, "sadhana session complete");
                sadhana_done = true;
                break;
            }
            // Optional intro picture first, its last moments fading into the session picture.
            if (t < intro_ms && !sadhana_paused)
            {
                const uint32_t fade_from = intro_ms - SADHANA_INTRO_FADE_MS;
                const float fade = t > fade_from ? static_cast<float>(t - fade_from) / SADHANA_INTRO_FADE_MS : 0.0f;
                display_show_sadhana_intro(s.picture, fade);
                break;
            }
            const uint64_t ts = t > intro_ms ? t - intro_ms : 0;
            // Repetitions spread evenly: repetition k starts at k * total / reps; its mantra plays then.
            const int reps = sadhana_repeats(s);
            const int k = static_cast<int>(ts * static_cast<uint64_t>(reps) / total_ms);
            if (k != sadhana_rep && !sadhana_paused)
            {
                sadhana_rep = k;
                audio_manager_play_sadhana_mantra(s.mantra_track);
            }
            display_show_sadhana(s.picture, s.label, sadhana_day, s.streak_days, k + 1, reps,
                                 static_cast<float>(ts) / static_cast<float>(total_ms),
                                 sadhana_paused ? SADHANA_TEXT_PAUSED : nullptr,
                                 sadhana_paused ? SADHANA_TEXT_RESUME : nullptr);
            break;
        }
        default:
            break;
    }
}

bool aura_ui_idle_update(std::time_t now, bool dnd, bool action_log_visible)
{
    // Wake once when the night window ends.
    const bool night = is_night(now);
    if (night_known && was_night && !night && !dnd && !reaction.active)
    {
        mood.stop();
        reaction.start(face("wake", AuraExpr::WAKE), false);
    }
    was_night = night;
    night_known = true;

    if (checkin_pending.exchange(false) && !reaction.active)
    {
        mood.stop();
        reaction.start(face("pa_checkin", AuraExpr::LOOKUP), false);
    }

    // Bottle put back: Curious while it is weighed, then Re-frosted after a refill.
    if (refill_pending)
    {
        refill_pending = false;
        curious.stop();
        curious_on = false;
        mood.stop();
        reaction.start(face("refrosted", AuraExpr::REFROSTED), false);
    }
    if (bottle_measuring && !reaction.active)
    {
        if (!curious_on)
        {
            curious_on = true;
            mood.stop();
            idle_face_on = false;
            curious.start(face("curious", AuraExpr::CURIOUS), true);
            return true;
        }
        curious.update();
        return true;
    }
    if (curious_on)
    {
        // Weighing over (no drink, no refill): back to the clock.
        curious_on = false;
        curious.stop();
        idle_anchor = now_ms();
        return false;
    }

    static bool reacting = false;
    if (reaction.update())
    {
        reacting = true;
        return true;
    }
    if (reacting)
    {
        // A reaction just ended: restart the cycle with the clock.
        reacting = false;
        idle_anchor = now_ms();
        idle_face_on = false;
        mood.stop();
        return false;
    }

    const uint64_t n = now_ms();
    const uint32_t pos = static_cast<uint32_t>((n - idle_anchor) % IDLE_CYCLE_MS);
    const bool face_slot = pos >= IDLE_CYCLE_MS - IDLE_FACE_MS && !action_log_visible;
    if (!face_slot)
    {
        if (idle_face_on)
        {
            idle_face_on = false;
            mood.stop();
        }
        return false;
    }
    if (!idle_face_on)
    {
        idle_face_on = true;
        mood.start(mood_face(now, dnd), true);
        return true;
    }
    return mood.update();
}

bool aura_ui_pomodoro_update(bool focus_stage, bool* needs_redraw)
{
    if (reaction.active)
    {
        if (reaction.update()) return true;
        if (needs_redraw) *needs_redraw = true;
        return false;
    }
    // FR-POM-04: the time remaining stays on screen for the whole Pomodoro; no Focus face slot.
    if (!focus_stage || !FOCUS_FACE_ENABLED)
    {
        focus_anchor = 0;
        if (focus_face_on)
        {
            focus_face_on = false;
            mood.stop();
            if (needs_redraw) *needs_redraw = true;
        }
        return false;
    }
    const uint64_t n = now_ms();
    if (focus_anchor == 0) focus_anchor = n;
    const uint32_t pos = static_cast<uint32_t>((n - focus_anchor) % FOCUS_CYCLE_MS);
    const bool face_slot = pos >= FOCUS_CYCLE_MS - FOCUS_FACE_MS;
    if (!face_slot)
    {
        if (focus_face_on)
        {
            focus_face_on = false;
            mood.stop();
            if (needs_redraw) *needs_redraw = true;
        }
        return false;
    }
    if (!focus_face_on)
    {
        focus_face_on = true;
        mood.start(face("focus", AuraExpr::FOCUS), true);
        return true;
    }
    return mood.update();
}

static int read_hm(const cJSON* obj, int fallback)
{
    if (!cJSON_IsObject(obj)) return fallback;
    const cJSON* h = cJSON_GetObjectItemCaseSensitive(obj, "h");
    const cJSON* m = cJSON_GetObjectItemCaseSensitive(obj, "m");
    if (!cJSON_IsNumber(h)) return fallback;
    const int hh = h->valueint, mm = cJSON_IsNumber(m) ? m->valueint : 0;
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return fallback;
    return hh * 60 + mm;
}

void aura_ui_apply_json(const char* json_text)
{
    int wake = 10 * 60, sleep = 22 * 60;
    if (json_text != nullptr)
    {
        cJSON* root = cJSON_Parse(json_text);
        if (root != nullptr)
        {
            const cJSON* aura = cJSON_GetObjectItemCaseSensitive(root, "aura");
            wake = read_hm(cJSON_GetObjectItemCaseSensitive(aura, "wake"), wake);
            sleep = read_hm(cJSON_GetObjectItemCaseSensitive(aura, "sleep"), sleep);
            cJSON_Delete(root);
        }
    }
    if (wake == sleep) sleep = (wake + 12 * 60) % 1440;
    wake_min = wake;
    sleep_min = sleep;
    ESP_LOGI(TAG, "day %02d:%02d to %02d:%02d (asleep outside)", wake / 60, wake % 60, sleep / 60, sleep % 60);
}

void aura_ui_set_bottle_measuring(bool measuring)
{
    bottle_measuring = measuring;
}

void aura_ui_bottle_refilled()
{
    refill_pending = true;
}

void aura_ui_app_connected()
{
    checkin_pending.store(true);
}

bool aura_ui_take_sadhana_done(int* item)
{
    const bool d = sadhana_done && rem.active && rem.sadhana;
    if (d)
    {
        sadhana_done = false;
        if (item) *item = rem.item;
    }
    return d;
}

void aura_ui_set_dock(bool known, bool docked)
{
    dock_known = known;
    dock_on = docked;
}

void aura_ui_set_sadhana_caption(const char* text)
{
    std::snprintf(sadhana_caption, sizeof(sadhana_caption), "%s", text ? text : "");
    sadhana_counted = true;
}

bool aura_ui_take_chakra_done()
{
    const bool d = chakra_done && rem.active && rem.chakra;
    if (d) chakra_done = false;
    return d;
}

void aura_ui_reset_idle()
{
    idle_anchor = now_ms();
    idle_face_on = false;
    mood.stop();
}
