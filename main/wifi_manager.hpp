#pragma once

#include <cstddef>
#include "esp_err.h"

esp_err_t wifi_manager_init();

bool wifi_manager_set_credentials(const char* new_ssid, const char* new_password);
bool wifi_manager_has_credentials();
bool wifi_manager_connect(unsigned timeout_ms = 45000);
/** How many join attempts the last wifi_manager_connect() made (up to 3). */
unsigned wifi_manager_last_attempts();
void wifi_manager_disconnect();

bool wifi_manager_is_connected();
void wifi_manager_get_status(char* output, std::size_t output_size);
/** True only if the Wi-Fi driver initialization call failed at boot. */
bool wifi_manager_driver_init_failed();
