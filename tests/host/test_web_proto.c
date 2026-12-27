// SPDX-License-Identifier: Apache-2.0
#include <string.h>

#include "app_web_proto.h"
#include "test_util.h"

typedef struct {
    char text[64 * 1024];
    size_t len;
} output_t;

static output_t s_output;

static void collect(void *ctx, const void *data, size_t len)
{
    output_t *output = ctx;
    CHECK(output->len + len < sizeof(output->text));
    memcpy(output->text + output->len, data, len);
    output->len += len;
    output->text[output->len] = '\0';
}

static void add_entry(app_web_text_t *text, uint8_t kind, uint8_t flags, int64_t time_us,
                      const char *payload)
{
    const app_record_entry_t entry = {
        .time_us = time_us, .len = (uint16_t)strlen(payload), .kind = kind, .flags = flags,
        .source = kind == APP_RECORD_KIND_IN ? APP_RECORD_SRC_UART : APP_RECORD_SRC_SYSTEM,
    };
    app_web_text_entry(text, &entry, (const uint8_t *)payload, collect, &s_output);
}

static bool parse(const char *text, app_web_message_t *message)
{
    return app_web_parse_message(text, strlen(text), message);
}

static void check_rejected(const char *text)
{
    app_web_message_t message;
    if (parse(text, &message)) {
        fprintf(stderr, "accepted: %.80s\n", text);
        CHECK(!"message must be rejected");
    }
}

static void test_entry_bytes(void)
{
    static const uint8_t expected[] = {
        0x01, 0x01, 0x00, 0x01, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
        0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x68, 0x69,
    };
    const app_record_entry_t entry = {
        .source = 1, .kind = 0, .flags = 1, .next = 0x0102030405060708, .time_us = 5, .len = 2,
    };
    uint8_t out[APP_WEB_ENTRY_HEADER + 2];
    app_web_encode_entry(&entry, out);
    memcpy(out + APP_WEB_ENTRY_HEADER, "hi", 2);
    CHECK(sizeof(out) == sizeof(expected) && memcmp(out, expected, sizeof(out)) == 0);
}

static void test_frame_header(void)
{
    uint8_t out[APP_WEB_FRAME_HEADER];
    CHECK(app_web_encode_frame(APP_WEB_OP_TEXT, 125, out) == 2);
    CHECK(out[0] == 0x81 && out[1] == 125);
    CHECK(app_web_encode_frame(APP_WEB_OP_BINARY, 126, out) == 4);
    CHECK(out[0] == 0x82 && out[1] == 126 && out[2] == 0 && out[3] == 126);
    CHECK(app_web_encode_frame(APP_WEB_OP_BINARY, 1044, out) == 4);
    CHECK(out[2] == 0x04 && out[3] == 0x14);
    CHECK(app_web_encode_frame(APP_WEB_OP_CLOSE, 0, out) == 2);
    CHECK(out[0] == 0x88 && out[1] == 0);
}

static void test_parse_open(void)
{
    app_web_message_t message;
    CHECK(parse("{\"t\":\"open\",\"boot\":\"0123456789abcdef\",\"cursor\":9007199254740992}",
                &message));
    CHECK(message.type == APP_WEB_MSG_OPEN);
    CHECK(strcmp(message.boot, "0123456789abcdef") == 0);
    CHECK(message.cursor == 9007199254740992u);
    CHECK(parse(" {\"t\":\"open\",\"boot\":\"\",\"cursor\":0}\n", &message));
    CHECK(message.boot[0] == '\0' && message.cursor == 0);
}

