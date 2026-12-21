#pragma once

/*
 * NFR-CON-01: one lock for the shared reminder engine, Pomodoro, statistics
 * and configuration state.
 *
 * The main loop owns this state and holds the lock for the part of each
 * iteration that reads or changes it. Any other task (the BLE JSON worker,
 * the NimBLE host task running BLE commands, the serial console) must hold
 * the lock while it touches the same state.
 *
 * The lock is a recursive FreeRTOS mutex, so a task that already holds it
 * may call code that takes it again. Calls made before engine_lock_init()
 * are a no-op (single-task boot code).
 */

#include <cstdint>

void engine_lock_init();

/* Waits up to timeout_ms (UINT32_MAX = forever). Returns true when held. */
bool engine_lock_take(uint32_t timeout_ms = UINT32_MAX);

void engine_lock_give();

/* Scoped holder: check held() when a timeout is given. */
class EngineLockGuard
{
public:
    explicit EngineLockGuard(uint32_t timeout_ms = UINT32_MAX)
        : held_(engine_lock_take(timeout_ms))
    {
    }

    ~EngineLockGuard()
    {
        if (held_)
        {
            engine_lock_give();
        }
    }

    bool held() const { return held_; }

    EngineLockGuard(const EngineLockGuard&) = delete;
    EngineLockGuard& operator=(const EngineLockGuard&) = delete;

private:
    bool held_;
};
