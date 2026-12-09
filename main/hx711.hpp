#pragma once

#include <cstdint>

#include "driver/gpio.h"
#include "esp_err.h"

struct Hx711Config
{
    gpio_num_t dout_gpio = GPIO_NUM_5;
    gpio_num_t sck_gpio = GPIO_NUM_6;
    uint32_t ready_timeout_us = 3000;
};

esp_err_t hx711_init(const Hx711Config& config);
bool hx711_is_initialized();
bool hx711_is_ready();

/*
 * Reads one signed 24-bit conversion.
 * Returns false if DOUT did not become ready before timeout
 * (config.ready_timeout_us, or timeout_us for the second form;
 * 0 = only read when a conversion is already waiting).
 * The 25 clock pulses run in a critical section (about 50 us) so an
 * interrupt can never hold SCK high past the 60 us power-down limit.
 */
bool hx711_read_raw(int32_t& raw_value);
bool hx711_read_raw_wait(int32_t& raw_value, uint32_t timeout_us);

/*
 * Sends 25 clock pulses total, selecting channel A gain 128.
 */
void hx711_power_down();
void hx711_power_up();