#include "bluetooth.hpp"
#include "engine_lock.hpp"
#include "ble_security.hpp"
#include "habit_log.hpp"
#include "sadhana.hpp"
#include "frost_errors.hpp"

// NFR-SEC-03: the developer key is per device, set at the factory (dev_key.hpp).
#include "dev_key.hpp"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include <cstddef>
#include <cstdlib>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <cstdio>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/util/util.h"

extern "C" void ble_store_config_init(void);

/* NFR-SEC-01: set to 0 only for a bench build that must talk to an old app. */
#ifndef FROST_BLE_REQUIRE_ENCRYPTION
#define FROST_BLE_REQUIRE_ENCRYPTION 1
#endif

#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "rtc_ds3231.hpp"
#include "pomodoro.hpp"
#include "reminder_types.hpp"
#include "esp_attr.h"
#include "bottle_calibration.hpp"
#include "user_statistics.hpp"
#include "statistics_history.hpp"
#include "wifi_manager.hpp"
#include "audio_upload.hpp"
#include "dfplayer.hpp"
#include "aura_ui.hpp"
#include "ota_manager.hpp"
#include "demo_mode.hpp"
#include "action_log.hpp"
#include "audio_manager.hpp"
#include "consumption_tracker.hpp"
#include <cstring>


static const char *TAG = "FROST_BLE";

static constexpr char VOLUME_NVS_NAMESPACE[] = "frost_audio";
static constexpr char VOLUME_NVS_KEY[] = "volume";
static constexpr char NIGHT_VOLUME_NVS_KEY[] = "night_vol";   // FR-AUD-03, 255 = off

void bluetooth_restore_saved_volume(void)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(VOLUME_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return;
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Cannot open saved volume: %s", esp_err_to_name(err));
        return;
    }

    uint8_t night_volume = AUDIO_NIGHT_VOLUME_OFF;
    if (nvs_get_u8(handle, NIGHT_VOLUME_NVS_KEY, &night_volume) == ESP_OK)
    {
        audio_manager_set_night_volume(night_volume);
    }

    uint8_t volume = 0;
    err = nvs_get_u8(handle, VOLUME_NVS_KEY, &volume);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return;
    if (err != ESP_OK || volume > 30)
    {
        ESP_LOGW(TAG, "Saved volume is invalid: %s", esp_err_to_name(err));
        return;
    }

    if (!audio_manager_set_volume(volume))
    {
        ESP_LOGW(TAG, "Could not restore saved volume %u", static_cast<unsigned>(volume));
    }
}

