







idf_component_register(
    SRCS
        "main.cpp"
        "ble_security.cpp"
        "configuration_storage.cpp"
        "display.cpp"
        "display_mirror.cpp"
        "display_assets.cpp"
        "aura_face.cpp"
        "aura_live.cpp"
        "aura_ui.cpp"
         "reminder_engine.cpp"
        "config_parser.cpp"
        "bluetooth.cpp"
        "rtc_ds3231.cpp"
         "pomodoro.cpp"
        "acknowledgement_input.cpp"
        "audio_manager.cpp"
        "dfplayer.cpp"
        "hx711.cpp"
        "scale.cpp"
        "bottle_away.cpp"
        "bottle_calibration.cpp"
        "consumption_tracker.cpp"
       "user_statistics.cpp"
       "statistics_history.cpp"
       "action_log.cpp"
        "wifi_manager.cpp"
        "ota_manager.cpp"
        "demo_mode.cpp"
        "morning_greeting.cpp"
        "onboarding.cpp"
        "factory_eol.cpp"
        "sys_monitor.cpp"
        "frost_errors.cpp"
        "frost_tune.cpp"
        "sd_share.cpp"
        "audio_upload.cpp"
        "sadhana.cpp"
        "engine_lock.cpp"

    INCLUDE_DIRS
        "."

    EMBED_TXTFILES
        "assets/aura_live.json"
        "assets/default_config.json"

    EMBED_FILES
        "assets/cards/card_hydration_0.png"
        "assets/cards/card_hydration_25.png"
        "assets/cards/card_hydration_50.png"
        "assets/cards/card_hydration_75.png"
        "assets/cards/card_hydration_100.png"
        "assets/cards/card_medication.png"
        "assets/cards/card_eye.png"
        "assets/cards/card_stretch.png"
        "assets/cards/card_walk.png"
        "assets/cards/card_meditation.png"
        "assets/cards/card_bottle.png"
        "assets/cards/card_healing.png"
        "assets/cards/card_pomodoro.png"
        "assets/cards/card_custom.png"

    REQUIRES
        esp_driver_spi
        esp_driver_sdspi
        esp_http_server
        fatfs
        sdmmc
        esp_driver_uart
        esp_lcd
        esp_timer
        driver
         bt
        nvs_flash
        spiffs
         esp_wifi
        esp_coex
        esp_event
        esp_netif
        esp_http_client
        esp_http_server
        esp_https_ota
        app_update
        esp_psram
        spi_flash
        mbedtls
        espressif__cjson
        qrcode
        
)

target_include_directories(
    ${COMPONENT_LIB}
    PRIVATE
        ../components/LovyanGFX/src
)
# Optional bench-test switch: set FROST_IGNORE_RTC_ERROR=1 in the build
# environment so a missing DS3231 does not raise service error E02.
if(DEFINED ENV{FROST_IGNORE_RTC_ERROR} AND "$ENV{FROST_IGNORE_RTC_ERROR}" STREQUAL "1")
    message(WARNING "FROST_IGNORE_RTC_ERROR=1: RTC errors will not block the UI (bench builds only)")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FROST_IGNORE_RTC_ERROR=1)
endif()
# Bench-test switch: start demo mode at boot (FROST_DEMO_AUTOSTART=1).
if(DEFINED ENV{FROST_DEMO_AUTOSTART} AND "$ENV{FROST_DEMO_AUTOSTART}" STREQUAL "1")
    message(WARNING "FROST_DEMO_AUTOSTART=1: demo mode starts at boot (bench builds only)")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FROST_DEMO_AUTOSTART=1)
endif()
# Bench-test switch: bottle-away prompt after 45 s / every 15 s / for 10 s instead of minutes (FR-HYD-15).
if(DEFINED ENV{FROST_BOTTLE_AWAY_FAST} AND "$ENV{FROST_BOTTLE_AWAY_FAST}" STREQUAL "1")
    message(WARNING "FROST_BOTTLE_AWAY_FAST=1: bottle-away prompt timing in seconds (bench builds only)")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FROST_BOTTLE_AWAY_FAST=1)
endif()
# Same for DFPlayer health checks (service error E03).
if(DEFINED ENV{FROST_IGNORE_AUDIO_ERROR} AND "$ENV{FROST_IGNORE_AUDIO_ERROR}" STREQUAL "1")
    message(WARNING "FROST_IGNORE_AUDIO_ERROR=1: DFPlayer errors will not block the UI (bench builds only)")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FROST_IGNORE_AUDIO_ERROR=1)
endif()

# Optional developer-only service screen bypass. Supply a unique 16–64 character
# alphanumeric key via the build environment; omit it in production builds.
if(DEFINED ENV{FROST_SERVICE_DEV_KEY} AND NOT "$ENV{FROST_SERVICE_DEV_KEY}" STREQUAL "")
    set(_frost_service_key "$ENV{FROST_SERVICE_DEV_KEY}")
    string(LENGTH "${_frost_service_key}" _frost_service_key_len)
    message(STATUS "FROST developer key detected: ${_frost_service_key_len} characters")
    if(_frost_service_key_len LESS 16 OR _frost_service_key_len GREATER 64 OR
       NOT _frost_service_key MATCHES "^[A-Za-z0-9]+$")
        message(FATAL_ERROR "FROST_SERVICE_DEV_KEY must be 16 to 64 alphanumeric characters")
    endif()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        FROST_SERVICE_DEV_KEY=\"${_frost_service_key}\")
endif()




