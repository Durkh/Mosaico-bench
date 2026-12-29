// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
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
struct app_web_viewer; /* One stream task per connected viewer; opaque outside app_web. */
typedef struct app_web_viewer app_web_viewer_t;

typedef struct {
    const char *name; /* Wire name: "i2c", "spi", "adc" or "pwm". */
    esp_err_t (*start)(void *ctx);
    esp_err_t (*stop)(void *ctx);
    /* The viewer parameter is the requesting viewer, the same one pump runs for;
     * tools that do not stream per viewer ignore it. */
    esp_err_t (*op)(const char *cmd, const char *args, void *ctx, char *data, size_t cap,
                    app_web_viewer_t *viewer);
    /* Optional. Runs on the viewer's task every stream cycle, after that
     * viewer's tool command and before its record entries, and streams the
     * tool's own data out with app_web_viewer_push_capture() and
     * app_web_viewer_event(). It must not block and sends nothing when it
     * has nothing to send; the viewer polls it about every 10 ms. */
    esp_err_t (*pump)(app_web_viewer_t *viewer, void *ctx);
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

/* Queues one capture chunk — u8 type=3, u16le seq, then the payload unchanged —
 * on a viewer's stream; the viewer task frames and sends it. Call only from
 * the tool's pump hook. False when the batch is full or the viewer is closing:
 * keep the chunk and retry on the next cycle. */
bool app_web_viewer_push_capture(app_web_viewer_t *viewer, uint16_t seq,
                                 const void *payload, size_t len);

/* Queues a tool event — {"t":"tool_event","tool":..,"text":..} — on a
 * viewer's stream; same rules as app_web_viewer_push_capture(). text must not
 * need escaping. */
bool app_web_viewer_event(app_web_viewer_t *viewer, const char *tool, const char *text);

#ifdef __cplusplus
}
#endif
