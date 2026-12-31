// SPDX-License-Identifier: Apache-2.0
/* The SPI flash tool: a spi_master bus on the bench SPI header, JEDEC ID reads,
 * reads, explicit page programs, sector and chip erases with busy polling, a
 * verify and a raw escape hatch, every one recorded into the app_record ring. The
 * portable framing lives in app_spi_flash.c; ownership, threading and the pin
 * handshake are in the component README. */
#include "app_spi.h"

#include <string.h>

#include "app_pins.h"      /* The pin grant the bus start and stop hold and release. */
#include "app_record_tools.h" /* app_tool_op_t and its encoder. */
#include "app_spi_flash.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

/* The bench SPI header, as the app_pins map grants it: SCLK 55, MOSI 53, MISO 19,
 * and CS 48, which this service drives itself. The bus is SPI2_HOST, a documented
 * deviation from the spec's SPI3_HOST: the LCD's QSPI panel holds SPI3_HOST
 * unconditionally and SPI1_HOST is the flash cache, so SPI2 — free at bench
 * runtime — is the only host left. See the component README. */
#define APP_SPI_HOST     SPI2_HOST
#define APP_SPI_PIN_SCLK 55
#define APP_SPI_PIN_MOSI 53
#define APP_SPI_PIN_MISO 19
#define APP_SPI_PIN_CS   48

/* The widest frame is a command/address prefix plus one maximum data payload. */
#define APP_SPI_FRAME_MAX (4 + APP_SPI_MAX_LEN)

/* Erase is asynchronous on a real NOR: poll the status register until the
 * write-in-progress bit clears. A sector takes milliseconds; a chip erase can take
 * minutes, so the budget is generous and the poll interval is one FreeRTOS tick. */
#define APP_SPI_ERASE_TIMEOUT_MS 300000
#define APP_SPI_STATUS_POLL_MS   10

/* The program splitter's worst case for APP_SPI_MAX_LEN bytes starting mid-page:
 * one stub, four full pages and one stub. */
#define APP_SPI_PROGRAM_MAX_PARTS 8

static struct {
    app_record_handle_t record; /* Borrowed; NULL records nothing. */
    SemaphoreHandle_t lock;
    spi_device_handle_t dev; /* NULL while the bus is down. */
    uint32_t clock_hz;
    bool pins_owned;      /* start() took the {55,53,19,48} grant itself; stop() releases it. */
    bool wiring_warning;  /* The clock is above APP_SPI_CLOCK_WARN_HZ. */
    bool have_jedec;
    uint8_t jedec[3];
    uint16_t last_result;
    bool erasing;          /* A chip erase is running; the snapshot reports it. */
    uint16_t erase_result; /* APP_SPI_ERASE_RESULT_NONE until a chip erase finishes. */
} s_spi;

/* The verify scratch and the record chunk are static because one op may move
 * APP_SPI_MAX_LEN bytes and the tasks that call ops run on 4 KiB stacks. Every
 * user holds s_spi.lock, so neither is ever touched by two tasks at once. */
static uint8_t s_verify_buf[APP_SPI_MAX_LEN];

/* ---- Recording ---- */

/* One chunk per op: the 8-byte op header, then the payload. Addressed ops carry
 * the full 24-bit address little-endian ahead of the data (the header's addr is
 * only 16 bits); the JEDEC op carries just the ID bytes. The result code is part
 * of the header, so a failed op is recorded like a successful one. */
static void record_op(uint8_t op, uint32_t addr, uint16_t result,
                      const uint8_t *data, size_t data_len, bool with_addr)
{
    if (s_spi.record == NULL || data_len > APP_SPI_MAX_LEN) {
        return;
    }
    const size_t prefix = with_addr ? 3 : 0;
    const size_t payload_len = prefix + data_len;
    static uint8_t chunk[8 + 3 + APP_SPI_MAX_LEN]; /* Only under s_spi.lock. */
    app_tool_op_t header = {
        .op = op,
        .addr = (uint16_t)(addr & 0xFFFF),
        .len = (uint16_t)payload_len,
        .result = result,
    };
    app_tool_op_encode(&header, chunk);
    if (with_addr) {
        chunk[8] = (uint8_t)addr;
        chunk[9] = (uint8_t)(addr >> 8);
        chunk[10] = (uint8_t)(addr >> 16);
    }
    if (data_len != 0) {
        memcpy(chunk + 8 + prefix, data, data_len);
    }
    (void)app_record_append(s_spi.record, APP_RECORD_SRC_SPI, APP_RECORD_KIND_IN,
                            esp_timer_get_time(), chunk, 8 + payload_len);
}

