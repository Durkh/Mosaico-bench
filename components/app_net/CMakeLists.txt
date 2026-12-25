idf_component_register(SRCS "app_net.c" "app_net_policy.c" "app_net_qr.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "private"
    REQUIRES esp_common
    PRIV_REQUIRES app_config bootloader_support esp_event esp_netif esp_wifi esp_timer esp_hw_support log mbedtls
        nvs_flash)
