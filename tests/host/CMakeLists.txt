cmake_minimum_required(VERSION 3.16)
project(bench_companion_host_tests C)

set(CMAKE_C_STANDARD 11)
set(COMPONENTS_DIR "${CMAKE_CURRENT_LIST_DIR}/../../components")
enable_testing()

# One executable per test: test_<name>.c plus the component's sources.
function(add_component_test name component)
    set(sources)
    foreach(source IN LISTS ARGN)
        list(APPEND sources "${COMPONENTS_DIR}/${component}/${source}")
    endforeach()
    add_executable(test_${name} test_${name}.c ${sources})
    target_include_directories(test_${name} PRIVATE
        "${CMAKE_CURRENT_LIST_DIR}"
        "${CMAKE_CURRENT_LIST_DIR}/shim"
        "${COMPONENTS_DIR}/${component}/include"
        "${COMPONENTS_DIR}/${component}/private")
    target_compile_options(test_${name} PRIVATE
        -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
    target_link_options(test_${name} PRIVATE -fsanitize=address,undefined)
    add_test(NAME ${name} COMMAND test_${name})
endfunction()

add_component_test(record app_record app_record.c)
add_component_test(record_tools app_record app_record_tools.c)
add_component_test(text app_text app_text.c)
add_component_test(uart_settings app_uart app_uart_settings.c)
add_component_test(uart_events app_uart app_uart_events.c)
add_component_test(auth app_auth app_auth.c)
add_component_test(net_policy app_net app_net_policy.c)
add_component_test(net_qr app_net app_net_qr.c)
add_component_test(pins app_pins app_pins.c)
add_component_test(i2c_logic app_i2c app_i2c_logic.c)
target_include_directories(test_i2c_logic PRIVATE "${COMPONENTS_DIR}/app_record/include")
target_sources(test_i2c_logic PRIVATE "${COMPONENTS_DIR}/app_record/app_record_tools.c")

# The portable ADC capture core: trigger maths, the pre/post window and the
# chunked read framing. No IDF; it shares the record tools' chunk codec.
add_component_test(adc_capture app_adc app_adc_capture.c)
target_include_directories(test_adc_capture PRIVATE "${COMPONENTS_DIR}/app_record/include")
target_sources(test_adc_capture PRIVATE "${COMPONENTS_DIR}/app_record/app_record_tools.c")

# The web protocol also uses two sibling components' public headers and cJSON,
# which the firmware's component manager downloads.
set(CJSON_DIR "${CMAKE_CURRENT_LIST_DIR}/../../managed_components/espressif__cjson/cJSON")
if(NOT EXISTS "${CJSON_DIR}/cJSON.c")
    message(FATAL_ERROR "cJSON is missing: configure or build the firmware first")
endif()
add_library(cjson STATIC "${CJSON_DIR}/cJSON.c")
target_include_directories(cjson SYSTEM PUBLIC "${CJSON_DIR}")
target_link_libraries(cjson PUBLIC m)
add_component_test(web_proto app_web app_web_proto.c ../app_pins/app_pins.c)
target_include_directories(test_web_proto PRIVATE
    "${COMPONENTS_DIR}/app_record/include"
    "${COMPONENTS_DIR}/app_uart/include"
    "${COMPONENTS_DIR}/app_pins/include")
target_link_libraries(test_web_proto PRIVATE cjson)

# Files that use ESP-IDF's drivers are compiled against the declarations in
# idf/idf_shim.h, under the header names of ESP-IDF, and run against fakes.
set(IDF_HEADERS "${CMAKE_CURRENT_BINARY_DIR}/idf_headers")
foreach(header IN ITEMS
        bootloader_random.h driver/gpio.h driver/gptimer.h driver/i2c_master.h driver/ledc.h
        driver/rmt_encoder.h driver/rmt_rx.h driver/rmt_tx.h driver/spi_master.h driver/uart.h
        esp_adc/adc_cali.h esp_adc/adc_continuous.h esp_adc/adc_oneshot.h
        esp_event.h
        esp_heap_caps.h esp_http_server.h esp_intr_alloc.h esp_log.h esp_mac.h esp_netif.h
        esp_random.h esp_timer.h
        esp_wifi.h esp_wifi_default.h freertos/FreeRTOS.h freertos/queue.h freertos/semphr.h
        freertos/task.h hal/uart_ll.h mbedtls/platform_util.h nvs.h soc/soc_caps.h)
    file(CONFIGURE OUTPUT "${IDF_HEADERS}/${header}" CONTENT "#include \"idf_shim.h\"\n")
endforeach()
function(add_driver_test name component)
    add_component_test(${name} ${component} ${ARGN})
    target_sources(test_${name} PRIVATE idf/idf_shim.c)
    target_include_directories(test_${name} PRIVATE "${IDF_HEADERS}" "${CMAKE_CURRENT_LIST_DIR}/idf")
    target_compile_definitions(test_${name} PRIVATE _GNU_SOURCE) # strlcpy(), memmem()
endfunction()

add_driver_test(web_download app_web app_web_download.c app_web_proto.c
    ../app_record/app_record.c ../app_record/app_record_tools.c ../app_pins/app_pins.c)
target_include_directories(test_web_download PRIVATE
    "${COMPONENTS_DIR}/app_record/include"
    "${COMPONENTS_DIR}/app_uart/include"
    "${COMPONENTS_DIR}/app_pins/include")
target_link_libraries(test_web_download PRIVATE cjson)

add_driver_test(uart app_uart app_uart.c app_uart_events.c app_uart_settings.c)
target_include_directories(test_uart PRIVATE "${COMPONENTS_DIR}/app_record/include")

# The I2C tool's recording path: app_i2c.c runs against a fake I2C master driver
# (faked in test_i2c.c), the real app_record ring and the real pin grants.
add_driver_test(i2c app_i2c app_i2c.c app_i2c_logic.c
    ../app_record/app_record.c ../app_record/app_record_tools.c ../app_pins/app_pins.c)
target_include_directories(test_i2c PRIVATE
    "${COMPONENTS_DIR}/app_record/include"
    "${COMPONENTS_DIR}/app_pins/include")

# The SPI flash tool's recording path: app_spi.c runs against a fake spi_master
# driver (faked in test_spi_flash.c) with a fake NOR-flash memory model, the real
# app_record ring and the real pin grants.
add_driver_test(spi_flash app_spi app_spi.c app_spi_flash.c
    ../app_record/app_record.c ../app_record/app_record_tools.c ../app_pins/app_pins.c)
target_include_directories(test_spi_flash PRIVATE
    "${COMPONENTS_DIR}/app_record/include"
    "${COMPONENTS_DIR}/app_pins/include")

# The ADC voltmeter + capture service: app_adc.c runs against a fake esp_adc driver
# (faked in test_adc.c) over the real app_record ring and the real pin grants, driving the
# capture task with idf_run_task(). The live sampler is a device/sim task and is not run.
add_driver_test(adc app_adc app_adc.c app_adc_capture.c
    ../app_record/app_record.c ../app_record/app_record_tools.c ../app_pins/app_pins.c)
target_include_directories(test_adc PRIVATE
    "${COMPONENTS_DIR}/app_record/include"
    "${COMPONENTS_DIR}/app_pins/include")

# The PWM/frequency-counter/RMT-pattern tool: app_signal.c runs against fake
# LEDC/RMT/GPTIMER drivers (faked in test_signal_config.c) over the real
# app_record ring and the real pin grants, driving the frequency measurement
# through its internal seam (app_signal_freq_measure()).
add_driver_test(signal_config app_signal app_signal.c app_signal_config.c
    ../app_record/app_record.c ../app_record/app_record_tools.c ../app_pins/app_pins.c)
target_include_directories(test_signal_config PRIVATE
    "${COMPONENTS_DIR}/app_record/include"
    "${COMPONENTS_DIR}/app_pins/include")

add_driver_test(net app_net app_net.c app_net_policy.c)
target_include_directories(test_net PRIVATE "${COMPONENTS_DIR}/app_config/include")

# The device screen runs against a fake GSP. Its scene header is generated by the
# compiler version that the installed GSP component names, as in the firmware build.
set(GSP_DIR "${CMAKE_CURRENT_LIST_DIR}/../../managed_components/espressif__esp-gsp")
if(NOT EXISTS "${GSP_DIR}/.gspc_version")
    message(FATAL_ERROR "ESP-GSP is missing: configure or build the firmware first")
endif()
file(STRINGS "${GSP_DIR}/.gspc_version" GSPC_VERSION LIMIT_COUNT 1)
set(GSPC_EXECUTABLE "$ENV{GSPC_EXECUTABLE}" CACHE FILEPATH "GSP scene compiler; empty: look in the tools cache")
set(gspc "${GSPC_EXECUTABLE}")
if(NOT gspc)
    file(GLOB gspc "$ENV{HOME}/.espressif/esp-gsp-tools/gspc/v${GSPC_VERSION}/*/bin/gspc")
endif()
set(gspc_found "")
if(gspc)
    list(GET gspc 0 gspc)
    execute_process(COMMAND "${gspc}" --version
        OUTPUT_VARIABLE gspc_found OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
endif()
if(NOT gspc_found STREQUAL "gspc ${GSPC_VERSION}")
    message(FATAL_ERROR
        "gspc ${GSPC_VERSION} is missing (found: '${gspc_found}'). From the workspace root, run\n"
        "  python3 mosaico.py project sim --project projects/bench_companion --headless --duration 1\n"
        "which downloads it, or set GSPC_EXECUTABLE to it.")
endif()

set(PANEL_UI "${COMPONENTS_DIR}/app_panel/ui")
set(PANEL_GENERATED "${CMAKE_CURRENT_BINARY_DIR}/panel_ui")
file(GLOB PANEL_ASSETS CONFIGURE_DEPENDS "${PANEL_UI}/*.png" "${PANEL_UI}/fonts/*.ttf")
# Scene ids are assigned by position, so uart.json must stay first (scene 0),
# i2c.json second (scene 1), spi.json third (scene 2), adc.json fourth (scene 3),
# pwm.json fifth (scene 4) and system.json last (scene 5), matching app_panel.h's
# app_panel_scene_t.
add_custom_command(OUTPUT "${PANEL_GENERATED}/bundle_gsp.h"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PANEL_GENERATED}"
    COMMAND "${gspc}" pack "${PANEL_UI}/uart.json" "${PANEL_UI}/i2c.json"
        "${PANEL_UI}/spi.json" "${PANEL_UI}/adc.json" "${PANEL_UI}/pwm.json"
        "${PANEL_UI}/system.json" --deployable
        --gen-dir "${PANEL_GENERATED}" --api-header "${PANEL_GENERATED}/bundle_gsp.h"
        -o "${PANEL_GENERATED}/app.gspb"
    DEPENDS "${PANEL_UI}/uart.json" "${PANEL_UI}/i2c.json" "${PANEL_UI}/spi.json"
        "${PANEL_UI}/adc.json" "${PANEL_UI}/pwm.json" "${PANEL_UI}/system.json"
        ${PANEL_ASSETS} "${gspc}"
    VERBATIM)

add_component_test(panel_qr app_panel app_panel_qr.c)
add_component_test(panel app_panel app_panel.c app_panel_chrome.c app_panel_qr.c
    ../app_net/app_net_qr.c ../app_record/app_record.c ../app_text/app_text.c
    ../app_uart/app_uart_settings.c ../app_pins/app_pins.c)
target_sources(test_panel PRIVATE "${PANEL_GENERATED}/bundle_gsp.h")
target_include_directories(test_panel PRIVATE
    "${COMPONENTS_DIR}/app_adc/include"
    "${COMPONENTS_DIR}/app_net/include"
    "${COMPONENTS_DIR}/app_i2c/include"
    "${COMPONENTS_DIR}/app_spi/include"
    "${COMPONENTS_DIR}/app_record/include"
    "${COMPONENTS_DIR}/app_signal/include"
    "${COMPONENTS_DIR}/app_text/include"
    "${COMPONENTS_DIR}/app_uart/include"
    "${COMPONENTS_DIR}/app_pins/include")
target_include_directories(test_panel SYSTEM PRIVATE "${PANEL_GENERATED}" "${GSP_DIR}/include")

# The chrome toggle runs the same controller plus the portable mapping module, against
# the same generated bundle header.
add_component_test(panel_chrome app_panel app_panel.c app_panel_chrome.c app_panel_qr.c
    ../app_net/app_net_qr.c ../app_record/app_record.c ../app_text/app_text.c
    ../app_uart/app_uart_settings.c ../app_pins/app_pins.c)
target_sources(test_panel_chrome PRIVATE "${PANEL_GENERATED}/bundle_gsp.h")
target_include_directories(test_panel_chrome PRIVATE
    "${COMPONENTS_DIR}/app_adc/include"
    "${COMPONENTS_DIR}/app_net/include"
    "${COMPONENTS_DIR}/app_i2c/include"
    "${COMPONENTS_DIR}/app_spi/include"
    "${COMPONENTS_DIR}/app_record/include"
    "${COMPONENTS_DIR}/app_signal/include"
    "${COMPONENTS_DIR}/app_text/include"
    "${COMPONENTS_DIR}/app_uart/include"
    "${COMPONENTS_DIR}/app_pins/include")
target_include_directories(test_panel_chrome SYSTEM PRIVATE "${PANEL_GENERATED}" "${GSP_DIR}/include")