static esp_err_t save_night_volume(uint8_t volume)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(VOLUME_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(handle, NIGHT_VOLUME_NVS_KEY, volume);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

static esp_err_t save_volume(uint8_t volume)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(VOLUME_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(handle, VOLUME_NVS_KEY, volume);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}


/* =========================================================
 * BLE configuration
 * ========================================================= */

#define BLE_DEFAULT_DEVICE_NAME "FROST"
#define BLE_DEVICE_NAME_MAX_LEN 24
#define BLE_DEVICE_NVS_NAMESPACE "frost_device"
#define BLE_DEVICE_NAME_NVS_KEY "ble_name"

#define BLE_COMMAND_MAX_LEN   128
#define JSON_CONFIG_MAX_LEN   8192
#define JSON_WORKER_STACK_SIZE 8192
#define JSON_WORKER_PRIORITY   5


/*
 * Service UUID:
 *
 * DEBC9A78-5634-12EF-CDAB-89674523F14A
 */
static const ble_uuid128_t frost_service_uuid =
    BLE_UUID128_INIT(
        0x4A, 0xF1, 0x23, 0x45,
        0x67, 0x89, 0xAB, 0xCD,
        0xEF, 0x12, 0x34, 0x56,
        0x78, 0x9A, 0xBC, 0xDE
    );


/*
 * Characteristic UUID:
 *
 * 4AF12345-6789-ABCD-EF12-3456789ABCDE
 */
static const ble_uuid128_t frost_command_uuid =
    BLE_UUID128_INIT(
        0xDE, 0xBC, 0x9A, 0x78,
        0x56, 0x34, 0x12, 0xEF,
        0xCD, 0xAB, 0x89, 0x67,
        0x45, 0x23, 0xF1, 0x4A
    );


static uint8_t own_address_type = 0;
static uint16_t command_value_handle = 0;

static bool ble_initialized = false;
static bool ble_controller_init_failed = false;

/*
 * The user-defined BLE name is stored separately from reminder JSON.
 * It is loaded from NVS before NimBLE advertising starts.
 */
static char current_ble_device_name[BLE_DEVICE_NAME_MAX_LEN + 1] =
    BLE_DEFAULT_DEVICE_NAME;
static std::size_t statistics_line_cursor = 0;
enum class StatisticsExportMode : uint8_t { TODAY, HISTORY, SELECTED_DAY };
static StatisticsExportMode statistics_export_mode = StatisticsExportMode::TODAY;

/*
 * BLE callbacks run in the NimBLE host task. Calibration changes the display,
 * so commands are queued here and consumed by the main application task.
 */
static std::atomic_bool bottle_calibration_start_requested{false};
static std::atomic_bool bottle_calibration_cancel_requested{false};
static std::atomic_bool bind_ok_requested{false};
static std::atomic_bool reminder_ack_requested{false};
static std::atomic_bool reminder_snooze_requested{false};
static std::atomic_bool chakra_start_requested{false};
/* FR-POM-03: 0 = none, else the cycle count of an instant Pomodoro to start. */
static std::atomic_int pomodoro_start_requested{0};
static std::atomic_bool pomodoro_stop_requested{false};
/* FR-REM-04: pause minutes asked for by the app; -1 = none, 0 = end the pause. */
static std::atomic_int pause_requested{-1};
static std::atomic_int sadhana_start_requested{-2};   // -2 none, -1 the first enabled, n = config index
static std::atomic_bool sadhana_reset_requested{false};
static std::atomic_bool bind_reset_requested{false};
static std::atomic_bool dnd_on_requested{false};
static std::atomic_bool dnd_off_requested{false};
static std::atomic_bool service_bypass_on_requested{false};
static std::atomic_bool service_bypass_off_requested{false};
static unsigned service_bypass_failed_attempts = 0;



static bluetooth_json_handler_t
    json_configuration_handler = nullptr;


/* =========================================================
 * JSON reception state
 * ========================================================= */

/* JSON buffers (2 x 8 KB) live in PSRAM: internal RAM is kept for Wi-Fi, BLE and the SD card. */
EXT_RAM_BSS_ATTR static char json_configuration_buffer[
    JSON_CONFIG_MAX_LEN
];

static size_t json_configuration_length = 0;
static bool json_reception_active = false;

/*
 * The NimBLE host callback must remain lightweight. Completed JSON is copied
 * into this worker buffer and parsed by a separate FreeRTOS task.
 */
EXT_RAM_BSS_ATTR static char json_worker_buffer[JSON_CONFIG_MAX_LEN];
static size_t json_worker_length = 0;
static bool json_worker_busy = false;
/* NFR-CON-01: how long BLE work waits for the main loop to release the engine lock. */
static constexpr uint32_t JSON_ENGINE_LOCK_TIMEOUT_MS = 10000;
static constexpr uint32_t BLE_COMMAND_ENGINE_LOCK_TIMEOUT_MS = 2000;
static TaskHandle_t json_worker_task_handle = nullptr;
static portMUX_TYPE json_worker_lock = portMUX_INITIALIZER_UNLOCKED;


/* =========================================================
 * Status returned when characteristic is read
 * ========================================================= */

static char last_ble_status[512] =   // 512 = longest ATT value (AUDIO:LIST_TRACKS)
    "FROST_BLE_READY";

/*
 * One reply slot, read by the app after each command write. Two rules keep a
 * reply from being lost:
 *  - The slot is copied under status_lock, so a reader never sees half of a
 *    value another task is writing (JSON worker, serial console, NimBLE host).
 *  - A result that arrives on its own (the JSON worker's OK:JSON_APPLIED) never
 *    replaces a command reply the app has not read yet. It waits in
 *    pending_async_status and moves into the slot once that reply has been
 *    read in full (all of it, for a long read), so the next read returns it.
 */
static portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;
static bool command_reply_unread = false;
static char pending_async_status[64] = "";
static bool pending_async_valid = false;



/* =========================================================
 * Device identity: BLE name and Bluetooth MAC
 * ========================================================= */

static bool is_valid_device_name(
    const char *name
)
{
    if (name == nullptr)
    {
        return false;
    }

    const size_t length = strlen(name);

    if (
        length == 0 ||
        length > BLE_DEVICE_NAME_MAX_LEN
    )
    {
        return false;
    }

    for (size_t index = 0; index < length; ++index)
    {
        const unsigned char value =
            static_cast<unsigned char>(name[index]);

        /*
         * Keep the advertised name printable and single-line.
         */
        if (value < 0x20 || value > 0x7E)
        {
            return false;
        }
    }

    return true;
}


static void load_ble_device_name(void)
{
    snprintf(
        current_ble_device_name,
        sizeof(current_ble_device_name),
        "%s",
        BLE_DEFAULT_DEVICE_NAME
    );

    nvs_handle_t handle = 0;

    const esp_err_t open_error =
        nvs_open(
            BLE_DEVICE_NVS_NAMESPACE,
            NVS_READONLY,
            &handle
        );

    if (open_error == ESP_ERR_NVS_NOT_FOUND)
    {
        ESP_LOGI(
            TAG,
            "No saved BLE device name; using default: %s",
            current_ble_device_name
        );

        return;
    }

    if (open_error != ESP_OK)
    {
        ESP_LOGW(
            TAG,
            "Could not open BLE device-name NVS: %s",
            esp_err_to_name(open_error)
        );

        return;
    }

    size_t required_length =
        sizeof(current_ble_device_name);

    const esp_err_t read_error =
        nvs_get_str(
            handle,
            BLE_DEVICE_NAME_NVS_KEY,
            current_ble_device_name,
            &required_length
        );

    nvs_close(handle);

    if (
        read_error != ESP_OK ||
        !is_valid_device_name(current_ble_device_name)
    )
    {
        snprintf(
            current_ble_device_name,
            sizeof(current_ble_device_name),
            "%s",
            BLE_DEFAULT_DEVICE_NAME
        );

        ESP_LOGW(
            TAG,
            "Saved BLE name invalid or unavailable; using default: %s",
            current_ble_device_name
        );

        return;
    }

    ESP_LOGI(
        TAG,
        "Loaded BLE device name: %s",
        current_ble_device_name
    );
}


static bool save_ble_device_name(
    const char *name
)
{
    if (!is_valid_device_name(name))
    {
        return false;
    }

    nvs_handle_t handle = 0;

    esp_err_t error =
        nvs_open(
            BLE_DEVICE_NVS_NAMESPACE,
            NVS_READWRITE,
            &handle
        );

    if (error != ESP_OK)
    {
        ESP_LOGE(
            TAG,
            "Could not open BLE device-name NVS: %s",
            esp_err_to_name(error)
        );

        return false;
    }

    error =
        nvs_set_str(
            handle,
            BLE_DEVICE_NAME_NVS_KEY,
            name
        );

    if (error == ESP_OK)
    {
        error = nvs_commit(handle);
    }

    nvs_close(handle);

    if (error != ESP_OK)
    {
        ESP_LOGE(
            TAG,
            "Could not save BLE device name: %s",
            esp_err_to_name(error)
        );

        return false;
    }

    snprintf(
        current_ble_device_name,
        sizeof(current_ble_device_name),
        "%s",
        name
    );

    /*
     * The current connection keeps working. The new name is used the
     * next time advertising starts, normally after disconnect/reconnect.
     */
    const int gap_result =
        ble_svc_gap_device_name_set(
            current_ble_device_name
        );

    if (gap_result != 0)
    {
        ESP_LOGE(
            TAG,
            "Saved name but could not update GAP name, rc=%d",
            gap_result
        );

        return false;
    }

    ESP_LOGI(
        TAG,
        "BLE device renamed to: %s",
        current_ble_device_name
    );

    return true;
}


static bool get_bluetooth_mac_string(
    char *output,
    size_t output_size
)
{
    if (
        output == nullptr ||
        output_size < 18
    )
    {
        return false;
    }

    uint8_t mac[6] = {};

    const esp_err_t error =
        esp_read_mac(
            mac,
            ESP_MAC_BT
        );

    if (error != ESP_OK)
    {
        output[0] = '\0';

        ESP_LOGE(
            TAG,
            "Could not read Bluetooth MAC: %s",
            esp_err_to_name(error)
        );

        return false;
    }

    const int written =
        snprintf(
            output,
            output_size,
            "%02X:%02X:%02X:%02X:%02X:%02X",
            mac[0],
            mac[1],
            mac[2],
            mac[3],
            mac[4],
            mac[5]
        );

    return
        written == 17;
}


enum class StatusSource : uint8_t
{
    COMMAND,      // reply to the command being processed
    ASYNC,        // result produced later on another task (JSON worker)
    CONNECTION    // a new connection: nothing earlier is still owed to anyone
};

static void store_status(
    const char *status,
    StatusSource source
)
{
    if (status == nullptr)
    {
        return;
    }

    taskENTER_CRITICAL(&status_lock);

    if (source == StatusSource::ASYNC && command_reply_unread)
    {
        strncpy(pending_async_status, status, sizeof(pending_async_status) - 1);
        pending_async_status[sizeof(pending_async_status) - 1] = '\0';
        pending_async_valid = true;
    }
    else
    {
        strncpy(last_ble_status, status, sizeof(last_ble_status) - 1);
        last_ble_status[sizeof(last_ble_status) - 1] = '\0';
        command_reply_unread = source == StatusSource::COMMAND;
        if (source == StatusSource::CONNECTION)
        {
            pending_async_valid = false;
        }
    }

    taskEXIT_CRITICAL(&status_lock);

    ESP_LOGI(
        TAG,
        "Status: %s",
        status
    );

    /* App/connection error codes E41-E47 (frost_errors). */
    errors_from_ble_status(status);
}

static void set_ble_status(
    const char *status
)
{
    store_status(status, StatusSource::COMMAND);
}

/*
 * Copies the reply for a reader. read_until = how many bytes of it the reader
 * has now received (offset + this packet); once that covers the whole reply it
 * counts as read and a waiting async result moves into the slot.
 */
static std::size_t take_status_for_reader(
    char *out,
    std::size_t out_size,
    std::size_t read_until
)
{
    taskENTER_CRITICAL(&status_lock);

    std::size_t length = strnlen(last_ble_status, sizeof(last_ble_status) - 1);
    if (length >= out_size)
    {
        length = out_size - 1;
    }
    memcpy(out, last_ble_status, length);
    out[length] = '\0';

    if (read_until >= length)
    {
        command_reply_unread = false;
        if (pending_async_valid)
        {
            strncpy(last_ble_status, pending_async_status, sizeof(last_ble_status) - 1);
            last_ble_status[sizeof(last_ble_status) - 1] = '\0';
            pending_async_valid = false;
        }
    }

    taskEXIT_CRITICAL(&status_lock);
    return length;
}


/* =========================================================
 * JSON reception
 * ========================================================= */

static void reset_json_reception(void)
{
    memset(
        json_configuration_buffer,
        0,
        sizeof(json_configuration_buffer)
    );

    json_configuration_length = 0;
    json_reception_active = false;
}


static void begin_json_reception(void)
{
    reset_json_reception();

    json_reception_active = true;
    action_log_show_configuration_syncing();

    set_ble_status("OK:JSON_BEGIN");

    ESP_LOGI(
        TAG,
        "JSON reception started"
    );
}


static bool append_json_chunk(
    const char *chunk
)
{
    if (!json_reception_active)
    {
        set_ble_status(
            "ERROR:JSON_BEGIN_REQUIRED"
        );

        return false;
    }

    if (chunk == nullptr)
    {
        set_ble_status(
            "ERROR:NULL_JSON_CHUNK"
        );

        return false;
    }

    size_t chunk_length = strlen(chunk);

    if (chunk_length == 0)
    {
        return true;
    }

    /*
     * Keep one byte for '\0'.
     */
    if (
        json_configuration_length +
        chunk_length >=
        sizeof(json_configuration_buffer)
    )
    {
        ESP_LOGE(
            TAG,
            "JSON buffer overflow"
        );

        reset_json_reception();

        action_log_show_configuration_failed();

        set_ble_status(
            "ERROR:JSON_TOO_LARGE"
        );

        return false;
    }

    memcpy(
        &json_configuration_buffer[
            json_configuration_length
        ],
        chunk,
        chunk_length
    );

    json_configuration_length +=
        chunk_length;

    json_configuration_buffer[
        json_configuration_length
    ] = '\0';

    ESP_LOGI(
        TAG,
        "JSON chunk received, total=%u bytes",
        static_cast<unsigned int>(
            json_configuration_length
        )
    );

    set_ble_status("OK:JSON_CHUNK");

    return true;
}


static void json_configuration_worker_task(
    void *parameter
)
{
    (void)parameter;

    ESP_LOGI(TAG, "JSON configuration worker started");

    for (;;)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        const size_t json_length = json_worker_length;

        bool configuration_applied = false;

        if (
            json_configuration_handler != nullptr &&
            json_length > 0
        )
        {
            ESP_LOGI(
                TAG,
                "Worker applying JSON, length=%u",
                static_cast<unsigned int>(json_length)
            );

            /*
             * NFR-CON-01: the main loop reads the reminder engine and
             * Pomodoro state while it holds this lock, so apply the new
             * configuration only while holding it too.
             */
            EngineLockGuard engine_guard(JSON_ENGINE_LOCK_TIMEOUT_MS);
            if (engine_guard.held())
            {
                configuration_applied =
                    json_configuration_handler(
                        json_worker_buffer,
                        json_length
                    );
            }
            else
            {
                ESP_LOGE(TAG, "Engine busy; JSON configuration not applied");
            }
        }

        if (configuration_applied)
        {
            store_status("OK:JSON_APPLIED", StatusSource::ASYNC);
            ESP_LOGI(TAG, "JSON configuration applied");
        }
        else
        {
            store_status("ERROR:JSON_PARSE_FAILED", StatusSource::ASYNC);
            action_log_show_configuration_failed();
            ESP_LOGE(TAG, "JSON configuration failed");
        }

        taskENTER_CRITICAL(&json_worker_lock);
        json_worker_length = 0;
        json_worker_buffer[0] = '\0';
        json_worker_busy = false;
        taskEXIT_CRITICAL(&json_worker_lock);
    }
}


