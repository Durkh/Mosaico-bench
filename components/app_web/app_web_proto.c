// SPDX-License-Identifier: Apache-2.0
#include "app_web_proto.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"

#define ENTRY_VERSION       1
#define MAX_SAFE_INTEGER    9007199254740992.0 /* 2^53: exact in JSON and JavaScript. */
#define FRAME_FIN           0x80
#define FRAME_SHORT_MAX     125 /* Longest payload with a one-byte length. */
#define FRAME_LENGTH_16     126
#define STAMP_SIZE          32
#define PIN_LEN             6
#define US_PER_S            1000000

static bool only_space(const char *text, const char *end)
{
    while (text < end && strchr(" \t\r\n", *text) && *text) {
        text++;
    }
    return text == end;
}

/* Parses one object without nested values. cJSON recurses for every level, so
 * nesting is refused beforehand: it could exhaust the caller's stack. Brackets
 * inside strings are refused as well; no valid message has any. */
static cJSON *parse_flat_object(const char *text, size_t len, size_t max)
{
    if (!text || len > max) {
        return NULL;
    }
    unsigned objects = 0;
    for (size_t i = 0; i < len; i++) {
        objects += text[i] == '{';
        if (text[i] == '[' || objects > 1) {
            return NULL;
        }
    }
    const char *end = NULL;
    cJSON *root = cJSON_ParseWithLengthOpts(text, len, &end, false);
    if (root && (!cJSON_IsObject(root) || !only_space(end, text + len))) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

static const char *get_string(const cJSON *object, const char *name)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, name));
}

static bool get_integer(const cJSON *object, const char *name, double max, uint64_t *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsNumber(item) || !(item->valuedouble >= 0 && item->valuedouble <= max)) {
        return false;
    }
    *out = (uint64_t)item->valuedouble;
    return (double) * out == item->valuedouble;
}

static bool parse_open(const cJSON *root, app_web_message_t *out)
{
    const char *boot = get_string(root, "boot");
    if (!boot || strlen(boot) > APP_WEB_BOOT_LEN) {
        return false;
    }
    strcpy(out->boot, boot);
    return get_integer(root, "cursor", MAX_SAFE_INTEGER, &out->cursor);
}

static bool parse_set(const cJSON *root, app_web_message_t *out)
{
    uint64_t baud;
    uint64_t data_bits;
    uint64_t stop_bits;
    const char *parity = get_string(root, "parity");
    if (!parity || strlen(parity) != 1 || !get_integer(root, "baud", UINT32_MAX, &baud) ||
            !get_integer(root, "data", UINT8_MAX, &data_bits) ||
            !get_integer(root, "stop", UINT8_MAX, &stop_bits)) {
        return false;
    }
    out->settings = (app_uart_settings_t) {
        .baud = (uint32_t)baud,
        .data_bits = (uint8_t)data_bits,
        .parity = parity[0],
        .stop_bits = (uint8_t)stop_bits,
    };
    return true;
}

static bool parse_typed(const cJSON *root, app_web_message_t *out)
{
    const char *type = get_string(root, "t");
    if (!type) {
        return false;
    }
    if (strcmp(type, "open") == 0) {
        out->type = APP_WEB_MSG_OPEN;
        return parse_open(root, out);
    }
    if (strcmp(type, "set") == 0) {
        out->type = APP_WEB_MSG_SET;
        return parse_set(root, out);
    }
    if (strcmp(type, "break") == 0) {
        out->type = APP_WEB_MSG_BREAK;
        return true;
    }
    if (strcmp(type, "clear") == 0) {
        out->type = APP_WEB_MSG_CLEAR;
        return true;
    }
    return false;
}

bool app_web_parse_message(const char *text, size_t len, app_web_message_t *out)
{
    cJSON *root = parse_flat_object(text, len, APP_WEB_MAX_TEXT);
    if (!root) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    const bool ok = parse_typed(root, out);
    cJSON_Delete(root);
    return ok;
}

/* Volatile access keeps the compiler from dropping the stores. */
static void wipe_string(char *text)
{
    for (volatile char *p = text; p && *p; p++) {
        *p = '\0';
    }
}

bool app_web_parse_login(const char *text, size_t len, char pin[APP_WEB_PIN_SIZE])
{
    pin[0] = '\0';
    cJSON *root = parse_flat_object(text, len, APP_WEB_MAX_LOGIN);
    char *value = root ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "pin")) : NULL;
    const bool ok = value != NULL;
    if (ok && strlen(value) == PIN_LEN) {
        strcpy(pin, value);
    }
    wipe_string(value);
    cJSON_Delete(root);
    return ok;
}

size_t app_web_encode_frame(app_web_opcode_t opcode, size_t len,
                            uint8_t out[APP_WEB_FRAME_HEADER])
{
    out[0] = (uint8_t)(FRAME_FIN | opcode);
    if (len <= FRAME_SHORT_MAX) {
        out[1] = (uint8_t)len;
        return 2;
    }
    out[1] = FRAME_LENGTH_16;
    out[2] = (uint8_t)(len >> 8);
    out[3] = (uint8_t)len;
    return 4;
}

