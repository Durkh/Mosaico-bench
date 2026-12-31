// SPDX-License-Identifier: Apache-2.0
/* The I2C tool: a master bus on the V1.2 dedicated I2C peripheral (GPIO0/1), address
 * scans, and transfers that every one records into the app_record ring. The portable
 * validation and framing live in app_i2c_logic.c; ownership, threading and the pin
 * handshake are in the component README. */
#include "app_i2c.h"

#include <string.h>

#include "app_i2c_logic.h"
#include "app_pins.h" /* The pin grant the bus start and stop hold and release. */
#include "bsp/esp_mosaico.h" /* BSP_SUBBOARD_I2C_PORT_V1_2 / _SDA / _SCL. */
#include "driver/i2c_master.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

/* A probe that finds no device answers within a few hundred microseconds at 100 kHz;
 * 5 ms leaves room for clock stretching without making a dead-bus scan interminable.
 * A transfer waits 100 ms for a slow device or a long clock stretch. */
#define SCAN_PROBE_TIMEOUT_MS 5
#define XFER_TIMEOUT_MS       100

#define SCAN_TASK_STACK    4096
#define SCAN_TASK_PRIORITY 3

static struct {
    app_record_handle_t record; /* Borrowed; NULL records nothing. */
    SemaphoreHandle_t lock;
    i2c_master_bus_handle_t bus; /* NULL while the bus is down. */
    uint32_t rate_hz;
    bool pins_owned; /* start() took the {0,1} grant itself; stop() must release it. */
    bool scanning;   /* A queued scan is waiting or running. */
    uint16_t last_result;
    size_t nhits; /* Total hits of the latest scan; may exceed the array below. */
    app_i2c_scan_hit_t hits[APP_I2C_SCAN_MAX_HITS];
    QueueHandle_t scan_queue; /* One slot: a newer request replaces a waiting one. */
    TaskHandle_t scan_task;
} s_i2c;

/* ---- Recording ---- */

/* One chunk per transfer: the 8-byte op header, then the payload. The result code is
 * part of the header, so a failed transfer is recorded like a successful one. A
 * register transfer's payload is up to 2 register bytes plus APP_I2C_MAX_LEN data
 * bytes, so the chunk carries that headroom; the header's len is u16 and 257 fits. */
static void record_op(uint8_t op, uint16_t addr, uint16_t result,
                      const uint8_t *payload, size_t payload_len)
{
    if (s_i2c.record == NULL || payload_len > 2 + APP_I2C_MAX_LEN) {
        return;
    }
    uint8_t chunk[8 + 2 + APP_I2C_MAX_LEN];
    app_i2c_op_header(op, addr, (uint16_t)payload_len, result, chunk);
    if (payload_len != 0) {
        memcpy(chunk + 8, payload, payload_len);
    }
    (void)app_record_append(s_i2c.record, APP_RECORD_SRC_I2C, APP_RECORD_KIND_IN,
                            esp_timer_get_time(), chunk, 8 + payload_len);
}

/* ---- Bus ---- */

/* The V1.2 board drives the subboard bus from a dedicated I2C peripheral; the app
 * never shares it with the stage-1 touch path. The internal pull-ups are enabled, but
 * the wiring help still notes that a target board without them may need external ones. */
