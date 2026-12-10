#pragma once
#include <stdint.h>
#include "esp_err.h"

esp_err_t ws2812_init(int gpio, int count);
void ws2812_set(int index, uint8_t r, uint8_t g, uint8_t b);
void ws2812_clear(void);
esp_err_t ws2812_show(void);