static bool finish_json_reception(void)
{
    if (!json_reception_active)
    {
        set_ble_status("ERROR:JSON_BEGIN_REQUIRED");
        return false;
    }

    json_reception_active = false;

    if (json_configuration_length == 0)
    {
        set_ble_status("ERROR:EMPTY_JSON");
        reset_json_reception();
        action_log_show_configuration_failed();
        return false;
    }

    if (json_configuration_handler == nullptr)
    {
        set_ble_status("ERROR:NO_JSON_HANDLER");
        reset_json_reception();
        action_log_show_configuration_failed();
        return false;
    }

    if (json_worker_task_handle == nullptr)
    {
        set_ble_status("ERROR:JSON_WORKER_NOT_READY");
        reset_json_reception();
        action_log_show_configuration_failed();
        return false;
    }

    ESP_LOGI(
        TAG,
        "Complete JSON received, length=%u",
        static_cast<unsigned int>(json_configuration_length)
    );

    bool accepted = false;

    taskENTER_CRITICAL(&json_worker_lock);

    if (!json_worker_busy)
    {
        json_worker_busy = true;
        accepted = true;
    }

    taskEXIT_CRITICAL(&json_worker_lock);

    if (accepted)
    {
        /*
         * The worker cannot access this buffer until it is notified below,
         * so the larger copy is deliberately performed outside the critical
         * section.
         */
        memcpy(
            json_worker_buffer,
            json_configuration_buffer,
            json_configuration_length + 1
        );

        json_worker_length = json_configuration_length;
    }

    reset_json_reception();

    if (!accepted)
    {
        set_ble_status("ERROR:JSON_WORKER_BUSY");
        action_log_show_configuration_failed();
        return false;
    }

    set_ble_status("OK:JSON_QUEUED");
    xTaskNotifyGive(json_worker_task_handle);

    ESP_LOGI(TAG, "JSON handed to configuration worker");

    return true;
}


/* =========================================================
 * BLE command processor
 * ========================================================= */

