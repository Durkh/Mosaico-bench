// SPDX-License-Identifier: Apache-2.0
#include <string.h>

#include "app_text.h"
#include "test_util.h"

#define COLS 10
#define ROWS 3
#define OSC_LIMIT 256

/* Feeds a string literal, embedded NUL bytes included. */
#define FEED(view, literal) feed(view, literal, sizeof(literal) - 1)

static app_text_handle_t create_view(void)
{
    app_text_handle_t view = NULL;
    CHECK(app_text_create(COLS, ROWS, &view) == ESP_OK);
    CHECK(view != NULL);
    return view;
}

static void feed(app_text_handle_t view, const char *data, size_t len)
{
    app_text_feed(view, (const uint8_t *)data, len);
}

static void feed_bytewise(app_text_handle_t view, const char *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        feed(view, data + i, 1);
    }
}

static void check_rows(app_text_handle_t view, const char *top, const char *middle,
                       const char *bottom)
{
    const char *const expected[ROWS] = { top, middle, bottom };
    for (uint16_t row = 0; row < ROWS; row++) {
        const char *actual = app_text_row(view, row);
        if (strcmp(actual, expected[row]) != 0) {
            fprintf(stderr, "row %u: expected \"%s\", got \"%s\"\n", (unsigned)row,
                    expected[row], actual);
            CHECK(!"row text");
        }
    }
}

/* Checks the rows after feeding whole, then again one byte at a time. */
static void check_feed(const char *data, size_t len, const char *top, const char *middle,
                       const char *bottom)
{
    app_text_handle_t view = create_view();
    feed(view, data, len);
    check_rows(view, top, middle, bottom);
    app_text_clear(view);
    feed_bytewise(view, data, len);
    check_rows(view, top, middle, bottom);
    app_text_destroy(&view);
}

#define CHECK_FEED(literal, top, middle, bottom) \
    check_feed(literal, sizeof(literal) - 1, top, middle, bottom)

static void test_lines(void)
{
    CHECK_FEED("a\r\nb", "a", "b", "");
    CHECK_FEED("a\nb", "a", "b", "");
    CHECK_FEED("1\n2\n3\n4", "2", "3", "4");
}

static void test_wrap(void)
{
    CHECK_FEED("0123456789AB", "0123456789", "AB", "");
    CHECK_FEED("0123456789\r\nx", "0123456789", "x", "");
    CHECK_FEED("0123456789\r\n\r\nx", "0123456789", "", "x");
    CHECK_FEED("0123456789\rAB", "AB23456789", "", ""); /* pragma: allowlist secret */
}

static void test_cursor_controls(void)
{
    CHECK_FEED("50%\r100%", "100%", "", "");
    CHECK_FEED("abc\b\bX", "aXc", "", "");
    CHECK_FEED("\b\ba", "a", "", "");
    CHECK_FEED("a\tb", "a       b", "", "");
    CHECK_FEED("abc\r\tX", "abc     X", "", "");
    CHECK_FEED("abcdefghi\r\tX", "abcdefghX", "", "");
    CHECK_FEED("a\t\tb", "a", "b", "");
}

static void test_escape_sequences(void)
{
    CHECK_FEED("\x1b[31mred\x1b[0m", "red", "", "");
    CHECK_FEED("\x1b]0;title\x07ok", "ok", "", "");
    CHECK_FEED("\x1b]0;t\x1b\\ok", "ok", "", "");
    CHECK_FEED("\x1b(Ba\x1b" "7b\x1b" "=c", "abc", "", "");
    CHECK_FEED("\x1b]0;t\x1b[1mok", "ok", "", "");
    CHECK_FEED("\x1b[3\x1b[1mok", "ok", "", "");
    CHECK_FEED("a\x1b[3\nmb", "a", "b", "");
    CHECK_FEED("\x1b[3\x18ok", "ok", "", "");
    CHECK_FEED("\x1b[\xc3\xa9x", "?x", "", "");
}

static void test_string_sequences(void)
{
    /* CAN and SUB are part of an OSC, unlike in other sequences. */
    CHECK_FEED("\x1b]0;t\x18t\x1at\x07ok", "ok", "", "");
    CHECK_FEED("\x1b[3\x1aok", "ok", "", "");
    /* DCS, APC and PM lose their introducer and terminator only. */
    CHECK_FEED("\x1bPq\x1b\\ok", "qok", "", "");
    CHECK_FEED("\x1b_a\x1b\\ok", "aok", "", "");
    CHECK_FEED("\x1b^p\x1b\\ok", "pok", "", "");
}

