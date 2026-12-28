// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "app_net.h"
#include "app_panel_chrome.h"
#include "app_pins.h"
#include "app_record.h"
#include "app_uart_settings.h"
#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Scene indices of the multi-scene bundle. The tool scenes append in Tasks
 * 7-10 in this order: uart, i2c, spi, adc, pwm, system; the system scene
 * stays last. The bundle is authored as ui/uart.json + ui/system.json in
 * that positional order. */
typedef enum {
    APP_PANEL_SCENE_UART = 0,
    APP_PANEL_SCENE_SYSTEM = 1,
    APP_PANEL_SCENE_COUNT = 2,
} app_panel_scene_t;

typedef struct {
    app_net_info_t net;
    app_uart_settings_t uart;   /* The settings in force, not the last ones requested. */
    uint64_t rx_bytes;
    uint32_t overruns;          /* Times data was lost; the hardware does not count bytes. */
    const char *pin;            /* Borrowed until the next status call. */
    app_pins_grant_t tools[APP_PIN_TOOL_COUNT]; /* From the arbiter snapshot. */
    size_t ntools;              /* Entries filled in tools; the owner copies app_pins_snapshot(). */
    int scene;                  /* Current scene index; the panel fills it, the owner keeps it. */
} app_panel_status_t;

/* The ports run on the UI loop, where any wait freezes the screen and touch.
 * They must return promptly: hand slow work, such as applying settings or
 * sending a 250 ms break, to another task. The outcome is read back through
 * status(). */
typedef struct {
    void *ctx;
    app_record_handle_t record;
    void (*status)(void *ctx, app_panel_status_t *out); /* out is zeroed */
    esp_err_t (*send)(void *ctx, const uint8_t *data, size_t len);
    esp_err_t (*apply)(void *ctx, const app_uart_settings_t *settings);
    esp_err_t (*send_break)(void *ctx); /* Queues the 250 ms break; must return promptly. */
    void (*retry_wifi)(void *ctx);
    void (*use_own_network)(void *ctx);
    /* Writes size * size modules, row by row, one byte each, nonzero = black. */
    esp_err_t (*qr)(void *ctx, const char *text, uint8_t *modules, size_t cap, int *size);
    /* Switches scenes, swipe or programmatic; the owner picks the transition. */
    esp_err_t (*scene_goto)(void *ctx, int scene);
    /* The panel reports every committed scene change here, swipe included. */
    void (*scene_changed)(void *ctx, int scene);
    /* Stops a running tool from the system scene; ESP_ERR_INVALID_STATE when
     * the tool is not running, and UART always refuses. */
    esp_err_t (*stop_tool)(void *ctx, int tool);
} app_panel_ports_t;

typedef struct app_panel *app_panel_handle_t;

/* Ownership, lifecycle, threading and errors are in the component README. */
esp_gsp_err_t app_panel_create(esp_gsp_handle_t ui, const app_panel_ports_t *ports,
                               app_panel_handle_t *out);
esp_gsp_err_t app_panel_destroy(app_panel_handle_t *panel);

/* Hands a button event to the UI loop, which applies it on its next tick. Callable
 * from any task and prompt, so an iot_button callback can use it directly; only
 * APP_CHROME_TOGGLE and APP_CHROME_UART_HOME are actionable. Returns
 * ESP_GSP_ERR_INVALID_ARG for a NULL panel or an event with no action, and
 * ESP_GSP_ERR_INVALID_STATE when the queue is full (the event is dropped). */
esp_gsp_err_t app_panel_post_button(app_panel_handle_t panel, app_chrome_event_t event);

#ifdef __cplusplus
}
#endif
