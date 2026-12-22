#include "action_log.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"

namespace
{
portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;

bool initialized = false;
bool visible = false;
ActionLogSource source = ActionLogSource::NONE;
bool ota_active = false;
bool indeterminate = false;
int progress_percentage = -1;
uint64_t expires_at_ms = 0;
uint64_t visible_since_ms = 0;
char message[64] = {};

uint64_t now_ms()
{
    return static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
}

void copy_message(const char* text)
{
    if (text == nullptr)
    {
        message[0] = '\0';
        return;
    }

    std::strncpy(message, text, sizeof(message) - 1);
    message[sizeof(message) - 1] = '\0';
}

/*
 * Short notifications wait their turn: a new one replaces the one on screen only after that one has shown
 * for MIN_SHOW_MS; until then it queues. A notification from the source already on screen (volume 10, 11,
 * 12...) updates the text in place, and one already queued from the same source is replaced.
 */
constexpr uint32_t MIN_SHOW_MS = 1500;
constexpr size_t QUEUE_SIZE = 4;

struct Pending
{
    ActionLogSource source;
    uint32_t duration_ms;
    char text[64];
};

Pending queue[QUEUE_SIZE] = {};
size_t queued = 0;

void show_now(ActionLogSource from, const char* text, uint32_t duration_ms, uint64_t current)
{
    visible = true;
    source = from;
    indeterminate = false;
    progress_percentage = -1;
    expires_at_ms = current + duration_ms;
    visible_since_ms = current;
    copy_message(text);
}

/* Called with the lock held. */
void post_temporary(ActionLogSource from, const char* text, uint32_t duration_ms)
{
    if (ota_active) return;   // OTA and audio upload keep display priority, as before
    const uint64_t current = now_ms();
    if (visible && source == from && !indeterminate)
    {
        // Same source on screen: new text, new lifetime, no new entry animation.
        expires_at_ms = current + duration_ms;
        copy_message(text);
        return;
    }
    if (visible && current - visible_since_ms < MIN_SHOW_MS)
    {
        size_t slot = queued;
        for (size_t i = 0; i < queued; ++i)
        {
            if (queue[i].source == from) slot = i;
        }
        if (slot == queued)
        {
            if (queued == QUEUE_SIZE)
            {
                // Full: the oldest waiting notification gives way.
                std::memmove(&queue[0], &queue[1], sizeof(Pending) * (QUEUE_SIZE - 1));
                slot = QUEUE_SIZE - 1;
            }
            else
            {
                ++queued;
            }
        }
        queue[slot].source = from;
        queue[slot].duration_ms = duration_ms;
        std::strncpy(queue[slot].text, text ? text : "", sizeof(queue[slot].text) - 1);
        queue[slot].text[sizeof(queue[slot].text) - 1] = '\0';
        return;
    }
    show_now(from, text, duration_ms, current);
}

/* Called with the lock held, when nothing is on screen. */
void show_next_queued(uint64_t current)
{
    if (queued == 0 || ota_active) return;
    const Pending next = queue[0];
    std::memmove(&queue[0], &queue[1], sizeof(Pending) * (QUEUE_SIZE - 1));
    --queued;
    show_now(next.source, next.text, next.duration_ms, current);
}
}

void action_log_init()
{
    taskENTER_CRITICAL(&lock);
    initialized = true;
    visible = false;
    source = ActionLogSource::NONE;
    ota_active = false;
    indeterminate = false;
    progress_percentage = -1;
    expires_at_ms = 0;
    visible_since_ms = 0;
    message[0] = '\0';
    queued = 0;
    taskEXIT_CRITICAL(&lock);
}

void action_log_update()
{
    if (!initialized)
    {
        return;
    }

    const uint64_t current = now_ms();

    taskENTER_CRITICAL(&lock);
    if (visible && !ota_active && expires_at_ms != 0 && current >= expires_at_ms)
    {
        visible = false;
        source = ActionLogSource::NONE;
        indeterminate = false;
        progress_percentage = -1;
        expires_at_ms = 0;
        visible_since_ms = 0;
        message[0] = '\0';
        show_next_queued(current);
    }
    else if (!visible)
    {
        show_next_queued(current);
    }
    taskEXIT_CRITICAL(&lock);
}