/* proto is optional: absent means 1; anything above the server's version is refused. */
static void test_parse_open_proto(void)
{
    app_web_message_t message;
    CHECK(parse("{\"t\":\"open\",\"proto\":2,\"boot\":\"\",\"cursor\":0}", &message));
    CHECK(message.type == APP_WEB_MSG_OPEN && message.proto == 2);
    CHECK(parse("{\"t\":\"open\",\"boot\":\"\",\"cursor\":0}", &message));
    CHECK(message.proto == 1);
    CHECK(parse("{\"t\":\"open\",\"proto\":1,\"boot\":\"\",\"cursor\":0}", &message));
    CHECK(message.proto == 1);
    check_rejected("{\"t\":\"open\",\"proto\":3,\"boot\":\"\",\"cursor\":0}");
    check_rejected("{\"t\":\"open\",\"proto\":0,\"boot\":\"\",\"cursor\":0}");
    check_rejected("{\"t\":\"open\",\"proto\":\"2\",\"boot\":\"\",\"cursor\":0}");
    check_rejected("{\"t\":\"open\",\"proto\":2.5,\"boot\":\"\",\"cursor\":0}");
    check_rejected("{\"t\":\"open\",\"proto\":-1,\"boot\":\"\",\"cursor\":0}");
}

static void test_parse_tool(void)
{
    app_web_message_t message;
    CHECK(parse("{\"t\":\"tool\",\"tool\":\"i2c\",\"cmd\":\"scan\"}", &message));
    CHECK(message.type == APP_WEB_MSG_TOOL && message.tool == APP_PIN_TOOL_I2C);
    CHECK(strcmp(message.cmd, "scan") == 0 && message.args[0] == '\0');
    CHECK(parse("{\"t\":\"tool\",\"tool\":\"spi\",\"cmd\":\"read\",\"args\":{\"addr\":80}}",
                &message));
    CHECK(message.tool == APP_PIN_TOOL_SPI && strcmp(message.cmd, "read") == 0);
    CHECK(strstr(message.args, "\"addr\":80") != NULL);
    CHECK(parse("{\"t\":\"tool\",\"tool\":\"adc\",\"cmd\":\"arm\",\"args\":[1,2]}", &message));
    CHECK(message.tool == APP_PIN_TOOL_ADC && message.args[0] == '[');
    check_rejected("{\"t\":\"tool\",\"tool\":\"uart\",\"cmd\":\"start\"}");
    check_rejected("{\"t\":\"tool\",\"tool\":\"nope\",\"cmd\":\"start\"}");
    check_rejected("{\"t\":\"tool\",\"cmd\":\"scan\"}");
    check_rejected("{\"t\":\"tool\",\"tool\":\"i2c\"}");
    check_rejected("{\"t\":\"tool\",\"tool\":\"i2c\",\"cmd\":\"\"}");
    check_rejected("{\"t\":\"tool\",\"tool\":\"i2c\",\"cmd\":\"0123456789abcdefg\"}");
    check_rejected("{\"t\":\"tool\",\"tool\":\"i2c\",\"cmd\":\"scan\",\"args\":5}");
    check_rejected("{\"t\":\"tool\",\"tool\":\"i2c\",\"cmd\":\"scan\",\"args\":{\"a\":{\"b\":1}}}");
    check_rejected("{\"t\":\"tool\",\"tool\":\"i2c\",\"cmd\":\"x\",\"junk\":[1]}");
}

static void test_parse_confirm(void)
{
    app_web_message_t message;
    static const uint8_t id[4] = {0xab, 0x12, 0xcd, 0x34};
    CHECK(parse("{\"t\":\"confirm\",\"id\":\"ab12cd34\",\"accept\":true}", &message));
    CHECK(message.type == APP_WEB_MSG_CONFIRM && message.accept);
    CHECK(memcmp(message.confirm_id, id, sizeof(id)) == 0);
    CHECK(parse("{\"t\":\"confirm\",\"id\":\"AB12CD34\",\"accept\":false}", &message));
    CHECK(!message.accept && memcmp(message.confirm_id, id, sizeof(id)) == 0);
    check_rejected("{\"t\":\"confirm\",\"id\":\"ab12cd3\",\"accept\":true}");
    check_rejected("{\"t\":\"confirm\",\"id\":\"ab12cd345\",\"accept\":true}");
    check_rejected("{\"t\":\"confirm\",\"id\":\"ab12cd3g\",\"accept\":true}");
    check_rejected("{\"t\":\"confirm\",\"id\":12345678,\"accept\":true}");
    check_rejected("{\"t\":\"confirm\",\"accept\":true}");
    check_rejected("{\"t\":\"confirm\",\"id\":\"ab12cd34\"}");
    check_rejected("{\"t\":\"confirm\",\"id\":\"ab12cd34\",\"accept\":\"yes\"}");
}

