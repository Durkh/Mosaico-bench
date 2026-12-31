// SPDX-License-Identifier: Apache-2.0
/* The screen's ports run on its UI loop, so nothing here may wait for long. */
#include "panel_ports.h"

#include <stdatomic.h>
#include <stdlib.h>

#include "app_adc.h"
#include "app_i2c.h"
#include "app_net.h"
#include "app_pins.h"
#include "app_signal.h"
#include "app_spi.h"
#include "app_uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "qrcodegen.h"

#define APPLY_STACK_SIZE  4096 /* Settings are saved to NVS on this stack. */
#define APPLY_PRIORITY    4
#define ERASE_STACK_SIZE  4096 /* Matches the apply task; the erase path itself moves only small frames. */
#define ERASE_PRIORITY    4
#define QR_MAX_VERSION    10 /* 57 x 57 modules, the most the panel accepts. */
#define QR_BUFFER_SIZE    qrcodegen_BUFFER_LEN_FOR_VERSION(QR_MAX_VERSION)

/* The panel scene has no trigger configuration (the web tool carries it), so its
 * capture arms with a fixed default: plane 0 -- GPIO46, always active while the
 * voltmeter runs -- rising at mid-scale of the 12-bit raw range, a short
 * pre-window and a longer post-window. */
#define ADC_DEFAULT_TRIGGER_LEVEL 2048u
#define ADC_DEFAULT_TRIGGER_PRE   512u
#define ADC_DEFAULT_TRIGGER_POST  4096u

static const char *TAG = "panel_ports";

/* One queue slot serves both slow serial operations: a newer request replaces
 * a waiting one, as the single-slot design has always done. */
typedef struct {
    bool do_break;                  /* false: apply settings; true: send a break. */
    app_uart_settings_t settings;   /* Valid when !do_break. */
} control_request_t;

typedef struct {
    esp_gsp_handle_t ui;
    app_auth_handle_t auth;
    QueueHandle_t control;          /* One slot; a newer request replaces a waiting one. */
    QueueHandle_t erase;            /* One slot for the chip erase, kept apart from control so a UART change cannot replace it. */
    atomic_bool erase_busy;         /* A chip erase is queued or running; the status shows it busy from the tap. */
    uint8_t qr[QR_BUFFER_SIZE];     /* UI loop only, as is the next; cleared after use. */
    uint8_t qr_work[QR_BUFFER_SIZE];
} panel_ports_t;

static void status(void *ctx, app_panel_status_t *out)
{
    const panel_ports_t *ports = ctx;
    const app_uart_stats_t stats = app_uart_get_stats();
    /* Straight into the panel's snapshot, which it clears: no copy of the password here. */
    app_net_get_info(&out->net);
    out->uart = app_uart_get_settings();
    app_i2c_snapshot(&out->i2c);
    app_spi_snapshot(&out->spi);
    /* The queued erase shows busy from the tap, before the erase task reaches
     * the driver; the driver's own flag takes over while the erase runs. */
    if (atomic_load(&ports->erase_busy)) {
        out->spi.erasing = true;
    }
    app_adc_snapshot(&out->adc);
    app_signal_snapshot(&out->sig);
    out->rx_bytes = stats.rx_bytes;
    out->overruns = stats.overruns;
    out->pin = app_auth_pin(ports->auth);
    out->ntools = app_pins_snapshot(out->tools, APP_PIN_TOOL_COUNT);
}

static esp_err_t send(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    return app_uart_send(data, len); /* Waits 20 ms at most. */
}

static void control_task(void *arg)
{
    const QueueHandle_t requests = arg;
    while (true) {
        control_request_t request;
        if (xQueueReceive(requests, &request, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        /* The screen shows the state in force, so a failure is seen as no change. */
        const esp_err_t err = request.do_break ? app_uart_send_break()
                              : app_uart_apply(&request.settings);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "serial %s not completed: %s",
                     request.do_break ? "break" : "settings", esp_err_to_name(err));
        }
    }
}

/* The chip erase runs here, not on the UI loop: it can hold the bus for
 * minutes. erase_busy rides the status from the tap until the driver finishes,
 * so the panel's "Erasing..." resolves on a status tick, never early. */
