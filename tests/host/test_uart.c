// SPDX-License-Identifier: Apache-2.0
/* Runs the serial port's calls against a fake driver whose transmitter takes the time
 * that the baud rate needs. The port can be started once, so the tests build on each
 * other. */
#include <string.h>

#include "app_uart.h"
#include "idf_shim.h"
#include "test_util.h"

#define TX_RING_FREE        4000 /* What the driver reports for an empty ring. */
#define DEFAULT_THRESHOLD   120  /* Set by the pinned driver when it is installed. */
#define BITS_PER_BYTE       10

static struct {
    bool installed;
    int threshold, intr_flags, queue_length;
    uint32_t baud;
    size_t unsent;              /* In the ring and the FIFO, at sent_us. */
    int64_t sent_us;
    size_t unsent_at_change;    /* When the baud rate was last changed. */
    bool frame_errors;
} driver;

static int record_dummy;

/* --- The fake driver --- */

static void transmit(void)
{
    const int64_t bytes = (idf_time_us - driver.sent_us) * driver.baud / BITS_PER_BYTE / 1000000;
    if (!driver.unsent || bytes >= (int64_t)driver.unsent) {
        driver.unsent = 0;
        driver.sent_us = idf_time_us;
    } else if (bytes > 0) {
        driver.unsent -= (size_t)bytes;
        driver.sent_us += bytes * BITS_PER_BYTE * 1000000 / driver.baud;
    }
}

esp_err_t uart_driver_install(uart_port_t port, int rx_size, int tx_size, int queue_length,
                              QueueHandle_t *queue, int intr_flags)
{
    CHECK(port == UART_NUM_1 && rx_size > SOC_UART_FIFO_LEN && tx_size > SOC_UART_FIFO_LEN);
    driver.installed = true;
    driver.threshold = DEFAULT_THRESHOLD;
    driver.intr_flags = intr_flags;
    driver.queue_length = queue_length;
    *queue = xQueueCreate((UBaseType_t)queue_length, sizeof(uart_event_t));
    return ESP_OK;
}

esp_err_t uart_driver_delete(uart_port_t port)
{
    (void)port;
    driver.installed = false;
    return ESP_OK;
}

esp_err_t uart_param_config(uart_port_t port, const uart_config_t *config)
{
    (void)port;
    driver.baud = (uint32_t)config->baud_rate;
    return ESP_OK;
}

esp_err_t uart_set_pin(uart_port_t port, int tx, int rx, int rts, int cts)
{
    (void)port;
    CHECK(tx == 10 && rx == 11 && rts == UART_PIN_NO_CHANGE && cts == UART_PIN_NO_CHANGE);
    return ESP_OK;
}

esp_err_t gpio_set_pull_mode(int gpio, int mode)
{
    CHECK(gpio == 11 && mode == GPIO_PULLUP_ONLY);
    return ESP_OK;
}

esp_err_t uart_enable_intr_mask(uart_port_t port, uint32_t mask)
{
    (void)port;
    driver.frame_errors = mask == UART_INTR_FRAM_ERR;
    return ESP_OK;
}

esp_err_t uart_set_rx_full_threshold(uart_port_t port, int threshold)
{
    (void)port;
    if (!driver.installed) {
        return ESP_ERR_INVALID_STATE;
    }
    driver.threshold = threshold;
    return ESP_OK;
}

esp_err_t uart_set_baudrate(uart_port_t port, uint32_t baud)
{
    (void)port;
    transmit();
    driver.unsent_at_change = driver.unsent;
    driver.baud = baud;
    return ESP_OK;
}

esp_err_t uart_set_word_length(uart_port_t port, uart_word_length_t bits)
{
    (void)port, (void)bits;
    return ESP_OK;
}

esp_err_t uart_set_parity(uart_port_t port, uart_parity_t parity)
{
    (void)port, (void)parity;
    return ESP_OK;
}

esp_err_t uart_set_stop_bits(uart_port_t port, uart_stop_bits_t bits)
{
    (void)port, (void)bits;
    return ESP_OK;
}

esp_err_t uart_set_line_inverse(uart_port_t port, uint32_t mask)
{
    (void)port, (void)mask;
    transmit();
    CHECK(driver.unsent == 0); /* It would go out inverted. */
    return ESP_OK;
}

esp_err_t uart_get_buffered_data_len(uart_port_t port, size_t *size)
{
    (void)port;
    *size = 0;
    return ESP_OK;
}

