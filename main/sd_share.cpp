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
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "sdmmc_cmd.h"
#include "diskio_impl.h"
#include "diskio_sdmmc.h"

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
constexpr uint32_t SD_POWER_SETTLE_MS = 500;  // after power returns, before mounting (250 gave CRC errors on the first try)
constexpr uint32_t MOUNT_RETRY_MS = 500;      // between mount attempts
constexpr int MOUNT_ATTEMPTS = 5;   // 2026-12-10 COM11 board: CRC errors on attempts 1-2, mounted on a later one
constexpr spi_host_device_t SD_HOST = SPI3_HOST;  // the display uses SPI2_HOST
constexpr int IO_ATTEMPTS = 5;

/*
 * Sector access with retries. On this board single SD commands fail now and
 * then while Wi-Fi is busy (timeouts and garbled replies, seen on the bench);
 * the next attempt works. The stock FATFS driver gives up on the first error,
 * which spoils the open file, so this one is registered in its place.
 */
sdmmc_card_t* io_card = nullptr;
unsigned io_retries = 0;

/*
 * Bounce buffer for sector access from buffers the SPI DMA cannot use (the FATFS window,
 * a PSRAM buffer). Without it the SD driver allocates one from internal DMA RAM on every such
 * access; during an upload Wi-Fi can hold all of that RAM, the allocation fails, and the failure
 * looked like a dead card (2026-12-12: re-init and power cycle mid-file, upload lost).
 * Allocated once, kept for the life of the firmware.
 */
constexpr size_t IO_DMA_BUF_SIZE = 4096;
void* io_dma_buf = nullptr;
constexpr int NO_MEM_WAITS = 50;   // 50 x 20 ms: wait for RAM, never treat it as a card fault
bool io_dead = false;   // recovery failed: fail fast until the card is handed over again

DSTATUS io_init(BYTE) { return io_card ? 0 : STA_NOINIT; }
DSTATUS io_status(BYTE) { return io_card ? 0 : STA_NOINIT; }

/*
 * Bring a card back that stopped answering. power_cycle also switches the card
 * supply off and on (the DFPlayer shares it, and has no card during upload).
 * sdmmc_card_init clears the card struct first; when it fails the old struct is
 * restored, since sector access with a half-filled one never returns.
 */
bool recover_card(bool power_cycle)
{
    const sdmmc_card_t saved = *io_card;
    if (power_cycle)
    {
        gpio_set_level(GPIO_NUM_38, 1);   // POWER_PIN, off
        vTaskDelay(pdMS_TO_TICKS(300));
        gpio_set_level(GPIO_NUM_38, 0);   // on
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    const sdmmc_host_t host = saved.host;
    const esp_err_t re = sdmmc_card_init(&host, io_card);
    ESP_LOGW("SD_SHARE", "SD card %s: %s", power_cycle ? "power cycle and re-init" : "re-init", esp_err_to_name(re));
    if (re != ESP_OK) *io_card = saved;
    return re == ESP_OK;
}

template <typename Op>
DRESULT with_retries(const char* what, uint32_t sector, unsigned count, Op op)
{
    if (io_dead) return RES_ERROR;
    int no_mem_waits = 0;
    for (int attempt = 1; attempt <= IO_ATTEMPTS; ++attempt)
    {
        const esp_err_t err = op();
        if (err == ESP_ERR_NO_MEM && no_mem_waits < NO_MEM_WAITS)
        {
            // Out of internal RAM, not a card problem: wait and try again, no re-init or power cycle.
            if (no_mem_waits++ == 0)
                ESP_LOGW("SD_SHARE", "SD %s of sector %u+%u: no DMA memory (internal free %u, largest %u), waiting",
                         what, static_cast<unsigned>(sector), count,
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL)),
                         static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL)));
            vTaskDelay(pdMS_TO_TICKS(20));
            --attempt;
            continue;
        }
        if (err == ESP_OK)
        {
            if (attempt > 1) ESP_LOGW("SD_SHARE", "SD %s of sector %u+%u worked on attempt %d", what,
                                      static_cast<unsigned>(sector), count, attempt);
            return RES_OK;
        }
        ++io_retries;
        vTaskDelay(pdMS_TO_TICKS(20 * attempt));
        // A card that keeps failing has usually reset itself (supply dip): init it again, then power cycle it.
        if (attempt == 2) recover_card(false);
        if (attempt == 3 && !recover_card(true))
        {
            io_dead = true;
            break;
        }
    }
    ESP_LOGE("SD_SHARE", "SD %s of sector %u+%u failed%s", what, static_cast<unsigned>(sector), count,
             io_dead ? ": card not answering until the next hand-over" : " after retries");
    return RES_ERROR;
}

