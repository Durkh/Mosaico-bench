cmake_minimum_required(VERSION 3.20)
project(panel_backend LANGUAGES C)

set(COMPONENTS_DIR "${CMAKE_CURRENT_LIST_DIR}/../..")
set(PROJECT_ROOT "${COMPONENTS_DIR}/..")
set(MANAGED_DIR "${PROJECT_ROOT}/managed_components")

if(NOT ESP_GSP_COMPONENT_DIR AND DEFINED ENV{ESP_GSP_COMPONENT_DIR})
    set(ESP_GSP_COMPONENT_DIR "$ENV{ESP_GSP_COMPONENT_DIR}")
endif()
if(NOT ESP_GSP_COMPONENT_DIR)
    get_filename_component(ESP_GSP_COMPONENT_DIR "${MANAGED_DIR}/espressif__esp-gsp" ABSOLUTE)
endif()
if(NOT EXISTS "${ESP_GSP_COMPONENT_DIR}/tools/sim_bridge/CMakeLists.txt")
    message(FATAL_ERROR
        "Install espressif/esp-gsp first, or set ESP_GSP_COMPONENT_DIR")
endif()
if(NOT EXISTS "${MANAGED_DIR}/espressif__qrcode/qrcodegen.c")
    message(FATAL_ERROR "espressif/qrcode is missing: configure or build the firmware first")
endif()

add_subdirectory("${ESP_GSP_COMPONENT_DIR}/tools/sim_bridge" sim_bridge)
gsp_add_backend(panel_backend
    SOURCES
        ../app_panel.c
        ../app_panel_chrome.c
        ../app_panel_qr.c
        platform_pc.c
        "${COMPONENTS_DIR}/app_net/app_net_qr.c"
        "${COMPONENTS_DIR}/app_record/app_record.c"
        "${COMPONENTS_DIR}/app_record/app_record_tools.c"
        "${COMPONENTS_DIR}/app_text/app_text.c"
        "${COMPONENTS_DIR}/app_uart/app_uart_settings.c"
        "${COMPONENTS_DIR}/app_pins/app_pins.c"
        "${MANAGED_DIR}/espressif__qrcode/qrcodegen.c"
    INCLUDE_DIRECTORIES
        ../include
        ../private
        "${COMPONENTS_DIR}/app_adc/include"
        "${COMPONENTS_DIR}/app_net/include"
        "${COMPONENTS_DIR}/app_i2c/include"
        "${COMPONENTS_DIR}/app_spi/include"
        "${COMPONENTS_DIR}/app_record/include"
        "${COMPONENTS_DIR}/app_signal/include"
        "${COMPONENTS_DIR}/app_text/include"
        "${COMPONENTS_DIR}/app_uart/include"
        "${COMPONENTS_DIR}/app_pins/include"
        "${PROJECT_ROOT}/tests/host/shim" # esp_err.h
        "${MANAGED_DIR}/espressif__qrcode"
    # Scene ids are positional: uart.json is scene 0, i2c.json scene 1, spi.json
    # scene 2, adc.json scene 3, pwm.json scene 4, system.json scene 5.
    SCENES ../ui/uart.json;../ui/i2c.json;../ui/spi.json;../ui/adc.json;../ui/pwm.json;../ui/system.json)