static void test_parse_commands(void)
{
    app_web_message_t message;
    CHECK(parse("{\"t\":\"set\",\"baud\":115200,\"data\":8,\"parity\":\"N\",\"stop\":1}", &message));
    CHECK(message.type == APP_WEB_MSG_SET);
    CHECK(message.settings.baud == 115200 && message.settings.data_bits == 8);
    CHECK(message.settings.parity == 'N' && message.settings.stop_bits == 1);
    CHECK(parse("{\"t\":\"break\"}", &message) && message.type == APP_WEB_MSG_BREAK);
    CHECK(parse("{\"t\":\"clear\"}", &message) && message.type == APP_WEB_MSG_CLEAR);
}

static void test_parse_needs_no_terminator(void)
{
    static const char text[] = "{\"t\":\"break\"}garbage";
    app_web_message_t message;
    CHECK(app_web_parse_message(text, strlen("{\"t\":\"break\"}"), &message));
    CHECK(!app_web_parse_message(text, strlen(text), &message));
}

static void test_reject_malformed(void)
{
    static const char complete[] = "{\"t\":\"open\",\"boot\":\"\",\"cursor\":12}";
    app_web_message_t message;
    for (size_t len = 0; len < strlen(complete); len++) {
        CHECK(!app_web_parse_message(complete, len, &message));
    }
    check_rejected("null");
    check_rejected("\"open\"");
    check_rejected("{}");
    check_rejected("{\"t\":1}");
    check_rejected("{\"t\":\"reboot\"}");
    check_rejected("{\"t\":\"break\"}{");
    check_rejected("{\"t\":\"break\",\"x\":{}}");
    check_rejected("{\"t\":\"break\",\"x\":[1]}");
}

static void test_reject_values(void)
{
    check_rejected("{\"t\":\"set\",\"baud\":1.5,\"data\":8,\"parity\":\"N\",\"stop\":1}");
    check_rejected("{\"t\":\"set\",\"baud\":\"115200\",\"data\":8,\"parity\":\"N\",\"stop\":1}");
    check_rejected("{\"t\":\"set\",\"baud\":4294967296,\"data\":8,\"parity\":\"N\",\"stop\":1}");
    check_rejected("{\"t\":\"set\",\"baud\":1e400,\"data\":8,\"parity\":\"N\",\"stop\":1}");
    check_rejected("{\"t\":\"set\",\"baud\":9600,\"data\":264,\"parity\":\"N\",\"stop\":1}");
    check_rejected("{\"t\":\"set\",\"baud\":9600,\"data\":8,\"parity\":\"NN\",\"stop\":1}");
    check_rejected("{\"t\":\"set\",\"baud\":9600,\"data\":8,\"parity\":\"\",\"stop\":1}");
    check_rejected("{\"t\":\"set\",\"baud\":9600,\"data\":8,\"parity\":\"N\"}");
    check_rejected("{\"t\":\"open\",\"boot\":\"\",\"cursor\":-1}");
    check_rejected("{\"t\":\"open\",\"boot\":\"\",\"cursor\":9007199254740994}");
    check_rejected("{\"t\":\"open\",\"boot\":\"0123456789abcdef0\",\"cursor\":0}");
    check_rejected("{\"t\":\"open\",\"cursor\":0}");
    check_rejected("{\"t\":\"open\",\"boot\":\"\"}");
}

