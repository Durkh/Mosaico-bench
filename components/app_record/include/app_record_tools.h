// SPDX-License-Identifier: Apache-2.0
/* Chunk codec and export renderers for the stage-2 tool record sources
 * (APP_RECORD_SRC_I2C/SPI/ADC/PWM in app_record.h). Portable pure C: no ESP-IDF
 * types beyond the esp_err codes of the return contracts, builds unchanged on
 * the host (tests/host/test_record_tools.c).
 *
 * Wire format: every multi-byte integer is little-endian. Producers (app_i2c,
 * app_spi, app_adc, app_signal) and consumers (the /api/download renderers,
 * host tools) must agree on the layouts pinned here. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- I2C/SPI operation chunk header --- */

/* The 8-byte header at the start of an I2C or SPI record entry; the payload
 * bytes the operation moved follow it. */
typedef struct {
    uint8_t op;     /* Operation; see the tables below. */
    uint16_t addr;  /* Device address (I2C) or operation address (SPI). */
    uint16_t len;   /* Payload bytes that follow the header, per producer. */
    uint16_t result; /* esp_err_t code; 0 = ok, else the error. Little-endian
                        u16 on the wire; a non-zero result is rendered by
                        app_record_render_text in lower-case hex without a 0x
                        prefix ("failed (err 105)" is result 0x105). */
    uint8_t pad[1]; /* Always zero on the wire; not copied by encode. */
} app_tool_op_t;

/* I2C op values: 1 write, 2 read, 3 write_reg, 4 read_reg, 5 scan.
 * For write_reg/read_reg the first payload byte is the register address and
 * the rest is data; the renderers show all payload bytes uniformly.
 * For scan the payload is a count byte followed by that many one-byte
 * 7-bit addresses; the header addr/len are then producer-defined and the
 * renderers ignore them. */
/* SPI op values: 1 jedec, 2 read, 3 program, 4 erase_sector, 5 erase_chip,
 * 6 verify, 7 raw. The jedec payload is the 3 ID bytes (EF 40 18 ...). Other
 * ops carry the moved data after the header when there is any (read, raw).
 * op.addr is 16 bits: a producer whose address needs more bits (SPI flash)
 * must carry the full address in the payload; the renderers show op.addr as
 * it is stored. */

/* Writes op to out[0..8): op, addr LE, len LE, result LE, then one zero pad
 * byte. The pad of the struct is ignored. */
void app_tool_op_encode(const app_tool_op_t *op, uint8_t out[8]);
/* Reads in[0..8) into out. False when the pad byte is not zero, which marks
 * a corrupt chunk; no other input is rejected. */
bool app_tool_op_decode(const uint8_t in[8], app_tool_op_t *out);

/* --- ADC capture chunk header --- */

/* The 8-byte header at the start of a time-series record entry: samples
 * follow as u16 LE, channel-major planes (all samples of channel 0, then
 * channel 1, ...). One CSV row is one sample per channel; the number of rows
 * is (entry len - 8) / (2 * channels). A trailing partial row is invalid.
 * The reserved[2] of the struct is not part of the wire format; encode
 * ignores it. */
typedef struct {
    uint32_t rate_hz;      /* Samples per second per channel. */
    uint8_t channels;      /* 1..255; 0 is invalid. */
    uint8_t trigger_edge;  /* 0 rising, 1 falling. */
    uint16_t trigger_level;
    uint8_t reserved[2];
} app_adc_capture_header_t;

/* Writes h to out[0..8): rate LE, channels, trigger_edge, trigger_level LE. */
void app_adc_capture_header_encode(const app_adc_capture_header_t *h, uint8_t out[8]);

/* --- Export renderers (used by /api/download) --- */

/* One line of human-readable text for an IN entry of a tool source.
 *
 * kind EVENT passes the payload through as text (events are UTF-8). Other
 * kinds render by source:
 *   I2C  "i2c write 0x50 (2 bytes) ok: 41 42" / "... failed (err 105)"
 *        "i2c scan: 3 devices: 0x3C 0x50 0x68" (or "1 device", "0 devices")
 *   SPI  "spi jedec: ef4018" / "spi erase_sector 0x0 ok" /
 *        "... failed (err 105)"; other ops append ": 41 42" (upper case)
 *        when payload bytes follow the header.
 *   ADC  "adc capture 100000 Hz 2 ch 500 samples trigger rising 1800"
 *   PWM  "pwm 10000 Hz duty 50.0%" — payload is freq u32 LE in Hz plus
 *        duty u16 LE in tenths of a percent (500 = 50.0%, 1000 = 100.0%);
 *        printed with one decimal, no floating point.
 * Errors print the result as lower-case hex without a 0x prefix ("failed
 * (err 105)" is result 0x105) and carry no data dump. Addresses print as
 * 0x%x; scan addresses as 0x%02X; data bytes as space-separated 0x%02X.
 *
 * A payload too short or malformed for its source renders "<source> invalid"
 * ("i2c invalid", "spi invalid", "adc invalid", "pwm invalid"); an unknown
 * source renders the empty string.
 *
 * Truncation: with cap > 0 the output is always NUL-terminated within cap and
 * cut at cap - 1 characters (mid-line); with cap == 0 nothing is written.
 * The function returns void; callers that must not lose data check the length
 * they need (the raw download holds the full bytes). */
void app_record_render_text(uint8_t source, uint8_t kind, const uint8_t *payload, size_t len,
                            char *out, size_t cap);

/* One ADC capture chunk as CSV: the comment lines
 *   "# rate <rate_hz>\n# trigger level <level> <rising|falling>\n"
 * then one row per sample " <index>,<ch0>,<ch1>,...\n" with the 0-based row
 * index first and the channel samples as decimal u16, channel-major planes
 * interleaved back into rows. There is no column header row; the first column
 * is the row index (sample n is n * 1e6/rate_hz microseconds into the
 * capture).
 *
 * Returns the bytes written, NUL-terminated when cap is larger. On failure
 * nothing is written and the return is (size_t)ESP_ERR_INVALID_SIZE when cap
 * is too small, or (size_t)ESP_ERR_INVALID_ARG when the chunk is malformed
 * (len < 8, zero channels, edge > 1 or a trailing partial row). A valid
 * render can in theory be exactly 258 or 260 bytes long, which a caller
 * cannot tell from those codes; producers keep chunks whole so this does not
 * arise in practice. */
size_t app_record_render_csv(const uint8_t *payload, size_t len, char *out, size_t cap);

/* Renders one ADC capture chunk like app_record_render_csv, but numbers the
 * rows from first_row and leaves out the two comment lines when with_header
 * is false. The CSV download uses this to stitch a capture that the producer
 * recorded as several chunks (app_adc slices a long capture into one entry
 * per chunk) into one table: the first chunk carries the header and row 0,
 * later chunks continue the indices. The return value and every failure
 * behave exactly as in app_record_render_csv. */
size_t app_record_render_csv_at(const uint8_t *payload, size_t len, uint32_t first_row,
                                bool with_header, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
