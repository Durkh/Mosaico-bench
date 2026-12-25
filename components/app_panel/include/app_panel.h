// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "app_net.h"
#include "app_record.h"
#include "app_uart_settings.h"
#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    app_net_info_t net;
    app_uart_settings_t uart;   /* The settings in force, not the last ones requested. */
    uint64_t rx_bytes;
    uint32_t overruns;          /* Times data was lost; the hardware does not count bytes. */
    const char *pin;            /* Borrowed until the next status call. */
} app_panel_status_t;

/* The ports run on the UI loop, where any wait freezes the screen and touch.
 * They must return promptly: hand slow work, such as applying settings, to
 * another task. The outcome is then read back through status(). */
typedef struct {
    void *ctx;
    app_record_handle_t record;
    void (*status)(void *ctx, app_panel_status_t *out); /* out is zeroed */
    esp_err_t (*send)(void *ctx, const uint8_t *data, size_t len);
    esp_err_t (*apply)(void *ctx, const app_uart_settings_t *settings);
    void (*retry_wifi)(void *ctx);
    void (*use_own_network)(void *ctx);
    /* Writes size * size modules, row by row, one byte each, nonzero = black. */
    esp_err_t (*qr)(void *ctx, const char *text, uint8_t *modules, size_t cap, int *size);
} app_panel_ports_t;

typedef struct app_panel *app_panel_handle_t;

/* Ownership, lifecycle, threading and errors are in the component README. */
esp_gsp_err_t app_panel_create(esp_gsp_handle_t ui, const app_panel_ports_t *ports,
                               app_panel_handle_t *out);
esp_gsp_err_t app_panel_destroy(app_panel_handle_t *panel);

#ifdef __cplusplus
}
#endif