static void test_reject_oversize(void)
{
    static char text[2048 + 1];
    static const char message[] = "{\"t\":\"break\"}";
    memset(text, ' ', sizeof(text) - 1);
    memcpy(text, message, strlen(message));
    app_web_message_t out;
    CHECK(app_web_parse_message(text, APP_WEB_MAX_TEXT, &out));
    CHECK(!app_web_parse_message(text, APP_WEB_MAX_TEXT + 1, &out));
    CHECK(!app_web_parse_message(text, 2048, &out));
}

/* The JSON parser recurses per level: deep input must never reach it. */
static void test_reject_nesting(void)
{
    char text[APP_WEB_MAX_TEXT + 1];
    memset(text, '[', APP_WEB_MAX_TEXT);
    text[APP_WEB_MAX_TEXT] = '\0';
    check_rejected(text);
    for (size_t i = 0; i + 5 <= APP_WEB_MAX_TEXT; i += 5) {
        memcpy(text + i, "{\"a\":", 5);
    }
    check_rejected(text);
}

static void test_parse_login(void)
{
    static const char good[] = "{\"pin\":\"000042\"}";
    char pin[APP_WEB_PIN_SIZE];
    CHECK(app_web_parse_login(good, strlen(good), pin) && strcmp(pin, "000042") == 0);
    CHECK(!app_web_parse_login(good, strlen(good) - 1, pin));
    CHECK(!app_web_parse_login("{\"pin\":42}", 10, pin));
    CHECK(!app_web_parse_login("{}", 2, pin));
    static const char longer[] = "{\"pin\":\"0000421\"}";
    CHECK(app_web_parse_login(longer, strlen(longer), pin) && pin[0] == '\0');
    char oversize[APP_WEB_MAX_LOGIN + 1];
    memset(oversize, ' ', sizeof(oversize));
    memcpy(oversize, good, strlen(good));
    CHECK(app_web_parse_login(oversize, APP_WEB_MAX_LOGIN, pin));
    CHECK(!app_web_parse_login(oversize, APP_WEB_MAX_LOGIN + 1, pin));
}

static void test_server_messages(void)
{
    char out[APP_WEB_JSON_SIZE];
    CHECK(app_web_format_hello("0123456789abcdef", true, 5000000000, out) == strlen(out));
    CHECK(strcmp(out, "{\"t\":\"hello\",\"boot\":\"0123456789abcdef\",\"proto\":2,"
                 "\"resumed\":true,\"head\":5000000000}") == 0);
    app_web_format_hello("0123456789abcdef", false, 0, out);
    CHECK(strstr(out, "\"proto\":2,\"resumed\":false,\"head\":0}"));

    const app_web_status_t status = {
        .settings = { 115200, 8, 'N', 1 },
        .uart = { .rx_bytes = 5000000000, .tx_bytes = 2, .overruns = 3, .line_errors = 4 },
        .dropped = 5, .viewers = 1,
    };
    CHECK(app_web_format_status(&status, out) == strlen(out));
    CHECK(strcmp(out, "{\"t\":\"status\",\"baud\":115200,\"data\":8,\"parity\":\"N\",\"stop\":1,"
                 "\"rx\":5000000000,\"tx\":2,\"overruns\":3,\"line_errors\":4,"
                 "\"dropped\":5,\"viewers\":1,\"tools\":[]}") == 0);
}

/* The tools array comes from an app_pins snapshot: a running UART and I2C, a
 * degraded ADC and two idle tools. */
