idf_component_register(SRCS "app_signal.c" "app_signal_config.c" "app_signal_web.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "private"
    REQUIRES app_record esp_common
    PRIV_REQUIRES app_pins esp_driver_ledc esp_driver_rmt esp_driver_gptimer esp_timer
    espressif__cjson)