/* ---- Bus ---- */

/* The CS line is a plain GPIO this service drives, not the driver's CS: a read is
 * a command transaction plus a data transaction, and only a manually held CS keeps
 * the flash from seeing two commands. Idles deselected (high). */
static esp_err_t cs_gpio_up(void)
{
    const gpio_config_t cs = {
        .pin_bit_mask = 1ULL << APP_SPI_PIN_CS,
                             .mode = GPIO_MODE_OUTPUT,
    };
    esp_err_t err = gpio_config(&cs);
    if (err == ESP_OK) {
        err = gpio_set_level(APP_SPI_PIN_CS, 1);
    }
    return err;
}

static esp_err_t device_add(void)
{
    const spi_device_interface_config_t config = {
        .clock_speed_hz = (int)s_spi.clock_hz,
        .mode = 0,                    /* SPI mode 0, the flash's default. */
        .duty_cycle_pos = 128,        /* 50% duty at the pin. */
        .spics_io_num = -1,           /* CS is the manual GPIO, not the driver's. */
        .queue_size = 1,              /* One transaction at a time; transmit blocks. */
    };
    return spi_bus_add_device(APP_SPI_HOST, &config, &s_spi.dev);
}

/* Brings the CS GPIO, the bus and the device up. The caller holds the lock. */
static esp_err_t bus_up(void)
{
    esp_err_t err = cs_gpio_up();
    if (err != ESP_OK) {
        return err;
    }
    const spi_bus_config_t config = {
        .mosi_io_num = APP_SPI_PIN_MOSI,
        .miso_io_num = APP_SPI_PIN_MISO,
        .sclk_io_num = APP_SPI_PIN_SCLK,
        .max_transfer_sz = APP_SPI_FRAME_MAX,
    };
    err = spi_bus_initialize(APP_SPI_HOST, &config, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        return err;
    }
    err = device_add();
    if (err != ESP_OK) {
        (void)spi_bus_free(APP_SPI_HOST);
    }
    return err;
}

/* One transaction, CS untouched. tx NULL sends no bytes (the read phase of a read
 * op); rx NULL receives nothing. The caller holds the lock. */
static esp_err_t transmit_nocs(const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len)
{
    spi_transaction_t trans = {
        .length = (tx != NULL ? tx_len : rx_len) * 8,
        .rxlength = rx_len * 8,
        .tx_buffer = tx,
        .rx_buffer = rx,
    };
    return spi_device_transmit(s_spi.dev, &trans);
}

/* One transaction with CS asserted across it: the single-command ops (JEDEC, one
 * page program, an erase command, a status poll, a raw frame). The caller holds
 * the lock. */
static esp_err_t transmit(const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len)
{
    (void)gpio_set_level(APP_SPI_PIN_CS, 0);
    const esp_err_t err = transmit_nocs(tx, tx_len, rx, rx_len);
    (void)gpio_set_level(APP_SPI_PIN_CS, 1);
    return err;
}

/* A read: the command/address transaction and the data phase share one CS
 * assertion, so the flash never sees the address transaction end early. The
 * caller holds the lock. */
static esp_err_t read_locked(uint32_t addr, uint8_t *out, size_t len)
{
    const uint8_t cmd[4] = { APP_SPI_CMD_READ,
                             (uint8_t)(addr >> 16), (uint8_t)(addr >> 8), (uint8_t)addr
                           };
    (void)gpio_set_level(APP_SPI_PIN_CS, 0);
    esp_err_t err = transmit_nocs(cmd, sizeof(cmd), NULL, 0);
    if (err == ESP_OK) {
        err = transmit_nocs(NULL, 0, out, len);
    }
    (void)gpio_set_level(APP_SPI_PIN_CS, 1);
    return err;
}

/* Polls the status register until the flash reports ready, the lock held
 * throughout. The sector erase calls it after its command — milliseconds, so
 * holding is fine; the chip erase uses wait_ready_released() below. */
static esp_err_t wait_ready(void)
{
    const int64_t deadline = esp_timer_get_time() + (int64_t)APP_SPI_ERASE_TIMEOUT_MS * 1000;
    uint8_t status = APP_SPI_STATUS_WIP;
    while ((status & APP_SPI_STATUS_WIP) != 0 && esp_timer_get_time() < deadline) {
        const uint8_t cmd[2] = { APP_SPI_CMD_READ_STATUS, 0x00 };
        uint8_t rx[2] = { 0 };
        const esp_err_t err = transmit(cmd, sizeof(cmd), rx, sizeof(rx));
        if (err != ESP_OK) {
            return err;
        }
        status = rx[1]; /* The flash drives the status on the second byte time. */
        vTaskDelay(pdMS_TO_TICKS(APP_SPI_STATUS_POLL_MS));
    }
    return (status & APP_SPI_STATUS_WIP) != 0 ? ESP_ERR_TIMEOUT : ESP_OK;
}

