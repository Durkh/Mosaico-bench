// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define APP_UART_ERROR_REPORT_US 1000000 /* At most one report in this time. */

/* Zero-initialize before first use. Single-task use. */
typedef struct {
    int64_t last_us;    /* Time of the last report. */
    uint32_t pending;   /* Errors since then, not yet reported. */
    bool reported;
} app_uart_error_gate_t;

/* Records one error. Returns true when a report is due; *count is then the number
 * of errors since the previous report, including this one. */
bool app_uart_error_gate(app_uart_error_gate_t *gate, int64_t now_us, uint32_t *count);
