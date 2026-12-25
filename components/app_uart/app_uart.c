// SPDX-License-Identifier: Apache-2.0
#include "app_uart.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_uart_events.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/uart_ll.h" /* Interrupt bits; driver/uart.h does not expose them. */
#include "nvs.h"
#include "soc/soc_caps.h"

#define UART_PORT           UART_NUM_1
#define UART_TX_GPIO        10 /* H1 pin 8 */
#define UART_RX_GPIO        11 /* H1 pin 6 */
#define RX_BUFFER_SIZE      (32 * 1024)
#define TX_BUFFER_SIZE      (4 * 1024)
/* Bytes in the 128-byte hardware FIFO that raise the interrupt. The driver's default of
 * 120 leaves 87 us at 921600 baud until the FIFO overflows, which Wi-Fi on the same core
 * can take. This leaves 0.7 ms, for about twice as many interrupts and events. */
#define RX_FULL_THRESHOLD   64
#define EVENT_QUEUE_LENGTH  128 /* 8 KiB of data at one event per threshold. */
#define RX_TASK_STACK_SIZE  4096
#define RX_TASK_PRIORITY    18
#define RX_IDLE_POLL_MS     100
#define RX_CHUNK_SIZE       APP_RECORD_MAX_PAYLOAD
#define SEND_LOCK_MS        20
#define CONTROL_LOCK_MS     2000 /* Outlasts a break in progress. */
#define TX_DRAIN_MS         1000
#define BREAK_MS            250
#define EVENT_TEXT_SIZE     64
/* uart_write_bytes() blocks or spins unless the whole request fits at once. The
 * pinned driver's TX ring is no-split: a write takes a descriptor item (20 bytes
 * with its header), then data in contiguous items with 8-byte headers. Free space
 * can be in two segments, and wrapping abandons the end of the ring. Requiring
 * twice the length leaves one segment able to hold all of the data whatever the
 * split; the margin covers both copies of the header and alignment (22), the
 * descriptor (20) and the tail it may abandon (19). */
#define TX_FREE_MARGIN      64
_Static_assert(APP_UART_RX_STASH_MAX >= SOC_UART_FIFO_LEN, "held-back chunk bound too small");

#define NVS_NAMESPACE       "bench"
#define NVS_KEY             "uart"

static const char *TAG = "app_uart";

typedef struct {
    app_record_handle_t record;
    QueueHandle_t events;               /* Owned by the UART driver. */
    SemaphoreHandle_t tx_lock;          /* Serializes send, break and apply. */
    size_t tx_empty_free;               /* Free size reported for an empty TX ring. */
    app_uart_error_gate_t line_gate;    /* Receive task only, as are the fields below. */
    app_uart_error_gate_t break_gate;
    app_uart_error_gate_t overload_gate;
    app_uart_loss_t loss;
    uint8_t rx_chunk[RX_CHUNK_SIZE];
} app_uart_t;

/* The single UART service; published once it is fully started, never freed. */
static app_uart_t *s_uart;
/* Guards the two values that other tasks read. */
static portMUX_TYPE s_shared_lock = portMUX_INITIALIZER_UNLOCKED;
static app_uart_settings_t s_settings = APP_UART_SETTINGS_DEFAULT;
static app_uart_stats_t s_stats;

static void publish_settings(const app_uart_settings_t *settings)
{
    portENTER_CRITICAL(&s_shared_lock);
    s_settings = *settings;
    portEXIT_CRITICAL(&s_shared_lock);
}

static void append_event(const app_uart_t *uart, const char *text)
{
    const esp_err_t err = app_record_append(uart->record, APP_RECORD_SRC_SYSTEM,
                                            APP_RECORD_KIND_EVENT, esp_timer_get_time(),
                                            text, strlen(text));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "event not recorded: %s", esp_err_to_name(err));
    }
}