/* The chip erase's poll loop: like wait_ready(), but the lock drops between
 * polls. A chip erase can run for minutes; a snapshot or the next op must not
 * wait for the whole erase, and op_begin() refuses every op while erasing is
 * set, so nothing else touches the bus between the polls. The caller holds the
 * lock on entry and on return. */
static esp_err_t wait_ready_released(void)
{
    const int64_t deadline = esp_timer_get_time() + (int64_t)APP_SPI_ERASE_TIMEOUT_MS * 1000;
    uint8_t status = APP_SPI_STATUS_WIP;
    while ((status & APP_SPI_STATUS_WIP) != 0 && esp_timer_get_time() < deadline) {
        xSemaphoreGive(s_spi.lock);
        vTaskDelay(pdMS_TO_TICKS(APP_SPI_STATUS_POLL_MS));
        xSemaphoreTake(s_spi.lock, portMAX_DELAY);
        const uint8_t cmd[2] = { APP_SPI_CMD_READ_STATUS, 0x00 };
        uint8_t rx[2] = { 0 };
        const esp_err_t err = transmit(cmd, sizeof(cmd), rx, sizeof(rx));
        if (err != ESP_OK) {
            return err;
        }
        status = rx[1]; /* The flash drives the status on the second byte time. */
    }
    return (status & APP_SPI_STATUS_WIP) != 0 ? ESP_ERR_TIMEOUT : ESP_OK;
}

/* ---- Lifecycle ---- */

esp_err_t app_spi_setup(app_record_handle_t record)
{
    if (s_spi.lock != NULL) {
        return ESP_ERR_INVALID_STATE; /* Already set up. */
    }
    s_spi.lock = xSemaphoreCreateMutex();
    if (s_spi.lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_spi.record = record;
    s_spi.clock_hz = APP_SPI_CLOCK_DEFAULT_HZ;
    s_spi.erase_result = APP_SPI_ERASE_RESULT_NONE;
    return ESP_OK;
}

esp_err_t app_spi_start(void)
{
    if (s_spi.lock == NULL) {
        return ESP_ERR_INVALID_STATE; /* setup() has not run. */
    }
    xSemaphoreTake(s_spi.lock, portMAX_DELAY);
    if (s_spi.dev != NULL) {
        xSemaphoreGive(s_spi.lock);
        return ESP_OK; /* Already up; the web server may have granted the pins first. */
    }
    if (!app_pins_is_running(APP_PIN_TOOL_SPI)) {
        /* The device scene takes the grant itself; a refused or pending start
         * (another tool holds the pool pins) leaves everything untouched. */
        if (app_pins_start(APP_PIN_TOOL_SPI, NULL, 0, NULL) != APP_PINS_START_OK) {
            xSemaphoreGive(s_spi.lock);
            return ESP_ERR_INVALID_STATE;
        }
        s_spi.pins_owned = true;
    }
    const esp_err_t err = bus_up();
    if (err != ESP_OK) {
        if (s_spi.pins_owned) {
            s_spi.pins_owned = false;
            (void)app_pins_stop(APP_PIN_TOOL_SPI);
        }
        xSemaphoreGive(s_spi.lock);
        return err;
    }
    s_spi.last_result = 0;
    xSemaphoreGive(s_spi.lock);
    return ESP_OK;
}

esp_err_t app_spi_stop(void)
{
    if (s_spi.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_spi.lock, portMAX_DELAY);
    if (s_spi.dev == NULL) {
        xSemaphoreGive(s_spi.lock);
        return ESP_OK; /* Already down; a repeated stop is not an error. */
    }
    if (s_spi.erasing) {
        xSemaphoreGive(s_spi.lock);
        return ESP_ERR_INVALID_STATE; /* The erase owns the bus; it finishes before a stop can run. */
    }
    (void)gpio_set_level(APP_SPI_PIN_CS, 1); /* Deselected before the bus goes. */
    (void)spi_bus_remove_device(s_spi.dev);
    s_spi.dev = NULL;
    (void)spi_bus_free(APP_SPI_HOST);
    if (s_spi.pins_owned) {
        s_spi.pins_owned = false;
        (void)app_pins_stop(APP_PIN_TOOL_SPI);
    }
    xSemaphoreGive(s_spi.lock);
    return ESP_OK;
}

esp_err_t app_spi_set_clock(uint32_t hz)
{
    if (hz < APP_SPI_CLOCK_MIN_HZ || hz > APP_SPI_CLOCK_MAX_HZ) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_spi.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_spi.lock, portMAX_DELAY);
    if (s_spi.erasing) {
        xSemaphoreGive(s_spi.lock);
        return ESP_ERR_INVALID_STATE; /* Re-adding the device mid-erase would pull the bus from under it. */
    }
    if (s_spi.dev != NULL) {
        /* The clock lives in the device config: re-add the device to apply it. A
         * failure here brings the bus down; the next start() rebuilds it. */
        (void)spi_bus_remove_device(s_spi.dev);
        s_spi.dev = NULL;
        if (device_add() != ESP_OK) {
            (void)spi_bus_free(APP_SPI_HOST);
        }
    }
    s_spi.clock_hz = hz;
    s_spi.wiring_warning = hz > APP_SPI_CLOCK_WARN_HZ;
    xSemaphoreGive(s_spi.lock);
    return ESP_OK;
}

