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
    CHECK(strcmp(out, "{\"t\":\"hello\",\"boot\":\"0123456789abcdef\",\"resumed\":true,"
                 "\"head\":5000000000}") == 0);
    app_web_format_hello("0123456789abcdef", false, 0, out);
    CHECK(strstr(out, "\"resumed\":false,\"head\":0}"));

    const app_web_status_t status = {
        .settings = { 115200, 8, 'N', 1 },
        .uart = { .rx_bytes = 5000000000, .tx_bytes = 2, .overruns = 3, .line_errors = 4 },
        .dropped = 5, .viewers = 1,
    };
    CHECK(app_web_format_status(&status, out) == strlen(out));
    CHECK(strcmp(out, "{\"t\":\"status\",\"baud\":115200,\"data\":8,\"parity\":\"N\",\"stop\":1,"
                 "\"rx\":5000000000,\"tx\":2,\"overruns\":3,\"line_errors\":4,"
                 "\"dropped\":5,\"viewers\":1}") == 0);
}

static void test_longest_status_fits(void)
{
    app_web_status_t status;
    memset(&status, 0xff, sizeof(status));
    status.settings.parity = 'N';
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
    RUN_TEST(test_parse_commands);
    RUN_TEST(test_parse_needs_no_terminator);
    RUN_TEST(test_reject_malformed);
    RUN_TEST(test_reject_values);
    RUN_TEST(test_reject_oversize);
    RUN_TEST(test_reject_nesting);
    RUN_TEST(test_parse_login);
    RUN_TEST(test_server_messages);
    RUN_TEST(test_longest_status_fits);
    RUN_TEST(test_replies);
    RUN_TEST(test_text_lines);
    RUN_TEST(test_text_newline_at_end);
    RUN_TEST(test_text_events);
    return 0;
}
