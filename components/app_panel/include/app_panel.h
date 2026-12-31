// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_adc.h"
#include "app_i2c.h"
#include "app_net.h"
#include "app_panel_chrome.h"
#include "app_pins.h"
#include "app_record.h"
#include "app_signal.h"
#include "app_spi.h"
#include "app_uart_settings.h"
#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Scene indices of the multi-scene bundle. The tool scenes append in Tasks
 * 7-10 in this order: uart, i2c, spi, adc, pwm, system; the system scene
 * stays last. The bundle is authored as ui/uart.json + ui/i2c.json +
 * ui/spi.json + ui/adc.json + ui/pwm.json + ui/system.json in that
 * positional order. */
typedef enum {
    APP_PANEL_SCENE_UART = 0,
    APP_PANEL_SCENE_I2C = 1,
    APP_PANEL_SCENE_SPI = 2,
    APP_PANEL_SCENE_ADC = 3,
    APP_PANEL_SCENE_PWM = 4,
    APP_PANEL_SCENE_SYSTEM = 5,
    APP_PANEL_SCENE_COUNT = 6,
} app_panel_scene_t;

typedef struct {
    app_net_info_t net;
    app_uart_settings_t uart;   /* The settings in force, not the last ones requested. */
    app_i2c_state_t i2c;        /* The I2C tool's state; the owner copies app_i2c_snapshot(). */
    app_spi_state_t spi;        /* The SPI tool's state; the owner copies app_spi_snapshot(). */
    app_adc_state_t adc;        /* The ADC tool's state; the owner copies app_adc_snapshot(). */
    app_signal_state_t sig;     /* The signal tool's state; the owner copies app_signal_snapshot(). */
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
    /* The I2C tool scene. All run on the UI loop and must return promptly: the
     * owner queues slow work or bounds the driver wait. The scan results and the
     * transfer outcome arrive through status() and the return code. A read fills
     * request->out with the bytes and request->out_len with how many. */
    esp_err_t (*i2c_start)(void *ctx);
    esp_err_t (*i2c_stop)(void *ctx);
    esp_err_t (*i2c_scan_request)(void *ctx); /* Queues the scan; returns at once. */
    esp_err_t (*i2c_set_rate)(void *ctx, uint32_t hz);
    esp_err_t (*i2c_transfer)(void *ctx, app_i2c_transfer_t *request);
    /* The SPI flash tool scene. The service is synchronous, so these run on the
     * UI loop, except the chip erase: a chip erase can take minutes, so the
     * owner queues it on its own task, this returns at once, and the scene
     * follows the snapshot's erasing and erase_result for the outcome. A sector
     * erases in milliseconds and runs inline; the scene confirms it before it
     * starts. A read fills out with the bytes and *len with how many. */
    esp_err_t (*spi_start)(void *ctx);
    esp_err_t (*spi_stop)(void *ctx);
    esp_err_t (*spi_jedec)(void *ctx, uint8_t id[3]);
    esp_err_t (*spi_set_clock)(void *ctx, uint32_t hz);
    esp_err_t (*spi_read)(void *ctx, uint32_t addr, uint8_t *out, size_t cap, size_t *len);
    esp_err_t (*spi_program)(void *ctx, uint32_t addr, const uint8_t *data, size_t len);
    esp_err_t (*spi_erase_sector)(void *ctx, uint32_t addr);
    esp_err_t (*spi_erase_chip)(void *ctx, bool confirmed);
    /* The ADC voltmeter scene. start takes the {46,47}(+{48,53} when free)
     * grant and brings the SAR up; against a running SPI it succeeds degraded
     * (the optional pins are simply not granted), never a confirm-refuse.
     * capture_arm reserves the PSRAM window and waits for the trigger
     * (ESP_ERR_NO_MEM when it cannot); capture_stop asks for an early finish.
     * The readings and the capture state arrive through status(). */
    esp_err_t (*adc_start)(void *ctx);
    esp_err_t (*adc_stop)(void *ctx);
    esp_err_t (*adc_set_rate)(void *ctx, uint32_t hz);
    esp_err_t (*adc_set_averaging)(void *ctx, uint8_t n);
    esp_err_t (*adc_set_channel_enabled)(void *ctx, uint8_t ch, bool on);
    esp_err_t (*adc_set_hold)(void *ctx, uint8_t ch, bool on);
    esp_err_t (*adc_capture_arm)(void *ctx); /* Reserves the window; returns at once. */
    esp_err_t (*adc_capture_stop)(void *ctx);
    /* The signal tool scene (PWM / frequency counter / RMT pattern). start takes
     * the {38} grant and brings up the selected mode's output; switching the mode
     * stops the previous mode's output first. The scene cannot edit patterns (the
     * web editor does), so there is no pattern port. The state arrives through
     * status(). */
    esp_err_t (*signal_start)(void *ctx);
    esp_err_t (*signal_stop)(void *ctx);
    esp_err_t (*signal_set_mode)(void *ctx, app_sig_mode_t mode);
    esp_err_t (*signal_pwm_set)(void *ctx, uint32_t freq_hz, uint32_t duty_millipct);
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