void app_spi_snapshot(app_spi_state_t *out)
{
    if (out == NULL) {
        return;
    }
    if (s_spi.lock == NULL) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_spi.lock, portMAX_DELAY);
    out->running = s_spi.dev != NULL;
    out->clock_hz = s_spi.clock_hz;
    out->wiring_warning = s_spi.wiring_warning;
    out->have_jedec = s_spi.have_jedec;
    memcpy(out->jedec, s_spi.jedec, sizeof(out->jedec));
    out->last_result = s_spi.last_result;
    out->erasing = s_spi.erasing;
    out->erase_result = s_spi.erase_result;
    xSemaphoreGive(s_spi.lock);
}

/* ---- Operations ---- */

/* The shared prologue: the lock is held on success and the bus is up and idle.
 * A down or erasing bus gives the lock back, so a refusal cannot wedge every
 * later op. A chip erase sets erasing before it first drops the lock to poll,
 * so no other op can slip a command between its status polls. */
static bool op_begin(void)
{
    if (s_spi.lock == NULL) {
        return false;
    }
    xSemaphoreTake(s_spi.lock, portMAX_DELAY);
    if (s_spi.dev == NULL || s_spi.erasing) {
        xSemaphoreGive(s_spi.lock);
        return false;
    }
    return true;
}

static bool op_valid_addr(uint32_t addr)
{
    return addr <= APP_SPI_ADDR_MAX;
}

esp_err_t app_spi_jedec(uint8_t out[3])
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!op_begin()) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t frame[4];
    (void)app_spi_jedec_frame(frame);
    uint8_t rx[4] = { 0 };
    const esp_err_t err = transmit(frame, sizeof(frame), rx, sizeof(rx));
    uint16_t result = (uint16_t)err;
    if (err == ESP_OK) {
        out[0] = rx[1];
        out[1] = rx[2];
        out[2] = rx[3];
        memcpy(s_spi.jedec, out, sizeof(s_spi.jedec));
        s_spi.have_jedec = true;
        result = 0;
    }
    s_spi.last_result = result;
    record_op(APP_SPI_OP_JEDEC, 0, result, err == ESP_OK ? out : NULL,
              err == ESP_OK ? 3 : 0, false);
    xSemaphoreGive(s_spi.lock);
    return err;
}

esp_err_t app_spi_read(uint32_t addr, uint8_t *out, size_t len)
{
    if (out == NULL || len == 0 || len > APP_SPI_MAX_LEN || !op_valid_addr(addr)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!op_begin()) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = read_locked(addr, out, len);
    const uint16_t result = (uint16_t)err;
    s_spi.last_result = result;
    record_op(APP_SPI_OP_READ, addr, result, err == ESP_OK ? out : NULL,
              err == ESP_OK ? len : 0, true);
    xSemaphoreGive(s_spi.lock);
    return err;
}