static void test_status_tools(void)
{
    const app_web_status_t status = {
        .settings = { 115200, 8, 'N', 1 },
        .uart = { .rx_bytes = 0, .tx_bytes = 0, .overruns = 0, .line_errors = 0 },
        .dropped = 0, .viewers = 2, .ntools = APP_PIN_TOOL_COUNT,
        .tools = {
            [APP_PIN_TOOL_UART] = {
                .tool = APP_PIN_TOOL_UART, .running = true, .pins = { 10, 11 }, .npins = 2,
            },
            [APP_PIN_TOOL_I2C] = {
                .tool = APP_PIN_TOOL_I2C, .running = true, .pins = { 0, 1 }, .npins = 2,
            },
            [APP_PIN_TOOL_SPI] = { .tool = APP_PIN_TOOL_SPI },
            [APP_PIN_TOOL_ADC] = {
                .tool = APP_PIN_TOOL_ADC, .running = true, .degraded = true,
                .pins = { 46, 47 }, .npins = 2,
            },
            [APP_PIN_TOOL_PWM] = { .tool = APP_PIN_TOOL_PWM },
        },
    };
    char out[APP_WEB_JSON_SIZE];
    CHECK(app_web_format_status(&status, out) == strlen(out));
    CHECK(strcmp(out, "{\"t\":\"status\",\"baud\":115200,\"data\":8,\"parity\":\"N\",\"stop\":1,"
                 "\"rx\":0,\"tx\":0,\"overruns\":0,\"line_errors\":0,\"dropped\":0,"
                 "\"viewers\":2,\"tools\":["
                 "{\"tool\":\"uart\",\"running\":true,\"pins\":[10,11],\"degraded\":false},"
                 "{\"tool\":\"i2c\",\"running\":true,\"pins\":[0,1],\"degraded\":false},"
                 "{\"tool\":\"spi\",\"running\":false,\"pins\":[],\"degraded\":false},"
                 "{\"tool\":\"adc\",\"running\":true,\"pins\":[46,47],\"degraded\":true},"
                 "{\"tool\":\"pwm\",\"running\":false,\"pins\":[],\"degraded\":false}]}") == 0);
}

static void test_format_confirm(void)
{
    static const uint8_t id[4] = {0xab, 0x12, 0xcd, 0x34};
    const app_pins_conflict_t conflicts[1] = {
        { .tool = APP_PIN_TOOL_ADC, .pins = { 48, 53 }, .npins = 2 },
    };
    char out[APP_WEB_JSON_SIZE];
    CHECK(app_web_format_confirm(id, APP_PIN_TOOL_SPI, conflicts, 1, out) == strlen(out));
    CHECK(strcmp(out, "{\"t\":\"confirm\",\"id\":\"ab12cd34\",\"tool\":\"spi\",\"pins\":[48,53],"
                 "\"text\":\"GPIO48/53 are used by ADC. Remove anything wired to them, then "
                 "confirm.\"}") == 0);
    /* Two holders name every pin and every tool, in conflict order. */
    const app_pins_conflict_t two[2] = {
        { .tool = APP_PIN_TOOL_ADC, .pins = { 48, 53 }, .npins = 2 },
        { .tool = APP_PIN_TOOL_I2C, .pins = { 0 }, .npins = 1 },
    };
    app_web_format_confirm(id, APP_PIN_TOOL_SPI, two, 2, out);
    CHECK(strstr(out, "\"pins\":[48,53,0]") != NULL);
    CHECK(strstr(out, "GPIO48/53/0 are used by ADC, I2C.") != NULL);
}

static void test_format_tool_result(void)
{
    char out[APP_WEB_JSON_SIZE];
    CHECK(app_web_format_tool_result("i2c", "scan", true, "{\"addrs\":[60,80]}", NULL, 0,
                                     out) == strlen(out));
    CHECK(strcmp(out, "{\"t\":\"tool_result\",\"tool\":\"i2c\",\"cmd\":\"scan\",\"ok\":true,"
                 "\"data\":{\"addrs\":[60,80]}}") == 0);
    /* No data: the field is null. */
    CHECK(app_web_format_tool_result("i2c", "scan", true, "", NULL, 0, out) == strlen(out));
    CHECK(strcmp(out, "{\"t\":\"tool_result\",\"tool\":\"i2c\",\"cmd\":\"scan\",\"ok\":true,"
                 "\"data\":null}") == 0);
    CHECK(app_web_format_tool_result("i2c", "scan", false, NULL, "bad_request", 0,
                                     out) == strlen(out));
    CHECK(strcmp(out, "{\"t\":\"tool_result\",\"tool\":\"i2c\",\"cmd\":\"scan\",\"ok\":false,"
                 "\"error\":\"bad_request\"}") == 0);
    CHECK(app_web_format_tool_result("spi", "start", false, NULL, "refused", 0, out) ==
          strlen(out));
    CHECK(strcmp(out, "{\"t\":\"tool_result\",\"tool\":\"spi\",\"cmd\":\"start\",\"ok\":false,"
                 "\"error\":\"refused\"}") == 0);
    /* A handler error carries its esp_err code as hex without a prefix, as the
     * record op headers do. */
    CHECK(app_web_format_tool_result("i2c", "write", false, NULL, "tool", 0x105, out) ==
          strlen(out));
    CHECK(strcmp(out, "{\"t\":\"tool_result\",\"tool\":\"i2c\",\"cmd\":\"write\",\"ok\":false,"
                 "\"error\":\"tool\",\"code\":\"105\"}") == 0);
}