int uart_read_bytes(uart_port_t port, void *out, uint32_t len, TickType_t wait)
{
    (void)port, (void)out, (void)len, (void)wait;
    return 0;
}

esp_err_t uart_get_tx_buffer_free_size(uart_port_t port, size_t *size)
{
    (void)port;
    transmit();
    const size_t in_ring = driver.unsent > SOC_UART_FIFO_LEN ? driver.unsent - SOC_UART_FIFO_LEN : 0;
    *size = TX_RING_FREE - in_ring;
    return ESP_OK;
}

esp_err_t uart_wait_tx_done(uart_port_t port, TickType_t wait)
{
    (void)port;
    for (;; wait--) {
        transmit();
        if (!driver.unsent) {
            return ESP_OK;
        }
        if (!wait) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
}

int uart_write_bytes(uart_port_t port, const void *data, size_t len)
{
    (void)port, (void)data;
    transmit();
    driver.unsent += len;
    return (int)len;
}

/* --- The record, which only gets events here --- */

static char s_event[64];

esp_err_t app_record_append(app_record_handle_t record, uint8_t source, uint8_t kind,
                            int64_t time_us, const void *data, size_t len)
{
    (void)time_us;
    CHECK(record == (app_record_handle_t)(void *)&record_dummy);
    CHECK(source == APP_RECORD_SRC_SYSTEM && kind == APP_RECORD_KIND_EVENT && len < sizeof(s_event));
    memcpy(s_event, data, len);
    s_event[len] = '\0';
    return ESP_OK;
}

/* --- Tests --- */

static app_uart_settings_t with_baud(uint32_t baud)
{
    app_uart_settings_t settings = APP_UART_SETTINGS_DEFAULT;
    settings.baud = baud;
    return settings;
}

static void apply(uint32_t baud)
{
    const app_uart_settings_t settings = with_baud(baud);
    CHECK(app_uart_apply(&settings) == ESP_OK);
    CHECK(driver.baud == baud && app_uart_get_settings().baud == baud);
}

static void send_bytes(size_t count)
{
    static const uint8_t data[APP_UART_MAX_SEND];
    CHECK(app_uart_send(data, count) == ESP_OK);
}

/* Half of the FIFO is left for bytes that arrive before the interrupt is served. */
static void test_receiver_interrupts_early(void)
{
    CHECK(app_uart_start((app_record_handle_t)(void *)&record_dummy) == ESP_OK);
    CHECK(driver.threshold == 64);
    CHECK(driver.intr_flags == ESP_INTR_FLAG_IRAM);
    CHECK(driver.queue_length == 128);
    CHECK(driver.frame_errors);
}

static void test_queued_bytes_leave_before_the_settings_change(void)
{
    send_bytes(APP_UART_MAX_SEND); /* 44 ms at 115200 baud. */
    driver.unsent_at_change = SIZE_MAX;
    apply(9600);
    CHECK(driver.unsent_at_change == 0);
    CHECK(strcmp(s_event, "settings: 9600 8N1") == 0);
    send_bytes(20); /* In the FIFO only. */
    apply(115200);
    CHECK(driver.unsent_at_change == 0);
}

static void test_settings_change_at_once_when_nothing_is_queued(void)
{
    const int64_t before = idf_time_us;
    apply(57600);
    CHECK(idf_time_us == before);
}

/* Otherwise a rate that is far too low could not be left for minutes. */
static void test_settings_change_although_bytes_are_left(void)
{
    apply(300);
    send_bytes(APP_UART_MAX_SEND); /* 17 s. */
    const int64_t before = idf_time_us;
    apply(115200);
    CHECK(driver.unsent_at_change > 0);
    CHECK(idf_time_us - before >= 1000000 && idf_time_us - before <= 1050000);
}

static void test_threshold_survives_every_later_call(void)
{
    CHECK(app_uart_send_break() == ESP_OK);
    apply(921600);
    app_uart_settings_t settings = with_baud(9600);
    settings.parity = 'E';
    settings.data_bits = 7;
    settings.stop_bits = 2;
    CHECK(app_uart_apply(&settings) == ESP_OK);
    CHECK(driver.threshold == 64);
}

int main(void)
{
    RUN_TEST(test_receiver_interrupts_early);
    RUN_TEST(test_queued_bytes_leave_before_the_settings_change);
    RUN_TEST(test_settings_change_at_once_when_nothing_is_queued);
    RUN_TEST(test_settings_change_although_bytes_are_left);
    RUN_TEST(test_threshold_survives_every_later_call);
    return 0;
}