static bool process_ble_command_unlocked(
    const char *command
)
{
    if (
        command == nullptr ||
        command[0] == '\0'
    )
    {
        set_ble_status(
            "ERROR:EMPTY_COMMAND"
        );

        return false;
    }

    // This command never returns the key. NFR-SEC-03: the key is per device (factory NVS).
    constexpr char enable_prefix[] = "DEV:ERRORS:OFF:";
    constexpr char disable_prefix[] = "DEV:ERRORS:ON:";
    const bool enable_bypass = strncmp(command, enable_prefix, sizeof(enable_prefix) - 1) == 0;
    const bool disable_bypass = strncmp(command, disable_prefix, sizeof(disable_prefix) - 1) == 0;
    if (enable_bypass || disable_bypass)
    {
        if (!dev_key_is_provisioned())
        {
            set_ble_status("ERROR:DEV_DISABLED");
            return false;
        }
        const char* supplied_key = command +
            (enable_bypass ? sizeof(enable_prefix) - 1 : sizeof(disable_prefix) - 1);
        if (service_bypass_failed_attempts >= 5 || !dev_key_matches(supplied_key))
        {
            if (service_bypass_failed_attempts < 5) ++service_bypass_failed_attempts;
            set_ble_status("ERROR:DEV_AUTH");
            ESP_LOGW(TAG, "Rejected developer command");
            return false;
        }
        if (enable_bypass) service_bypass_on_requested.store(true);
        else service_bypass_off_requested.store(true);
        set_ble_status(enable_bypass ? "OK:ERRORS_BYPASS_10MIN" : "OK:ERRORS_ON");
        ESP_LOGW(TAG, "Developer service bypass %s requested", enable_bypass ? "ON" : "OFF");
        return true;
    }

    if (strcmp(command, "BIND:OK") == 0)
    {
        bind_ok_requested.store(true);
        set_ble_status("OK:BIND");
        ESP_LOGI(TAG, "Binding confirmation queued");
        return true;
    }

    if (strcmp(command, "BIND:RESET") == 0)
    {
        bind_reset_requested.store(true);
        set_ble_status("OK:BIND_RESET");
        ESP_LOGI(TAG, "Binding reset queued");
        return true;
    }

    /* Same as a tap on the device: acknowledge / snooze the reminder on screen. */
    if (strcmp(command, "REMINDER:ACK") == 0)
    {
        reminder_ack_requested.store(true);
        set_ble_status("OK:REMINDER_ACK");
        return true;
    }

    /*
     * FR-POM-03: Pomodoro from the app only. POMO:START starts one focus+break
     * round now, POMO:START:<n> runs n rounds (1..12); POMO:STOP ends any
     * session, scheduled or instant. The main loop does the work.
     */
    if (strcmp(command, "POMO:START") == 0 || strncmp(command, "POMO:START:", 11) == 0)
    {
        int cycles = 1;
        if (command[10] == ':')
        {
            char* end = nullptr;
            const long value = strtol(command + 11, &end, 10);
            if (end == command + 11 || *end != '\0' || value < 1 || value > 12)
            {
                set_ble_status("ERROR:POMO_CYCLES");
                return false;
            }
            cycles = static_cast<int>(value);
        }
        pomodoro_stop_requested.store(false);
        pomodoro_start_requested.store(cycles);
        set_ble_status("OK:POMO_START");
        return true;
    }

    /*
     * FR-REM-04: PAUSE:<minutes> (1..240; the app offers 30, 60 and 120)
     * pauses every reminder except medication; PAUSE:OFF ends it.
     */
    /*
     * FR-AUD-03: VOLUME:NIGHT:<0..30> sets the volume used outside the Aura
     * wake..sleep window; VOLUME:NIGHT:OFF uses the day volume all the time.
     * VOLUME:NIGHT:GET reads it. Saved in NVS.
     */
    if (strncmp(command, "VOLUME:NIGHT:", 13) == 0)
    {
        const char* arg = command + 13;
        char reply[40];
        if (strcmp(arg, "GET") == 0)
        {
            const uint8_t v = audio_manager_get_night_volume();
            if (v > 30) snprintf(reply, sizeof(reply), "OK:NIGHT_VOLUME_OFF");
            else snprintf(reply, sizeof(reply), "OK:NIGHT_VOLUME_%u", static_cast<unsigned>(v));
            set_ble_status(reply);
            return true;
        }
        uint8_t value = AUDIO_NIGHT_VOLUME_OFF;
        if (strcmp(arg, "OFF") != 0)
        {
            char* end = nullptr;
            const long v = strtol(arg, &end, 10);
            if (end == arg || *end != '\0' || v < 0 || v > 30)
            {
                set_ble_status("ERROR:VOLUME_RANGE");
                return false;
            }
            value = static_cast<uint8_t>(v);
        }
        audio_manager_set_night_volume(value);
        if (save_night_volume(value) != ESP_OK)
        {
            set_ble_status("ERROR:VOLUME_SAVE");
            return false;
        }
        if (value > 30) snprintf(reply, sizeof(reply), "OK:NIGHT_VOLUME_OFF");
        else snprintf(reply, sizeof(reply), "OK:NIGHT_VOLUME_%u", static_cast<unsigned>(value));
        set_ble_status(reply);
        return true;
    }

    if (strcmp(command, "PAUSE:OFF") == 0)
    {
        pause_requested.store(0);
        set_ble_status("OK:PAUSE_OFF");
        return true;
    }
    if (strncmp(command, "PAUSE:", 6) == 0)
    {
        char* end = nullptr;
        const long minutes = strtol(command + 6, &end, 10);
        if (end == command + 6 || *end != '\0' || minutes < 1 || minutes > 240)
        {
            set_ble_status("ERROR:PAUSE_MINUTES");
            return false;
        }
        pause_requested.store(static_cast<int>(minutes));
        char reply[24];
        snprintf(reply, sizeof(reply), "OK:PAUSE_%ld", minutes);
        set_ble_status(reply);
        return true;
    }

    if (strcmp(command, "POMO:STOP") == 0)
    {
        pomodoro_start_requested.store(0);
        pomodoro_stop_requested.store(true);
        set_ble_status("OK:POMO_STOP");
        return true;
    }

    /* Temporary Chakra habit: start a session now (stop = REMINDER:ACK). */
    if (strcmp(command, "CHAKRA:START") == 0)
    {
        chakra_start_requested.store(true);
        set_ble_status("OK:CHAKRA_START");
        return true;
    }

    /* Sadhana: SADHANA:START (first enabled) or SADHANA:START:<n> (config index from 0) starts a
     * session now; stop = REMINDER:ACK. SADHANA:RESET clears every streak (testing). */
    if (strcmp(command, "SADHANA:START") == 0 || strncmp(command, "SADHANA:START:", 14) == 0)
    {
        const int index = command[13] == ':' ? atoi(command + 14) : -1;
        if (index < -1 || index >= static_cast<int>(MAX_SADHANAS))
        {
            set_ble_status("ERROR:SADHANA_INDEX");
            return false;
        }
        sadhana_start_requested.store(index);
        set_ble_status("OK:SADHANA_START");
        return true;
    }
    /* SADHANA:STATUS: every item in one reply, "SADHANA:COUNT=<n>;SADHANA:<i>:done=<d>/<N>:missed=<m>:
     * today=<done|pending|missed|waiting|running|paused>:finished=<0|1>;..." (no labels, so 8 items fit).
     * SADHANA:STATUS:<i>: one item, with its label after the index. Runs under the engine lock. */
    if (strcmp(command, "SADHANA:STATUS") == 0 || strncmp(command, "SADHANA:STATUS:", 15) == 0)
    {
        const std::time_t now = time(nullptr);
        char line[160];
        if (command[14] == ':')
        {
            const int index = atoi(command + 15);
            if (!sadhana_status_line(index, now, true, line, sizeof(line)))
            {
                set_ble_status("ERROR:SADHANA_INDEX");
                return false;
            }
            set_ble_status(line);
            return true;
        }
        char all[sizeof(last_ble_status) - 8];
        const std::size_t count = sadhana_count();
        int used = snprintf(all, sizeof(all), "SADHANA:COUNT=%u", static_cast<unsigned>(count));
        for (std::size_t i = 0; i < count; ++i)
        {
            if (!sadhana_status_line(static_cast<int>(i), now, false, line, sizeof(line))) continue;
            const int n = snprintf(all + used, sizeof(all) - used, ";%s", line);
            if (n < 0 || used + n >= static_cast<int>(sizeof(all))) break;   // the rest: SADHANA:STATUS:<i>
            used += n;
        }
        set_ble_status(all);
        return true;
    }
    if (strcmp(command, "SADHANA:RESET") == 0)
    {
        sadhana_reset_requested.store(true);
        set_ble_status("OK:SADHANA_RESET");
        return true;
    }

    if (strcmp(command, "REMINDER:SNOOZE") == 0)
    {
        reminder_snooze_requested.store(true);
        set_ble_status("OK:REMINDER_SNOOZE");
        return true;
    }

    if (strcmp(command, "DND:ON") == 0)
    {
        dnd_on_requested.store(true);
        set_ble_status("OK:DND_ON");
        ESP_LOGI(TAG, "DND enable request queued");
        return true;
    }

    if (strcmp(command, "DND:OFF") == 0)
    {
        dnd_off_requested.store(true);
        set_ble_status("OK:DND_OFF");
        ESP_LOGI(TAG, "DND disable request queued");
        return true;
    }

    /*
     * Device identity commands:
     *
     * DEVICE:GET
     * DEVICE:NAME:GET
     * DEVICE:NAME:SET:<new name>
     * DEVICE:MAC:GET
     */
    if (strcmp(command, "DEVICE:NAME:GET") == 0)
    {
        char response[64] = {};

        snprintf(
            response,
            sizeof(response),
            "DEVICE_NAME:%s",
            current_ble_device_name
        );

        set_ble_status(response);
        return true;
    }

    if (strcmp(command, "MAC:GET") == 0)
    {
        char mac_text[18] = {};

        if (
            !get_bluetooth_mac_string(
                mac_text,
                sizeof(mac_text)
            )
        )
        {
            set_ble_status("ERROR:DEVICE_MAC");
            return false;
        }

        char response[40] = {};

        snprintf(
            response,
            sizeof(response),
            "DEVICE_MAC:%s",
            mac_text
        );

        set_ble_status(response);
        return true;
    }

    if (strcmp(command, "DEVICE:GET") == 0)
    {
        char mac_text[18] = {};

        if (
            !get_bluetooth_mac_string(
                mac_text,
                sizeof(mac_text)
            )
        )
        {
            set_ble_status("ERROR:DEVICE_MAC");
            return false;
        }

        char response[96] = {};

        snprintf(
            response,
            sizeof(response),
            "DEVICE:name=%s,mac=%s",
            current_ble_device_name,
            mac_text
        );

        set_ble_status(response);
        return true;
    }

    static constexpr char device_name_set_prefix[] =
        "DEVICE:NAME:SET:";

    static constexpr size_t device_name_set_prefix_length =
        sizeof(device_name_set_prefix) - 1;

    if (
        strncmp(
            command,
            device_name_set_prefix,
            device_name_set_prefix_length
        ) == 0
    )
    {
        const char *new_name =
            command +
            device_name_set_prefix_length;

        if (!is_valid_device_name(new_name))
        {
            set_ble_status(
                "ERROR:DEVICE_NAME_INVALID"
            );

            return false;
        }

        if (!save_ble_device_name(new_name))
        {
            set_ble_status(
                "ERROR:DEVICE_NAME_SAVE"
            );

            return false;
        }

        char response[64] = {};

        snprintf(
            response,
            sizeof(response),
            "OK:DEVICE_NAME_SET:%s",
            current_ble_device_name
        );

        set_ble_status(response);
        return true;
    }


    if (strncmp(command, "WIFI:SET:", 9) == 0)
    {
        char credentials[100] = {};
        std::strncpy(credentials, command + 9, sizeof(credentials) - 1);

        char* separator = std::strchr(credentials, '|');
        if (separator == nullptr)
        {
            set_ble_status("ERROR:WIFI_FORMAT");
            return false;
        }

        *separator = '\0';
        const char* ssid = credentials;
        const char* password = separator + 1;

        if (!wifi_manager_set_credentials(ssid, password))
        {
            set_ble_status("ERROR:WIFI_SAVE");
            return false;
        }

        set_ble_status("OK:WIFI_SAVED");
        return true;
    }

    if (strcmp(command, "WIFI:STATUS") == 0)
    {
        char response[128] = {};
        wifi_manager_get_status(response, sizeof(response));
        set_ble_status(response);
        return true;
    }

    /*
     * Audio upload (shared SD card, audio_upload.hpp). AUDIO:UPLOAD_START: the board moves
     * the card to the ESP32 (mux, power cycle, mount), then starts its access point
     * FROST_Audio_XXXX with a new password. The app polls AUDIO:UPLOAD_STATUS until
     * AUDIO_UPLOAD_READY mode=ap ssid=.. pass=.. ip=192.168.4.1 port=80 token=.., joins the
     * network, POSTs NNNN.mp3 files to http://192.168.4.1/upload and ends with AUDIO:UPLOAD_STOP.
     */
    if (strcmp(command, "AUDIO:UPLOAD_START") == 0)
    {
        const bool queued = audio_upload_request_start(AudioUploadMode::ACCESS_POINT);
        set_ble_status(queued ? "AUDIO_UPLOAD_STARTED" : "AUDIO_UPLOAD_ERROR:BUSY");
        return queued;
    }

    if (strcmp(command, "AUDIO:UPLOAD_STOP") == 0)
    {
        const bool queued = audio_upload_request_stop();
        set_ble_status(queued ? "AUDIO_UPLOAD_STOPPING" : "AUDIO_UPLOAD_STOPPED");
        return true;
    }

    if (strncmp(command, "AUDIO:DELETE:", 13) == 0)
    {
        const int track = atoi(command + 13);
        const int rc = audio_upload_delete_track(track);
        char response[48] = {};
        std::snprintf(response, sizeof(response), "%s:%d",
                      rc == 0 ? "OK:AUDIO_DELETED" : rc == 1 ? "ERROR:AUDIO_NOT_FOUND"
                      : rc == 2 ? "ERROR:AUDIO_TRACK_RANGE" : "ERROR:AUDIO_UPLOAD_NOT_ACTIVE", track);
        set_ble_status(response);
        return rc == 0;
    }

    if (strcmp(command, "AUDIO:UPLOAD_STATUS") == 0)
    {
        char response[160] = {};
        audio_upload_get_status(response, sizeof(response));
        set_ble_status(response);
        return true;
    }

    // AUDIO:PLAY:<n> plays /mp3/NNNN.mp3 (an uploaded file); AUDIO:STOP stops it.
    if (strncmp(command, "AUDIO:PLAY:", 11) == 0)
    {
        const int track = atoi(command + 11);
        if (track < 1 || track > 9999)
        {
            set_ble_status("ERROR:AUDIO_TRACK_RANGE");
            return false;
        }
        if (audio_upload_is_active() || !dfplayer_card_available())
        {
            set_ble_status("ERROR:AUDIO_UPLOAD_ACTIVE");
            return false;
        }
        const bool ok = dfplayer_play_track(static_cast<uint16_t>(track)) == ESP_OK;
        char response[40] = {};
        std::snprintf(response, sizeof(response), ok ? "OK:AUDIO_PLAY:%d" : "ERROR:AUDIO_PLAY:%d", track);
        set_ble_status(response);
        return ok;
    }

    if (strcmp(command, "AUDIO:STOP") == 0)
    {
        dfplayer_stop();
        set_ble_status("OK:AUDIO_STOP");
        return true;
    }

    if (strcmp(command, "AUDIO:GET_DEVICE_ID") == 0)
    {
        uint8_t mac[6] = {};
        esp_read_mac(mac, ESP_MAC_BT);
        char response[40] = {};
        std::snprintf(response, sizeof(response), "DEVICE_ID:%02X%02X%02X%02X%02X%02X",
                      mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        set_ble_status(response);
        return true;
    }

    if (strcmp(command, "AUDIO:LIST_TRACKS") == 0)
    {
        // AUDIO:LIST_TRACKS -> TRACKS_MAX:1042 count=12 next=1043 (user tracks only; fixed size
        // however many files the card holds).
        static char response[64];
        audio_upload_track_summary(response, sizeof(response));
        set_ble_status(response);
        return true;
    }

    if (strcmp(command, "AUDIO:LIST_TRACKS_ALL") == 0 || strncmp(command, "AUDIO:LIST_TRACKS_ALL:", 22) == 0)
    {
        // AUDIO:LIST_TRACKS_ALL[:<first>] -> TRACKS:1,2,7 (tracks >= first); a reply ending in ",+"
        // was cut at 512 bytes: ask again from the last number + 1. Used by the PC Console.
        const int first = command[21] == ':' ? atoi(command + 22) : 1;
        static char response[500];
        audio_upload_list_tracks(response, sizeof(response), first);
        set_ble_status(response);
        return true;
    }

    if (strcmp(command, "OTA:INFO") == 0)
    {
        char response[128] = {};
        std::snprintf(
            response,
            sizeof(response),
            "OTA_INFO:version=%s,busy=%s",
            FROST_FIRMWARE_VERSION,
            ota_manager_is_busy() ? "yes" : "no"
        );
        set_ble_status(response);
        return true;
    }

    if (strcmp(command, "OTA:CHECK") == 0)
    {
        const bool queued = ota_manager_request_check();
        set_ble_status(queued ? "OK:OTA_CHECK_QUEUED" : "ERROR:OTA_BUSY");
        return queued;
    }

    if (strcmp(command, "OTA:START") == 0)
    {
        const bool queued = ota_manager_request_start();
        set_ble_status(queued ? "OK:OTA_START_QUEUED" : "ERROR:OTA_BUSY");
        return queued;
    }

    if (strcmp(command, "OTA:STATUS") == 0)
    {
        char response[128] = {};
        ota_manager_get_status(response, sizeof(response));
        set_ble_status(response);
        return true;
    }

    if (strcmp(command, "OTA:CANCEL") == 0)
    {
        const bool accepted = ota_manager_request_cancel();
        set_ble_status(accepted ? "OK:OTA_CANCEL_REQUESTED" : "ERROR:OTA_NOT_ACTIVE");
        return accepted;
    }

    /*
     * Audio volume command:
     *
     * SET VOLUME 25
     *
     * Valid DFPlayer range: 0..30.
     * Volume 0 is treated as muted.
     */
    static constexpr char volume_set_prefix[] =
        "SET VOLUME ";

    static constexpr size_t volume_set_prefix_length =
        sizeof(volume_set_prefix) - 1;

    if (
        strncmp(
            command,
            volume_set_prefix,
            volume_set_prefix_length
        ) == 0
    )
    {
        const char* value_text =
            command + volume_set_prefix_length;

        if (value_text[0] == '\0')
        {
            set_ble_status("ERROR:VOLUME_FORMAT");
            return false;
        }

        char* end_pointer = nullptr;

        const long requested_volume =
            std::strtol(
                value_text,
                &end_pointer,
                10
            );

        if (
            end_pointer == value_text ||
            end_pointer == nullptr ||
            *end_pointer != '\0'
        )
        {
            set_ble_status("ERROR:VOLUME_FORMAT");
            return false;
        }

        if (
            requested_volume < 0 ||
            requested_volume > 30
        )
        {
            set_ble_status("ERROR:VOLUME_RANGE");
            return false;
        }

        const uint8_t volume =
            static_cast<uint8_t>(
                requested_volume
            );

        if (!audio_manager_set_volume(volume))
        {
            set_ble_status("ERROR:VOLUME_SET");
            return false;
        }

        const esp_err_t save_error = save_volume(volume);
        if (save_error != ESP_OK)
        {
            ESP_LOGE(TAG, "Could not save volume: %s", esp_err_to_name(save_error));
            set_ble_status("ERROR:VOLUME_SAVE");
            return false;
        }

        action_log_show_volume(
            volume,
            3000
        );

        char response[32] = {};

        std::snprintf(
            response,
            sizeof(response),
            "OK:VOLUME:%u",
            static_cast<unsigned>(volume)
        );

        set_ble_status(response);

        ESP_LOGI(
            TAG,
            "Volume command applied: %u%s",
            static_cast<unsigned>(volume),
            volume == 0 ? " (muted)" : ""
        );

        return true;
    }

    /*
     * Daily hydration goal command:
     *
     * SET GOAL 2500
     *
     * Valid range: 100..10000 ml.
     */
    static constexpr char goal_set_prefix[] = "SET:GOAL ";
    static constexpr size_t goal_set_prefix_length =
        sizeof(goal_set_prefix) - 1;

    if (
        strncmp(
            command,
            goal_set_prefix,
            goal_set_prefix_length
        ) == 0
    )
    {
        const char* value_text =
            command + goal_set_prefix_length;

        if (value_text[0] == '\0')
        {
            set_ble_status("ERROR:GOAL_FORMAT");
            return false;
        }

        char* end_pointer = nullptr;

        const long requested_goal =
            std::strtol(
                value_text,
                &end_pointer,
                10
            );

        if (
            end_pointer == value_text ||
            *end_pointer != '\0'
        )
        {
            set_ble_status("ERROR:GOAL_FORMAT");
            return false;
        }

        if (
            requested_goal < 100 ||
            requested_goal > 10000
        )
        {
            set_ble_status("ERROR:GOAL_RANGE");
            return false;
        }

        consumption_tracker_set_daily_goal_ml(
            static_cast<uint32_t>(
                requested_goal
            )
        );

        char response[32] = {};

        std::snprintf(
            response,
            sizeof(response),
            "OK:GOAL:%ld",
            requested_goal
        );

        set_ble_status(response);

        ESP_LOGI(
            TAG,
            "Daily hydration goal set to %ld ml",
            requested_goal
        );

        return true;
    }

    /*
     * RTC command:
     *
     * SET 2026-07-20 22:30:00
     */
    if (strncmp(command, "SET ", 4) == 0)
    {
        bool success =
            rtc_ds3231_process_set_command(
                command
            );

        set_ble_status(
            success
                ? "OK:TIME_SET"
                : "ERROR:TIME_SET_FAILED"
        );

        return success;
    }

    if (strcmp(command, "JSON_BEGIN") == 0)
    {
        begin_json_reception();
        return true;
    }

    static constexpr char json_chunk_prefix[] =
        "JSON_CHUNK:";

    static constexpr size_t json_chunk_prefix_length =
        sizeof(json_chunk_prefix) - 1;

    if (
        strncmp(
            command,
            json_chunk_prefix,
            json_chunk_prefix_length
        ) == 0
    )
    {
        return append_json_chunk(
            command +
            json_chunk_prefix_length
        );
    }

    if (strcmp(command, "JSON_END") == 0)
    {
        return finish_json_reception();
    }

    if (strcmp(command, "JSON_CANCEL") == 0)
    {
        reset_json_reception();
        action_log_show_configuration_failed("Sync cancelled");

        set_ble_status(
            "OK:JSON_CANCELLED"
        );

        return true;
    }



    if (
        strcmp(command, "STATS:GET") == 0 ||
        strcmp(command, "STATS:TODAY") == 0
    )
    {
        statistics_line_cursor = 0;
        statistics_export_mode = StatisticsExportMode::TODAY;

        char response[128] = {};
        if (!user_statistics_get_line(
                statistics_line_cursor,
                response,
                sizeof(response)
            ))
        {
            set_ble_status("ERROR:STATS_NOT_READY");
            return false;
        }

        set_ble_status(response);
        return true;
    }

    if (strcmp(command, "STATS:HISTORY") == 0)
    {
        statistics_line_cursor = 0;
        statistics_export_mode = StatisticsExportMode::HISTORY;

        char response[128] = {};
        if (!statistics_history_get_line(0, response, sizeof(response)))
        {
            set_ble_status("ERROR:HISTORY_NOT_READY");
            return false;
        }
        set_ble_status(response);
        return true;
    }

    static constexpr char stats_day_prefix[] = "STATS:DAY:";
    if (strncmp(command, stats_day_prefix, sizeof(stats_day_prefix) - 1) == 0)
    {
        const char* date_text = command + sizeof(stats_day_prefix) - 1;
        char* end = nullptr;
        const unsigned long day = std::strtoul(date_text, &end, 10);
        if (end == date_text || *end != '\0' || day > 99999999UL ||
            !statistics_history_select_day(static_cast<uint32_t>(day)))
        {
            set_ble_status("ERROR:HISTORY_DAY_NOT_FOUND");
            return false;
        }

        statistics_line_cursor = 0;
        statistics_export_mode = StatisticsExportMode::SELECTED_DAY;
        char response[128] = {};
        if (!statistics_history_get_selected_day_line(0, response, sizeof(response)))
        {
            set_ble_status("ERROR:HISTORY_DAY");
            return false;
        }
        set_ble_status(response);
        return true;
    }

    /* FR-STA-03: timestamped action log export (habit_log.hpp). */
    if (strcmp(command, "LOG:GET") == 0 || strcmp(command, "LOG:NEXT") == 0)
    {
        static std::size_t log_cursor = 0;
        if (command[4] == 'G') log_cursor = 0;
        else if (log_cursor + 1 < habit_log_line_count()) ++log_cursor;
        char response[160] = {};
        if (!habit_log_get_line(log_cursor, response, sizeof(response)))
        {
            set_ble_status("ERROR:LOG_LINE");
            return false;
        }
        set_ble_status(response);
        return true;
    }
    if (strcmp(command, "LOG:CLEAR") == 0)
    {
        habit_log_clear();
        set_ble_status("OK:LOG_CLEAR");
        return true;
    }

    if (strcmp(command, "STATS:HISTORY_CLEAR") == 0)
    {
        if (!statistics_history_clear())
        {
            set_ble_status("ERROR:HISTORY_CLEAR");
            return false;
        }
        statistics_line_cursor = 0;
        statistics_export_mode = StatisticsExportMode::TODAY;
        set_ble_status("HISTORY_CLEAR_OK");
        return true;
    }

    if (strcmp(command, "STATS:NEXT") == 0 ||
        strcmp(command, "STATS:HISTORY_NEXT") == 0)
    {
        std::size_t line_count = 0;
        if (statistics_export_mode == StatisticsExportMode::TODAY)
            line_count = user_statistics_line_count();
        else if (statistics_export_mode == StatisticsExportMode::HISTORY)
            line_count = statistics_history_line_count();
        else
            line_count = statistics_history_selected_day_line_count();

        if (line_count == 0)
        {
            set_ble_status("ERROR:STATS_NOT_READY");
            return false;
        }

        if (statistics_line_cursor + 1 < line_count)
        {
            ++statistics_line_cursor;
        }

        char response[128] = {};
        bool ok = false;
        if (statistics_export_mode == StatisticsExportMode::TODAY)
            ok = user_statistics_get_line(statistics_line_cursor, response, sizeof(response));
        else if (statistics_export_mode == StatisticsExportMode::HISTORY)
            ok = statistics_history_get_line(statistics_line_cursor, response, sizeof(response));
        else
            ok = statistics_history_get_selected_day_line(statistics_line_cursor, response, sizeof(response));

        if (!ok)
        {
            set_ble_status("ERROR:STATS_LINE");
            return false;
        }

        set_ble_status(response);
        return true;
    }

    if (strcmp(command, "CONSUMPTION_RESET") == 0)
    {
        consumption_tracker_reset_daily();
        set_ble_status("CONSUMPTION_RESET_OK");

        

        return true;
    }

    if (strcmp(command, "STATS:RESET") == 0)
    {
        user_statistics_reset_today();
        statistics_line_cursor = 0;
        statistics_export_mode = StatisticsExportMode::TODAY;
        set_ble_status("STATS_RESET_OK");
        return true;
    }

    if (strcmp(command, "BOTTLE:LEARN_START") == 0)
    {
        bool expected = false;

        if (!bottle_calibration_start_requested.compare_exchange_strong(
                expected,
                true
            ))
        {
            set_ble_status("ERROR:BOTTLE_LEARN_ALREADY_QUEUED");
            return true;
        }

        set_ble_status("OK:BOTTLE_LEARN_QUEUED");
        ESP_LOGI(TAG, "Bottle calibration start request queued");
        return true;
    }

    if (strcmp(command, "BOTTLE:LEARN_CANCEL") == 0)
    {
        bottle_calibration_cancel_requested.store(true);
        set_ble_status("OK:BOTTLE_LEARN_CANCEL_QUEUED");
        ESP_LOGI(TAG, "Bottle calibration cancel request queued");
        return true;
    }

    if (strcmp(command, "BOTTLE:STATUS") == 0)
    {
        char response[128] = {};
        bottle_calibration_get_status(response, sizeof(response));
        set_ble_status(response);
        return true;
    }

    if (strcmp(command, "POMO:LAP_STATUS") == 0)
    {
        char response[128] = {};

        const int active_index =
            pomodoro_get_active_lap_index();

        std::snprintf(
            response,
            sizeof(response),
            "POMO_LAP:mode=%s,active=%s,index=%d,laps=%u",
            active_index == POMODORO_INSTANT_LAP
                ? "instant"
                : pomodoro_is_lap_mode_enabled()
                    ? "lap"
                    : "manual",
            pomodoro_is_running()
                ? "running"
                : "idle",
            active_index,
            static_cast<unsigned>(
                pomodoro_get_lap_count()
            )
        );

        set_ble_status(response);
        return true;
    }

    if (strcmp(command, "DEMO:GALLERY") == 0 || strcmp(command, "DEMO:START") == 0 ||
        strcmp(command, "DEMO:STOP") == 0)
    {
        demo_mode_request(
            command[5] == 'G' ? DemoRequest::START_GALLERY
            : command[7] == 'A' ? DemoRequest::START_REMINDERS
                                : DemoRequest::STOP);
        set_ble_status("OK:DEMO_REQUESTED");
        return true;
    }

    if (strcmp(command, "GET_TIME") == 0)
    {
        char time_text[40];

        if (
            rtc_ds3231_get_time_string(
                time_text,
                sizeof(time_text)
            )
        )
        {
            char response[64];

            int written = snprintf(
                response,
                sizeof(response),
                "TIME:%s",
                time_text
            );

            if (
                written < 0 ||
                static_cast<size_t>(written) >=
                    sizeof(response)
            )
            {
                set_ble_status(
                    "ERROR:TIME_RESPONSE"
                );

                return false;
            }

            set_ble_status(response);
            return true;
        }

        set_ble_status(
            "ERROR:RTC_READ_FAILED"
        );

        return false;
    }

    /* ERRORS:GET / ERRORS:ACK / ERRORS:CLEAR_LOG */
    {
        char error_reply[sizeof(last_ble_status)] = {};
        if (errors_handle_ble(command, error_reply, sizeof(error_reply)))
        {
            set_ble_status(error_reply);
            return true;
        }
    }

    set_ble_status(
        "ERROR:UNKNOWN_COMMAND"
    );

    ESP_LOGE(
        TAG,
        "Unknown command: %s",
        command
    );

    return false;
}


/* =========================================================
 * GATT characteristic
 * ========================================================= */

/*
 * NFR-CON-01: commands that read or change state owned by the main loop
 * (statistics, consumption, Pomodoro, bottle calibration, the clock) run while
 * holding the engine lock. Other commands only set request flags that the main
 * loop picks up, or talk to modules with their own locks (audio, OTA, Wi-Fi),
 * so they do not wait for the main loop.
 */
static bool command_touches_engine_state(const char *command)
{
    return strncmp(command, "STATS:", 6) == 0 ||
           strcmp(command, "CONSUMPTION_RESET") == 0 ||
           strncmp(command, "POMO:", 5) == 0 ||
           strcmp(command, "BOTTLE:STATUS") == 0 ||
           strncmp(command, "SADHANA:STATUS", 14) == 0 ||
           strncmp(command, "SET ", 4) == 0;
}

static bool process_ble_command(
    const char *command
)
{
    if (command == nullptr || !command_touches_engine_state(command))
    {
        return process_ble_command_unlocked(command);
    }

    EngineLockGuard engine_guard(BLE_COMMAND_ENGINE_LOCK_TIMEOUT_MS);
    if (!engine_guard.held())
    {
        set_ble_status("ERROR:BUSY");
        return false;
    }
    return process_ble_command_unlocked(command);
}


static int command_characteristic_access(
    uint16_t connection_handle,
    uint16_t attribute_handle,
    struct ble_gatt_access_ctxt *context,
    void *argument
)
{
    (void)attribute_handle;
    (void)argument;

    if (
        context->op ==
        BLE_GATT_ACCESS_OP_WRITE_CHR
    )
    {
        uint16_t packet_length =
            OS_MBUF_PKTLEN(context->om);

        if (
            packet_length == 0 ||
            packet_length >=
                BLE_COMMAND_MAX_LEN
        )
        {
            ESP_LOGE(
                TAG,
                "Invalid command length: %u",
                packet_length
            );

            set_ble_status(
                "ERROR:COMMAND_TOO_LONG"
            );

            return
                BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }

        char command[BLE_COMMAND_MAX_LEN];

        uint16_t copied_length = 0;

        int result = ble_hs_mbuf_to_flat(
            context->om,
            command,
            sizeof(command) - 1,
            &copied_length
        );

        if (result != 0)
        {
            ESP_LOGE(
                TAG,
                "Could not read BLE packet, rc=%d",
                result
            );

            return BLE_ATT_ERR_UNLIKELY;
        }

        command[copied_length] = '\0';

        /*
         * Remove CR/LF from terminal applications.
         */
        while (
            copied_length > 0 &&
            (
                command[copied_length - 1] == '\r' ||
                command[copied_length - 1] == '\n'
            )
        )
        {
            copied_length--;
            command[copied_length] = '\0';
        }

        if (strncmp(command, "WIFI:SET:", 9) == 0)
            ESP_LOGI(TAG, "Wi-Fi credentials received (password redacted)");
        else if (strncmp(command, "DEV:ERRORS:", 11) == 0)
            ESP_LOGI(TAG, "Developer command received (key redacted)");
        else
            ESP_LOGI(TAG, "Command received: %s", command);

#if FROST_BLE_REQUIRE_ENCRYPTION
        /*
         * NFR-SEC-01: settings need an encrypted (bonded) link. Raw JSON
         * chunks belong to a JSON_BEGIN that already passed this check.
         */
        if (!json_reception_active && !ble_command_is_read_only(command))
        {
            struct ble_gap_conn_desc desc;
            const bool encrypted =
                ble_gap_conn_find(connection_handle, &desc) == 0 && desc.sec_state.encrypted;
            if (!encrypted)
            {
                ESP_LOGW(TAG, "Settings command on a plain link: asking the phone to pair");
                set_ble_status("ERROR:NOT_ENCRYPTED");
                ble_gap_security_initiate(connection_handle);
                return 0;
            }
        }
#endif

        /*
         * The BLE write itself succeeded. Application-level failures are
         * reported through last_ble_status as ERROR:...
         */
        process_ble_command(command);
        return 0;
    }

    if (
        context->op ==
        BLE_GATT_ACCESS_OP_READ_CHR
    )
    {
        /*
         * Diagnostics: log a read once per status value, so the Console's Audio upload log
         * can show whether the app actually read AUDIO_UPLOAD_READY (IP and token).
         */
        /* This read returns bytes [offset, offset + MTU - 1) of the reply. */
        const uint16_t mtu = ble_att_mtu(connection_handle);
        const std::size_t read_until =
            static_cast<std::size_t>(context->offset) + (mtu > 1 ? mtu - 1 : 22);
        static char reply[sizeof(last_ble_status)];   // NimBLE host task only
        const std::size_t reply_length =
            take_status_for_reader(reply, sizeof(reply), read_until);

        static char last_read_logged[96] = "";
        if (strncmp(last_read_logged, reply, sizeof(last_read_logged) - 1) != 0)
        {
            strncpy(last_read_logged, reply, sizeof(last_read_logged) - 1);
            last_read_logged[sizeof(last_read_logged) - 1] = '\0';
            ESP_LOGI(TAG, "Status read by app: %.80s", reply);
        }

        int result = os_mbuf_append(
            context->om,
            reply,
            reply_length
        );

        if (result != 0)
        {
            return
                BLE_ATT_ERR_INSUFFICIENT_RES;
        }

        return 0;
    }

    return BLE_ATT_ERR_UNLIKELY;
}


/* =========================================================
 * GATT services
 * =========================================================
 *
 * ESP-IDF 6 / GCC 15 treats missing and out-of-order C++
 * designated initializers as errors. Build these structures
 * at runtime instead of using designated initializers.
 */

static struct ble_gatt_chr_def
gatt_characteristics[2] = {};

static struct ble_gatt_svc_def
gatt_services[2] = {};


static void initialize_gatt_definitions(void)
{
    memset(
        gatt_characteristics,
        0,
        sizeof(gatt_characteristics)
    );

    memset(
        gatt_services,
        0,
        sizeof(gatt_services)
    );

    gatt_characteristics[0].uuid =
        &frost_command_uuid.u;

    gatt_characteristics[0].access_cb =
        command_characteristic_access;

    gatt_characteristics[0].arg =
        nullptr;

    gatt_characteristics[0].descriptors =
        nullptr;

    gatt_characteristics[0].flags =
        BLE_GATT_CHR_F_READ |
        BLE_GATT_CHR_F_WRITE |
        BLE_GATT_CHR_F_WRITE_NO_RSP;

    gatt_characteristics[0].min_key_size =
        0;

    gatt_characteristics[0].val_handle =
        &command_value_handle;

    gatt_characteristics[0].cpfd =
        nullptr;

    /*
     * gatt_characteristics[1] remains zeroed and terminates
     * the characteristic array.
     */

    gatt_services[0].type =
        BLE_GATT_SVC_TYPE_PRIMARY;

    gatt_services[0].uuid =
        &frost_service_uuid.u;

    gatt_services[0].includes =
        nullptr;

    gatt_services[0].characteristics =
        gatt_characteristics;

    /*
     * gatt_services[1] remains zeroed and terminates
     * the service array.
     */
}


/* =========================================================
 * Advertising
 * ========================================================= */

static void start_advertising(void);


/* Handle of the connected phone, for bluetooth_set_upload_mode(). */
static uint16_t current_conn_handle = BLE_HS_CONN_HANDLE_NONE;

/* True during an audio upload: advertise about once a second instead of every 30-60 ms. */
static volatile bool slow_advertising = false;

static int gap_event_handler(
    struct ble_gap_event *event,
    void *argument
)
{
    (void)argument;

    switch (event->type)
    {
        case BLE_GAP_EVENT_CONNECT:

            if (event->connect.status == 0)
            {
                ESP_LOGI(
                    TAG,
                    "BLE connected, handle=%u",
                    event->connect.conn_handle
                );

                current_conn_handle = event->connect.conn_handle;

                store_status(
                    "OK:CONNECTED",
                    StatusSource::CONNECTION
                );

                // App connect is an island notification only (no full-screen Check-in face).

                action_log_show_bluetooth(
                    true,
                    3000
                );
            }
            else
            {
                ESP_LOGW(
                    TAG,
                    "Connection failed, status=%d",
                    event->connect.status
                );

                start_advertising();
            }

            return 0;

        case BLE_GAP_EVENT_DISCONNECT:

            ESP_LOGI(
                TAG,
                "BLE disconnected, reason=%d",
                event->disconnect.reason
            );

            current_conn_handle = BLE_HS_CONN_HANDLE_NONE;

            reset_json_reception();

            action_log_show_bluetooth(
                false,
                3000
            );

            start_advertising();

            return 0;

        case BLE_GAP_EVENT_ADV_COMPLETE:

            start_advertising();
            return 0;

        case BLE_GAP_EVENT_ENC_CHANGE:
        {
            struct ble_gap_conn_desc desc;
            const bool ok = event->enc_change.status == 0 &&
                ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0;
            ESP_LOGI(
                TAG,
                "Link security: status=%d encrypted=%d bonded=%d",
                event->enc_change.status,
                ok ? desc.sec_state.encrypted : 0,
                ok ? desc.sec_state.bonded : 0
            );
            if (ok && desc.sec_state.encrypted)
            {
                store_status("OK:ENCRYPTED", StatusSource::ASYNC);
            }
            return 0;
        }

        case BLE_GAP_EVENT_REPEAT_PAIRING:
        {
            /* The phone forgot the bond (e.g. "Forget device"): drop ours and pair again. */
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0)
            {
                ble_store_util_delete_peer(&desc.peer_id_addr);
            }
            ESP_LOGI(TAG, "Repeat pairing: old bond removed");
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        }

        case BLE_GAP_EVENT_MTU:

            ESP_LOGI(
                TAG,
                "MTU updated: %u",
                event->mtu.value
            );

            return 0;

        default:
            return 0;
    }
}


