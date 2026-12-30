idf_component_register(SRCS "app_pins.c" "app_pins_device.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common
    PRIV_REQUIRES freertos)