static void erase_task(void *arg)
{
    panel_ports_t *ports = arg;
    while (true) {
        uint8_t confirmed;
        if (xQueueReceive(ports->erase, &confirmed, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        const esp_err_t err = app_spi_erase_chip(confirmed != 0);
        atomic_store(&ports->erase_busy, false);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "chip erase not completed: %s", esp_err_to_name(err));
        }
    }
}

/* app_uart_apply() can wait 3 s for a break and for queued data, and
 * app_uart_send_break() up to 1 s plus the 250 ms break, so another task calls
 * them; the ports return promptly. */
static esp_err_t apply(void *ctx, const app_uart_settings_t *settings)
{
    const panel_ports_t *ports = ctx;
    const control_request_t request = { .do_break = false, .settings = *settings };
    (void)xQueueOverwrite(ports->control, &request); /* Always succeeds. */
    return ESP_OK;
}

static esp_err_t send_break(void *ctx)
{
    const panel_ports_t *ports = ctx;
    const control_request_t request = { .do_break = true };
    (void)xQueueOverwrite(ports->control, &request); /* Always succeeds. */
    return ESP_OK;
}

static esp_err_t scene_goto(void *ctx, int scene)
{
    const panel_ports_t *ports = ctx;
    if (scene < 0 || scene >= APP_PANEL_SCENE_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    /* The owner picks the transition; the bundle swipes horizontally. */
    return esp_gsp_goto_scene(ports->ui, (uint16_t)scene, ESP_GSP_SLIDE_LEFT) == ESP_GSP_OK
           ? ESP_OK
           : ESP_FAIL;
}

static void scene_changed(void *ctx, int scene)
{
    (void)ctx;
    ESP_LOGI(TAG, "scene %d", scene);
}

static esp_err_t stop_tool(void *ctx, int tool)
{
    (void)ctx;
    if (tool < 0 || tool >= APP_PIN_TOOL_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    if (tool == APP_PIN_TOOL_I2C) {
        /* The driver owns the bus and its pin grant together: stopping the bus
         * releases the grant it took at start. Stopping the grant alone would
         * leave the bus up. */
        return app_i2c_stop();
    }
    if (tool == APP_PIN_TOOL_SPI) {
        /* The same ownership as I2C: the SPI service holds the bus and its pin
         * grant together, so stopping it releases the grant it took at start. */
        return app_spi_stop();
    }
    if (tool == APP_PIN_TOOL_ADC) {
        /* The same ownership again: the voltmeter holds its pin grant with its
         * driver, so stopping it releases both. */
        return app_adc_stop();
    }
    if (tool == APP_PIN_TOOL_PWM) {
        /* And again: the signal tool holds the GPIO38 grant with its output and
         * counter, so stopping it releases both. */
        return app_signal_stop();
    }
    return app_pins_stop((app_pin_tool_t)tool);
}

/* The I2C driver takes no context; the panel's ports carry one. */
static esp_err_t i2c_start(void *ctx)
{
    (void)ctx;
    return app_i2c_start();
}

static esp_err_t i2c_stop(void *ctx)
{
    (void)ctx;
    return app_i2c_stop();
}

static esp_err_t i2c_scan_request(void *ctx)
{
    (void)ctx;
    return app_i2c_scan_request();
}

static esp_err_t i2c_set_rate(void *ctx, uint32_t hz)
{
    (void)ctx;
    return app_i2c_set_rate(hz);
}

static esp_err_t i2c_transfer(void *ctx, app_i2c_transfer_t *request)
{
    (void)ctx;
    const esp_err_t err = app_i2c_transfer(request);
    /* The driver reads exactly len bytes or fails; it does not report the count
     * through the request, so the port does, as the panel's contract asks. */
    if (err == ESP_OK && request->out != NULL) {
        request->out_len = request->len;
    }
    return err;
}

/* The SPI service runs synchronously on the caller's task and takes no context;
 * the ports only forward — except the chip erase, which erase_task() runs: a
 * chip erase can hold the bus for minutes and the UI loop must not wait for
 * it. The sector erase stays synchronous — milliseconds — and the scene
 * confirms it before it starts. */
static esp_err_t spi_start(void *ctx)
{
    (void)ctx;
    return app_spi_start();
}

static esp_err_t spi_stop(void *ctx)
{
    (void)ctx;
    return app_spi_stop();
}

static esp_err_t spi_jedec(void *ctx, uint8_t id[3])
{
    (void)ctx;
    return app_spi_jedec(id);
}

static esp_err_t spi_set_clock(void *ctx, uint32_t hz)
{
    (void)ctx;
    return app_spi_set_clock(hz);
}

static esp_err_t spi_read(void *ctx, uint32_t addr, uint8_t *out, size_t cap, size_t *len)
{
    (void)ctx;
    /* The service reads exactly cap bytes or fails, so a success fills all of
     * the buffer; the port reports the count the panel's contract asks for. */
    const esp_err_t err = app_spi_read(addr, out, cap);
    if (err == ESP_OK && len != NULL) {
        *len = cap;
    }
    return err;
}

static esp_err_t spi_program(void *ctx, uint32_t addr, const uint8_t *data, size_t len)
{
    (void)ctx;
    return app_spi_program(addr, data, len);
}

static esp_err_t spi_erase_sector(void *ctx, uint32_t addr)
{
    (void)ctx;
    return app_spi_erase_sector(addr);
}

static esp_err_t spi_erase_chip(void *ctx, bool confirmed)
{
    panel_ports_t *ports = ctx;
    const uint8_t request = confirmed ? 1u : 0u;
    /* Busy first, so a status between the queue send and the task's start still
     * shows the erase running; the driver's flag takes over from there. */
    atomic_store(&ports->erase_busy, true);
    (void)xQueueOverwrite(ports->erase, &request); /* Always succeeds; the panel queues one erase at a time. */
    return ESP_OK;
}

/* The ADC driver takes no context; the ports only forward. A start against a
 * running SPI succeeds degraded (the optional pins are simply not granted), and
 * the arm reserves the PSRAM window, so NO_MEM is a normal outcome, not a hang. */
static esp_err_t adc_start(void *ctx)
{
    (void)ctx;
    return app_adc_start();
}

static esp_err_t adc_stop(void *ctx)
{
    (void)ctx;
    return app_adc_stop();
}

static esp_err_t adc_set_rate(void *ctx, uint32_t hz)
{
    (void)ctx;
    return app_adc_set_rate(hz);
}

static esp_err_t adc_set_averaging(void *ctx, uint8_t n)
{
    (void)ctx;
    return app_adc_set_averaging(n);
}

static esp_err_t adc_set_channel_enabled(void *ctx, uint8_t ch, bool on)
{
    (void)ctx;
    return app_adc_set_channel_enabled(ch, on);
}

static esp_err_t adc_set_hold(void *ctx, uint8_t ch, bool on)
{
    (void)ctx;
    return app_adc_set_hold(ch, on);
}

static esp_err_t adc_capture_arm(void *ctx)
{
    (void)ctx;
    const app_adc_trigger_t trigger = {
        .channel = 0,
        .level = ADC_DEFAULT_TRIGGER_LEVEL,
        .edge = 0,
        .pre = ADC_DEFAULT_TRIGGER_PRE,
        .post = ADC_DEFAULT_TRIGGER_POST,
    };
    return app_adc_capture_arm(&trigger);
}

static esp_err_t adc_capture_stop(void *ctx)
{
    (void)ctx;
    return app_adc_capture_stop();
}

/* The signal service runs on the caller's task and takes no context; the ports
 * only forward. The scene cannot edit patterns (the web tool does), so there is
 * no pattern port. */
static esp_err_t signal_start(void *ctx)
{
    (void)ctx;
    return app_signal_start();
}

static esp_err_t signal_stop(void *ctx)
{
    (void)ctx;
    return app_signal_stop();
}

static esp_err_t signal_set_mode(void *ctx, app_sig_mode_t mode)
{
    (void)ctx;
    return app_signal_set_mode(mode);
}

static esp_err_t signal_pwm_set(void *ctx, uint32_t freq_hz, uint32_t duty_millipct)
{
    (void)ctx;
    return app_signal_pwm_set(freq_hz, duty_millipct);
}

static void retry_wifi(void *ctx)
{
    (void)ctx;
    const esp_err_t err = app_net_retry();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi retry not accepted: %s", esp_err_to_name(err));
    }
}

static void use_own_network(void *ctx)
{
    (void)ctx;
    const esp_err_t err = app_net_use_own();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "own network not accepted: %s", esp_err_to_name(err));
    }
}