static void start_advertising(void)
{
    int result = ble_gap_adv_stop();

    if (
        result != 0 &&
        result != BLE_HS_EALREADY &&
        result != BLE_HS_ENOTCONN
    )
    {
        ESP_LOGW(
            TAG,
            "ble_gap_adv_stop returned %d",
            result
        );
    }

    struct ble_hs_adv_fields fields;

    memset(
        &fields,
        0,
        sizeof(fields)
    );

    fields.flags =
        BLE_HS_ADV_F_DISC_GEN |
        BLE_HS_ADV_F_BREDR_UNSUP;

    const char *device_name =
        ble_svc_gap_device_name();

    fields.name =
        reinterpret_cast<const uint8_t *>(
            device_name
        );

    fields.name_len =
        strlen(device_name);

    fields.name_is_complete = 1;

    result = ble_gap_adv_set_fields(
        &fields
    );

    if (result != 0)
    {
        ESP_LOGE(
            TAG,
            "Advertising fields failed, rc=%d",
            result
        );

        return;
    }

    struct ble_hs_adv_fields response_fields;

    memset(
        &response_fields,
        0,
        sizeof(response_fields)
    );

    response_fields.uuids128 =
        const_cast<ble_uuid128_t *>(
            &frost_service_uuid
        );

    response_fields.num_uuids128 = 1;
    response_fields.uuids128_is_complete = 1;

    result = ble_gap_adv_rsp_set_fields(
        &response_fields
    );

    if (result != 0)
    {
        ESP_LOGE(
            TAG,
            "Scan response failed, rc=%d",
            result
        );

        return;
    }

    struct ble_gap_adv_params parameters;

    memset(
        &parameters,
        0,
        sizeof(parameters)
    );

    parameters.conn_mode =
        BLE_GAP_CONN_MODE_UND;

    parameters.disc_mode =
        BLE_GAP_DISC_MODE_GEN;

    if (slow_advertising)
    {
        // Units of 0.625 ms: 1.0 to 1.1 s, so the Wi-Fi access point keeps the radio.
        parameters.itvl_min = 1600;
        parameters.itvl_max = 1760;
    }

    result = ble_gap_adv_start(
        own_address_type,
        nullptr,
        BLE_HS_FOREVER,
        &parameters,
        gap_event_handler,
        nullptr
    );

    if (result != 0)
    {
        ESP_LOGE(
            TAG,
            "Advertising start failed, rc=%d",
            result
        );

        return;
    }

    ESP_LOGI(
        TAG,
        "Advertising as %s",
        device_name
    );
}