static void put_u64le(uint8_t *out, uint64_t value)
{
    for (int i = 0; i < 8; i++) {
        out[i] = (uint8_t)(value >> (8 * i));
    }
}

void app_web_encode_entry(const app_record_entry_t *entry, uint8_t out[APP_WEB_ENTRY_HEADER])
{
    out[0] = ENTRY_VERSION;
    out[1] = entry->source;
    out[2] = entry->kind;
    out[3] = entry->flags;
    put_u64le(out + 4, entry->next);
    put_u64le(out + 12, (uint64_t)entry->time_us);
}

size_t app_web_format_hello(const char *boot, bool resumed, uint64_t head,
                            char out[APP_WEB_JSON_SIZE])
{
    return (size_t)snprintf(out, APP_WEB_JSON_SIZE,
                            "{\"t\":\"hello\",\"boot\":\"%s\",\"resumed\":%s,"
                            "\"head\":%" PRIu64 "}", boot, resumed ? "true" : "false", head);
}

size_t app_web_format_status(const app_web_status_t *status, char out[APP_WEB_JSON_SIZE])
{
    const app_uart_settings_t *settings = &status->settings;
    const app_uart_stats_t *uart = &status->uart;
    return (size_t)snprintf(out, APP_WEB_JSON_SIZE,
                            "{\"t\":\"status\",\"baud\":%" PRIu32 ",\"data\":%u,\"parity\":\"%c\","
                            "\"stop\":%u,\"rx\":%" PRIu64 ",\"tx\":%" PRIu64 ",\"overruns\":%" PRIu32
                            ",\"line_errors\":%" PRIu32 ",\"dropped\":%" PRIu64 ",\"viewers\":%u}",
                            settings->baud, settings->data_bits, settings->parity,
                            settings->stop_bits, uart->rx_bytes, uart->tx_bytes, uart->overruns,
                            uart->line_errors, status->dropped, status->viewers);
}

size_t app_web_format_reply(const app_web_reply_t *reply, char out[APP_WEB_JSON_SIZE])
{
    const char *error = "";
    switch (reply->code) {
    case APP_WEB_REPLY_SENT:
        return (size_t)snprintf(out, APP_WEB_JSON_SIZE, "{\"t\":\"sent\",\"n\":%u}", reply->sent);
    case APP_WEB_REPLY_BUSY:
        return (size_t)snprintf(out, APP_WEB_JSON_SIZE, "{\"t\":\"busy\"}");
    case APP_WEB_REPLY_BAD_REQUEST:
        error = "bad_request\"";
        break;
    case APP_WEB_REPLY_BAD_SETTINGS:
        error = "bad_settings\"";
        break;
    case APP_WEB_REPLY_FULL:
        error = "full\"";
        break;
    case APP_WEB_REPLY_UART:
        error = "uart\"";
        break;
    case APP_WEB_REPLY_UART_SET:
        error = "uart\",\"op\":\"set\"";
        break;
    case APP_WEB_REPLY_UART_BREAK:
        error = "uart\",\"op\":\"break\"";
        break;
    }
    return (size_t)snprintf(out, APP_WEB_JSON_SIZE, "{\"t\":\"error\",\"code\":\"%s}", error);
}

static void put_text(app_web_sink_t sink, void *ctx, const char *text)
{
    sink(ctx, text, strlen(text));
}

static void put_stamp(int64_t time_us, app_web_sink_t sink, void *ctx)
{
    char stamp[STAMP_SIZE];
    snprintf(stamp, sizeof(stamp), "[%5" PRId64 ".%06" PRId64 "] ", time_us / US_PER_S,
             time_us % US_PER_S);
    put_text(sink, ctx, stamp);
}

static void put_note(app_web_text_t *text, int64_t time_us, const void *note, size_t len,
                     app_web_sink_t sink, void *ctx)
{
    if (text->mid_line) {
        put_text(sink, ctx, "\n");
    }
    put_stamp(time_us, sink, ctx);
    put_text(sink, ctx, "-- ");
    sink(ctx, note, len);
    put_text(sink, ctx, " --\n");
    text->mid_line = false;
}

void app_web_text_entry(app_web_text_t *text, const app_record_entry_t *entry,
                        const uint8_t *payload, app_web_sink_t sink, void *ctx)
{
    static const char dropped[] = "earlier output was dropped";
    if (entry->flags & APP_RECORD_FLAG_GAP) {
        put_note(text, entry->time_us, dropped, sizeof(dropped) - 1, sink, ctx);
    }
    if (entry->kind == APP_RECORD_KIND_EVENT) {
        put_note(text, entry->time_us, payload, entry->len, sink, ctx);
        return;
    }
    const uint8_t *const end = payload + entry->len;
    while (payload < end) {
        if (!text->mid_line) {
            put_stamp(entry->time_us, sink, ctx);
        }
        const uint8_t *newline = memchr(payload, '\n', (size_t)(end - payload));
        const uint8_t *next = newline ? newline + 1 : end;
        sink(ctx, payload, (size_t)(next - payload));
        text->mid_line = !newline;
        payload = next;
    }
}
