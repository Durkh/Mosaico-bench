// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "app_record.h"
#include "app_uart_settings.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_UART_MAX_SEND 512 /* Bytes per app_uart_send(). */

typedef struct {
    uint64_t rx_bytes, tx_bytes;    /* Appended to the record; accepted for sending. */
    uint32_t overruns, line_errors; /* Occurrences, not bytes. */
} app_uart_stats_t;

/* One UART per device. Threading, timeouts and errors are in the component README. */
esp_err_t app_uart_start(app_record_handle_t record); /* loads saved settings, else default */
/* All or nothing; ESP_ERR_TIMEOUT means busy or buffer full, so retry. */
esp_err_t app_uart_send(const uint8_t *data, size_t len);
esp_err_t app_uart_send_break(void); /* 250 ms */
/* ESP_ERR_INVALID_ARG leaves the settings unchanged. */
esp_err_t app_uart_apply(const app_uart_settings_t *settings);
app_uart_settings_t app_uart_get_settings(void);
app_uart_stats_t app_uart_get_stats(void);

#ifdef __cplusplus
}
#endif