/* =========================================================
 * NimBLE lifecycle
 * ========================================================= */

static void nimble_on_reset(int reason)
{
    ESP_LOGE(
        TAG,
        "NimBLE reset, reason=%d",
        reason
    );
}


static void nimble_on_sync(void)
{
    int result =
        ble_hs_util_ensure_addr(0);

    if (result != 0)
    {
        ESP_LOGE(
            TAG,
            "No BLE address, rc=%d",
            result
        );

        return;
    }

    result = ble_hs_id_infer_auto(
        0,
        &own_address_type
    );

    if (result != 0)
    {
        ESP_LOGE(
            TAG,
            "Address inference failed, rc=%d",
            result
        );

        return;
    }

    start_advertising();
}


static void nimble_host_task(
    void *parameter
)
{
    (void)parameter;

    ESP_LOGI(
        TAG,
        "NimBLE host task started"
    );

    nimble_port_run();

    nimble_port_freertos_deinit();
}


/* =========================================================
 * Public initialization
 * ========================================================= */

esp_err_t bluetooth_init(
    bluetooth_json_handler_t json_handler
)
{
    if (ble_initialized)
    {
        return ESP_OK;
    }

    if (json_handler == nullptr)
    {
        ESP_LOGE(
            TAG,
            "JSON handler cannot be null"
        );

        return ESP_ERR_INVALID_ARG;
    }

    json_configuration_handler =
        json_handler;

    reset_json_reception();

    /*
     * NVS is initialized by app_main() before bluetooth_init().
     */
    load_ble_device_name();

    ble_controller_init_failed = false;
    esp_err_t error =
        nimble_port_init();

    if (error != ESP_OK)
    {
        ble_controller_init_failed = true;
        ESP_LOGE(
            TAG,
            "nimble_port_init failed: %s",
            esp_err_to_name(error)
        );

        return error;
    }

    ble_hs_cfg.reset_cb =
        nimble_on_reset;

    ble_hs_cfg.sync_cb =
        nimble_on_sync;

    /*
     * NFR-SEC-01: Just Works bonding with LE Secure Connections. The board has
     * no keypad or code display, so there is no passkey. Bonds live in NVS.
     */
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();

    initialize_gatt_definitions();
    ble_store_config_init();

    int result =
        ble_svc_gap_device_name_set(
            current_ble_device_name
        );

    if (result != 0)
    {
        ESP_LOGE(
            TAG,
            "Could not set BLE name, rc=%d",
            result
        );

        return ESP_FAIL;
    }

    result = ble_gatts_count_cfg(
        gatt_services
    );

    if (result != 0)
    {
        ESP_LOGE(
            TAG,
            "ble_gatts_count_cfg failed, rc=%d",
            result
        );

        return ESP_FAIL;
    }

    result = ble_gatts_add_svcs(
        gatt_services
    );

    if (result != 0)
    {
        ESP_LOGE(
            TAG,
            "ble_gatts_add_svcs failed, rc=%d",
            result
        );

        return ESP_FAIL;
    }

    BaseType_t task_result = xTaskCreate(
        json_configuration_worker_task,
        "ble_json_worker",
        JSON_WORKER_STACK_SIZE,
        nullptr,
        JSON_WORKER_PRIORITY,
        &json_worker_task_handle
    );

    if (task_result != pdPASS)
    {
        ESP_LOGE(TAG, "Could not create JSON worker task");
        json_worker_task_handle = nullptr;
        return ESP_ERR_NO_MEM;
    }

    nimble_port_freertos_init(
        nimble_host_task
    );

    ble_initialized = true;

    ESP_LOGI(
        TAG,
        "Bluetooth initialized"
    );

    return ESP_OK;
}


