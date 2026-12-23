#include "dfplayer.hpp"
#include "fault_detect.hpp"
#include "frost_tune.hpp"

#include <algorithm>
#include <cstdint>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace
{
constexpr uart_port_t UART_PORT = UART_NUM_1;
// Fixed, as on the main branch: ESP32 IO17 -> DFPlayer RX, DFPlayer TX -> ESP32 IO18.
constexpr gpio_num_t TX_PIN = GPIO_NUM_17;
constexpr gpio_num_t RX_PIN = GPIO_NUM_18;
constexpr gpio_num_t BUSY_PIN = GPIO_NUM_14;
constexpr int BAUD_RATE = 9600;
constexpr int RX_BUFFER_SIZE = 512;
constexpr uint8_t FEEDBACK = 0x00;

constexpr uint8_t CMD_QUERY_STATUS = 0x42;
constexpr uint8_t CMD_PLAY_FOLDER_TRACK = 0x0F;  // /NN/NNN.mp3, parameter = folder << 8 | track
constexpr uint8_t CMD_PLAY_TRACK = 0x12;
constexpr uint8_t CMD_SET_VOLUME = 0x06;
constexpr uint8_t CMD_SELECT_DEVICE = 0x09;
constexpr uint8_t CMD_RESUME = 0x0D;
constexpr uint8_t CMD_PAUSE = 0x0E;
constexpr uint8_t CMD_ADVERTISE = 0x13;
constexpr uint8_t CMD_STOP = 0x16;

constexpr uint16_t DEVICE_TF_CARD = 0x0002;

const char* TAG = "DFPLAYER";
bool initialized = false;
volatile bool card_available = true;   // false while the ESP32 owns the shared SD card

DfFrameParser rx_parser;
SdCardCheck card_check;
BusyLineCheck busy_check;

void handle_frame(uint8_t command, uint16_t parameter)
{
    if (command == CMD_QUERY_STATUS || !card_available) return;
    const bool before = card_check.fault();
    card_check.on_frame(command, parameter);
    if (card_check.fault() != before)
        ESP_LOGW(TAG, "SD card %s (frame 0x%02X parameter %u)", card_check.fault() ? "fault" : "ok", command,
                 static_cast<unsigned>(parameter));
}

uint16_t checksum(
    uint8_t command,
    uint8_t feedback,
    uint16_t parameter)
{
    const uint16_t sum =
        0xFFU +
        0x06U +
        command +
        feedback +
        ((parameter >> 8U) & 0xFFU) +
        (parameter & 0xFFU);

    return static_cast<uint16_t>(0U - sum);
}

esp_err_t send_command(
    uint8_t command,
    uint16_t parameter)
{
    if (!card_available && (command == CMD_PLAY_TRACK || command == CMD_PLAY_FOLDER_TRACK ||
                            command == CMD_ADVERTISE || command == CMD_RESUME))
    {
        ESP_LOGW(TAG, "Command 0x%02X skipped: SD card is with the ESP32 (audio upload)", command);
        return ESP_ERR_INVALID_STATE;
    }

    if (!initialized && command != CMD_SELECT_DEVICE)
    {
        ESP_LOGW(TAG, "Command 0x%02X sent before initialization", command);
    }

    const uint16_t value =
        checksum(command, FEEDBACK, parameter);

    const uint8_t frame[10] = {
        0x7E,
        0xFF,
        0x06,
        command,
        FEEDBACK,
        static_cast<uint8_t>((parameter >> 8U) & 0xFFU),
        static_cast<uint8_t>(parameter & 0xFFU),
        static_cast<uint8_t>((value >> 8U) & 0xFFU),
        static_cast<uint8_t>(value & 0xFFU),
        0xEF
    };

    const int written =
        uart_write_bytes(
            UART_PORT,
            reinterpret_cast<const char*>(frame),
            sizeof(frame)
        );

    if (written != static_cast<int>(sizeof(frame)))
    {
        ESP_LOGE(
            TAG,
            "UART write failed: wrote %d of %u bytes",
            written,
            static_cast<unsigned>(sizeof(frame))
        );

        return ESP_FAIL;
    }

    const esp_err_t result =
        uart_wait_tx_done(
            UART_PORT,
            pdMS_TO_TICKS(200)
        );

    if (result == ESP_OK)
    {
        ESP_LOGI(
            TAG,
            "Command=0x%02X parameter=%u",
            command,
            static_cast<unsigned>(parameter)
        );
    }

    return result;
}
}

