// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APP_UART_BAUD_MIN 300
#define APP_UART_BAUD_MAX 5000000
#define APP_UART_SETTINGS_TEXT_SIZE 20

typedef struct {
    uint32_t baud;      /* APP_UART_BAUD_MIN..APP_UART_BAUD_MAX */
    uint8_t data_bits;  /* 7 or 8 */
    char parity;        /* 'N', 'E' or 'O' */
    uint8_t stop_bits;  /* 1 or 2 */
} app_uart_settings_t;

#define APP_UART_SETTINGS_DEFAULT ((app_uart_settings_t){115200, 8, 'N', 1})

bool app_uart_settings_valid(const app_uart_settings_t *settings);
/* Writes the short form, such as "115200 8N1". settings must be valid. */
void app_uart_settings_format(const app_uart_settings_t *settings,
                              char out[APP_UART_SETTINGS_TEXT_SIZE]);

#ifdef __cplusplus
}
#endif
