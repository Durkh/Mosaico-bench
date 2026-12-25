// SPDX-License-Identifier: Apache-2.0
#include "app_text.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define TAB_WIDTH        8
#define OSC_MAX_LEN      256 /* Bytes after "ESC ]" before the sequence is abandoned. */
#define REPLACEMENT_CHAR '?'
#define NOTICE_PREFIX    "-- "
#define NOTICE_SUFFIX    " --"

#define BYTE_BEL 0x07
#define BYTE_CAN 0x18
#define BYTE_SUB 0x1A
#define BYTE_ESC 0x1B

/* What the CSI parameters read so far ask of a final 'K'. */
typedef enum { CSI_EMPTY, CSI_ZERO, CSI_OTHER } csi_params_t;

typedef enum { STATE_TEXT, STATE_ESC, STATE_CSI, STATE_OSC, STATE_OSC_ESC, STATE_UTF8 } parser_state_t;

struct app_text {
    uint16_t cols, rows;
    uint16_t first;  /* Storage row shown at the top. */
    uint16_t row;    /* Cursor row, 0 = top. */
    uint16_t col;    /* Cursor column; cols when the row is full and the wrap is pending. */
    uint16_t len;    /* Characters in the cursor row. */
    parser_state_t state;
    csi_params_t csi_params;
    uint16_t osc_len;
    uint8_t utf8_left; /* Continuation bytes still expected. */
    char cells[];      /* rows strings of cols + 1 bytes, NUL-filled past their text. */
};

/* Index in cells of a row's first character. */
static size_t row_start(const struct app_text *view, uint16_t row)
{
    return (size_t)((view->first + row) % view->rows) * (view->cols + 1u);
}

static void new_row(struct app_text *view)
{
    if (view->row + 1 < view->rows) {
        view->row++;
    } else {
        view->first = (uint16_t)((view->first + 1) % view->rows);
    }
    memset(view->cells + row_start(view, view->row), 0, view->cols + 1u);
    view->col = 0;
    view->len = 0;
}

static void put_char(struct app_text *view, char c)
{
    if (view->col == view->cols) {
        new_row(view);
    }
    char *cells = view->cells + row_start(view, view->row);
    if (view->col > view->len) { /* A tab moved past the end of the text. */
        memset(cells + view->len, ' ', (size_t)(view->col - view->len));
    }
    cells[view->col++] = c;
    if (view->col > view->len) {
        view->len = view->col;
    }
}

/* From the cursor to the end of its row; the cursor stays. */
static void erase_to_end(struct app_text *view)
{
    if (view->col < view->len) {
        memset(view->cells + row_start(view, view->row) + view->col, 0, (size_t)(view->len - view->col));
        view->len = view->col;
    }
}

static bool is_printable(uint8_t byte)
{
    return byte >= 0x20 && byte <= 0x7E;
}

static void text_control(struct app_text *view, uint8_t byte)
{
    switch (byte) {
    case '\n':
        new_row(view);
        break;
    case '\r':
        view->col = 0;
        break;
    case '\b':
        if (view->col > 0) {
            view->col--;
        }
        break;
    case '\t': {
        const uint32_t stop = (view->col / TAB_WIDTH + 1u) * TAB_WIDTH;
        view->col = stop < view->cols ? (uint16_t)stop : view->cols;
        break;
    }
    case BYTE_ESC:
        view->state = STATE_ESC;
        break;
    default:
        break;
    }
}

static void text_byte(struct app_text *view, uint8_t byte)
{
    if (is_printable(byte)) {
        put_char(view, (char)byte);
        return;
    }
    if (byte < 0x80) {
        text_control(view, byte);
        return;
    }
    /* Each UTF-8 character, or byte that cannot start one, shows as one replacement. */
    put_char(view, REPLACEMENT_CHAR);
    if (byte >= 0xC2 && byte <= 0xF4) {
        view->utf8_left = byte >= 0xF0 ? 3 : byte >= 0xE0 ? 2 : 1;
        view->state = STATE_UTF8;
    }
}

/* A parameter, intermediate or final byte of a CSI. Only erase to end of line is honoured. */
static void csi_byte(struct app_text *view, uint8_t byte)
{
    if (byte >= 0x40 && byte <= 0x7E) {
        if (byte == 'K' && view->csi_params != CSI_OTHER) {
            erase_to_end(view);
        }
        view->state = STATE_TEXT;
    } else {
        view->csi_params = byte == '0' && view->csi_params == CSI_EMPTY ? CSI_ZERO : CSI_OTHER;
    }
}