DRESULT io_read(BYTE, BYTE* buff, uint32_t sector, unsigned count)
{
    if (!io_card) return RES_NOTRDY;
    return with_retries("read", sector, count, [&] { return sdmmc_read_sectors(io_card, buff, sector, count); });
}

DRESULT io_write(BYTE, const BYTE* buff, uint32_t sector, unsigned count)
{
    if (!io_card) return RES_NOTRDY;
    return with_retries("write", sector, count, [&] { return sdmmc_write_sectors(io_card, buff, sector, count); });
}

DRESULT io_ioctl(BYTE, BYTE cmd, void* buff)
{
    if (!io_card) return RES_NOTRDY;
    switch (cmd)
    {
        case CTRL_SYNC: return RES_OK;
        case GET_SECTOR_COUNT: *static_cast<DWORD*>(buff) = io_card->csd.capacity; return RES_OK;
        case GET_SECTOR_SIZE: *static_cast<WORD*>(buff) = io_card->csd.sector_size; return RES_OK;
        default: return RES_ERROR;
    }
}

const ff_diskio_impl_t RETRY_IO = {io_init, io_status, io_read, io_write, io_ioctl};

SdOwner owner = SdOwner::DFPLAYER;
SemaphoreHandle_t sd_mutex = nullptr;
StaticSemaphore_t sd_mutex_buf;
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

