// SPDX-License-Identifier: Apache-2.0
/* Chunk codec and export renderers for the tool record sources. The wire
 * layouts and output formats are pinned in app_record_tools.h and
 * tests/host/test_record_tools.c. Portable pure C: nothing but the esp_err
 * codes of the return contracts, so the same file runs on the host. */
#include "app_record_tools.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "app_record.h"
#include "esp_err.h"

/* --- Little-endian wire access --- */

static uint16_t get_u16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8));
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void put_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put_u32le(uint8_t *p, uint32_t v)
{
    put_u16le(p, (uint16_t)v);
    put_u16le(p + 2, (uint16_t)(v >> 16));
}

/* --- Codec --- */

void app_tool_op_encode(const app_tool_op_t *op, uint8_t out[8])
{
    out[0] = op->op;
    put_u16le(out + 1, op->addr);
    put_u16le(out + 3, op->len);
    put_u16le(out + 5, op->result); /* Result LE at 5..6; the pad at 7. */
    out[7] = 0; /* The pad is zero on the wire; the struct's pad is ignored. */
}

bool app_tool_op_decode(const uint8_t in[8], app_tool_op_t *out)
{
    if (in[7] != 0) {
        return false; /* A nonzero pad marks a corrupt chunk. */
    }
    out->op = in[0];
    out->addr = get_u16le(in + 1);
    out->len = get_u16le(in + 3);
    out->result = get_u16le(in + 5);
    out->pad[0] = 0;
    return true;
}

void app_adc_capture_header_encode(const app_adc_capture_header_t *h, uint8_t out[8])
{
    put_u32le(out, h->rate_hz);
    out[4] = h->channels;
    out[5] = h->trigger_edge;
    put_u16le(out + 6, h->trigger_level); /* reserved[2] is not on the wire. */
}

/* --- Text output: append with a NUL kept inside cap --- */

typedef struct {
    char *out;
    size_t cap; /* At least 1. */
    size_t used;
} text_out_t;

/* Invariant: used <= cap - 1, so out[used] = '\0' always fits. */
static void tx(text_out_t *t, const char *s, size_t n)
{
    const size_t room = t->cap - 1 - t->used;
    const size_t part = n < room ? n : room;
    memcpy(t->out + t->used, s, part);
    t->used += part;
    t->out[t->used] = '\0';
}

static void tx_str(text_out_t *t, const char *s)
{
    tx(t, s, strlen(s));
}

