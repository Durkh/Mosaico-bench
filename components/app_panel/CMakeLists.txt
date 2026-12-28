idf_component_register(SRCS "app_panel.c" "app_panel_chrome.c" "app_panel_qr.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "private"
    REQUIRES app_net app_pins app_record app_uart esp-gsp
    PRIV_REQUIRES app_text)
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/gsp_bundle.cmake")
# Scene ids are positional: uart.json is scene 0, system.json scene 1.
mosaico_gsp_add_ui_bundle(${COMPONENT_LIB} "ui/uart.json;ui/system.json")
