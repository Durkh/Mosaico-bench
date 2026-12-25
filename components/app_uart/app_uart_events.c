// SPDX-License-Identifier: Apache-2.0
#include "app_uart_events.h"

bool app_uart_error_gate(app_uart_error_gate_t *gate, int64_t now_us, uint32_t *count)
{
    gate->pending++;
    if (gate->reported && now_us - gate->last_us < APP_UART_ERROR_REPORT_US) {
        return false;
    }
    *count = gate->pending;
    gate->pending = 0;
    gate->last_us = now_us;
    gate->reported = true;
    return true;
}