static void tx_u32(text_out_t *t, uint32_t v) /* Decimal, as pinned. */
{
    char digits[10]; /* At most 4294967295. */
    size_t n = 0;
    do {
        digits[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    while (n != 0) {
        tx(t, &digits[--n], 1);
    }
}

static const char HEX_UPPER[] = "0123456789ABCDEF";
static const char HEX_LOWER[] = "0123456789abcdef";

static void tx_byte(text_out_t *t, uint8_t v, const char digits[16])
{
    tx(t, &digits[v >> 4], 1);
    tx(t, &digits[v & 15], 1);
}

/* Lower-case hex, no 0x prefix, no leading zeros: 0x105 -> "105". */
static void tx_hex_digits(text_out_t *t, uint16_t v)
{
    char digits[4]; /* At most 0xFFFF. */
    size_t n = 0;
    do {
        digits[n++] = HEX_LOWER[v & 15];
        v >>= 4;
    } while (v != 0);
    while (n != 0) {
        tx(t, &digits[--n], 1);
    }
}

/* "0x50": hex without leading zeros, lower case; "0x0" for zero. */
static void tx_hex(text_out_t *t, uint16_t v)
{
    tx_str(t, "0x");
    tx_hex_digits(t, v);
}

static void tx_err(text_out_t *t, uint16_t result)
{
    tx_str(t, "failed (err ");
    tx_hex_digits(t, result); /* Lower-case hex, no 0x prefix: 0x105 -> "105". */
    tx_str(t, ")");
}

/* " 41 42": one space before each upper-case byte. */
static void tx_dump(text_out_t *t, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        tx(t, " ", 1);
        tx_byte(t, data[i], HEX_UPPER);
    }
}

/* --- Per-source text forms --- */

static const char *const I2C_OP_NAMES[] = {
    NULL, "write", "read", "write_reg", "read_reg", "scan",
};
static const char *const SPI_OP_NAMES[] = {
    NULL, "jedec", "read", "program", "erase_sector", "erase_chip", "verify", "raw",
};

static void render_i2c(text_out_t *t, const uint8_t *payload, size_t len)
{
    if (len < 8) {
        tx_str(t, "i2c invalid");
        return;
    }
    const uint8_t op = payload[0];
    const uint16_t result = get_u16le(payload + 5); /* Result LE at offset 5. */
    const uint8_t *const data = payload + 8;
    const size_t dlen = len - 8;
    if (op == 5) { /* scan: a count byte, then one-byte 7-bit addresses */
        if (result != 0) {
            tx_str(t, "i2c scan ");
            tx_err(t, result);
            return;
        }
        if (dlen < 1 || dlen < 1 + (size_t)data[0]) {
            tx_str(t, "i2c invalid");
            return;
        }
        const uint8_t count = data[0];
        tx_str(t, "i2c scan: ");
        tx_u32(t, count);
        tx_str(t, count == 1 ? " device" : " devices");
        if (count != 0) {
            tx_str(t, ":");
            for (uint8_t i = 0; i < count; i++) {
                tx_str(t, " 0x");
                tx_byte(t, data[1 + i], HEX_UPPER);
            }
        }
        return;
    }
    if (op < 1 || op > 4 || dlen < 1) {
        tx_str(t, "i2c invalid");
        return;
    }
    tx_str(t, "i2c ");
    tx_str(t, I2C_OP_NAMES[op]);
    tx_str(t, " ");
    tx_hex(t, get_u16le(payload + 1));
    tx_str(t, " (");
    tx_u32(t, (uint32_t)dlen);
    tx_str(t, " bytes) ");
    if (result != 0) {
        tx_err(t, result);
        return;
    }
    tx_str(t, "ok:");
    tx_dump(t, data, dlen);
}

static void render_spi(text_out_t *t, const uint8_t *payload, size_t len)
{
    if (len < 8) {
        tx_str(t, "spi invalid");
        return;
    }
    const uint8_t op = payload[0];
    const uint16_t result = get_u16le(payload + 5); /* Result LE at offset 5. */
    const uint8_t *const data = payload + 8;
    const size_t dlen = len - 8;
    if (op == 1) { /* jedec: the ID bytes, lower case and unspaced */
        if (result != 0) {
            tx_str(t, "spi jedec ");
            tx_err(t, result);
            return;
        }
        if (dlen < 1) {
            tx_str(t, "spi invalid");
            return;
        }
        tx_str(t, "spi jedec: ");
        for (size_t i = 0; i < dlen; i++) {
            tx_byte(t, data[i], HEX_LOWER);
        }
        return;
    }
    if (op < 2 || op > 7) {
        tx_str(t, "spi invalid");
        return;
    }
    tx_str(t, "spi ");
    tx_str(t, SPI_OP_NAMES[op]);
    tx_str(t, " ");
    tx_hex(t, get_u16le(payload + 1));
    tx(t, " ", 1);
    if (result != 0) {
        tx_err(t, result);
        return;
    }
    tx_str(t, "ok");
    if (dlen != 0) {
        tx_str(t, ":");
        tx_dump(t, data, dlen);
    }
}

/* Reads the 8-byte capture header; false when the chunk is malformed. The
 * row size is channels * 2 bytes and the sample bytes must fill whole rows. */
static bool adc_header(const uint8_t *payload, size_t len, uint32_t *rate, uint8_t *channels,
                       uint8_t *edge, uint16_t *level, size_t *dlen)
{
    if (len < 8) {
        return false;
    }
    *rate = get_u32le(payload);
    *channels = payload[4];
    *edge = payload[5];
    *level = get_u16le(payload + 6);
    *dlen = len - 8;
    return *channels != 0 && *edge <= 1 && (*dlen % ((size_t) * channels * 2)) == 0;
}

static void render_adc(text_out_t *t, const uint8_t *payload, size_t len)
{
    uint32_t rate;
    uint8_t channels, edge;
    uint16_t level;
    size_t dlen;
    if (!adc_header(payload, len, &rate, &channels, &edge, &level, &dlen)) {
        tx_str(t, "adc invalid");
        return;
    }
    tx_str(t, "adc capture ");
    tx_u32(t, rate);
    tx_str(t, " Hz ");
    tx_u32(t, channels);
    tx_str(t, " ch ");
    tx_u32(t, (uint32_t)(dlen / ((size_t)channels * 2))); /* Rows, samples per channel. */
    tx_str(t, " samples trigger ");
    tx_str(t, edge == 0 ? "rising" : "falling");
    tx_str(t, " ");
    tx_u32(t, level);
}

static void render_pwm(text_out_t *t, const uint8_t *payload, size_t len)
{
    if (len < 6) {
        tx_str(t, "pwm invalid");
        return;
    }
    const uint32_t freq = get_u32le(payload);
    const uint16_t duty = get_u16le(payload + 4); /* Tenths of a percent. */
    tx_str(t, "pwm ");
    tx_u32(t, freq);
    tx_str(t, " Hz duty ");
    tx_u32(t, duty / 10); /* Integer: one decimal place, no floating point. */
    tx(t, ".", 1);
    tx_u32(t, duty % 10);
    tx(t, "%", 1);
}

void app_record_render_text(uint8_t source, uint8_t kind, const uint8_t *payload, size_t len,
                            char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return; /* With cap 0 there is not even room for a terminator. */
    }
    out[0] = '\0';
    text_out_t t = { .out = out, .cap = cap, .used = 0 };
    if (kind == APP_RECORD_KIND_EVENT) {
        if (len != 0) {
            tx(&t, (const char *)payload, len); /* Events are text: pass through. */
        }
        return;
    }
    switch (source) {
    case APP_RECORD_SRC_I2C:
        render_i2c(&t, payload, len);
        break;
    case APP_RECORD_SRC_SPI:
        render_spi(&t, payload, len);
        break;
    case APP_RECORD_SRC_ADC:
        render_adc(&t, payload, len);
        break;
    case APP_RECORD_SRC_PWM:
        render_pwm(&t, payload, len);
        break;
    default:
        break; /* SYSTEM and UART keep the plain rendering of the download. */
    }
}