static app_uart_settings_t load_settings(void)
{
    app_uart_settings_t saved = { 0 };
    size_t size = sizeof(saved);
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_OK) {
        err = nvs_get_blob(nvs, NVS_KEY, &saved, &size);
        nvs_close(nvs);
    }
    if (err == ESP_OK && size == sizeof(saved) && app_uart_settings_valid(&saved)) {
        return saved;
    }
    if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "saved settings unusable (%s); using the default", esp_err_to_name(err));
    }
    return APP_UART_SETTINGS_DEFAULT;
}

static esp_err_t save_settings(const app_uart_settings_t *settings)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(nvs, NVS_KEY, settings, sizeof(*settings));
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

static uart_word_length_t word_length(const app_uart_settings_t *settings)
{
    return settings->data_bits == 7 ? UART_DATA_7_BITS : UART_DATA_8_BITS;
}

static uart_parity_t parity_mode(const app_uart_settings_t *settings)
{
    switch (settings->parity) {
    case 'E':
        return UART_PARITY_EVEN;
    case 'O':
        return UART_PARITY_ODD;
    default:
        return UART_PARITY_DISABLE;
    }
}

static uart_stop_bits_t stop_bits(const app_uart_settings_t *settings)
{
    return settings->stop_bits == 2 ? UART_STOP_BITS_2 : UART_STOP_BITS_1;
}

/* Changes a running port. Unlike uart_param_config() this keeps both FIFOs. */
static esp_err_t set_line_format(const app_uart_settings_t *settings)
{
    esp_err_t err = uart_set_baudrate(UART_PORT, settings->baud);
    if (err == ESP_OK) {
        err = uart_set_word_length(UART_PORT, word_length(settings));
    }
    if (err == ESP_OK) {
        err = uart_set_parity(UART_PORT, parity_mode(settings));
    }
    if (err == ESP_OK) {
        err = uart_set_stop_bits(UART_PORT, stop_bits(settings));
    }
    return err;
}

static size_t buffered_length(void)
{
    size_t buffered = 0;
    return uart_get_buffered_data_len(UART_PORT, &buffered) == ESP_OK ? buffered : 0;
}

/* Appends the remaining bytes the driver had buffered. Data arriving meanwhile
 * is left for the next call, so that a busy line cannot starve the event queue.
 * The ring can fill while this runs, so its level is checked before each further
 * chunk; returns the number of such losses, for the caller to report. */
static uint32_t drain_received(app_uart_t *uart, size_t remaining)
{
    uint32_t losses = 0;
    /* Reads at least once: a read also releases data the driver held back while full. */
    while (true) {
        const int len = uart_read_bytes(UART_PORT, uart->rx_chunk, sizeof(uart->rx_chunk), 0);
        if (len <= 0) {
            break;
        }
        const esp_err_t err = app_record_append(uart->record, APP_RECORD_SRC_UART,
                                                APP_RECORD_KIND_IN, esp_timer_get_time(),
                                                uart->rx_chunk, len);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "%d received bytes not recorded: %s", len, esp_err_to_name(err));
            break;
        }
        portENTER_CRITICAL(&s_shared_lock);
        s_stats.rx_bytes += len;
        portEXIT_CRITICAL(&s_shared_lock);
        remaining -= (size_t)len < remaining ? (size_t)len : remaining;
        if (!remaining) {
            break;
        }
        const size_t buffered = buffered_length();
        if (app_uart_loss_check(&uart->loss, buffered, RX_BUFFER_SIZE, APP_UART_LOSS_NO_EVENT,
                                uxQueueMessagesWaiting(uart->events))) {
            /* What the ring holds came before the loss, so append it first. Extend
             * only once, to stay bounded under a sustained overload. */
            if (!losses++) {
                remaining = buffered;
            }
        }
    }
    return losses;
}

static void count_overruns(uint32_t count)
{
    portENTER_CRITICAL(&s_shared_lock);
    s_stats.overruns += count;
    portEXIT_CRITICAL(&s_shared_lock);
}

/* Counts every loss found around one drain, but records them as one entry: several
 * would have the same place in the record and say the same. */
static void report_overruns(const app_uart_t *uart, uint32_t count)
{
    if (count) {
        count_overruns(count);
        append_event(uart, "data lost: receiver overrun");
    }
}

