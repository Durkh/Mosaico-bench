// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_record.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_I2C_RATE_DEFAULT_HZ 100000u /* The rate in force at start. */
#define APP_I2C_RATE_MIN_HZ     100000u
#define APP_I2C_RATE_MAX_HZ     400000u
#define APP_I2C_MAX_LEN         255u    /* Bytes per transfer payload. */
#define APP_I2C_SCAN_MAX_HITS   16      /* Hits the snapshot keeps; a scan finds more. */

/* Record op codes. app_record_tools.h renders them; the 8-byte wire header is
 * app_tool_op_t (op, addr LE, len LE, result LE, pad). */
#define APP_I2C_OP_WRITE     1
#define APP_I2C_OP_READ      2
#define APP_I2C_OP_WRITE_REG 3
#define APP_I2C_OP_READ_REG  4
#define APP_I2C_OP_SCAN      5

typedef struct {
    uint8_t addr;
} app_i2c_scan_hit_t;

/* One queued transfer, as the device scene's port contract carries it. `data`/`len`
 * are the bytes to write or the number of bytes to read; `out`/`out_cap` receive a
 * read and `out_len` reports how many arrived. `reg`/`reg_width` matter only for
 * the _REG ops; the raw ops ignore them (pass 8). */
typedef struct {
    uint8_t op;         /* APP_I2C_OP_WRITE/READ/WRITE_REG/READ_REG, never SCAN. */
    uint8_t addr;       /* 7-bit target address. */
    uint16_t reg;       /* Register address; an 8-bit width takes its low byte. */
    uint16_t reg_width; /* 8 or 16. */
    const uint8_t *data;
    size_t len;
    uint8_t *out;
    size_t out_cap;
    size_t out_len; /* Filled: bytes read. */
} app_i2c_transfer_t;

typedef struct {
    bool running;           /* The bus is up and the pins are held. */
    uint32_t rate_hz;       /* The rate in force for the next transfer. */
    uint16_t last_result;   /* esp_err of the last recorded op; 0 = ok. */
    bool scanning;          /* A queued scan is running or waiting to run. */
    size_t nhits;           /* Addresses the latest scan ACKed; may exceed the array. */
    app_i2c_scan_hit_t hits[APP_I2C_SCAN_MAX_HITS]; /* The first hits, in probe order. */
} app_i2c_state_t;

/* Ownership, threading, recording and pin rules are in the component README. */

/* Once at boot, before any start. `record` is borrowed; NULL records nothing.
 * Creates the scan worker task, which lives until reboot. */
esp_err_t app_i2c_setup(app_record_handle_t record);

/* Brings the bus up on GPIO0/1, the V1.2 dedicated I2C peripheral. Takes the {0,1}
 * pin grant itself when nobody holds it yet (the web server grants first, then
 * calls start). ESP_ERR_INVALID_STATE when the grant is refused or the bus fails. */
esp_err_t app_i2c_start(void);
/* Brings the bus down and releases the grant when start took it. ESP_OK when idle. */
esp_err_t app_i2c_stop(void);

/* APP_I2C_RATE_MIN_HZ..APP_I2C_RATE_MAX_HZ; ESP_ERR_INVALID_ARG outside. Applies to
 * the next transfer; no bus re-creation is needed. */
esp_err_t app_i2c_set_rate(uint32_t hz);

/* Synchronous scan of 0x03..0x77 in probe order, for the web tool task: fills up to
 * cap hits and records one scan chunk (count byte + one-byte addresses). NAK or
 * timeout on an address simply means no hit. ESP_ERR_INVALID_STATE when the bus is
 * down; it holds the bus for the whole scan (tens of ms at most on a healthy bus). */
esp_err_t app_i2c_scan(app_i2c_scan_hit_t *out, size_t cap, size_t *n);
/* Queues the same scan for the device scene and returns at once; the results arrive
 * through app_i2c_snapshot(). ESP_ERR_INVALID_STATE when the bus is down or a scan
 * is already queued or running. */
esp_err_t app_i2c_scan_request(void);

/* Transfers. Each validates its arguments, records one chunk (op header + payload,
 * the result code included) and returns the driver error: a NAK or a timeout is an
 * error, never thrown. len is 1..APP_I2C_MAX_LEN; reg_width is 8 or 16 and the
 * register address (0..0xFFFF) goes on the wire little-endian; an 8-bit width
 * takes the low byte and refuses a register above 0xFF instead of truncating.
 * Register ops use a repeated start. */
esp_err_t app_i2c_write(uint8_t addr, const uint8_t *data, size_t len);
esp_err_t app_i2c_read(uint8_t addr, uint8_t *out, size_t len);
esp_err_t app_i2c_write_reg(uint8_t addr, uint16_t reg, uint16_t reg_width,
                            const uint8_t *data, size_t len);
esp_err_t app_i2c_read_reg(uint8_t addr, uint16_t reg, uint16_t reg_width,
                           uint8_t *out, size_t len);
/* Runs one app_i2c_transfer_t (the device scene's port): the same validation and
 * recording as the four calls above. ESP_ERR_NOT_FOUND for an op outside the four. */
esp_err_t app_i2c_transfer(const app_i2c_transfer_t *request);

/* Copies the current state; safe from any task, including the UI loop. */
void app_i2c_snapshot(app_i2c_state_t *out);

#ifdef __cplusplus
}
#endif
