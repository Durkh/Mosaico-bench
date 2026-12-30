idf_component_register(SRCS "app_adc.c" "app_adc_capture.c" "app_adc_web.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "private"
    REQUIRES app_record esp_common
    PRIV_REQUIRES app_pins app_web esp_adc esp_timer espressif__cjson)