esp_err_t dfplayer_init(uint8_t volume)
{
    if (initialized)
    {
        return dfplayer_set_volume(volume);
    }

    const uart_config_t uart_config = {
        .baud_rate = BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 0,
        .source_clk = UART_SCLK_DEFAULT,
        .flags = {}
    };

    esp_err_t result =
        uart_driver_install(
            UART_PORT,
            RX_BUFFER_SIZE,
            0,
            0,
            nullptr,
            0
        );

    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGE(TAG, "UART driver install failed: %s", esp_err_to_name(result));
        return result;
    }

    ESP_RETURN_ON_ERROR(
        uart_param_config(UART_PORT, &uart_config),
        TAG,
        "UART parameter configuration failed"
    );

    ESP_RETURN_ON_ERROR(
        uart_set_pin(
            UART_PORT,
            TX_PIN,
            RX_PIN,
            UART_PIN_NO_CHANGE,
            UART_PIN_NO_CHANGE
        ),
        TAG,
        "UART pin configuration failed"
    );

    const gpio_config_t busy_config = {
        .pin_bit_mask = 1ULL << BUSY_PIN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };

    ESP_RETURN_ON_ERROR(
        gpio_config(&busy_config),
        TAG,
        "BUSY pin configuration failed"
    );

    ESP_LOGI(TAG, "Waiting for DFPlayer and TF card...");
    vTaskDelay(pdMS_TO_TICKS(4000));

    {
        // Diagnostic: the module normally sends a power-on/card-online frame here.
        uint8_t boot_bytes[64] = {};
        const int n = uart_read_bytes(UART_PORT, boot_bytes, sizeof(boot_bytes), 0);
        ESP_LOGW(TAG, "Bytes received during power-up wait: %d, RX pin level=%d", n, gpio_get_level(RX_PIN));
        // Diagnostic: with the weak pull-up on, a floating (open) line reads 1;
        // a line actively held low (short, or module TX stuck low) still reads 0.
        gpio_pullup_en(RX_PIN);
        vTaskDelay(pdMS_TO_TICKS(20));
        ESP_LOGW(TAG, "RX pin level with internal pull-up: %d", gpio_get_level(RX_PIN));
        if (n > 0) ESP_LOG_BUFFER_HEX_LEVEL(TAG, boot_bytes, n, ESP_LOG_WARN);
        for (int i = 0; i < n; ++i)
        {
            uint8_t command = 0;
            uint16_t parameter = 0;
            if (rx_parser.push(boot_bytes[i], command, parameter)) handle_frame(command, parameter);
        }
    }

    initialized = true;

    ESP_RETURN_ON_ERROR(
        send_command(CMD_SELECT_DEVICE, DEVICE_TF_CARD),
        TAG,
        "TF card selection failed"
    );

    vTaskDelay(pdMS_TO_TICKS(500));

    ESP_RETURN_ON_ERROR(
        dfplayer_set_volume(volume),
        TAG,
        "Volume configuration failed"
    );

    ESP_LOGI(
        TAG,
        "Ready: TX=%d RX=%d BUSY=%d volume=%u",
        static_cast<int>(TX_PIN),
        static_cast<int>(RX_PIN),
        static_cast<int>(BUSY_PIN),
        static_cast<unsigned>(std::min<uint8_t>(volume, 30))
    );

    return ESP_OK;
}

void dfplayer_set_card_available(bool available)
{
    card_available = available;
    card_check.reset();
    busy_check.reset();
}

bool dfplayer_card_available()
{
    return card_available;
}

esp_err_t dfplayer_reconnect(uint8_t volume)
{
    if (!initialized) return dfplayer_init(volume);
    // After a supply reset the module reports 0x3F within ~0.5-3 s (more with many files).
    uart_flush_input(UART_PORT);
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(5000);
    bool online = false;
    uint8_t frame[10] = {};
    size_t used = 0;
    while (!online && static_cast<int32_t>(deadline - xTaskGetTickCount()) > 0)
    {
        uint8_t byte = 0;
        if (uart_read_bytes(UART_PORT, &byte, 1, pdMS_TO_TICKS(50)) != 1) continue;
        if (used == 0 && byte != 0x7E) continue;
        frame[used++] = byte;
        if (used < sizeof(frame)) continue;
        online = frame[3] == 0x3F || frame[3] == 0x3A;
        if (online) card_check.on_frame(frame[3], static_cast<uint16_t>((frame[5] << 8) | frame[6]));
        used = 0;
    }
    ESP_LOGI(TAG, "Reconnect after SD hand-back: %s", online ? "module online" : "no power-on frame, continuing");
    vTaskDelay(pdMS_TO_TICKS(200));
    send_command(CMD_SELECT_DEVICE, DEVICE_TF_CARD);
    vTaskDelay(pdMS_TO_TICKS(500));
    card_available = true;
    return dfplayer_set_volume(volume);
}