esp_err_t app_spi_program(uint32_t addr, const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0 || len > APP_SPI_MAX_LEN || !op_valid_addr(addr)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!op_begin()) {
        return ESP_ERR_INVALID_STATE;
    }
    app_spi_xfer_t parts[APP_SPI_PROGRAM_MAX_PARTS];
    const size_t nparts = app_spi_program_split(addr, data, len, parts, APP_SPI_PROGRAM_MAX_PARTS);
    esp_err_t err = nparts == (size_t)ESP_ERR_INVALID_SIZE ? ESP_ERR_INVALID_SIZE : ESP_OK;
    if (err == ESP_OK) {
        for (size_t i = 0; i < nparts; i++) {
            uint8_t frame[4 + APP_SPI_PAGE_SIZE];
            frame[0] = APP_SPI_CMD_PAGE_PROGRAM;
            frame[1] = (uint8_t)(parts[i].addr >> 16);
            frame[2] = (uint8_t)(parts[i].addr >> 8);
            frame[3] = (uint8_t)parts[i].addr;
            memcpy(frame + 4, parts[i].data, parts[i].len);
            /* One CS assertion per page: the flash latches a page per command. */
            err = transmit(frame, 4 + parts[i].len, NULL, 0);
            if (err != ESP_OK) {
                break;
            }
        }
    }
    const uint16_t result = (uint16_t)err;
    s_spi.last_result = result;
    record_op(APP_SPI_OP_PROGRAM, addr, result, data, len, true);
    xSemaphoreGive(s_spi.lock);
    return err;
}

esp_err_t app_spi_erase_sector(uint32_t addr)
{
    if (!op_valid_addr(addr)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!op_begin()) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t frame[4];
    app_spi_sector_erase_frame(addr, frame);
    esp_err_t err = transmit(frame, sizeof(frame), NULL, 0);
    if (err == ESP_OK) {
        err = wait_ready();
    }
    const uint16_t result = (uint16_t)err;
    s_spi.last_result = result;
    record_op(APP_SPI_OP_ERASE_SECTOR, addr, result, NULL, 0, true);
    xSemaphoreGive(s_spi.lock);
    return err;
}

esp_err_t app_spi_erase_chip(bool confirmed)
{
    if (!confirmed) {
        return ESP_ERR_INVALID_ARG; /* The UI layer must confirm; nothing is recorded. */
    }
    if (!op_begin()) {
        return ESP_ERR_INVALID_STATE;
    }
    s_spi.erasing = true; /* The snapshot reports the busy bus; every other op refuses while it is set. */
    uint8_t frame[4];
    app_spi_chip_erase_frame(frame);
    esp_err_t err = transmit(frame, sizeof(frame), NULL, 0);
    if (err == ESP_OK) {
        err = wait_ready_released(); /* The lock drops between polls; the erase must not wedge a snapshot. */
    }
    const uint16_t result = (uint16_t)err;
    s_spi.erasing = false;
    s_spi.erase_result = result;
    s_spi.last_result = result;
    record_op(APP_SPI_OP_ERASE_CHIP, 0, result, NULL, 0, true);
    xSemaphoreGive(s_spi.lock);
    return err;
}

esp_err_t app_spi_verify(uint32_t addr, const uint8_t *expect, size_t len, uint32_t *first_bad)
{
    if (expect == NULL || len == 0 || len > APP_SPI_MAX_LEN || !op_valid_addr(addr)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!op_begin()) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = read_locked(addr, s_verify_buf, len);
    bool have_bytes = false;
    if (err == ESP_OK) {
        have_bytes = true;
        for (size_t i = 0; i < len; i++) {
            if (s_verify_buf[i] != expect[i]) {
                if (first_bad != NULL) {
                    *first_bad = (uint32_t)i;
                }
                err = ESP_ERR_INVALID_RESPONSE;
                break;
            }
        }
        if (err == ESP_OK && first_bad != NULL) {
            *first_bad = (uint32_t)len; /* All matched: the end. */
        }
    }
    const uint16_t result = (uint16_t)err;
    s_spi.last_result = result;
    /* The record carries the bytes read, a mismatch included. */
    record_op(APP_SPI_OP_VERIFY, addr, result, have_bytes ? s_verify_buf : NULL,
              have_bytes ? len : 0, true);
    xSemaphoreGive(s_spi.lock);
    return err;
}

esp_err_t app_spi_raw(const app_spi_xfer_t *xfer)
{
    if (xfer == NULL || xfer->data == NULL || xfer->len == 0 ||
            xfer->len > APP_SPI_MAX_LEN || !op_valid_addr(xfer->addr)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!op_begin()) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = transmit(xfer->data, xfer->len, NULL, 0);
    const uint16_t result = (uint16_t)err;
    s_spi.last_result = result;
    record_op(APP_SPI_OP_RAW, xfer->addr, result, xfer->data, xfer->len, true);
    xSemaphoreGive(s_spi.lock);
    return err;
}
