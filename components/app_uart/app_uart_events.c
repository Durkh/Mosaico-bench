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

bool app_uart_loss_check(app_uart_loss_t *loss, size_t buffered, size_t capacity,
                         app_uart_loss_event_t event, uint32_t queued)
{
    bool covered = false;
    if (event != APP_UART_LOSS_NO_EVENT && loss->covered) {
        loss->covered--;
        covered = true;
    }
    if (buffered + APP_UART_RX_STASH_MAX >= capacity) {
        /* Each drain empties the ring it found, so finding it full again is new. */
        loss->covered = queued;
        return true;
    }
    return event == APP_UART_LOSS_OVERRUN_EVENT && !covered;
}