bool bluetooth_is_initialized(void)
{
    return ble_initialized;
}

bool bluetooth_take_bottle_calibration_start_request(void)
{
    return bottle_calibration_start_requested.exchange(false);
}

bool bluetooth_take_bottle_calibration_cancel_request(void)
{
    return bottle_calibration_cancel_requested.exchange(false);
}

const char *bluetooth_get_device_name(void)
{
    return current_ble_device_name;
}
bool bluetooth_take_bind_ok_request(void)
{
    return bind_ok_requested.exchange(false);
}

bool bluetooth_take_bind_reset_request(void)
{
    return bind_reset_requested.exchange(false);
}


bool bluetooth_take_reminder_ack_request(void)
{
    return reminder_ack_requested.exchange(false);
}

bool bluetooth_take_reminder_snooze_request(void)
{
    return reminder_snooze_requested.exchange(false);
}

bool bluetooth_take_pause_request(uint32_t* minutes)
{
    const int value = pause_requested.exchange(-1);
    if (value < 0) return false;
    if (minutes != nullptr) *minutes = static_cast<uint32_t>(value);
    return true;
}

int bluetooth_take_pomodoro_start_request(void)
{
    return pomodoro_start_requested.exchange(0);
}

bool bluetooth_take_pomodoro_stop_request(void)
{
    return pomodoro_stop_requested.exchange(false);
}