static esp_err_t bus_up(void)
{
    const i2c_master_bus_config_t config = {
        .i2c_port = BSP_SUBBOARD_I2C_PORT_V1_2,
        .sda_io_num = BSP_SUBBOARD_I2C_SDA,
        .scl_io_num = BSP_SUBBOARD_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    return i2c_new_master_bus(&config, &s_i2c.bus);
}

/* ---- Scan ---- */

/* Probes 0x03..0x77 and collects the ACKed addresses. The caller holds s_i2c.lock and
 * the bus is up. out may be NULL (the snapshot-only path); n receives the total found.
 * A NAK or a timeout on one address means no hit there, and the scan goes on. */
static esp_err_t scan_locked(app_i2c_scan_hit_t *out, size_t cap, size_t *n)
{
    uint8_t addrs[APP_I2C_SCAN_TARGETS];
    uint8_t found_addrs[APP_I2C_SCAN_TARGETS];
    (void)app_i2c_scan_frame(addrs, sizeof(addrs));
    size_t found = 0;
    for (size_t i = 0; i < sizeof(addrs); i++) {
        if (i2c_master_probe(s_i2c.bus, addrs[i], SCAN_PROBE_TIMEOUT_MS) != ESP_OK) {
            continue;
        }
        found_addrs[found++] = addrs[i];
    }
    /* The snapshot keeps the first hits in probe order; the caller's array and the
     * record get all of them. */
    const size_t kept = found < APP_I2C_SCAN_MAX_HITS ? found : APP_I2C_SCAN_MAX_HITS;
    memcpy(s_i2c.hits, found_addrs, kept * sizeof(found_addrs[0]));
    s_i2c.nhits = found;
    if (out != NULL) {
        const size_t copy = found < cap ? found : cap;
        for (size_t i = 0; i < copy; i++) {
            out[i].addr = found_addrs[i];
        }
    }
    if (n != NULL) {
        *n = found;
    }
    uint8_t payload[1 + APP_I2C_SCAN_TARGETS]; /* A count byte, then one-byte addresses. */
    payload[0] = (uint8_t)found;
    memcpy(payload + 1, found_addrs, found);
    record_op(APP_I2C_OP_SCAN, 0, 0, payload, 1 + found);
    s_i2c.last_result = 0;
    return ESP_OK;
}

static void scan_task(void *arg)
{
    (void)arg;
    while (true) {
        int queued = 0;
        if (xQueueReceive(s_i2c.scan_queue, &queued, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        xSemaphoreTake(s_i2c.lock, portMAX_DELAY);
        if (s_i2c.bus == NULL) {
            s_i2c.scanning = false; /* The bus went down while the scan waited. */
            s_i2c.last_result = (uint16_t)ESP_ERR_INVALID_STATE;
        } else {
            (void)scan_locked(NULL, 0, NULL);
            s_i2c.scanning = false;
        }
        xSemaphoreGive(s_i2c.lock);
    }
}

/* ---- Transfers ---- */

/* One transfer against one address: the device is added at the rate in force, the
 * transfer runs, and the device is removed again. The caller holds s_i2c.lock. tx is
 * the write buffer (for the _REG ops it already carries the register address); rx and
 * rx_len describe the read. The chunk records the payload the wire saw: the written
 * bytes for the write ops, the bytes read for the read ops. */
static esp_err_t run_transfer(uint8_t op, uint8_t addr, const uint8_t *tx, size_t tx_len,
                              uint8_t *rx, size_t rx_len)
{
    const i2c_device_config_t dev_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = s_i2c.rate_hz,
        .scl_wait_us = 0, /* The driver default: stretches as the device allows. */
    };
    i2c_master_dev_handle_t dev = NULL;
    esp_err_t err = i2c_master_bus_add_device(s_i2c.bus, &dev_config, &dev);
    const uint8_t *payload = tx;
    size_t payload_len = tx_len;
    if (err == ESP_OK) {
        switch (op) {
        case APP_I2C_OP_WRITE:
        case APP_I2C_OP_WRITE_REG:
            err = i2c_master_transmit(dev, tx, tx_len, XFER_TIMEOUT_MS);
            break;
        case APP_I2C_OP_READ:
            err = i2c_master_receive(dev, rx, rx_len, XFER_TIMEOUT_MS);
            payload = rx;
            payload_len = err == ESP_OK ? rx_len : 0;
            break;
        default: /* APP_I2C_OP_READ_REG: the register address goes out, then the read,
                  * in one repeated start. */
            err = i2c_master_transmit_receive(dev, tx, tx_len, rx, rx_len, XFER_TIMEOUT_MS);
            payload = rx;
            payload_len = err == ESP_OK ? rx_len : 0;
            break;
        }
        (void)i2c_master_bus_rm_device(dev);
    }
    record_op(op, addr, (uint16_t)err, payload, payload_len);
    s_i2c.last_result = (uint16_t)err;
    return err;
}

/* The four public transfers share this shape: validate the arguments, then lock, check
 * the bus and run. A down bus is ESP_ERR_INVALID_STATE; nothing is recorded. */

/* The register address goes on the wire little-endian: 8-bit width takes the low
 * byte, 16-bit width takes both. app_i2c_reg_valid() refuses reg > 0xFF at 8-bit
 * width, so the low byte is never a silent truncation. */
static size_t reg_bytes(uint16_t reg, uint16_t reg_width, uint8_t out[2])
{
    out[0] = (uint8_t)reg;
    if (reg_width == 16) {
        out[1] = (uint8_t)(reg >> 8);
        return 2;
    }
    return 1;
}

esp_err_t app_i2c_write(uint8_t addr, const uint8_t *data, size_t len)
{
    if (data == NULL || !app_i2c_addr_valid(addr) || len < 1 || len > APP_I2C_MAX_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_i2c.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_i2c.lock, portMAX_DELAY);
    const esp_err_t err = s_i2c.bus != NULL
                          ? run_transfer(APP_I2C_OP_WRITE, addr, data, len, NULL, 0)
                          : ESP_ERR_INVALID_STATE;
    xSemaphoreGive(s_i2c.lock);
    return err;
}

esp_err_t app_i2c_read(uint8_t addr, uint8_t *out, size_t len)
{
    if (out == NULL || !app_i2c_addr_valid(addr) || len < 1 || len > APP_I2C_MAX_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_i2c.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_i2c.lock, portMAX_DELAY);
    const esp_err_t err = s_i2c.bus != NULL
                          ? run_transfer(APP_I2C_OP_READ, addr, NULL, 0, out, len)
                          : ESP_ERR_INVALID_STATE;
    xSemaphoreGive(s_i2c.lock);
    return err;
}

esp_err_t app_i2c_write_reg(uint8_t addr, uint16_t reg, uint16_t reg_width,
                            const uint8_t *data, size_t len)
{
    if (data == NULL || !app_i2c_xfer_valid(addr, len, reg_width) ||
            !app_i2c_reg_valid(reg, reg_width)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_i2c.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t reg_wire[2];
    const size_t reg_len = reg_bytes(reg, reg_width, reg_wire);
    uint8_t frame[2 + APP_I2C_MAX_LEN];
    memcpy(frame, reg_wire, reg_len);
    memcpy(frame + reg_len, data, len);
    xSemaphoreTake(s_i2c.lock, portMAX_DELAY);
    const esp_err_t err = s_i2c.bus != NULL
                          ? run_transfer(APP_I2C_OP_WRITE_REG, addr, frame, reg_len + len,
                                         NULL, 0)
                          : ESP_ERR_INVALID_STATE;
    xSemaphoreGive(s_i2c.lock);
    return err;
}

esp_err_t app_i2c_read_reg(uint8_t addr, uint16_t reg, uint16_t reg_width,
                           uint8_t *out, size_t len)
{
    if (out == NULL || !app_i2c_xfer_valid(addr, len, reg_width) ||
            !app_i2c_reg_valid(reg, reg_width)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_i2c.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t reg_wire[2];
    const size_t reg_len = reg_bytes(reg, reg_width, reg_wire);
    xSemaphoreTake(s_i2c.lock, portMAX_DELAY);
    const esp_err_t err = s_i2c.bus != NULL
                          ? run_transfer(APP_I2C_OP_READ_REG, addr, reg_wire, reg_len, out, len)
                          : ESP_ERR_INVALID_STATE;
    xSemaphoreGive(s_i2c.lock);
    return err;
}

esp_err_t app_i2c_transfer(const app_i2c_transfer_t *request)
{
    if (request == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    switch (request->op) {
    case APP_I2C_OP_WRITE:
        return app_i2c_write(request->addr, request->data, request->len);
    case APP_I2C_OP_READ:
        if (request->out == NULL || request->len > request->out_cap) {
            return ESP_ERR_INVALID_ARG;
        }
        return app_i2c_read(request->addr, request->out, request->len);
    case APP_I2C_OP_WRITE_REG:
        return app_i2c_write_reg(request->addr, request->reg, request->reg_width,
                                 request->data, request->len);
    case APP_I2C_OP_READ_REG:
        return app_i2c_read_reg(request->addr, request->reg, request->reg_width,
                                request->out, request->len);
    default:
        return ESP_ERR_NOT_FOUND; /* A scan is not a transfer; the scene has its own port. */
    }
}

/* ---- Lifecycle ---- */

esp_err_t app_i2c_setup(app_record_handle_t record)
{
    if (s_i2c.lock != NULL) {
        return ESP_ERR_INVALID_STATE; /* Already set up. */
    }
    s_i2c.lock = xSemaphoreCreateMutex();
    s_i2c.scan_queue = xQueueCreate(1, sizeof(int));
    if (s_i2c.lock == NULL || s_i2c.scan_queue == NULL) {
        vSemaphoreDelete(s_i2c.lock);
        vQueueDelete(s_i2c.scan_queue);
        s_i2c.lock = NULL;
        s_i2c.scan_queue = NULL;
        return ESP_ERR_NO_MEM;
    }
    s_i2c.record = record;
    s_i2c.rate_hz = APP_I2C_RATE_DEFAULT_HZ;
    if (xTaskCreate(scan_task, "app_i2c_scan", SCAN_TASK_STACK, NULL, SCAN_TASK_PRIORITY,
                    &s_i2c.scan_task) != pdPASS) {
        vSemaphoreDelete(s_i2c.lock);
        vQueueDelete(s_i2c.scan_queue);
        s_i2c.lock = NULL;
        s_i2c.scan_queue = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t app_i2c_start(void)
{
    if (s_i2c.lock == NULL) {
        return ESP_ERR_INVALID_STATE; /* setup() has not run. */
    }
    xSemaphoreTake(s_i2c.lock, portMAX_DELAY);
    if (s_i2c.bus != NULL) {
        xSemaphoreGive(s_i2c.lock);
        return ESP_OK; /* Already up; the web server may have granted the pins first. */
    }
    if (!app_pins_is_running(APP_PIN_TOOL_I2C)) {
        /* The device scene takes the grant itself; a refused start (another tool is
         * pending, or the pins are taken) leaves everything untouched. I2C owns pins
         * 0/1, which no other tool maps, so a confirmation cannot arise here. */
        if (app_pins_start(APP_PIN_TOOL_I2C, NULL, 0, NULL) != APP_PINS_START_OK) {
            xSemaphoreGive(s_i2c.lock);
            return ESP_ERR_INVALID_STATE;
        }
        s_i2c.pins_owned = true;
    }
    const esp_err_t err = bus_up();
    if (err != ESP_OK) {
        if (s_i2c.pins_owned) {
            s_i2c.pins_owned = false;
            (void)app_pins_stop(APP_PIN_TOOL_I2C);
        }
        xSemaphoreGive(s_i2c.lock);
        return err;
    }
    s_i2c.last_result = 0;
    xSemaphoreGive(s_i2c.lock);
    return ESP_OK;
}

esp_err_t app_i2c_stop(void)
{
    if (s_i2c.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_i2c.lock, portMAX_DELAY);
    if (s_i2c.bus == NULL) {
        xSemaphoreGive(s_i2c.lock);
        return ESP_OK; /* Already down; a repeated stop is not an error. */
    }
    (void)i2c_del_master_bus(s_i2c.bus);
    s_i2c.bus = NULL;
    s_i2c.scanning = false; /* A queued scan finds the bus down and gives up. */
    if (s_i2c.pins_owned) {
        s_i2c.pins_owned = false;
        (void)app_pins_stop(APP_PIN_TOOL_I2C);
    }
    xSemaphoreGive(s_i2c.lock);
    return ESP_OK;
}

esp_err_t app_i2c_set_rate(uint32_t hz)
{
    if (hz < APP_I2C_RATE_MIN_HZ || hz > APP_I2C_RATE_MAX_HZ) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_i2c.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_i2c.lock, portMAX_DELAY);
    s_i2c.rate_hz = hz; /* The rate lives in the per-transfer device config. */
    xSemaphoreGive(s_i2c.lock);
    return ESP_OK;
}

esp_err_t app_i2c_scan(app_i2c_scan_hit_t *out, size_t cap, size_t *n)
{
    if (s_i2c.lock == NULL || (out == NULL && cap != 0) || n == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_i2c.lock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (s_i2c.bus != NULL) {
        s_i2c.scanning = true; /* The scene shows the same "scanning" state. */
        err = scan_locked(out, cap, n);
        s_i2c.scanning = false;
    }
    xSemaphoreGive(s_i2c.lock);
    return err;
}

esp_err_t app_i2c_scan_request(void)
{
    if (s_i2c.lock == NULL || s_i2c.scan_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_i2c.lock, portMAX_DELAY);
    if (s_i2c.bus == NULL || s_i2c.scanning) {
        xSemaphoreGive(s_i2c.lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_i2c.scanning = true;
    xSemaphoreGive(s_i2c.lock);
    const int request = 1;
    (void)xQueueOverwrite(s_i2c.scan_queue, &request); /* Always succeeds. */
    return ESP_OK;
}

void app_i2c_snapshot(app_i2c_state_t *out)
{
    if (out == NULL) {
        return;
    }
    if (s_i2c.lock == NULL) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_i2c.lock, portMAX_DELAY);
    out->running = s_i2c.bus != NULL;
    out->rate_hz = s_i2c.rate_hz;
    out->last_result = s_i2c.last_result;
    out->scanning = s_i2c.scanning;
    out->nhits = s_i2c.nhits;
    memcpy(out->hits, s_i2c.hits, sizeof(s_i2c.hits));
    xSemaphoreGive(s_i2c.lock);
}
