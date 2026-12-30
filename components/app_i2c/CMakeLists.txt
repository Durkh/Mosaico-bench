idf_component_register(SRCS "app_i2c.c" "app_i2c_logic.c" "app_i2c_web.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "private"
    REQUIRES app_record esp_common
    PRIV_REQUIRES app_pins esp_driver_i2c esp-mosaico-bsp esp_timer espressif__cjson)