static void append_overload(const app_uart_t *uart)
{
    append_event(uart, "data may be lost: receiver overloaded");
}

/* A full queue drops reports, overflows among them: counted as a possible loss. */
static void report_overload(app_uart_t *uart)
{
    count_overruns(1);
    uint32_t count;
    if (app_uart_error_gate(&uart->overload_gate, esp_timer_get_time(), &count)) {
        append_overload(uart);
    }
}

static void append_line_errors(const app_uart_t *uart, uint32_t count)
{
    char text[EVENT_TEXT_SIZE];
    snprintf(text, sizeof(text), "%" PRIu32 " line errors: check baud rate and wiring", count);
    append_event(uart, text);
}

static void report_line_error(app_uart_t *uart)
{
    portENTER_CRITICAL(&s_shared_lock);
    s_stats.line_errors++;
    portEXIT_CRITICAL(&s_shared_lock);
    uint32_t count;
    if (app_uart_error_gate(&uart->line_gate, esp_timer_get_time(), &count)) {
        append_line_errors(uart, count);
    }
}

static void append_break(const app_uart_t *uart)
{
    append_event(uart, "break received");
}

static void report_break(app_uart_t *uart)
{
    uint32_t count;
    if (app_uart_error_gate(&uart->break_gate, esp_timer_get_time(), &count)) {
        append_break(uart);
    }
}

/* Emits what the gates held back once their time has passed. */
static void flush_reports(app_uart_t *uart)
{
    const int64_t now = esp_timer_get_time();
    uint32_t count;
    if (app_uart_error_gate_flush(&uart->overload_gate, now, &count)) {
        append_overload(uart);
    }
    if (app_uart_error_gate_flush(&uart->line_gate, now, &count)) {
        append_line_errors(uart, count);
    }
    if (app_uart_error_gate_flush(&uart->break_gate, now, &count)) {
        append_break(uart);
    }
}

static app_uart_loss_event_t loss_event(bool received, const uart_event_t *event)
{
    if (!received) {
        return APP_UART_LOSS_NO_EVENT;
    }
    return event->type == UART_FIFO_OVF || event->type == UART_BUFFER_FULL ?
           APP_UART_LOSS_OVERRUN_EVENT : APP_UART_LOSS_OTHER_EVENT;
}

/* Reports what an event says beyond data and overruns. */
static void handle_event(app_uart_t *uart, const uart_event_t *event)
{
    switch (event->type) {
    case UART_PARITY_ERR:
    case UART_FRAME_ERR:
        report_line_error(uart);
        break;
    case UART_BREAK:
        report_break(uart);
        break;
    default:
        break;
    }
}

static void receive_task(void *arg)
{
    app_uart_t *uart = arg;
    while (true) {
        uart_event_t event;
        const bool received = xQueueReceive(uart->events, &event,
                                            pdMS_TO_TICKS(RX_IDLE_POLL_MS)) == pdTRUE;
        /* Checked after receiving, so a queue that filled during the wait counts. */
        const bool overloaded = received &&
                                app_uart_queue_overflowed(uxQueueMessagesWaiting(uart->events),
                                                          EVENT_QUEUE_LENGTH);
        const size_t buffered = buffered_length();
        uint32_t losses = app_uart_loss_check(&uart->loss, buffered, RX_BUFFER_SIZE,
                                              loss_event(received, &event),
                                              uxQueueMessagesWaiting(uart->events));
        /* Data first, so that it precedes the report of a later problem. */
        losses += drain_received(uart, buffered);
        report_overruns(uart, losses);
        if (overloaded) {
            report_overload(uart);
        }
        if (received) {
            handle_event(uart, &event);
        }
        flush_reports(uart);
    }
}