void action_log_show_bottle(const char* text, uint32_t duration_ms)
{
    if (!initialized) action_log_init();
    taskENTER_CRITICAL(&lock);
    post_temporary(ActionLogSource::BOTTLE, text, duration_ms);
    taskEXIT_CRITICAL(&lock);
}

void action_log_hide_bottle(const char* text)
{
    if (!initialized || text == nullptr) return;
    taskENTER_CRITICAL(&lock);
    size_t kept = 0;
    for (size_t i = 0; i < queued; ++i)
    {
        if (queue[i].source == ActionLogSource::BOTTLE && std::strcmp(queue[i].text, text) == 0) continue;
        if (kept != i) queue[kept] = queue[i];
        ++kept;
    }
    queued = kept;
    if (visible && source == ActionLogSource::BOTTLE && std::strcmp(message, text) == 0)
    {
        expires_at_ms = now_ms();   // the next action_log_update() closes it and shows what waits
    }
    taskEXIT_CRITICAL(&lock);
}

void action_log_show_bluetooth(bool connected, uint32_t duration_ms)
{
    if (!initialized) action_log_init();
    taskENTER_CRITICAL(&lock);
    post_temporary(ActionLogSource::BLUETOOTH, connected ? "connected" : "disconnected", duration_ms);
    taskEXIT_CRITICAL(&lock);
}

void action_log_show_volume(uint8_t volume, uint32_t duration_ms)
{
    if (!initialized) action_log_init();
    char volume_message[64] = {};
    if (volume == 0) std::snprintf(volume_message, sizeof(volume_message), "Muted");
    else std::snprintf(volume_message, sizeof(volume_message), "Volume %u", static_cast<unsigned>(volume));
    taskENTER_CRITICAL(&lock);
    post_temporary(ActionLogSource::VOLUME, volume_message, duration_ms);
    taskEXIT_CRITICAL(&lock);
}

void action_log_show_configuration_updated(uint32_t duration_ms)
{
    if (!initialized) action_log_init();
    taskENTER_CRITICAL(&lock);
    // Ends "Syncing" (same source) in place, or waits its turn behind another notification.
    if (visible && source == ActionLogSource::CONFIGURATION && indeterminate)
    {
        indeterminate = false;
        expires_at_ms = now_ms() + duration_ms;
        copy_message("Habits loaded");
    }
    else
    {
        post_temporary(ActionLogSource::CONFIGURATION, "Habits loaded", duration_ms);
    }
    taskEXIT_CRITICAL(&lock);
}

void action_log_show_configuration_syncing()
{
    if (!initialized) action_log_init();
    taskENTER_CRITICAL(&lock);
    if (!ota_active)
    {
        visible = true;
        source = ActionLogSource::CONFIGURATION;
        indeterminate = true;
        progress_percentage = -1;
        expires_at_ms = 0; // Remain visible until JSON_END, failure or cancellation.
        visible_since_ms = now_ms();
        copy_message("Syncing");
    }
    taskEXIT_CRITICAL(&lock);
}

void action_log_show_configuration_failed(const char* reason, uint32_t duration_ms)
{
    if (!initialized) action_log_init();
    taskENTER_CRITICAL(&lock);
    if (!ota_active && source == ActionLogSource::CONFIGURATION)
    {
        visible = true;
        indeterminate = false;
        progress_percentage = -1;
        const uint64_t current = now_ms();
        expires_at_ms = current + duration_ms;
        visible_since_ms = current;
        copy_message(reason);
    }
    taskEXIT_CRITICAL(&lock);
}

void action_log_show_ota(const char* text, bool show_indeterminate)
{
    if (!initialized)
    {
        action_log_init();
    }

    taskENTER_CRITICAL(&lock);

    const bool starting_new_ota =
        !visible ||
        source != ActionLogSource::OTA;

    visible = true;
    source = ActionLogSource::OTA;
    ota_active = true;
    indeterminate = show_indeterminate;
    progress_percentage = -1;
    expires_at_ms = 0;

    /*
     * Preserve the existing Dynamic Island animation while OTA changes
     * state, for example:
     *
     * WiFi connecting -> Checking update -> Downloading.
     *
     * Reset the entry animation only when OTA first becomes visible.
     */
    if (starting_new_ota)
    {
        visible_since_ms = now_ms();
    }

    copy_message(text);

    taskEXIT_CRITICAL(&lock);
}

