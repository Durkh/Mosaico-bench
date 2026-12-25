cmake_minimum_required(VERSION 3.16)
project(bench_companion_host_tests C)

set(CMAKE_C_STANDARD 11)
set(COMPONENTS_DIR "${CMAKE_CURRENT_LIST_DIR}/../../components")
enable_testing()

# One executable per portable component: test_<name>.c plus the component's sources.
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
add_component_test(text app_text app_text.c)
add_component_test(uart_settings app_uart app_uart_settings.c)
add_component_test(uart_events app_uart app_uart_events.c)
add_component_test(auth app_auth app_auth.c)
add_component_test(net_policy app_net app_net_policy.c)
add_component_test(net_qr app_net app_net_qr.c)

# The web protocol also uses two sibling components' public headers and cJSON,
# which the firmware's component manager downloads.
set(CJSON_DIR "${CMAKE_CURRENT_LIST_DIR}/../../managed_components/espressif__cjson/cJSON")
if(NOT EXISTS "${CJSON_DIR}/cJSON.c")
    message(FATAL_ERROR "cJSON is missing: configure or build the firmware first")
endif()
add_library(cjson STATIC "${CJSON_DIR}/cJSON.c")
target_include_directories(cjson SYSTEM PUBLIC "${CJSON_DIR}")
target_link_libraries(cjson PUBLIC m)
add_component_test(web_proto app_web app_web_proto.c)
target_include_directories(test_web_proto PRIVATE
    "${COMPONENTS_DIR}/app_record/include"
    "${COMPONENTS_DIR}/app_uart/include")
target_link_libraries(test_web_proto PRIVATE cjson)
