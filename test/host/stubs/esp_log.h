#pragma once
/* Host-test stand-in for ESP-IDF esp_log.h: logs go to stderr only when FROST_TEST_VERBOSE is set. */
#include <stdio.h>
#include <stdlib.h>
#define FROST_TEST_LOG(level, tag, fmt, ...) \
    do { if (getenv("FROST_TEST_VERBOSE")) fprintf(stderr, level " (%s) " fmt "\n", tag, ##__VA_ARGS__); } while (0)
#define ESP_LOGE(tag, fmt, ...) FROST_TEST_LOG("E", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) FROST_TEST_LOG("W", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) FROST_TEST_LOG("I", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) FROST_TEST_LOG("D", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGV(tag, fmt, ...) FROST_TEST_LOG("V", tag, fmt, ##__VA_ARGS__)
