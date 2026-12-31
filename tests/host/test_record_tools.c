// SPDX-License-Identifier: Apache-2.0
/* The tool record chunk codec and export renderers: the wire layouts, the text
 * lines and the CSV of an ADC capture, pinned exactly as app_record_tools.h
 * documents them. */
#include <string.h>

#include "app_record.h"
#include "app_record_tools.h"
#include "test_util.h"

/* --- Helpers --- */

static void put_op(uint8_t *payload, uint8_t op, uint16_t addr, uint16_t len, uint16_t result)
{
    const app_tool_op_t header = { .op = op, .addr = addr, .len = len, .result = result };
    app_tool_op_encode(&header, payload);
}

static void put_u16le(uint8_t *out, uint16_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
}

static void put_u32le(uint8_t *out, uint32_t value)
{
    put_u16le(out, (uint16_t)value);
    put_u16le(out + 2, (uint16_t)(value >> 16));
}

static void render(char *out, size_t cap, uint8_t source, uint8_t kind,
                   const uint8_t *payload, size_t len)
{
    app_record_render_text(source, kind, payload, len, out, cap);
}

/* The capture of the CSV and ADC-text tests: two channels, samples 1800 and
 * 1801 on ch0, 1810 and 1809 on ch1, channel-major planes after the header. */
static void put_capture(uint8_t *payload, uint32_t rate, uint8_t channels, uint8_t edge,
                        uint16_t level)
{
    const app_adc_capture_header_t header = {
        .rate_hz = rate, .channels = channels, .trigger_edge = edge, .trigger_level = level,
    };
    app_adc_capture_header_encode(&header, payload);
    put_u16le(payload + 8, 1800);  /* ch0 sample 0 */
    put_u16le(payload + 10, 1801); /* ch0 sample 1 */
    put_u16le(payload + 12, 1810); /* ch1 sample 0 */
    put_u16le(payload + 14, 1809); /* ch1 sample 1 */
}

/* --- Codec --- */

static void test_op_roundtrip(void)
{
    const app_tool_op_t op = { .op = 3, .addr = 0x50, .len = 2, .result = 0 };
    uint8_t wire[8];
    app_tool_op_encode(&op, wire);
    static const uint8_t expected[8] = { 3, 0x50, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00 };
    CHECK(memcmp(wire, expected, sizeof(wire)) == 0); /* Little-endian addr and len. */

    app_tool_op_t back;
    CHECK(app_tool_op_decode(wire, &back));
    CHECK(back.op == 3 && back.addr == 0x50 && back.len == 2 && back.result == 0);
    CHECK(back.pad[0] == 0);

    const app_tool_op_t wide = { .op = 7, .addr = 0xFFFF, .len = 700, .result = 0xA5 };
    app_tool_op_encode(&wide, wire);
    CHECK(wire[3] == 0xBC && wire[4] == 0x02); /* 700 = 0x02BC, little-endian. */
    CHECK(app_tool_op_decode(wire, &back));
    CHECK(back.op == 7 && back.addr == 0xFFFF && back.len == 700 && back.result == 0xA5);

    wire[7] = 0xFF; /* A corrupt chunk is refused: the pad is the last byte. */
    CHECK(!app_tool_op_decode(wire, &back));
}

/* The result is a u16, so an ESP error code such as ESP_ERR_INVALID_ARG
 * (0x105) fits the field; it travels LE at offset 5 and renders as hex
 * without the 0x prefix. */
static void test_op_result_u16(void)
{
    const app_tool_op_t op = { .op = 4, .addr = 0, .len = 0, .result = 0x105 };
    uint8_t wire[8];
    app_tool_op_encode(&op, wire);
    CHECK(wire[5] == 0x05 && wire[6] == 0x01); /* 0x105 little-endian. */
    CHECK(wire[7] == 0);                       /* One pad byte at the end. */

    app_tool_op_t back;
    CHECK(app_tool_op_decode(wire, &back));
    CHECK(back.op == 4 && back.result == 0x105 && back.pad[0] == 0);

    char text[64];
    render(text, sizeof(text), APP_RECORD_SRC_SPI, APP_RECORD_KIND_IN, wire, sizeof(wire));
    /* The pinned tail "failed (err 105)": hex, no 0x prefix, no data dump. */
    CHECK(strcmp(text, "spi erase_sector 0x0 failed (err 105)") == 0);
}