static esp_err_t copy_modules(const uint8_t *qr, uint8_t *modules, size_t cap, int *size)
{
    const int side = qrcodegen_getSize(qr);
    if ((size_t)side * (size_t)side > cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    for (int y = 0; y < side; y++) {
        for (int x = 0; x < side; x++) {
            *modules++ = qrcodegen_getModule(qr, x, y);
        }
    }
    *size = side;
    return ESP_OK;
}

/* Uses the generator inside espressif/qrcode directly: esp_qrcode_generate() logs the
 * text, here a password or PIN, and frees its buffers without clearing them. */
static esp_err_t encode_qr(void *ctx, const char *text, uint8_t *modules, size_t cap, int *size)
{
    panel_ports_t *ports = ctx;
    esp_err_t err = ESP_ERR_INVALID_SIZE;
    if (qrcodegen_encodeText(text, ports->qr_work, ports->qr, qrcodegen_Ecc_MEDIUM,
                             qrcodegen_VERSION_MIN, QR_MAX_VERSION, qrcodegen_Mask_AUTO, true)) {
        err = copy_modules(ports->qr, modules, cap, size);
    }
    mbedtls_platform_zeroize(ports->qr, sizeof(ports->qr));
    mbedtls_platform_zeroize(ports->qr_work, sizeof(ports->qr_work));
    return err;
}

esp_err_t panel_ports_create(esp_gsp_handle_t ui, app_record_handle_t record,
                             app_auth_handle_t auth, app_panel_ports_t *out)
{
    panel_ports_t *ports = calloc(1, sizeof(*ports));
    if (!ports) {
        return ESP_ERR_NO_MEM;
    }
    ports->ui = ui;
    ports->auth = auth;
    ports->control = xQueueCreate(1, sizeof(control_request_t));
    if (!ports->control) {
        goto free_ports;
    }
    ports->erase = xQueueCreate(1, sizeof(uint8_t));
    if (!ports->erase) {
        goto delete_control;
    }
    TaskHandle_t erase_handle = NULL;
    if (xTaskCreate(erase_task, "panel_erase", ERASE_STACK_SIZE, ports, ERASE_PRIORITY,
                    &erase_handle) != pdPASS) {
        goto delete_erase;
    }
    if (xTaskCreate(control_task, "panel_apply", APPLY_STACK_SIZE, ports->control,
                    APPLY_PRIORITY, NULL) != pdPASS) {
        vTaskDelete(erase_handle);
        goto delete_erase;
    }
    *out = (app_panel_ports_t) {
        .ctx = ports,
        .record = record,
        .status = status,
        .send = send,
        .apply = apply,
        .send_break = send_break,
        .retry_wifi = retry_wifi,
        .use_own_network = use_own_network,
        .qr = encode_qr,
        .scene_goto = scene_goto,
        .scene_changed = scene_changed,
        .stop_tool = stop_tool,
        .i2c_start = i2c_start,
        .i2c_stop = i2c_stop,
        .i2c_scan_request = i2c_scan_request,
        .i2c_set_rate = i2c_set_rate,
        .i2c_transfer = i2c_transfer,
        .spi_start = spi_start,
        .spi_stop = spi_stop,
        .spi_jedec = spi_jedec,
        .spi_set_clock = spi_set_clock,
        .spi_read = spi_read,
        .spi_program = spi_program,
        .spi_erase_sector = spi_erase_sector,
        .spi_erase_chip = spi_erase_chip,
        .adc_start = adc_start,
        .adc_stop = adc_stop,
        .adc_set_rate = adc_set_rate,
        .adc_set_averaging = adc_set_averaging,
        .adc_set_channel_enabled = adc_set_channel_enabled,
        .adc_set_hold = adc_set_hold,
        .adc_capture_arm = adc_capture_arm,
        .adc_capture_stop = adc_capture_stop,
        .signal_start = signal_start,
        .signal_stop = signal_stop,
        .signal_set_mode = signal_set_mode,
        .signal_pwm_set = signal_pwm_set,
    };
    return ESP_OK;

delete_erase:
    vQueueDelete(ports->erase);
delete_control:
    vQueueDelete(ports->control);
free_ports:
    free(ports);
    return ESP_ERR_NO_MEM;
}
