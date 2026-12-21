#include "engine_lock.hpp"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"

namespace
{
const char* TAG = "ENGINE_LOCK";
StaticSemaphore_t lock_buffer;
SemaphoreHandle_t lock_handle = nullptr;
}

void engine_lock_init()
{
    if (lock_handle == nullptr)
    {
        lock_handle = xSemaphoreCreateRecursiveMutexStatic(&lock_buffer);
    }
}

bool engine_lock_take(uint32_t timeout_ms)
{
    if (lock_handle == nullptr)
    {
        return true;
    }
    const TickType_t ticks =
        timeout_ms == UINT32_MAX ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    if (xSemaphoreTakeRecursive(lock_handle, ticks) == pdTRUE)
    {
        return true;
    }
    ESP_LOGW(TAG, "Engine busy: lock not taken within %u ms", static_cast<unsigned>(timeout_ms));
    return false;
}

void engine_lock_give()
{
    if (lock_handle != nullptr)
    {
        xSemaphoreGiveRecursive(lock_handle);
    }
}