bool bluetooth_take_chakra_start_request(void)
{
    return chakra_start_requested.exchange(false);
}

bool bluetooth_take_sadhana_start_request(int* index)
{
    const int v = sadhana_start_requested.exchange(-2);
    if (v == -2) return false;
    if (index) *index = v;
    return true;
}

bool bluetooth_take_sadhana_reset_request(void)
{
    return sadhana_reset_requested.exchange(false);
}

void bluetooth_console_command(const char *command)
{
    /*
     * Bench path: the serial console feeds the same command handler the web
     * app reaches over BLE (JSON_BEGIN / JSON_CHUNK: / JSON_END, STATS:GET...).
     */
    process_ble_command(command);
    static char reply[sizeof(last_ble_status)];   // serial console task only
    take_status_for_reader(reply, sizeof(reply), sizeof(reply));
    ESP_LOGI("FROST_BLE", "%s", reply);
}

bool bluetooth_take_dnd_on_request(void)
{
    return dnd_on_requested.exchange(false);
}

bool bluetooth_take_dnd_off_request(void)
{
    return dnd_off_requested.exchange(false);
}

bool bluetooth_take_service_bypass_on_request(void)
{
    return service_bypass_on_requested.exchange(false);
}

bool bluetooth_take_service_bypass_off_request(void)
{
    return service_bypass_off_requested.exchange(false);
}

// The NimBLE/controller initialization call failed during this boot.
bool bluetooth_controller_init_failed(void)
{
    return ble_controller_init_failed;
}

/*
 * Wi-Fi and BLE share one 2.4 GHz radio. During an audio upload the soft AP
 * needs the airtime for a phone's WPA2 handshake and DHCP, so:
 *  - a connected phone is asked for a slow interval with a little slave
 *    latency (it may refuse; that is harmless), and a normal one afterwards;
 *  - advertising (when no phone is connected) runs about once a second
 *    instead of every 30-60 ms, and back to the default afterwards.
 */
void bluetooth_set_upload_mode(bool on)
{
    slow_advertising = on;

    const uint16_t handle = current_conn_handle;
    if (handle == BLE_HS_CONN_HANDLE_NONE)
    {
        if (ble_gap_adv_active())
        {
            start_advertising();   // restarts with the new interval
        }
        ESP_LOGI(TAG, "BLE advertising %s", on ? "slow (upload)" : "normal");
        return;
    }

    struct ble_gap_upd_params params;
    memset(&params, 0, sizeof(params));
    // Units: interval 1.25 ms, supervision timeout 10 ms.
    params.itvl_min = on ? 80 : 24;    // 100 ms : 30 ms
    params.itvl_max = on ? 120 : 40;   // 150 ms : 50 ms
    params.latency = on ? 4 : 0;
    params.supervision_timeout = 600;  // 6 s
    params.min_ce_len = 0;
    params.max_ce_len = 0;

    const int rc = ble_gap_update_params(handle, &params);
    ESP_LOGI(TAG, "BLE link %s requested, rc=%d", on ? "slow (upload)" : "normal", rc);
}
