idf_component_register(SRCS "main.c" "ws2812.c" "sound.c"
                       INCLUDE_DIRS "."
                       REQUIRES bt nvs_flash cjson esp_timer vfs
                                esp_driver_gpio esp_driver_rmt esp_driver_ledc esp_driver_uart esp_driver_usb_serial_jtag)
