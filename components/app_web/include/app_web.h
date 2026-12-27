// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>

#include "app_auth.h"
#include "app_record.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One tool of the protocol v2 tool channels, registered at start through the
 * config; there is no runtime registration. The wire name must be one of
 * "i2c", "spi", "adc" or "pwm". start and stop may be NULL only when the
 * table is empty; op may be NULL when the tool has no extra commands.
 *
 * All handlers run on the requesting viewer's task, never on the httpd task,
 * so they may block. start and stop also arbitrate the pins themselves
 * through app_pins; op sees the pins the tool already holds. op writes the
 * JSON "data" value of the tool result into data (at most cap bytes,
 * NUL-terminated) or writes nothing for null; ESP_ERR_NOT_FOUND maps to the
 * "bad_request" error code. */
typedef struct {
    const char *name; /* Wire name: "i2c", "spi", "adc" or "pwm". */
    esp_err_t (*start)(void *ctx);
    esp_err_t (*stop)(void *ctx);
    esp_err_t (*op)(const char *cmd, const char *args, void *ctx, char *data, size_t cap);
    void *ctx;
} app_web_tool_t;

typedef struct {
    app_record_handle_t record; /* Borrowed; created with lock callbacks. */
    app_auth_handle_t auth;     /* Borrowed; created with lock callbacks. */
    const app_web_tool_t *tools; /* Borrowed; NULL or ntools 0: no tool channels. */
    size_t ntools;               /* Entries in tools. */
} app_web_config_t;

/* One web server per device, on port 80. The HTTP and WebSocket contract,
 * lifetime and threading are in the component README. */
esp_err_t app_web_start(const app_web_config_t *config);

/* Wake every viewer so that the next status shows a pin change at once.
 * Call from the app_pins changed callback. Viewers also compare snapshots
 * within about 10 ms, so this only makes the broadcast immediate. */
void app_web_pins_changed(void);

#ifdef __cplusplus
}
#endif