/* Configures an installed driver for its pins and the saved settings. */
static esp_err_t configure_port(const app_uart_settings_t *settings)
{
    const uart_config_t config = {
        .baud_rate = (int)settings->baud,
        .data_bits = word_length(settings),
        .parity = parity_mode(settings),
        .stop_bits = stop_bits(settings),
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_param_config(UART_PORT, &config);
    if (err == ESP_OK) {
        err = uart_set_pin(UART_PORT, UART_TX_GPIO, UART_RX_GPIO, UART_PIN_NO_CHANGE,
                           UART_PIN_NO_CHANGE);
    }
    if (err == ESP_OK) {
        /* An unconnected input must idle high rather than float. */
        err = gpio_set_pull_mode(UART_RX_GPIO, GPIO_PULLUP_ONLY);
    }
    if (err == ESP_OK) {
        /* Not among the driver's defaults; without it a wrong baud rate is silent. */
        err = uart_enable_intr_mask(UART_PORT, UART_INTR_FRAM_ERR);
    }
    if (err == ESP_OK) {
        /* Only uart_driver_install() sets the default, so this lasts. */
        err = uart_set_rx_full_threshold(UART_PORT, RX_FULL_THRESHOLD);
    }
    return err;
}

esp_err_t app_uart_start(app_record_handle_t record)
{
    if (!record) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_uart) {
        return ESP_ERR_INVALID_STATE;
    }
    app_uart_t *uart = calloc(1, sizeof(*uart));
    if (!uart) {
        return ESP_ERR_NO_MEM;
    }
    uart->record = record;
    uart->tx_lock = xSemaphoreCreateMutex();
    if (!uart->tx_lock) {
        free(uart);
        return ESP_ERR_NO_MEM;
    }
    const app_uart_settings_t settings = load_settings();
    esp_err_t err = uart_driver_install(UART_PORT, RX_BUFFER_SIZE, TX_BUFFER_SIZE,
                                        EVENT_QUEUE_LENGTH, &uart->events,
                                        ESP_INTR_FLAG_IRAM); /* CONFIG_UART_ISR_IN_IRAM */
    if (err != ESP_OK) {
        goto delete_lock;
    }
    err = configure_port(&settings);
    if (err != ESP_OK) {
        goto delete_driver;
    }
    /* Nothing has been sent, so this is the value of an empty ring. */
    err = uart_get_tx_buffer_free_size(UART_PORT, &uart->tx_empty_free);
    if (err != ESP_OK) {
        goto delete_driver;
    }
    publish_settings(&settings);
    if (xTaskCreate(receive_task, "app_uart_rx", RX_TASK_STACK_SIZE, uart, RX_TASK_PRIORITY,
                    NULL) != pdPASS) {
        err = ESP_ERR_NO_MEM;
        goto delete_driver;
    }
    s_uart = uart;
    return ESP_OK;

delete_driver:
    uart_driver_delete(UART_PORT);
delete_lock:
    vSemaphoreDelete(uart->tx_lock);
    free(uart);
    publish_settings(&APP_UART_SETTINGS_DEFAULT);
    return err;
}

