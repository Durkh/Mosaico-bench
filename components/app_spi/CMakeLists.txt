idf_component_register(SRCS "app_spi.c" "app_spi_flash.c" "app_spi_web.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "private"
    REQUIRES app_record esp_common
    PRIV_REQUIRES app_pins esp_driver_gpio esp_driver_spi esp_timer espressif__cjson)