static void test_adc_header_bytes(void)
{
    uint8_t wire[8];
    const app_adc_capture_header_t header = {
        .rate_hz = 100000, .channels = 2, .trigger_edge = 0, .trigger_level = 1800,
        .reserved = { 0xAA, 0xBB }, /* Not part of the wire format. */
    };
    app_adc_capture_header_encode(&header, wire);
    static const uint8_t expected[8] = {
        0xA0, 0x86, 0x01, 0x00, /* rate 100000 LE */
        0x02,                   /* channels */
        0x00,                   /* rising */
        0x08, 0x07,             /* level 1800 LE */
    };
    CHECK(memcmp(wire, expected, sizeof(wire)) == 0);
}

/* --- Text --- */

static void test_text_i2c_write(void)
{
    uint8_t payload[10];
    put_op(payload, 1, 0x50, 2, 0);
    payload[8] = 'A';
    payload[9] = 'B';
    char text[64];
    render(text, sizeof(text), APP_RECORD_SRC_I2C, APP_RECORD_KIND_IN, payload, sizeof(payload));
    CHECK(strcmp(text, "i2c write 0x50 (2 bytes) ok: 41 42") == 0);
}

static void test_text_i2c_error(void)
{
    uint8_t payload[10];
    put_op(payload, 1, 0x50, 2, 0x105); /* ESP_ERR_INVALID_ARG fits the u16 result. */
    payload[8] = 'A';
    payload[9] = 'B';
    char text[64];
    render(text, sizeof(text), APP_RECORD_SRC_I2C, APP_RECORD_KIND_IN, payload, sizeof(payload));
    CHECK(strcmp(text, "i2c write 0x50 (2 bytes) failed (err 105)") == 0);
}

static void test_text_i2c_scan(void)
{
    uint8_t payload[12];
    put_op(payload, 5, 0, 4, 0); /* The renderer ignores addr/len for a scan. */
    payload[8] = 3;
    payload[9] = 0x3C;
    payload[10] = 0x50;
    payload[11] = 0x68;
    char text[64];
    render(text, sizeof(text), APP_RECORD_SRC_I2C, APP_RECORD_KIND_IN, payload, sizeof(payload));
    CHECK(strcmp(text, "i2c scan: 3 devices: 0x3C 0x50 0x68") == 0);
}

static void test_text_scan_counts(void)
{
    uint8_t payload[16];
    char text[64];
    put_op(payload, 5, 0, 2, 0);
    payload[8] = 1;
    payload[9] = 0x50;
    render(text, sizeof(text), APP_RECORD_SRC_I2C, APP_RECORD_KIND_IN, payload, 10);
    CHECK(strcmp(text, "i2c scan: 1 device: 0x50") == 0);
    put_op(payload, 5, 0, 1, 0);
    payload[8] = 0;
    render(text, sizeof(text), APP_RECORD_SRC_I2C, APP_RECORD_KIND_IN, payload, 9);
    CHECK(strcmp(text, "i2c scan: 0 devices") == 0);
}

static void test_text_spi_jedec(void)
{
    uint8_t payload[11];
    put_op(payload, 1, 0, 3, 0);
    payload[8] = 0xEF;
    payload[9] = 0x40;
    payload[10] = 0x18;
    char text[64];
    render(text, sizeof(text), APP_RECORD_SRC_SPI, APP_RECORD_KIND_IN, payload, sizeof(payload));
    CHECK(strcmp(text, "spi jedec: ef4018") == 0);
}

static void test_text_spi_error(void)
{
    uint8_t payload[8];
    char text[64];
    put_op(payload, 4, 0, 0, 0);
    render(text, sizeof(text), APP_RECORD_SRC_SPI, APP_RECORD_KIND_IN, payload, sizeof(payload));
    CHECK(strcmp(text, "spi erase_sector 0x0 ok") == 0);
    put_op(payload, 4, 0, 0, 0x105); /* Result 0x105, printed as hex "105". */
    render(text, sizeof(text), APP_RECORD_SRC_SPI, APP_RECORD_KIND_IN, payload, sizeof(payload));
    CHECK(strcmp(text, "spi erase_sector 0x0 failed (err 105)") == 0);
}

static void test_text_spi_read(void)
{
    uint8_t payload[10];
    put_op(payload, 2, 0x1000, 2, 0);
    payload[8] = 0x41;
    payload[9] = 0x42;
    char text[64];
    render(text, sizeof(text), APP_RECORD_SRC_SPI, APP_RECORD_KIND_IN, payload, sizeof(payload));
    CHECK(strcmp(text, "spi read 0x1000 ok: 41 42") == 0);
}

static void test_text_adc_event(void)
{
    static const uint8_t note[] = "capture done 1000 samples";
    char text[64];
    render(text, sizeof(text), APP_RECORD_SRC_ADC, APP_RECORD_KIND_EVENT,
           note, sizeof(note) - 1);
    CHECK(strcmp(text, "capture done 1000 samples") == 0);
}

