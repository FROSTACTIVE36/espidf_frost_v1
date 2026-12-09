#include "sd_share.hpp"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <initializer_list>
#include <strings.h>
#include <sys/stat.h>

#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"

namespace
{
const char* TAG = "SD_SHARE";
constexpr const char* MP3_DIR = "/sdcard/mp3";

/* Pins from the schematic (ESP32-S3-WROOM-1) and the transfer sketch. */
constexpr gpio_num_t MUX_PIN = GPIO_NUM_40;    // RL2: card lines, HIGH = ESP32, LOW = DFPlayer
constexpr gpio_num_t POWER_PIN = GPIO_NUM_38;  // TR2: card + DFPlayer supply, LOW = on, HIGH = off
constexpr gpio_num_t SD_CS = GPIO_NUM_21;      // MC_CS
constexpr gpio_num_t SD_SCK = GPIO_NUM_15;     // MC-CLK
constexpr gpio_num_t SD_MOSI = GPIO_NUM_47;    // MC-CMD
constexpr gpio_num_t SD_MISO = GPIO_NUM_48;    // MC-DAT
constexpr int MUX_ESP32 = 1, MUX_DFPLAYER = 0;
constexpr int POWER_ON = 0, POWER_OFF = 1;

constexpr uint32_t MUX_SETTLE_MS = 500;       // after the mux switch, before the power reset
constexpr uint32_t POWER_OFF_MS = 1000;       // supply off time
constexpr uint32_t SD_POWER_SETTLE_MS = 250;  // after power returns, before mounting
constexpr int MOUNT_ATTEMPTS = 3;
constexpr spi_host_device_t SD_HOST = SPI3_HOST;  // the display uses SPI2_HOST

SdOwner owner = SdOwner::DFPLAYER;
sdmmc_card_t* card = nullptr;
bool bus_ready = false;

void out_pin(gpio_num_t pin, int level)
{
    gpio_set_level(pin, level);  // set first so the pin starts at the wanted level
    gpio_config_t c = {};
    c.pin_bit_mask = 1ULL << pin;
    c.mode = GPIO_MODE_OUTPUT;
    gpio_config(&c);
    gpio_set_level(pin, level);
}

void power_cycle()
{
    ESP_LOGI(TAG, "Power reset: SD/DFPlayer off");
    gpio_set_level(POWER_PIN, POWER_OFF);
    vTaskDelay(pdMS_TO_TICKS(POWER_OFF_MS));
    gpio_set_level(POWER_PIN, POWER_ON);
    ESP_LOGI(TAG, "Power reset: SD/DFPlayer on");
}

void switch_mux(int level)
{
    gpio_set_level(MUX_PIN, level);
    ESP_LOGI(TAG, "Mux: SD lines -> %s", level == MUX_ESP32 ? "ESP32" : "DFPlayer");
    vTaskDelay(pdMS_TO_TICKS(MUX_SETTLE_MS));
    power_cycle();
}

void release_bus()
{
    if (card)
    {
        esp_vfs_fat_sdcard_unmount(SD_SHARE_MOUNT, card);
        card = nullptr;
    }
    if (bus_ready)
    {
        spi_bus_free(SD_HOST);
        bus_ready = false;
    }
    // Leave the SPI pins as inputs so they do not fight the DFPlayer side of the mux.
    for (gpio_num_t p : {SD_SCK, SD_MOSI, SD_MISO}) gpio_reset_pin(p);
    out_pin(SD_CS, 1);
}
} // namespace

void sd_share_board_init()
{
    out_pin(POWER_PIN, POWER_ON);
    out_pin(MUX_PIN, MUX_DFPLAYER);
    out_pin(SD_CS, 1);
    owner = SdOwner::DFPLAYER;
    ESP_LOGI(TAG, "Board: SD/DFPlayer power on (GPIO%d), card on DFPlayer (GPIO%d)", POWER_PIN, MUX_PIN);
}

SdOwner sd_share_owner()
{
    return owner;
}

esp_err_t sd_share_take_for_esp32()
{
    if (owner == SdOwner::ESP32 && card) return ESP_OK;

    out_pin(SD_CS, 1);
    switch_mux(MUX_ESP32);
    owner = SdOwner::ESP32;
    vTaskDelay(pdMS_TO_TICKS(SD_POWER_SETTLE_MS));

    spi_bus_config_t bus = {};
    bus.mosi_io_num = SD_MOSI;
    bus.miso_io_num = SD_MISO;
    bus.sclk_io_num = SD_SCK;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    bus.max_transfer_sz = 4096;
    esp_err_t err = spi_bus_initialize(SD_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(err));
        return err;
    }
    bus_ready = true;
    // The card lines run through the relay mux: weak pull-ups keep DO/DI/CS defined while the card
    // is idle (the SD spec wants pull-ups on these lines; the sketch's Arduino SD library sets them too).
    for (gpio_num_t p : {SD_MISO, SD_MOSI, SD_CS}) gpio_pullup_en(p);

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SD_HOST;
    host.max_freq_khz = 1000;  // the sketch mounts at 1 MHz; the relay mux adds capacitance
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = SD_CS;
    slot.host_id = SD_HOST;

    esp_vfs_fat_sdmmc_mount_config_t mount = {};
    mount.format_if_mount_failed = false;  // never format the user's card
    mount.max_files = 3;
    mount.allocation_unit_size = 16 * 1024;

    for (int attempt = 1; attempt <= MOUNT_ATTEMPTS; ++attempt)
    {
        err = esp_vfs_fat_sdspi_mount(SD_SHARE_MOUNT, &host, &slot, &mount, &card);
        if (err == ESP_OK)
        {
            ESP_LOGI(TAG, "SD card mounted (attempt %d): %s, %llu MB", attempt, card->cid.name,
                     static_cast<unsigned long long>(card->csd.capacity) * card->csd.sector_size / (1024ULL * 1024ULL));
            mkdir(MP3_DIR, 0775);
            return ESP_OK;
        }
        ESP_LOGW(TAG, "SD mount attempt %d of %d failed: %s", attempt, MOUNT_ATTEMPTS, esp_err_to_name(err));
        card = nullptr;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    return err;
}

esp_err_t sd_share_return_to_dfplayer()
{
    release_bus();
    switch_mux(MUX_DFPLAYER);
    owner = SdOwner::DFPLAYER;
    return ESP_OK;
}

size_t sd_share_list_tracks(char* out, size_t out_size)
{
    if (!out || out_size == 0) return 0;
    out[0] = '\0';
    if (owner != SdOwner::ESP32 || !card) return 0;

    DIR* dir = opendir(MP3_DIR);
    if (!dir) return 0;
    size_t used = 0, count = 0;
    while (dirent* e = readdir(dir))
    {
        const char* n = e->d_name;
        if (std::strlen(n) != 8 || strcasecmp(n + 4, ".mp3") != 0) continue;
        if (!isdigit((unsigned char)n[0]) || !isdigit((unsigned char)n[1]) || !isdigit((unsigned char)n[2]) ||
            !isdigit((unsigned char)n[3]))
            continue;
        const int track = (n[0] - '0') * 1000 + (n[1] - '0') * 100 + (n[2] - '0') * 10 + (n[3] - '0');
        if (track < 1) continue;
        const int w = std::snprintf(out + used, out_size - used, "%s%d", count ? "," : "", track);
        if (w < 0 || static_cast<size_t>(w) >= out_size - used) break;
        used += static_cast<size_t>(w);
        ++count;
    }
    closedir(dir);
    return count;
}