static void test_format_tool_event(void)
{
    char out[APP_WEB_JSON_SIZE];
    CHECK(app_web_format_tool_event("adc", "capture done", out) == strlen(out));
    CHECK(strcmp(out, "{\"t\":\"tool_event\",\"tool\":\"adc\",\"text\":\"capture done\"}") == 0);
}

/* A capture chunk is u8 type=3, u16le seq, then the opaque payload; it travels
 * inside an ordinary binary frame and reads back the same. */
static void test_capture_chunk(void)
{
    static const uint8_t payload[] = { 0x34, 0x12, 0x00, 0x80, 0x01 };
    uint8_t chunk[3 + sizeof(payload)];
    CHECK(app_web_encode_capture_chunk(7, payload, sizeof(payload), chunk) ==
          3 + sizeof(payload));
    CHECK(chunk[0] == APP_WEB_BIN_CAPTURE && chunk[0] == 3);
    CHECK(chunk[1] == 7 && chunk[2] == 0); /* u16le seq */
    CHECK(memcmp(chunk + 3, payload, sizeof(payload)) == 0);

    uint8_t frame[APP_WEB_FRAME_HEADER + 3 + sizeof(payload)];
    const size_t header = app_web_encode_frame(APP_WEB_OP_BINARY, sizeof(chunk), frame);
    memcpy(frame + header, chunk, sizeof(chunk));
    CHECK(header == 2 && frame[0] == 0x82 && frame[1] == 3 + sizeof(payload));
    CHECK(frame[header] == 3 && frame[header + 1] == 7);
    CHECK(memcmp(frame + header + 3, payload, sizeof(payload)) == 0);

    /* The sequence number crosses the byte boundary little-endian. */
    CHECK(app_web_encode_capture_chunk(0x0100, payload, sizeof(payload), chunk) ==
          3 + sizeof(payload));
    CHECK(chunk[1] == 0x00 && chunk[2] == 0x01);
}

static void test_longest_status_fits(void)
{
    app_web_status_t status;
    memset(&status, 0xff, sizeof(status));
    status.settings.parity = 'N';
    for (size_t i = 0; i < APP_PIN_TOOL_COUNT; i++) {
        status.tools[i].running = false; /* A valid bool, and the longer word. */
        status.tools[i].degraded = false;
    }
    char out[APP_WEB_JSON_SIZE];
    CHECK(app_web_format_status(&status, out) == strlen(out));
    CHECK(out[strlen(out) - 1] == '}');
}