static void test_text_adc_capture(void)
{
    uint8_t payload[8 + 8];
    put_capture(payload, 100000, 2, 0, 1800);
    char text[96];
    render(text, sizeof(text), APP_RECORD_SRC_ADC, APP_RECORD_KIND_IN, payload, sizeof(payload));
    CHECK(strcmp(text, "adc capture 100000 Hz 2 ch 2 samples trigger rising 1800") == 0);
}

static void test_text_pwm(void)
{
    uint8_t payload[6];
    char text[64];
    put_u32le(payload, 10000);
    put_u16le(payload + 4, 500); /* Tenths of a percent: 500 = 50.0%. */
    render(text, sizeof(text), APP_RECORD_SRC_PWM, APP_RECORD_KIND_IN, payload, sizeof(payload));
    CHECK(strcmp(text, "pwm 10000 Hz duty 50.0%") == 0);
    put_u32le(payload, 1000);
    put_u16le(payload + 4, 0);
    render(text, sizeof(text), APP_RECORD_SRC_PWM, APP_RECORD_KIND_IN, payload, sizeof(payload));
    CHECK(strcmp(text, "pwm 1000 Hz duty 0.0%") == 0);
    put_u16le(payload + 4, 999);
    render(text, sizeof(text), APP_RECORD_SRC_PWM, APP_RECORD_KIND_IN, payload, sizeof(payload));
    CHECK(strcmp(text, "pwm 1000 Hz duty 99.9%") == 0);
    put_u16le(payload + 4, 1000);
    render(text, sizeof(text), APP_RECORD_SRC_PWM, APP_RECORD_KIND_IN, payload, sizeof(payload));
    CHECK(strcmp(text, "pwm 1000 Hz duty 100.0%") == 0);
}

static void test_text_malformed(void)
{
    static const uint8_t any[16] = { 0 };
    char text[64];
    render(text, sizeof(text), APP_RECORD_SRC_PWM, APP_RECORD_KIND_IN, any, 5);
    CHECK(strcmp(text, "pwm invalid") == 0);
    render(text, sizeof(text), APP_RECORD_SRC_I2C, APP_RECORD_KIND_IN, any, 7);
    CHECK(strcmp(text, "i2c invalid") == 0);
    uint8_t payload[10] = { 0 };
    put_op(payload, 0, 0, 0, 0); /* An unknown op. */
    render(text, sizeof(text), APP_RECORD_SRC_I2C, APP_RECORD_KIND_IN, payload, sizeof(payload));
    CHECK(strcmp(text, "i2c invalid") == 0);
    uint8_t adc[8];
    const app_adc_capture_header_t zero = { .rate_hz = 1, .channels = 0, .trigger_level = 0 };
    app_adc_capture_header_encode(&zero, adc);
    render(text, sizeof(text), APP_RECORD_SRC_ADC, APP_RECORD_KIND_IN, adc, sizeof(adc));
    CHECK(strcmp(text, "adc invalid") == 0);
    render(text, sizeof(text), 9, APP_RECORD_KIND_IN, any, sizeof(any)); /* Unknown source. */
    CHECK(strcmp(text, "") == 0);
    char keep[4] = { 'a', 'b', 'c', 'd' };
    render(keep, 0, APP_RECORD_SRC_PWM, APP_RECORD_KIND_IN, any, sizeof(any));
    CHECK(memcmp(keep, "abcd", 4) == 0); /* cap 0 writes nothing. */
}

static void test_text_truncation(void)
{
    uint8_t payload[6];
    put_u32le(payload, 10000);
    put_u16le(payload + 4, 500);
    char text[8];
    render(text, sizeof(text), APP_RECORD_SRC_PWM, APP_RECORD_KIND_IN, payload, sizeof(payload));
    CHECK(strlen(text) == 7);                /* NUL-terminated within cap ... */
    CHECK(text[7] == '\0');
    CHECK(strncmp(text, "pwm 100", 7) == 0); /* ... and cut mid-line. */

    static const uint8_t note[] = "capture done 1000 samples";
    char small[5];
    render(small, sizeof(small), APP_RECORD_SRC_ADC, APP_RECORD_KIND_EVENT,
           note, sizeof(note) - 1);
    CHECK(strcmp(small, "capt") == 0);
    CHECK(small[4] == '\0');
}

/* --- CSV --- */

static void test_csv_capture(void)
{
    uint8_t payload[8 + 8];
    put_capture(payload, 100000, 2, 0, 1800);
    static const char expected[] =
        "# rate 100000\n"
        "# trigger level 1800 rising\n"
        "0,1800,1810\n"
        "1,1801,1809\n";
    char out[128];
    const size_t written = app_record_render_csv(payload, sizeof(payload), out, sizeof(out));
    CHECK(written == strlen(expected));
    CHECK(memcmp(out, expected, written) == 0);
    CHECK(out[written] == '\0'); /* NUL-terminated when cap has room. */
}

