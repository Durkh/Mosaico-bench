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
