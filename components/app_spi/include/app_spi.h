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

#define APP_SPI_CLOCK_DEFAULT_HZ 10000000u /* The clock in force at start. */
#define APP_SPI_CLOCK_MIN_HZ     100000u
#define APP_SPI_CLOCK_MAX_HZ     40000000u
#define APP_SPI_CLOCK_WARN_HZ    10000000u /* Above this the wiring warning is set. */

/* Data bytes per operation. One record entry is the 8-byte op header plus the
 * payload, and a payload is a 3-byte address plus the data, so the entry fits
 * APP_RECORD_MAX_PAYLOAD at 1013 data bytes. */
#define APP_SPI_MAX_LEN 1013u

/* Record op codes. app_record_tools.h renders them; the 8-byte wire header is
 * app_tool_op_t (op, addr LE, len LE, result LE, pad). */
#define APP_SPI_OP_JEDEC        1
#define APP_SPI_OP_READ         2
#define APP_SPI_OP_PROGRAM      3
#define APP_SPI_OP_ERASE_SECTOR 4
#define APP_SPI_OP_ERASE_CHIP   5
#define APP_SPI_OP_VERIFY       6
#define APP_SPI_OP_RAW          7

/* One transfer: a 24-bit flash address, a length, and the bytes. The raw escape
 * hatch and the program splitter both use it; `data` is the write direction only,
 * so a raw read goes through app_spi_read(). */
typedef struct {
    uint32_t addr;
    size_t len;
    const uint8_t *data;
} app_spi_xfer_t;

/* The erase_result value until a chip erase has finished; no esp_err is 0xFFFF. */
#define APP_SPI_ERASE_RESULT_NONE 0xFFFFu

typedef struct {
    bool running;         /* The bus is up and the pins are held. */
    uint32_t clock_hz;    /* The clock in force for the next transfer. */
    bool wiring_warning;  /* The clock is above APP_SPI_CLOCK_WARN_HZ. */
    bool have_jedec;      /* A JEDEC ID read has happened since boot. */
    uint8_t jedec[3];     /* The last JEDEC ID read. */
    uint16_t last_result; /* esp_err of the last recorded op; 0 = ok. */
    bool erasing;         /* A chip erase is running; the bus is held for its duration. */
    uint16_t erase_result; /* esp_err of the latest finished chip erase; NONE until one finishes. */
} app_spi_state_t;

/* Ownership, threading, recording and pin rules are in the component README. */

/* Once at boot, before any start. `record` is borrowed; NULL records nothing.
 * ESP_ERR_INVALID_STATE when already set up. */
esp_err_t app_spi_setup(app_record_handle_t record);

/* Brings the bus up on the bench SPI header (SCLK 55, MOSI 53, MISO 19, manual CS
 * 48). Takes the {55,53,19,48} pin grant itself when nobody holds it yet (the web
 * server grants first, then calls start). ESP_ERR_INVALID_STATE when the grant is
 * refused or the bus fails. */
esp_err_t app_spi_start(void);
/* Brings the bus down and releases the grant when start took it. ESP_OK when idle. */
esp_err_t app_spi_stop(void);

/* APP_SPI_CLOCK_MIN_HZ..APP_SPI_CLOCK_MAX_HZ; ESP_ERR_INVALID_ARG outside, and a
 * refused change leaves the state in force. Above APP_SPI_CLOCK_WARN_HZ the wiring
 * warning is set (the bench wiring is rated to 10 MHz); it clears when the clock
 * goes back at or under the limit. Applied by re-adding the device when the bus is
 * up. */
esp_err_t app_spi_set_clock(uint32_t hz);

/* Reads the three JEDEC ID bytes (one full-duplex 9F transaction) and records them;
 * the snapshot keeps them for the views. ESP_ERR_INVALID_STATE when the bus is down. */
esp_err_t app_spi_jedec(uint8_t out[3]);

/* Transfers. Each validates its arguments, records one chunk (op header plus a
 * 3-byte little-endian full address plus the moved data; the header's addr is only
 * 16 bits) and returns the driver error: nothing is thrown. len is 1..APP_SPI_MAX_LEN
 * and addr fits 24 bits. Program is explicit — it never erases first; writing over
 * set bits needs an erase before it. */
esp_err_t app_spi_read(uint32_t addr, uint8_t *out, size_t len);
esp_err_t app_spi_program(uint32_t addr, const uint8_t *data, size_t len);

/* Erases, then waits for the flash to leave the busy state before returning: a
 * sector erase is milliseconds, a chip erase can take minutes on a real part and
 * holds the bus for its whole duration. erase_chip(false) refuses with
 * ESP_ERR_INVALID_ARG; the UI layer passes the confirmation flag. The snapshot
 * reports `erasing` while a chip erase runs and `erase_result` once it
 * finishes, so a caller that must not block queues it on its own task and
 * polls the snapshot. */
esp_err_t app_spi_erase_sector(uint32_t addr);
esp_err_t app_spi_erase_chip(bool confirmed);

/* Reads `len` bytes at addr and compares them with `expect`. On a mismatch returns
 * ESP_ERR_INVALID_RESPONSE and reports the first differing offset in *first_bad
 * (may be NULL); on a full match *first_bad is len. The record carries the bytes
 * read either way. */
esp_err_t app_spi_verify(uint32_t addr, const uint8_t *expect, size_t len, uint32_t *first_bad);

/* Sends one frame verbatim (the escape hatch): `data` of 1..APP_SPI_MAX_LEN bytes
 * out, no read phase — a raw read goes through app_spi_read(). Recorded like any
 * other op. */
esp_err_t app_spi_raw(const app_spi_xfer_t *xfer);

/* Copies the current state; safe from any task, including the UI loop. */
void app_spi_snapshot(app_spi_state_t *out);

#ifdef __cplusplus
}
#endif