void action_log_show_ota_progress(int percentage)
{
    const int bounded = std::clamp(percentage, 0, 100);

    taskENTER_CRITICAL(&lock);
    const bool starting_new_ota = !visible || source != ActionLogSource::OTA;
    visible = true;
    source = ActionLogSource::OTA;
    ota_active = true;
    indeterminate = false;
    if (starting_new_ota)
    {
        visible_since_ms = now_ms();
    }
    progress_percentage = bounded;
    expires_at_ms = 0;

    char progress_message[64] = {};
    std::snprintf(progress_message, sizeof(progress_message), "Downloading %d%%", bounded);
    copy_message(progress_message);
    taskEXIT_CRITICAL(&lock);
}

void action_log_show_transfer_progress(const char* label, int percentage)
{
    if (!initialized) action_log_init();
    const int bounded = std::clamp(percentage, 0, 100);
    taskENTER_CRITICAL(&lock);
    const bool starting_new_ota = !visible || source != ActionLogSource::OTA;
    visible = true;
    source = ActionLogSource::OTA;
    ota_active = true;
    indeterminate = false;
    if (starting_new_ota) visible_since_ms = now_ms();
    progress_percentage = bounded;
    expires_at_ms = 0;
    char progress_message[64] = {};
    std::snprintf(progress_message, sizeof(progress_message), "%s %d%%", label, bounded);
    copy_message(progress_message);
    taskEXIT_CRITICAL(&lock);
}

void action_log_show_ota_result(const char* text, uint32_t duration_ms)
{
    taskENTER_CRITICAL(&lock);
    visible = true;
    source = ActionLogSource::OTA;
    ota_active = false;
    indeterminate = false;
    progress_percentage = 100;
    const uint64_t current = now_ms();
    expires_at_ms = current + duration_ms;
    visible_since_ms = current;
    copy_message(text);
    taskEXIT_CRITICAL(&lock);
}

void action_log_clear_ota()
{
    taskENTER_CRITICAL(&lock);
    if (source == ActionLogSource::OTA)
    {
        visible = false;
        source = ActionLogSource::NONE;
        ota_active = false;
        indeterminate = false;
        progress_percentage = -1;
        expires_at_ms = 0;
        visible_since_ms = 0;
        message[0] = '\0';
    }
    taskEXIT_CRITICAL(&lock);
}

bool action_log_is_visible()
{
    action_log_update();

    taskENTER_CRITICAL(&lock);
    const bool result = visible;
    taskEXIT_CRITICAL(&lock);
    return result;
}

bool action_log_get_snapshot(ActionLogSnapshot& snapshot)
{
    action_log_update();

    taskENTER_CRITICAL(&lock);
    snapshot.visible = visible;
    snapshot.source = source;
    snapshot.ota_active = ota_active;
    snapshot.indeterminate = indeterminate;
    snapshot.progress_percentage = progress_percentage;
    const uint64_t current = now_ms();
    snapshot.animation_phase = static_cast<uint32_t>((current / 35ULL) % 360ULL);
    snapshot.visible_elapsed_ms =
        (visible && visible_since_ms != 0 && current >= visible_since_ms)
            ? static_cast<uint32_t>(std::min<uint64_t>(current - visible_since_ms, UINT32_MAX))
            : 0;
    snapshot.visible_remaining_ms =
        (visible && !ota_active && expires_at_ms > current)
            ? static_cast<uint32_t>(std::min<uint64_t>(expires_at_ms - current, UINT32_MAX))
            : 0;
    std::strncpy(snapshot.message, message, sizeof(snapshot.message) - 1);
    snapshot.message[sizeof(snapshot.message) - 1] = '\0';
    taskEXIT_CRITICAL(&lock);

    return snapshot.visible;
}
