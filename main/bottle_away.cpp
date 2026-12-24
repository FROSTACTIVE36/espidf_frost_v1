#include "bottle_away.hpp"

#include "action_log.hpp"
#include "audio_manager.hpp"
#include "esp_log.h"

namespace
{
constexpr const char* TAG = "BOTTLE_AWAY";

// Too little time left to be worth bringing the island back.
constexpr uint64_t MIN_RESUME_MS = 1000;

bool away = false;
uint64_t away_since_ms = 0;
uint64_t next_prompt_ms = 0;   // when the next prompt is due
uint64_t remaining_ms = 0;     // display time left of the current prompt, 0 = none
uint64_t last_update_ms = 0;
uint32_t prompts = 0;
}

void bottle_away_update(uint64_t now_ms, bool docked, bool screen_free)
{
    const uint64_t elapsed_ms = now_ms - last_update_ms;
    last_update_ms = now_ms;

    if (docked)
    {
        if (away && prompts > 0)
        {
            // Normally the "Docked" island has replaced the text already; this catches a prompt still waiting.
            action_log_hide_bottle(BOTTLE_AWAY_TEXT);
            ESP_LOGI(TAG, "cleared (docked) after %u prompt(s)", static_cast<unsigned>(prompts));
        }
        away = false;
        remaining_ms = 0;
        prompts = 0;
        return;
    }

    if (!away)
    {
        away = true;
        away_since_ms = now_ms;
        next_prompt_ms = now_ms + BOTTLE_AWAY_PROMPT_MS;
        return;
    }

    if (!screen_free)
    {
        if (remaining_ms > 0) action_log_hide_bottle(BOTTLE_AWAY_TEXT);
        return;
    }

    if (now_ms >= next_prompt_ms)
    {
        ++prompts;
        next_prompt_ms = now_ms + BOTTLE_AWAY_REPEAT_MS;
        remaining_ms = BOTTLE_AWAY_SHOW_MS;
        ESP_LOGI(TAG, "prompt %u after %u s away", static_cast<unsigned>(prompts),
                 static_cast<unsigned>((now_ms - away_since_ms) / 1000ULL));
        action_log_show_bottle(BOTTLE_AWAY_TEXT, static_cast<uint32_t>(remaining_ms));
        audio_manager_play_cue_bell("bottle away");   // FR-AUD-08: heard, not only seen
        return;
    }

    if (remaining_ms == 0) return;
    remaining_ms = remaining_ms > elapsed_ms ? remaining_ms - elapsed_ms : 0;
    // Covered by another notification, or hidden behind a card: back for the rest of its time.
    if (remaining_ms >= MIN_RESUME_MS && !action_log_is_visible())
    {
        action_log_show_bottle(BOTTLE_AWAY_TEXT, static_cast<uint32_t>(remaining_ms));
    }
}