void release_bus()
{
    if (card)
    {
        esp_vfs_fat_sdcard_unmount(SD_SHARE_MOUNT, card);
        card = nullptr;
        io_card = nullptr;
        io_dead = false;
        heap_caps_free(io_dma_buf);   // the next mount allocates it again
        io_dma_buf = nullptr;
        if (io_retries) ESP_LOGW(TAG, "SD commands retried %u time(s) this session", io_retries);
        io_retries = 0;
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

bool sd_share_lock(uint32_t timeout_ms)
{
    if (!sd_mutex) sd_mutex = xSemaphoreCreateRecursiveMutexStatic(&sd_mutex_buf);
    return xSemaphoreTakeRecursive(sd_mutex, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void sd_share_unlock()
{
    if (sd_mutex) xSemaphoreGiveRecursive(sd_mutex);
}

void sd_share_board_init()
{
    if (!sd_mutex) sd_mutex = xSemaphoreCreateRecursiveMutexStatic(&sd_mutex_buf);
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

namespace
{
bool init_bus()
{
    spi_bus_config_t bus = {};
    bus.mosi_io_num = SD_MOSI;
    bus.miso_io_num = SD_MISO;
    bus.sclk_io_num = SD_SCK;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    bus.max_transfer_sz = 4096;
    // Called from the upload worker on core 1: the SPI interrupt is allocated there too.
    const esp_err_t err = spi_bus_initialize(SD_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(err));
        return false;
    }
    bus_ready = true;
    // The card lines run through the relay mux: weak pull-ups keep DO/DI/CS defined while the card
    // is idle (the SD spec wants pull-ups on these lines; the sketch's Arduino SD library sets them too).
    for (gpio_num_t p : {SD_MISO, SD_MOSI, SD_CS}) gpio_pullup_en(p);
    return true;
}

esp_err_t mount_once(int attempt)
{
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SD_HOST;
    host.max_freq_khz = 1000;  // the sketch mounts at 1 MHz; the relay mux adds capacitance
    if (!io_dma_buf) io_dma_buf = heap_caps_malloc(IO_DMA_BUF_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    host.dma_aligned_buffer = io_dma_buf;   // nullptr: the driver allocates per access, as before
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = SD_CS;
    slot.host_id = SD_HOST;

    esp_vfs_fat_sdmmc_mount_config_t mount = {};
    mount.format_if_mount_failed = false;  // never format the user's card
    mount.max_files = 3;
    mount.allocation_unit_size = 16 * 1024;

    const esp_err_t err = esp_vfs_fat_sdspi_mount(SD_SHARE_MOUNT, &host, &slot, &mount, &card);
    if (err == ESP_OK)
    {
        ESP_LOGI(TAG, "SD card mounted (attempt %d): %s, %llu MB", attempt, card->cid.name,
                 static_cast<unsigned long long>(card->csd.capacity) * card->csd.sector_size / (1024ULL * 1024ULL));
        io_card = card;
        io_dead = false;
        const BYTE pdrv = ff_diskio_get_pdrv_card(card);
        if (pdrv != 0xFF) ff_diskio_register(pdrv, &RETRY_IO);
        mkdir(MP3_DIR, 0775);
        return ESP_OK;
    }
    ESP_LOGW(TAG, "SD mount attempt %d of %d failed: %s", attempt, MOUNT_ATTEMPTS, esp_err_to_name(err));
    card = nullptr;
    return err;
}

enum class Step : uint8_t { IDLE, MUX_SETTLE, POWER_OFF, POWER_SETTLE, MOUNT_RETRY };
struct
{
    Step step = Step::IDLE;
    SdOwner to = SdOwner::DFPLAYER;
    uint64_t due_ms = 0;
    int attempt = 0;
    bool locked = false;
} ho;

SdHandover finish(SdHandover result)
{
    ho.step = Step::IDLE;
    if (ho.locked) sd_share_unlock();
    ho.locked = false;
    return result;
}

uint64_t now_ms_local()
{
    return static_cast<uint64_t>(esp_timer_get_time() / 1000);
}
} // namespace

void sd_share_handover_begin(SdOwner to, uint64_t now_ms)
{
    if (!ho.locked) ho.locked = sd_share_lock(30000);   // a running write finishes first
    ho.to = to;
    ho.attempt = 0;
    if (to == SdOwner::ESP32) out_pin(SD_CS, 1);
    else release_bus();   // unmount and free the SPI bus before the lines go to the DFPlayer
    gpio_set_level(MUX_PIN, to == SdOwner::ESP32 ? MUX_ESP32 : MUX_DFPLAYER);
    ESP_LOGI(TAG, "Mux: SD lines -> %s (power reset in %u ms)", to == SdOwner::ESP32 ? "ESP32" : "DFPlayer",
             static_cast<unsigned>(MUX_SETTLE_MS));
    ho.step = Step::MUX_SETTLE;
    ho.due_ms = now_ms + MUX_SETTLE_MS;
}

SdHandover sd_share_handover_poll(uint64_t now_ms)
{
    if (ho.step == Step::IDLE) return SdHandover::DONE;
    if (now_ms < ho.due_ms) return SdHandover::BUSY;
    switch (ho.step)
    {
        case Step::MUX_SETTLE:
            gpio_set_level(POWER_PIN, POWER_OFF);
            ESP_LOGI(TAG, "Power reset: SD/DFPlayer off for %u ms", static_cast<unsigned>(POWER_OFF_MS));
            ho.step = Step::POWER_OFF;
            ho.due_ms = now_ms + POWER_OFF_MS;
            return SdHandover::BUSY;

        case Step::POWER_OFF:
            gpio_set_level(POWER_PIN, POWER_ON);
            owner = ho.to;
            ESP_LOGI(TAG, "Power reset: SD/DFPlayer on (%s in %u ms)",
                     ho.to == SdOwner::ESP32 ? "mount" : "DFPlayer start", static_cast<unsigned>(SD_POWER_SETTLE_MS));
            ho.step = Step::POWER_SETTLE;
            ho.due_ms = now_ms + SD_POWER_SETTLE_MS;
            return SdHandover::BUSY;

        case Step::POWER_SETTLE:
            if (ho.to == SdOwner::DFPLAYER) return finish(SdHandover::DONE);
            if (!init_bus()) return finish(SdHandover::FAILED);
            [[fallthrough]];

        case Step::MOUNT_RETRY:
            if (mount_once(++ho.attempt) == ESP_OK) return finish(SdHandover::DONE);
            if (ho.attempt >= MOUNT_ATTEMPTS) return finish(SdHandover::FAILED);
            ho.step = Step::MOUNT_RETRY;
            ho.due_ms = now_ms_local() + MOUNT_RETRY_MS;   // from the end of this try (a try takes up to 0.5 s)
            return SdHandover::BUSY;

        case Step::IDLE:
            break;
    }
    return SdHandover::DONE;
}

/* Blocking forms of the same sequence (not used by the upload worker, which polls). */
esp_err_t sd_share_take_for_esp32()
{
    SdLock lock(30000);
    if (!lock) return ESP_ERR_TIMEOUT;
    if (owner == SdOwner::ESP32 && card) return ESP_OK;
    sd_share_handover_begin(SdOwner::ESP32, now_ms_local());
    SdHandover r;
    while ((r = sd_share_handover_poll(now_ms_local())) == SdHandover::BUSY) vTaskDelay(pdMS_TO_TICKS(10));
    return r == SdHandover::DONE ? ESP_OK : ESP_FAIL;
}

esp_err_t sd_share_return_to_dfplayer()
{
    SdLock lock(30000);
    sd_share_handover_begin(SdOwner::DFPLAYER, now_ms_local());
    while (sd_share_handover_poll(now_ms_local()) == SdHandover::BUSY) vTaskDelay(pdMS_TO_TICKS(10));
    return ESP_OK;
}

size_t sd_share_list_tracks(char* out, size_t out_size)
{
    if (!out || out_size == 0) return 0;
    out[0] = '\0';
    SdLock lock(5000);
    if (!lock || owner != SdOwner::ESP32 || !card) return 0;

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
