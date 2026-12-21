#pragma once
/* Host-test stand-in for ESP-IDF esp_timer.h: time is set by the test (fake_time.hpp). */
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int64_t esp_timer_get_time(void);
#ifdef __cplusplus
}
#endif
