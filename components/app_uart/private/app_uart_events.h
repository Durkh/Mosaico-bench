// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define APP_UART_ERROR_REPORT_US 1000000 /* At most one report in this time. */
/* Largest chunk the driver can hold back when its receive ring has no room. */
#define APP_UART_RX_STASH_MAX 128

/* Zero-initialize before first use. Single-task use. */
typedef struct {
    int64_t last_us;    /* Time of the last report. */
    uint32_t pending;   /* Errors since then, not yet reported. */
    bool reported;
} app_uart_error_gate_t;

/* Records one error. Returns true when a report is due; *count is then the number
 * of errors since the previous report, including this one. */
bool app_uart_error_gate(app_uart_error_gate_t *gate, int64_t now_us, uint32_t *count);
/* Call periodically. Returns true, with *count, when errors are still unreported
 * and the time since the last report has passed, so a burst that stops is not lost. */
bool app_uart_error_gate_flush(app_uart_error_gate_t *gate, int64_t now_us, uint32_t *count);

/* Whether reports may have been dropped, given the events still waiting just
 * after one was received from a queue of the given length. */
bool app_uart_queue_overflowed(uint32_t waiting, uint32_t length);

typedef enum {
    APP_UART_LOSS_NO_EVENT,         /* Nothing was taken from the event queue. */
    APP_UART_LOSS_OTHER_EVENT,
    APP_UART_LOSS_OVERRUN_EVENT,    /* FIFO overflow or receive ring full. */
} app_uart_loss_event_t;

/* Zero-initialize before first use. Single-task use. */
typedef struct {
    uint32_t covered;   /* Queued events that belong to an overrun already counted. */
} app_uart_loss_t;

/* Decides whether to count an overrun: once per wake-up of the receiver, and with
 * APP_UART_LOSS_NO_EVENT before each further chunk it reads. The event queue drops
 * reports when full, so a ring with no room for another chunk counts by itself.
 * buffered is the ring's fill, event what was just received and queued the events
 * still waiting, read after buffered. */
bool app_uart_loss_check(app_uart_loss_t *loss, size_t buffered, size_t capacity,
                         app_uart_loss_event_t event, uint32_t queued);