/* --- CSV output: count first, then write, so failure writes nothing --- */

typedef struct {
    char *out; /* NULL while counting. */
    size_t cap;
    size_t used;
} csv_out_t;

/* The write pass only runs once cap was verified against the counted length,
 * so the clamp below never triggers. */
static void cx(csv_out_t *c, const char *s, size_t n)
{
    if (c->out != NULL) {
        const size_t room = c->cap - c->used;
        const size_t part = n < room ? n : room;
        memcpy(c->out + c->used, s, part);
    }
    c->used += n;
}

static void cx_str(csv_out_t *c, const char *s)
{
    cx(c, s, strlen(s));
}

static void cx_u32(csv_out_t *c, uint32_t v)
{
    char digits[10];
    size_t n = 0;
    do {
        digits[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    while (n != 0) {
        cx(c, &digits[--n], 1);
    }
}

/* Comment lines (unless with_header is false), then one row per sample: the
 * row index counting up from first_row, then the channel-major planes
 * interleaved back into rows. */
static void csv_body(csv_out_t *c, uint32_t rate, uint8_t channels, uint8_t edge,
                     uint16_t level, uint32_t first_row, bool with_header,
                     const uint8_t *data, size_t dlen)
{
    if (with_header) {
        cx_str(c, "# rate ");
        cx_u32(c, rate);
        cx(c, "\n", 1);
        cx_str(c, "# trigger level ");
        cx_u32(c, level);
        cx_str(c, edge == 0 ? " rising\n" : " falling\n");
    }
    const size_t rows = dlen / ((size_t)channels * 2); /* adc_header checked whole rows. */
    const size_t plane = rows * 2; /* Bytes of one channel's plane. */
    for (size_t row = 0; row < rows; row++) {
        cx_u32(c, first_row + (uint32_t)row);
        for (uint8_t ch = 0; ch < channels; ch++) {
            cx(c, ",", 1);
            cx_u32(c, get_u16le(data + (size_t)ch * plane + row * 2));
        }
        cx(c, "\n", 1);
    }
}

size_t app_record_render_csv_at(const uint8_t *payload, size_t len, uint32_t first_row,
                                bool with_header, char *out, size_t cap)
{
    uint32_t rate;
    uint8_t channels, edge;
    uint16_t level;
    size_t dlen;
    if (!adc_header(payload, len, &rate, &channels, &edge, &level, &dlen)) {
        return (size_t)ESP_ERR_INVALID_ARG;
    }
    csv_out_t counted = { .out = NULL, .cap = 0, .used = 0 };
    csv_body(&counted, rate, channels, edge, level, first_row, with_header, payload + 8, dlen);
    if (cap < counted.used) {
        return (size_t)ESP_ERR_INVALID_SIZE;
    }
    csv_out_t written = { .out = out, .cap = cap, .used = 0 };
    csv_body(&written, rate, channels, edge, level, first_row, with_header, payload + 8, dlen);
    if (cap > written.used) {
        out[written.used] = '\0';
    }
    return written.used;
}

size_t app_record_render_csv(const uint8_t *payload, size_t len, char *out, size_t cap)
{
    return app_record_render_csv_at(payload, len, 0, true, out, cap);
}