static void test_erase_to_end_of_line(void)
{
    CHECK_FEED("abc\b\x1b[K", "ab", "", ""); /* What a shell sends to delete a character. */
    CHECK_FEED("50% done\r100%\x1b[0K", "100%", "", "");
    CHECK_FEED("abc\r\x1b[2Kx", "xbc", "", "");
    CHECK_FEED("abc\r\x1b[1K\x1b[J\x1b[?K\x1b[00K\x1b[0;0K\x1b[ Kx", "xbc", "", "");
    CHECK_FEED("abc\r\x1b[1m\x1b[Kx", "x", "", ""); /* Parameters do not carry over. */
    CHECK_FEED("abc\b\b\x1b[Kd\r\n\x1b[Ke", "ad", "e", "");
    CHECK_FEED("ab\t\x1b[Kc", "ab      c", "", "");
    CHECK_FEED("0123456789\x1b[K", "0123456789", "", "");
}

static void check_osc(size_t payload_len, const char *expected)
{
    app_text_handle_t view = create_view();
    FEED(view, "\x1b]");
    for (size_t i = 0; i < payload_len; i++) {
        FEED(view, "t");
    }
    FEED(view, "\x07ok");
    check_rows(view, expected, "", "");
    app_text_destroy(&view);
}

static void test_osc_limit(void)
{
    check_osc(OSC_LIMIT, "ok");
    check_osc(OSC_LIMIT + 1, "tok"); /* Abandoned: the rest is ordinary text. */
}

static void test_non_ascii_and_controls(void)
{
    CHECK_FEED("\xc3\xa9x", "?x", "", "");
    CHECK_FEED("\xe2\x82\xac\xf0\x9f\x98\x80x", "??x", "", "");
    CHECK_FEED("\x80\xff\xc0x", "???x", "", "");
    CHECK_FEED("\xc3x\xe2\x82\ny", "?x?", "y", "");
    CHECK_FEED("\x00\x07\x7fz", "z", "", "");
}

static void test_notice(void)
{
    app_text_handle_t view = create_view();
    FEED(view, "ab");
    app_text_notice(view, "gap");
    check_rows(view, "ab", "-- gap --", "");
    FEED(view, "cd");
    check_rows(view, "ab", "-- gap --", "cd");

    app_text_clear(view);
    app_text_notice(view, "gap");
    check_rows(view, "-- gap --", "", "");

    app_text_clear(view);
    FEED(view, "ab\r\n");
    app_text_notice(view, "much too long");
    FEED(view, "c");
    check_rows(view, "ab", "-- much to", "c");

    app_text_clear(view);
    FEED(view, "\t");
    app_text_notice(view, "\xc3\n");
    check_rows(view, "-- ?? --", "", "");
    app_text_destroy(&view);
}

/* A notice often reports lost data, so what follows is not the rest of a cut sequence. */
static void test_notice_ends_sequences(void)
{
    static const char *const cut[] = { "\x1b", "\x1b[3", "\x1b]0;title", "\x1b]0;title\x1b", "\xe2\x82" };
    for (size_t i = 0; i < sizeof(cut) / sizeof(cut[0]); i++) {
        app_text_handle_t view = create_view();
        feed(view, cut[i], strlen(cut[i]));
        app_text_notice(view, "gap");
        FEED(view, "2mok");
        const uint16_t row = strcmp(app_text_row(view, 0), "-- gap --") == 0 ? 1 : 2;
        CHECK(strcmp(app_text_row(view, row), "2mok") == 0);
        app_text_destroy(&view);
    }
}

static void check_cursor(app_text_handle_t view, uint16_t expected_row, uint16_t expected_col)
{
    uint16_t row = UINT16_MAX;
    uint16_t col = UINT16_MAX;
    app_text_cursor(view, &row, &col);
    CHECK(row == expected_row);
    CHECK(col == expected_col);
}

static void test_cursor_position(void)
{
    app_text_handle_t view = create_view();
    check_cursor(view, 0, 0);
    FEED(view, "$ ls");
    check_cursor(view, 0, 4);
    FEED(view, "\b\b");
    check_cursor(view, 0, 2);
    FEED(view, "\r\n\n");
    check_cursor(view, 2, 0);
    FEED(view, "\n0123456789"); /* Full row: the wrap waits for the next character. */
    check_cursor(view, 2, COLS);
    app_text_notice(view, "gap");
    check_cursor(view, 2, 0);
    app_text_clear(view);
    check_cursor(view, 0, 0);
    app_text_destroy(&view);
    check_cursor(NULL, 0, 0);
}

