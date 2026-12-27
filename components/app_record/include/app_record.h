// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_RECORD_MAX_PAYLOAD 1024 /* Bytes per entry. */

typedef enum { APP_RECORD_SRC_SYSTEM = 0, APP_RECORD_SRC_UART = 1 } app_record_source_t;
typedef enum { APP_RECORD_KIND_IN = 0, APP_RECORD_KIND_EVENT = 1 } app_record_kind_t; /* event payload: UTF-8 text */

/* Stage-2 tool sources extend app_record_source_t. Their chunk payload layouts are in
 * app_record_tools.h; SYSTEM and UART keep the plain byte payloads of stage 1. */
#define APP_RECORD_SRC_I2C 2
#define APP_RECORD_SRC_SPI 3
#define APP_RECORD_SRC_ADC 4
#define APP_RECORD_SRC_PWM 5

#define APP_RECORD_FLAG_GAP     (1u << 0) /* data before this entry was dropped */
#define APP_RECORD_FLAG_CLEARED (1u << 1) /* record was cleared since the cursor */

typedef struct {
    uint8_t *buffer; size_t capacity;           /* borrowed; must outlive the record */
    void (*lock)(void *); void (*unlock)(void *); void *lock_ctx; /* Both or neither. */
} app_record_config_t;

typedef struct {
    int64_t time_us;    /* As passed to append, microseconds. */
    uint64_t next;      /* Cursor for the following read. */
    uint16_t len;       /* 1..APP_RECORD_MAX_PAYLOAD bytes. */
    uint8_t source, kind, flags;
} app_record_entry_t;

typedef struct {
    uint64_t head, tail;    /* Cursors: the end and the oldest entry; equal when empty. */
    uint64_t dropped_bytes; /* Payload bytes. */
    size_t capacity;        /* As created; head - tail stays within it. */
} app_record_stats_t;

typedef struct app_record *app_record_handle_t;

/* Ownership, threading and cursor rules are in the component README. */
esp_err_t app_record_create(const app_record_config_t *config, app_record_handle_t *out);
esp_err_t app_record_append(app_record_handle_t record, uint8_t source, uint8_t kind,
                            int64_t time_us, const void *data, size_t len);
/* cursor 0 means oldest available; ESP_ERR_NOT_FOUND when caught up. */
esp_err_t app_record_read(app_record_handle_t record, uint64_t cursor, app_record_entry_t *out,
                          uint8_t *buf, size_t cap);
esp_err_t app_record_clear(app_record_handle_t record);
app_record_stats_t app_record_stats(app_record_handle_t record);
void app_record_destroy(app_record_handle_t *record);

#ifdef __cplusplus
}
#endif