/* One byte inside an escape or control sequence. */
static void sequence_byte(struct app_text *view, uint8_t byte)
{
    if (byte == BYTE_CAN || byte == BYTE_SUB) {
        view->state = STATE_TEXT;
    } else if (byte < 0x20) {
        text_control(view, byte); /* Controls act as usual; ESC restarts the sequence. */
    } else if (byte >= 0x80) {
        view->state = STATE_TEXT; /* Not part of any sequence: show it. */
        text_byte(view, byte);
    } else if (view->state == STATE_CSI) {
        csi_byte(view, byte);
    } else if (byte == '[') {
        view->state = STATE_CSI;
        view->csi_params = CSI_EMPTY;
    } else if (byte == ']') {
        view->state = STATE_OSC;
        view->osc_len = 0;
    } else if (byte >= 0x30 && byte <= 0x7E) {
        view->state = STATE_TEXT; /* Final byte; 0x20..0x2F are intermediates. */
    }
}

static void parse_byte(struct app_text *view, uint8_t byte)
{
    switch (view->state) {
    case STATE_TEXT:
        text_byte(view, byte);
        break;
    case STATE_ESC:
    case STATE_CSI:
        sequence_byte(view, byte);
        break;
    case STATE_OSC:
        if (byte == BYTE_BEL) {
            view->state = STATE_TEXT;
        } else if (byte == BYTE_ESC) {
            view->state = STATE_OSC_ESC;
        } else if (++view->osc_len > OSC_MAX_LEN) {
            view->state = STATE_TEXT;
            text_byte(view, byte);
        }
        break;
    case STATE_OSC_ESC:
        if (byte == '\\') {
            view->state = STATE_TEXT;
        } else { /* The ESC ended the OSC and starts another sequence. */
            view->state = STATE_ESC;
            sequence_byte(view, byte);
        }
        break;
    case STATE_UTF8:
        if ((byte & 0xC0) != 0x80) { /* Cut short: the byte stands on its own. */
            view->state = STATE_TEXT;
            text_byte(view, byte);
        } else if (--view->utf8_left == 0) {
            view->state = STATE_TEXT;
        }
        break;
    }
}

/* Writes as much of text as fits on the cursor row. */
static void put_clipped(struct app_text *view, const char *text)
{
    for (; *text != '\0' && view->col < view->cols; text++) {
        put_char(view, is_printable((uint8_t)*text) ? *text : REPLACEMENT_CHAR);
    }
}

esp_err_t app_text_create(uint16_t cols, uint16_t rows, app_text_handle_t *out)
{
    if (cols == 0 || rows == 0 || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    struct app_text *view = calloc(1, sizeof(*view) + (size_t)rows * (cols + 1u));
    if (view == NULL) {
        return ESP_ERR_NO_MEM;
    }
    view->cols = cols;
    view->rows = rows;
    *out = view;
    return ESP_OK;
}

void app_text_feed(app_text_handle_t text_view, const uint8_t *data, size_t len)
{
    if (text_view == NULL || data == NULL) {
        return;
    }
    for (size_t i = 0; i < len; i++) {
        parse_byte(text_view, data[i]);
    }
}

void app_text_notice(app_text_handle_t text_view, const char *text)
{
    if (text_view == NULL || text == NULL) {
        return;
    }
    text_view->state = STATE_TEXT; /* Entering any other state sets the fields it uses. */
    if (text_view->len > 0) {
        new_row(text_view);
    }
    text_view->col = 0;
    put_clipped(text_view, NOTICE_PREFIX);
    put_clipped(text_view, text);
    put_clipped(text_view, NOTICE_SUFFIX);
    new_row(text_view);
}

const char *app_text_row(app_text_handle_t text_view, uint16_t row)
{
    if (text_view == NULL || row >= text_view->rows) {
        return "";
    }
    return text_view->cells + row_start(text_view, row);
}

void app_text_cursor(app_text_handle_t text_view, uint16_t *row, uint16_t *col)
{
    *row = text_view != NULL ? text_view->row : 0;
    *col = text_view != NULL ? text_view->col : 0;
}

void app_text_clear(app_text_handle_t text_view)
{
    if (text_view == NULL) {
        return;
    }
    const uint16_t cols = text_view->cols;
    const uint16_t rows = text_view->rows;
    memset(text_view, 0, sizeof(*text_view) + (size_t)rows * (cols + 1u));
    text_view->cols = cols;
    text_view->rows = rows;
}

void app_text_destroy(app_text_handle_t *text_view)
{
    if (text_view == NULL) {
        return;
    }
    free(*text_view);
    *text_view = NULL;
}