static void test_clear(void)
{
    app_text_handle_t view = create_view();
    FEED(view, "1\n2\n3\n4\x1b[");
    app_text_clear(view);
    check_rows(view, "", "", "");
    FEED(view, "m");
    check_rows(view, "m", "", "");
    app_text_destroy(&view);
}

static void test_invalid_arguments(void)
{
    app_text_handle_t view = NULL;
    CHECK(app_text_create(0, ROWS, &view) == ESP_ERR_INVALID_ARG);
    CHECK(app_text_create(COLS, 0, &view) == ESP_ERR_INVALID_ARG);
    CHECK(app_text_create(COLS, ROWS, NULL) == ESP_ERR_INVALID_ARG);
    CHECK(view == NULL);
    app_text_feed(NULL, (const uint8_t *)"a", 1);
    app_text_notice(NULL, "a");
    app_text_clear(NULL);
    CHECK(strcmp(app_text_row(NULL, 0), "") == 0);

    view = create_view();
    app_text_feed(view, NULL, 1);
    app_text_notice(view, NULL);
    CHECK(strcmp(app_text_row(view, ROWS), "") == 0);
    check_rows(view, "", "", "");
    app_text_destroy(&view);
    CHECK(view == NULL);
    app_text_destroy(&view);
    app_text_destroy(NULL);
}

/* A fixed sequence of bytes, half of them ones that the parser treats specially. */
static uint8_t next_byte(uint32_t *state)
{
    static const uint8_t special[] = "\x1b[];0Kmt\r\n\b\t\x07\x18\x1a\\\xc3\xe2\xf0\xa9";
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    const uint8_t value = (uint8_t)(*state >> 8);
    return *state & 1u ? special[value % (sizeof(special) - 1)] : value;
}

static void check_sound(app_text_handle_t view, uint16_t cols, uint16_t rows)
{
    for (uint16_t row = 0; row < rows; row++) {
        const char *text = app_text_row(view, row);
        const size_t len = strnlen(text, cols + 1u);
        CHECK(len <= cols);
        for (size_t i = 0; i < len; i++) {
            CHECK(text[i] >= 0x20 && text[i] <= 0x7e);
        }
    }
    uint16_t row;
    uint16_t col;
    app_text_cursor(view, &row, &col);
    CHECK(row < rows && col <= cols);
}

static void test_random_bytes(void)
{
    static const uint16_t sizes[][2] = { { COLS, ROWS }, { 41, 14 }, { 1, 1 } };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        const uint16_t cols = sizes[i][0];
        const uint16_t rows = sizes[i][1];
        app_text_handle_t whole = NULL;
        app_text_handle_t bytewise = NULL;
        CHECK(app_text_create(cols, rows, &whole) == ESP_OK);
        CHECK(app_text_create(cols, rows, &bytewise) == ESP_OK);
        uint32_t state = 0x2545f491u + (uint32_t)i;
        for (int round = 0; round < 4000; round++) {
            char data[61];
            const size_t len = next_byte(&state) % sizeof(data);
            for (size_t j = 0; j < len; j++) {
                data[j] = (char)next_byte(&state);
            }
            feed(whole, data, len);
            feed_bytewise(bytewise, data, len);
            if (round % 100 == 99) {
                app_text_notice(whole, "gap");
                app_text_notice(bytewise, "gap");
            }
            check_sound(whole, cols, rows);
            for (uint16_t row = 0; row < rows; row++) {
                CHECK(strcmp(app_text_row(whole, row), app_text_row(bytewise, row)) == 0);
            }
        }
        app_text_destroy(&whole);
        app_text_destroy(&bytewise);
    }
}

int main(void)
{
    RUN_TEST(test_lines);
    RUN_TEST(test_wrap);
    RUN_TEST(test_cursor_controls);
    RUN_TEST(test_escape_sequences);
    RUN_TEST(test_string_sequences);
    RUN_TEST(test_erase_to_end_of_line);
    RUN_TEST(test_osc_limit);
    RUN_TEST(test_non_ascii_and_controls);
    RUN_TEST(test_notice);
    RUN_TEST(test_notice_ends_sequences);
    RUN_TEST(test_cursor_position);
    RUN_TEST(test_clear);
    RUN_TEST(test_invalid_arguments);
    RUN_TEST(test_random_bytes);
    return 0;
}
