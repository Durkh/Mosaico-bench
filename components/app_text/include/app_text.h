// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct app_text *app_text_handle_t;

/* Ownership, threading and how bytes are interpreted are in the component README. */
esp_err_t app_text_create(uint16_t cols, uint16_t rows, app_text_handle_t *out);
void app_text_feed(app_text_handle_t text_view, const uint8_t *data, size_t len);
void app_text_notice(app_text_handle_t text_view, const char *text); /* own row, shown as "-- text --" */
/* 0 = top; NUL-terminated ASCII; "" if unused. Valid until the next call that changes the view. */
const char *app_text_row(app_text_handle_t text_view, uint16_t row);
/* Where the next character goes, 0,0 = top left; col equals cols while a full row waits to wrap. */
void app_text_cursor(app_text_handle_t text_view, uint16_t *row, uint16_t *col);
void app_text_clear(app_text_handle_t text_view);
void app_text_destroy(app_text_handle_t *text_view);

#ifdef __cplusplus
}
#endif
