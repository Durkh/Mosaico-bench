idf_component_register(SRCS "main.c" "panel_ports.c"
    PRIV_REQUIRES app_adc app_auth app_display app_i2c app_net app_panel app_pins app_record
        app_signal app_spi app_uart app_web
        bootloader_support esp_hw_support esp_iris esp_mosaico_app_recovery
        esp_mosaico_gsp_bundle esp_mosaico_gsp_iris esp_netif esp_timer esp-mosaico-bsp
        espressif__button espressif__qrcode heap log mbedtls nvs_flash)
# qrcodegen.h is not among the public headers of espressif/qrcode; see encode_qr().
idf_component_get_property(qrcode_dir espressif__qrcode COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${qrcode_dir}")
