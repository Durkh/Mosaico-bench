idf_component_register(SRCS "app_uart.c" "app_uart_events.c" "app_uart_settings.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "private"
    REQUIRES app_record esp_common
    PRIV_REQUIRES esp_driver_gpio esp_driver_uart esp_hal_uart esp_timer log nvs_flash)