/* The CSV download stitches a capture the producer recorded as several
 * slices: a later slice continues the row indices and leaves out the comment
 * lines. with_header is independent of the offset. */
static void test_csv_at_offset(void)
{
    uint8_t payload[8 + 8];
    put_capture(payload, 100000, 2, 0, 1800);
    static const char expected[] = "2,1800,1810\n3,1801,1809\n";
    char out[128];
    const size_t written = app_record_render_csv_at(payload, sizeof(payload), 2, false, out,
                                                    sizeof(out));
    CHECK(written == strlen(expected));
    CHECK(memcmp(out, expected, written) == 0);
    CHECK(out[written] == '\0');

    static const char with_header[] =
        "# rate 100000\n"
        "# trigger level 1800 rising\n"
        "2,1800,1810\n"
        "3,1801,1809\n";
    CHECK(app_record_render_csv_at(payload, sizeof(payload), 2, true, out, sizeof(out)) ==
          strlen(with_header));
    CHECK(memcmp(out, with_header, strlen(with_header)) == 0);
}

static void test_csv_undersized(void)
{
    uint8_t payload[8 + 8];
    put_capture(payload, 100000, 2, 0, 1800);
    static const char expected[] =
        "# rate 100000\n"
        "# trigger level 1800 rising\n"
        "0,1800,1810\n"
        "1,1801,1809\n";
    const size_t needed = strlen(expected);

    char out[128];
    memset(out, 'x', sizeof(out));
    CHECK(app_record_render_csv(payload, sizeof(payload), out, needed - 1) ==
          (size_t)ESP_ERR_INVALID_SIZE);
    for (size_t i = 0; i < sizeof(out); i++) {
        CHECK(out[i] == 'x'); /* Nothing is written on failure. */
    }

    char tight[96];
    CHECK(app_record_render_csv(payload, sizeof(payload), tight, needed) == needed);
    CHECK(memcmp(tight, expected, needed) == 0); /* An exact cap fits. */
    char roomy[128];
    CHECK(app_record_render_csv(payload, sizeof(payload), roomy, sizeof(roomy)) == needed);
    CHECK(roomy[needed] == '\0');
}

static void test_csv_malformed(void)
{
    uint8_t payload[16] = { 0 };
    char out[128];
    CHECK(app_record_render_csv(payload, 7, out, sizeof(out)) == (size_t)ESP_ERR_INVALID_ARG);
    const app_adc_capture_header_t zero = { .rate_hz = 1000, .channels = 0, .trigger_level = 0 };
    app_adc_capture_header_encode(&zero, payload);
    CHECK(app_record_render_csv(payload, 8 + 4, out, sizeof(out)) == (size_t)ESP_ERR_INVALID_ARG);
    const app_adc_capture_header_t edge = {
        .rate_hz = 1000, .channels = 1, .trigger_edge = 2, .trigger_level = 0,
    };
    app_adc_capture_header_encode(&edge, payload);
    CHECK(app_record_render_csv(payload, 8 + 2, out, sizeof(out)) == (size_t)ESP_ERR_INVALID_ARG);
    const app_adc_capture_header_t two = {
        .rate_hz = 1000, .channels = 2, .trigger_edge = 1, .trigger_level = 1800,
    };
    app_adc_capture_header_encode(&two, payload);
    /* Two channels need four bytes a row; nine leave a partial one. */
    CHECK(app_record_render_csv(payload, 8 + 9, out, sizeof(out)) == (size_t)ESP_ERR_INVALID_ARG);
}

int main(void)
{
    RUN_TEST(test_op_roundtrip);
    RUN_TEST(test_op_result_u16);
    RUN_TEST(test_adc_header_bytes);
    RUN_TEST(test_text_i2c_write);
    RUN_TEST(test_text_i2c_error);
    RUN_TEST(test_text_i2c_scan);
    RUN_TEST(test_text_scan_counts);
    RUN_TEST(test_text_spi_jedec);
    RUN_TEST(test_text_spi_error);
    RUN_TEST(test_text_spi_read);
    RUN_TEST(test_text_adc_event);
    RUN_TEST(test_text_adc_capture);
    RUN_TEST(test_text_pwm);
    RUN_TEST(test_text_malformed);
    RUN_TEST(test_text_truncation);
    RUN_TEST(test_csv_capture);
    RUN_TEST(test_csv_at_offset);
    RUN_TEST(test_csv_undersized);
    RUN_TEST(test_csv_malformed);
    return 0;
}
