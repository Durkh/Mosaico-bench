idf_component_register(SRCS "app_panel.c" "app_panel_chrome.c" "app_panel_qr.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "private"
    REQUIRES app_adc app_net app_i2c app_spi app_pins app_record app_signal app_uart esp-gsp
    PRIV_REQUIRES app_text)
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/gsp_bundle.cmake")
# Scene ids are positional: uart.json is scene 0, i2c.json scene 1, spi.json scene 2,
# adc.json scene 3, pwm.json scene 4 and system.json scene 5.
mosaico_gsp_add_ui_bundle(${COMPONENT_LIB}
    "ui/uart.json;ui/i2c.json;ui/spi.json;ui/adc.json;ui/pwm.json;ui/system.json")