static bool lock_tx(const app_uart_t *uart, uint32_t timeout_ms)
{
    return xSemaphoreTake(uart->tx_lock, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

/* Queues the whole request or nothing. The caller holds tx_lock. */
static esp_err_t write_if_it_fits(const uint8_t *data, size_t len)
{
    size_t free_size = 0;
    esp_err_t err = uart_get_tx_buffer_free_size(UART_PORT, &free_size);
    if (err != ESP_OK) {
        return err;
    }
    if (free_size < 2 * len + TX_FREE_MARGIN) {
        return ESP_ERR_TIMEOUT;
    }
    if (uart_write_bytes(UART_PORT, data, len) != (int)len) {
        return ESP_FAIL;
    }
    portENTER_CRITICAL(&s_shared_lock);
    s_stats.tx_bytes += len;
    portEXIT_CRITICAL(&s_shared_lock);
    return ESP_OK;
}

esp_err_t app_uart_send(const uint8_t *data, size_t len)
{
    const app_uart_t *uart = s_uart;
    if (!uart) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!data || !len || len > APP_UART_MAX_SEND) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!lock_tx(uart, SEND_LOCK_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    const esp_err_t err = write_if_it_fits(data, len);
    xSemaphoreGive(uart->tx_lock);
    return err;
}

/* Waits until both the TX ring and the transmitter are empty, for TX_DRAIN_MS at most.
 * The caller holds tx_lock. Reception goes on: the receive task takes no lock that is
 * held here. */
static esp_err_t wait_tx_empty(const app_uart_t *uart)
{
    const TickType_t limit = pdMS_TO_TICKS(TX_DRAIN_MS);
    const TickType_t start = xTaskGetTickCount();
    while (true) {
        size_t free_size = 0;
        esp_err_t err = uart_get_tx_buffer_free_size(UART_PORT, &free_size);
        if (err != ESP_OK) {
            return err;
        }
        const bool ring_empty = free_size == uart->tx_empty_free;
        const TickType_t elapsed = xTaskGetTickCount() - start;
        err = uart_wait_tx_done(UART_PORT, elapsed < limit ? limit - elapsed : 0);
        if (err != ESP_OK || ring_empty) {
            return err;
        }
        if (xTaskGetTickCount() - start >= limit) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
}

/* Holds TX at the break level. The caller holds tx_lock. */
static esp_err_t send_break_when_idle(const app_uart_t *uart)
{
    const esp_err_t drained = wait_tx_empty(uart);
    if (drained != ESP_OK) {
        return drained; /* What is left would go out inverted. */
    }
    const esp_err_t inverted = uart_set_line_inverse(UART_PORT, UART_SIGNAL_TXD_INV);
    if (inverted == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(BREAK_MS));
    }
    /* Restore even if inverting reported an error. */
    const esp_err_t restored = uart_set_line_inverse(UART_PORT, UART_SIGNAL_INV_DISABLE);
    return inverted != ESP_OK ? inverted : restored;
}

esp_err_t app_uart_send_break(void)
{
    const app_uart_t *uart = s_uart;
    if (!uart) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!lock_tx(uart, CONTROL_LOCK_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    const esp_err_t err = send_break_when_idle(uart);
    xSemaphoreGive(uart->tx_lock);
    return err;
}

/* Applies, publishes, saves and records valid settings. The caller holds tx_lock. */
static esp_err_t change_settings(const app_uart_t *uart, const app_uart_settings_t *settings)
{
    /* Queued bytes were meant for the old settings. Those that do not leave in time go
     * out with the new ones: at a rate that is far too low they would otherwise block
     * the way out for minutes. */
    esp_err_t err = wait_tx_empty(uart);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "settings change before all data was sent: %s", esp_err_to_name(err));
    }
    err = set_line_format(settings);
    if (err != ESP_OK) {
        const esp_err_t restored = set_line_format(&s_settings);
        if (restored != ESP_OK) {
            ESP_LOGE(TAG, "previous settings not restored: %s", esp_err_to_name(restored));
        }
        return err;
    }
    publish_settings(settings);
    err = save_settings(settings);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "settings applied but not saved: %s", esp_err_to_name(err));
    }
    char format[APP_UART_SETTINGS_TEXT_SIZE];
    app_uart_settings_format(settings, format);
    char text[EVENT_TEXT_SIZE];
    snprintf(text, sizeof(text), "settings: %s", format);
    append_event(uart, text);
    return ESP_OK;
}

esp_err_t app_uart_apply(const app_uart_settings_t *settings)
{
    const app_uart_t *uart = s_uart;
    if (!uart) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!app_uart_settings_valid(settings)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!lock_tx(uart, CONTROL_LOCK_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    const esp_err_t err = change_settings(uart, settings);
    xSemaphoreGive(uart->tx_lock);
    return err;
}

app_uart_settings_t app_uart_get_settings(void)
{
    portENTER_CRITICAL(&s_shared_lock);
    const app_uart_settings_t settings = s_settings;
    portEXIT_CRITICAL(&s_shared_lock);
    return settings;
}

app_uart_stats_t app_uart_get_stats(void)
{
    portENTER_CRITICAL(&s_shared_lock);
    const app_uart_stats_t stats = s_stats;
    portEXIT_CRITICAL(&s_shared_lock);
    return stats;
}