static void test_replies(void)
{
    static const char *const expected[] = {
        [APP_WEB_REPLY_SENT] = "{\"t\":\"sent\",\"n\":512}",
        [APP_WEB_REPLY_BUSY] = "{\"t\":\"busy\"}",
        [APP_WEB_REPLY_BAD_REQUEST] = "{\"t\":\"error\",\"code\":\"bad_request\"}",
        [APP_WEB_REPLY_BAD_SETTINGS] = "{\"t\":\"error\",\"code\":\"bad_settings\"}",
        [APP_WEB_REPLY_FULL] = "{\"t\":\"error\",\"code\":\"full\"}",
        [APP_WEB_REPLY_UART] = "{\"t\":\"error\",\"code\":\"uart\"}",
        [APP_WEB_REPLY_UART_SET] = "{\"t\":\"error\",\"code\":\"uart\",\"op\":\"set\"}",
        [APP_WEB_REPLY_UART_BREAK] = "{\"t\":\"error\",\"code\":\"uart\",\"op\":\"break\"}",
    };
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
        const app_web_reply_t reply = { .code = (app_web_reply_code_t)i, .sent = 512 };
        char out[APP_WEB_JSON_SIZE];
        CHECK(app_web_format_reply(&reply, out) == strlen(expected[i]));
        CHECK(strcmp(out, expected[i]) == 0);
    }
}

static void test_text_lines(void)
{
    app_web_text_t text = { 0 };
    s_output.len = 0;
    add_entry(&text, APP_RECORD_KIND_IN, 0, 412345, "abc");
    CHECK(strcmp(s_output.text, "[    0.412345] abc") == 0);

    text = (app_web_text_t) {
        0
    };
    s_output.len = 0;
    add_entry(&text, APP_RECORD_KIND_IN, 0, 1000000, "ab");
    add_entry(&text, APP_RECORD_KIND_IN, 0, 2000000, "c\nd");
    CHECK(strcmp(s_output.text, "[    1.000000] abc\n[    2.000000] d") == 0);
}

static void test_text_newline_at_end(void)
{
    app_web_text_t text = { 0 };
    s_output.len = 0;
    add_entry(&text, APP_RECORD_KIND_IN, 0, 1000000, "a\r\n");
    add_entry(&text, APP_RECORD_KIND_IN, 0, 2000000, "\nb");
    CHECK(strcmp(s_output.text,
                 "[    1.000000] a\r\n[    2.000000] \n[    2.000000] b") == 0);
}

static void test_text_events(void)
{
    app_web_text_t text = { 0 };
    s_output.len = 0;
    add_entry(&text, APP_RECORD_KIND_EVENT, 0, 1000000, "text");
    add_entry(&text, APP_RECORD_KIND_IN, 0, 2000000, "ab");
    add_entry(&text, APP_RECORD_KIND_EVENT, 0, 3000000, "break received");
    add_entry(&text, APP_RECORD_KIND_IN, 0, 4000000, "c");
    add_entry(&text, APP_RECORD_KIND_IN, APP_RECORD_FLAG_GAP, 5000000, "d");
    CHECK(strcmp(s_output.text,
                 "[    1.000000] -- text --\n"
                 "[    2.000000] ab\n"
                 "[    3.000000] -- break received --\n"
                 "[    4.000000] c\n"
                 "[    5.000000] -- earlier output was dropped --\n"
                 "[    5.000000] d") == 0);
}

int main(void)
{
    RUN_TEST(test_entry_bytes);
    RUN_TEST(test_frame_header);
    RUN_TEST(test_parse_open);
    RUN_TEST(test_parse_open_proto);
    RUN_TEST(test_parse_tool);
    RUN_TEST(test_parse_confirm);
    RUN_TEST(test_parse_commands);
    RUN_TEST(test_parse_needs_no_terminator);
    RUN_TEST(test_reject_malformed);
    RUN_TEST(test_reject_values);
    RUN_TEST(test_reject_oversize);
    RUN_TEST(test_reject_nesting);
    RUN_TEST(test_parse_login);
    RUN_TEST(test_server_messages);
    RUN_TEST(test_status_tools);
    RUN_TEST(test_format_confirm);
    RUN_TEST(test_format_tool_result);
    RUN_TEST(test_format_tool_event);
    RUN_TEST(test_capture_chunk);
    RUN_TEST(test_longest_status_fits);
    RUN_TEST(test_replies);
    RUN_TEST(test_text_lines);
    RUN_TEST(test_text_newline_at_end);
    RUN_TEST(test_text_events);
    return 0;
}
