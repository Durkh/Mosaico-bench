idf_component_register(SRCS "app_panel.c"
    INCLUDE_DIRS "include"
    REQUIRES app_net app_record app_uart esp-gsp
    PRIV_REQUIRES app_text)
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/gsp_bundle.cmake")
mosaico_gsp_add_ui_bundle(${COMPONENT_LIB} "ui/main.json")
