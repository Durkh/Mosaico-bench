// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { APP_PIN_TOOL_UART = 0, APP_PIN_TOOL_I2C, APP_PIN_TOOL_SPI,
               APP_PIN_TOOL_ADC, APP_PIN_TOOL_PWM, APP_PIN_TOOL_COUNT
             } app_pin_tool_t;

typedef struct {                       /* one tool's current grant */
    app_pin_tool_t tool;
    bool running;
    bool degraded;                     /* optional pins not held (ADC without 48/53) */
    uint8_t pins[6]; uint8_t npins;    /* granted GPIOs, ascending */
} app_pins_grant_t;

typedef struct {                       /* one running tool blocking a start */
    app_pin_tool_t tool;
    uint8_t pins[4]; uint8_t npins;    /* pins to be taken from it */
} app_pins_conflict_t;

typedef enum { APP_PINS_START_OK, APP_PINS_START_NEED_CONFIRM, APP_PINS_START_REFUSED } app_pins_start_t;

/* Rules, the pin map and the changed-firing model are in the component README. */

/* Installs the changed callback only; the state is valid from static
 * initialization (UART runs on {10,11}, all other tools idle) and is never
 * reset here. `changed` may be NULL. */
esp_err_t app_pins_create(void (*changed)(void *), void *ctx);
/* Fills up to cap conflict entries and writes their count to *nconflicts
 * (0 when there are none). An invalid tool is REFUSED. */
app_pins_start_t app_pins_start(app_pin_tool_t tool, app_pins_conflict_t *conflicts, size_t cap, size_t *nconflicts);
/* Executes the pending start; ESP_ERR_INVALID_STATE if none. */
esp_err_t app_pins_confirm(app_pin_tool_t tool);
/* Refuses the pending start; changes nothing. ESP_ERR_INVALID_STATE if none. */
esp_err_t app_pins_cancel(app_pin_tool_t tool);
/* ESP_ERR_INVALID_STATE if not running; UART refuses (it always runs). */
esp_err_t app_pins_stop(app_pin_tool_t tool);
/* Fills up to cap grants in tool-enum order; returns the number written. */
size_t app_pins_snapshot(app_pins_grant_t *out, size_t cap);
bool app_pins_is_running(app_pin_tool_t tool);
const char *app_pins_tool_name(app_pin_tool_t tool); /* "uart","i2c","spi","adc","pwm" */

#ifdef __cplusplus
}
#endif
