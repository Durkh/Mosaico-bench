// SPDX-License-Identifier: Apache-2.0
/* The screen's ports run on its UI loop, so nothing here may wait for long. */
#include "panel_ports.h"

#include <stdlib.h>

#include "app_net.h"
#include "app_uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "qrcodegen.h"

#define APPLY_STACK_SIZE  4096 /* Settings are saved to NVS on this stack. */
#define APPLY_PRIORITY    4
#define QR_MAX_VERSION    10 /* 57 x 57 modules, the most the panel accepts. */
#define QR_BUFFER_SIZE    qrcodegen_BUFFER_LEN_FOR_VERSION(QR_MAX_VERSION)

static const char *TAG = "panel_ports";

typedef struct {
    app_auth_handle_t auth;
    QueueHandle_t settings;         /* One slot; a newer request replaces a waiting one. */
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
    out->rx_bytes = stats.rx_bytes;
    out->overruns = stats.overruns;
    out->pin = app_auth_pin(ports->auth);
}

static esp_err_t send(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    return app_uart_send(data, len); /* Waits 20 ms at most. */
}

static void apply_task(void *arg)
{
    const QueueHandle_t requests = arg;
    while (true) {
        app_uart_settings_t settings;
        if (xQueueReceive(requests, &settings, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        /* The screen shows the settings in force, so a failure is seen as no change. */
        const esp_err_t err = app_uart_apply(&settings);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "serial settings not changed: %s", esp_err_to_name(err));
        }
    }
}

/* app_uart_apply() can wait 3 s for a break and for queued data, so another task calls it. */
static esp_err_t apply(void *ctx, const app_uart_settings_t *settings)
{
    const panel_ports_t *ports = ctx;
    (void)xQueueOverwrite(ports->settings, settings); /* Always succeeds. */
    return ESP_OK;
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

esp_err_t panel_ports_create(app_record_handle_t record, app_auth_handle_t auth,
                             app_panel_ports_t *out)
{
    panel_ports_t *ports = calloc(1, sizeof(*ports));
    if (!ports) {
        return ESP_ERR_NO_MEM;
    }
    ports->auth = auth;
    ports->settings = xQueueCreate(1, sizeof(app_uart_settings_t));
    if (!ports->settings) {
        goto free_ports;
    }
    if (xTaskCreate(apply_task, "panel_apply", APPLY_STACK_SIZE, ports->settings, APPLY_PRIORITY,
                    NULL) != pdPASS) {
        goto delete_queue;
    }
    *out = (app_panel_ports_t) {
        .ctx = ports,
        .record = record,
        .status = status,
        .send = send,
        .apply = apply,
        .retry_wifi = retry_wifi,
        .use_own_network = use_own_network,
        .qr = encode_qr,
    };
    return ESP_OK;

delete_queue:
    vQueueDelete(ports->settings);
free_ports:
    free(ports);
    return ESP_ERR_NO_MEM;
}