esp_err_t dfplayer_set_volume(uint8_t volume)
{
    return send_command(
        CMD_SET_VOLUME,
        std::min<uint8_t>(volume, 30)
    );
}

esp_err_t dfplayer_play_track(uint16_t track)
{
    if (track == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    return send_command(CMD_PLAY_TRACK, track);
}

esp_err_t dfplayer_play_advertisement(uint16_t track)
{
    if (track == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    return send_command(CMD_ADVERTISE, track);
}

esp_err_t dfplayer_play_folder_track(uint8_t folder, uint8_t track)
{
    if (folder < 1 || folder > 99 || track == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    return send_command(
        CMD_PLAY_FOLDER_TRACK,
        static_cast<uint16_t>((static_cast<uint16_t>(folder) << 8U) | track)
    );
}

esp_err_t dfplayer_pause()
{
    return send_command(CMD_PAUSE, 0);
}

esp_err_t dfplayer_resume()
{
    return send_command(CMD_RESUME, 0);
}

esp_err_t dfplayer_stop()
{
    return send_command(CMD_STOP, 0);
}

bool dfplayer_is_playing()
{
    return gpio_get_level(BUSY_PIN) == 0;
}

void dfplayer_update()
{
    uint8_t data[64];

    const int length =
        uart_read_bytes(
            UART_PORT,
            data,
            sizeof(data),
            0
        );

    if (length > 0)
    {
        ESP_LOG_BUFFER_HEX_LEVEL(TAG, data, length, ESP_LOG_DEBUG);
        for (int i = 0; i < length; ++i)
        {
            uint8_t command = 0;
            uint16_t parameter = 0;
            if (rx_parser.push(data[i], command, parameter)) handle_frame(command, parameter);
        }
    }
}
// Query the module and require a valid reply. UART transmit alone does not
// establish that a player is physically connected.
bool dfplayer_is_healthy()
{
    if (!initialized) return false;
    dfplayer_update();   // card and error frames that are already waiting (FR-ERR-06)
    uart_flush_input(UART_PORT);
    if (send_command(CMD_QUERY_STATUS, 0) != ESP_OK) return false;
    DfFrameParser parser;
    uint8_t raw[32] = {};  // diagnostic: every byte received during the query
    size_t raw_used = 0;
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(tune_u(TuneId::AUDIO_REPLY_MS));  /* Macros tab (frost_tune) */
    while (static_cast<int32_t>(deadline - xTaskGetTickCount()) > 0)
    {
        uint8_t byte = 0;
        if (uart_read_bytes(UART_PORT, &byte, 1, pdMS_TO_TICKS(20)) != 1) continue;
        if (raw_used < sizeof(raw)) raw[raw_used++] = byte;
        uint8_t command = 0;
        uint16_t parameter = 0;
        if (!parser.push(byte, command, parameter)) continue;
        if (command != CMD_QUERY_STATUS)
        {
            handle_frame(command, parameter);
            continue;
        }
        const uint8_t status = static_cast<uint8_t>(parameter & 0xFFU);   // 0 stopped, 1 playing, 2 paused
        if (status <= 2)
        {
            const bool busy_low = dfplayer_is_playing();
            busy_check.sample(status == 1, busy_low);
            if (status == 1 && busy_low) card_check.on_playing();
        }
        return true;
    }
    ESP_LOGW(TAG, "Status query: no valid reply, %u raw bytes, BUSY=%d RX level=%d", static_cast<unsigned>(raw_used),
             gpio_get_level(BUSY_PIN), gpio_get_level(RX_PIN));
    if (raw_used > 0) ESP_LOG_BUFFER_HEX_LEVEL(TAG, raw, raw_used, ESP_LOG_WARN);
    return false;
}

bool dfplayer_card_fault()
{
    return card_check.fault();
}

bool dfplayer_busy_stuck()
{
    return busy_check.fault();
}
