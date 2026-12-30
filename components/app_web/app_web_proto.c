// SPDX-License-Identifier: Apache-2.0
#include "app_web_proto.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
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

/* Counts the objects and arrays outside strings, skipping their escapes, so
 * that brackets in text do not count. False when there are more than max: the
 * caller then refuses the message before cJSON sees it. cJSON recurses for
 * every level, so the count bounds the nesting and cannot exhaust the stack. */
static bool count_containers(const char *text, size_t len, size_t max, size_t *out)
{
    size_t count = 0;
    bool string = false;
    bool escaped = false;
    for (size_t i = 0; i < len; i++) {
        const char c = text[i];
        if (string) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                string = false;
            }
        } else if (c == '"') {
            string = true;
        } else if (c == '{' || c == '[') {
            if (++count > max) {
                return false;
            }
        }
    }
    *out = count;
    return true;
}

/* Parses one object with at most containers_max objects and arrays in it,
 * counting them beforehand. *ncontainers receives the number found: stage-1
 * messages allow one (the object itself); a tool command allows its args. */
static cJSON *parse_object(const char *text, size_t len, size_t len_max,
                           size_t containers_max, size_t *ncontainers)
{
    if (!text || len > len_max || !count_containers(text, len, containers_max, ncontainers)) {
        return NULL;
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
    out->proto = 1; /* Absent means protocol 1. */
    const cJSON *proto = cJSON_GetObjectItemCaseSensitive(root, "proto");
    if (proto != NULL) {
        if (!cJSON_IsNumber(proto)) {
            return false;
        }
        const double value = proto->valuedouble;
        if (value < 1 || value > APP_WEB_PROTO_VERSION || (uint64_t)value != value) {
            return false;
        }
        out->proto = (uint8_t)value;
    }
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

/* The tools of the tool channel. The UART keeps the stage-1 messages and is
 * not started or stopped here. */
static const struct {
    const char *name;
    app_pin_tool_t tool;
} s_tool_names[] = {
    {"i2c", APP_PIN_TOOL_I2C}, {"spi", APP_PIN_TOOL_SPI},
    {"adc", APP_PIN_TOOL_ADC}, {"pwm", APP_PIN_TOOL_PWM},
};

/* A tool command: a known tool, a cmd, and an optional args object or array
 * that the server normalizes into text for the handler. A second container
 * anywhere else in the message is refused, so only args may nest. */
static bool parse_tool(const cJSON *root, size_t ncontainers, app_web_message_t *out)
{
    const char *name = get_string(root, "tool");
    const char *cmd = get_string(root, "cmd");
    if (!name || !cmd || cmd[0] == '\0' || strlen(cmd) >= APP_WEB_CMD_SIZE) {
        return false;
    }
    bool found = false;
    for (size_t i = 0; i < sizeof(s_tool_names) / sizeof(s_tool_names[0]); i++) {
        if (strcmp(name, s_tool_names[i].name) == 0) {
            out->tool = s_tool_names[i].tool;
            found = true;
            break;
        }
    }
    if (!found) {
        return false;
    }
    strcpy(out->cmd, cmd);
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(root, "args");
    if (args == NULL) {
        return ncontainers == 1; /* The only container is the object itself. */
    }
    if (!cJSON_IsObject(args) && !cJSON_IsArray(args)) {
        return false;
    }
    char *text = cJSON_PrintUnformatted(args);
    if (text == NULL) {
        return false;
    }
    const bool ok = strlen(text) < APP_WEB_ARGS_SIZE;
    if (ok) {
        strcpy(out->args, text);
    }
    free(text);
    return ok;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static bool parse_confirm(const cJSON *root, app_web_message_t *out)
{
    const char *id = get_string(root, "id");
    const cJSON *accept = cJSON_GetObjectItemCaseSensitive(root, "accept");
    if (!id || strlen(id) != 2 * sizeof(out->confirm_id) || !cJSON_IsBool(accept)) {
        return false;
    }
    for (size_t i = 0; i < sizeof(out->confirm_id); i++) {
        const int high = hex_value(id[2 * i]);
        const int low = hex_value(id[2 * i + 1]);
        if (high < 0 || low < 0) {
            return false;
        }
        out->confirm_id[i] = (uint8_t)(high * 16 + low);
    }
    out->accept = cJSON_IsTrue(accept);
    return true;
}

static bool parse_typed(const cJSON *root, size_t ncontainers, app_web_message_t *out)
{
    const char *type = get_string(root, "t");
    if (!type) {
        return false;
    }
    if (strcmp(type, "open") == 0) {
        out->type = APP_WEB_MSG_OPEN;
        return ncontainers == 1 && parse_open(root, out);
    }
    if (strcmp(type, "set") == 0) {
        out->type = APP_WEB_MSG_SET;
        return ncontainers == 1 && parse_set(root, out);
    }
    if (strcmp(type, "break") == 0) {
        out->type = APP_WEB_MSG_BREAK;
        return ncontainers == 1;
    }
    if (strcmp(type, "clear") == 0) {
        out->type = APP_WEB_MSG_CLEAR;
        return ncontainers == 1;
    }
    if (strcmp(type, "tool") == 0) {
        out->type = APP_WEB_MSG_TOOL;
        return parse_tool(root, ncontainers, out);
    }
    if (strcmp(type, "confirm") == 0) {
        out->type = APP_WEB_MSG_CONFIRM;
        return ncontainers == 1 && parse_confirm(root, out);
    }
    return false;
}

bool app_web_parse_message(const char *text, size_t len, app_web_message_t *out)
{
    size_t ncontainers = 0;
    cJSON *root = parse_object(text, len, APP_WEB_MAX_TEXT, 2, &ncontainers);
    if (!root) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    const bool ok = parse_typed(root, ncontainers, out);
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
    size_t ncontainers = 0;
    cJSON *root = parse_object(text, len, APP_WEB_MAX_LOGIN, 1, &ncontainers);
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

/* Appends formatted text at len, never writing past the buffer. Returns the
 * length the text now has, so that the result is always strlen(out). */
static size_t append_json(char *out, size_t cap, size_t len, const char *format, ...)
{
    if (len + 1 >= cap) {
        return len;
    }
    va_list args;
    va_start(args, format);
    const int written = vsnprintf(out + len, cap - len, format, args);
    va_end(args);
    if (written < 0) {
        return len;
    }
    const size_t used = (size_t)written;
    return len + (used < cap - len - 1 ? used : cap - len - 1);
}

size_t app_web_format_hello(const char *boot, bool resumed, uint64_t head,
                            char out[APP_WEB_JSON_SIZE])
{
    return (size_t)snprintf(out, APP_WEB_JSON_SIZE,
                            "{\"t\":\"hello\",\"boot\":\"%s\",\"proto\":%d,"
                            "\"resumed\":%s,\"head\":%" PRIu64 "}", boot, APP_WEB_PROTO_VERSION,
                            resumed ? "true" : "false", head);
}

size_t app_web_format_status(const app_web_status_t *status, char out[APP_WEB_JSON_SIZE])
{
    const app_uart_settings_t *settings = &status->settings;
    const app_uart_stats_t *uart = &status->uart;
    size_t len = (size_t)snprintf(out, APP_WEB_JSON_SIZE,
                                  "{\"t\":\"status\",\"baud\":%" PRIu32 ",\"data\":%u,"
                                  "\"parity\":\"%c\",\"stop\":%u,\"rx\":%" PRIu64 ",\"tx\":%" PRIu64
                                  ",\"overruns\":%" PRIu32 ",\"line_errors\":%" PRIu32
                                  ",\"dropped\":%" PRIu64 ",\"viewers\":%u,\"tools\":[",
                                  settings->baud, settings->data_bits, settings->parity,
                                  settings->stop_bits, uart->rx_bytes, uart->tx_bytes,
                                  uart->overruns, uart->line_errors, status->dropped,
                                  status->viewers);
    const size_t n = status->ntools < APP_PIN_TOOL_COUNT ? status->ntools : APP_PIN_TOOL_COUNT;
    for (size_t i = 0; i < n; i++) {
        const app_pins_grant_t *grant = &status->tools[i];
        const uint8_t npins =
            grant->npins < sizeof(grant->pins) ? grant->npins : (uint8_t)sizeof(grant->pins);
        const char *name = app_pins_tool_name(grant->tool);
        len = append_json(out, APP_WEB_JSON_SIZE, len, "%s{\"tool\":\"%s\",\"running\":%s,\"pins\":[",
                          i ? "," : "", name != NULL ? name : "?", grant->running ? "true" : "false");
        for (uint8_t p = 0; p < npins; p++) {
            len = append_json(out, APP_WEB_JSON_SIZE, len, "%s%u", p ? "," : "", grant->pins[p]);
        }
        len = append_json(out, APP_WEB_JSON_SIZE, len, "],\"degraded\":%s}",
                          grant->degraded ? "true" : "false");
    }
    return append_json(out, APP_WEB_JSON_SIZE, len, "]}");
}

size_t app_web_format_confirm(const uint8_t id[4], app_pin_tool_t tool,
                              const app_pins_conflict_t *conflicts, size_t nconflicts,
                              char out[APP_WEB_JSON_SIZE])
{
    const char *name = app_pins_tool_name(tool);
    size_t len = (size_t)snprintf(out, APP_WEB_JSON_SIZE,
                                  "{\"t\":\"confirm\",\"id\":\"%02x%02x%02x%02x\",\"tool\":\"%s\","
                                  "\"pins\":[", id[0], id[1], id[2], id[3],
                                  name != NULL ? name : "?");
    if (nconflicts == 0) {
        return append_json(out, APP_WEB_JSON_SIZE, len,
                           "],\"text\":\"Confirm to start this tool.\"}");
    }
    /* The pins as a JSON array, in conflict order. */
    bool first = true;
    for (size_t i = 0; i < nconflicts; i++) {
        for (uint8_t p = 0; p < conflicts[i].npins && p < sizeof(conflicts[i].pins); p++) {
            len = append_json(out, APP_WEB_JSON_SIZE, len, "%s%u", first ? "" : ",",
                              conflicts[i].pins[p]);
            first = false;
        }
    }
    len = append_json(out, APP_WEB_JSON_SIZE, len, "],\"text\":\"GPIO");
    /* The same pins, slash-joined, for the text. */
    first = true;
    for (size_t i = 0; i < nconflicts; i++) {
        for (uint8_t p = 0; p < conflicts[i].npins && p < sizeof(conflicts[i].pins); p++) {
            len = append_json(out, APP_WEB_JSON_SIZE, len, "%s%u", first ? "" : "/",
                              conflicts[i].pins[p]);
            first = false;
        }
    }
    len = append_json(out, APP_WEB_JSON_SIZE, len, " are used by ");
    for (size_t i = 0; i < nconflicts; i++) {
        len = append_json(out, APP_WEB_JSON_SIZE, len, i ? ", " : "");
        const char *holder = app_pins_tool_name(conflicts[i].tool);
        if (holder == NULL) {
            holder = "?";
        }
        for (const char *c = holder; *c != '\0'; c++) {
            len = append_json(out, APP_WEB_JSON_SIZE, len, "%c",
                              (char)toupper((unsigned char) * c));
        }
    }
    return append_json(out, APP_WEB_JSON_SIZE, len,
                       ". Remove anything wired to them, then confirm.\"}");
}

size_t app_web_format_tool_result(const char *tool, const char *cmd, bool ok,
                                  const char *data, const char *error, uint16_t code,
                                  char out[APP_WEB_JSON_SIZE])
{
    size_t len = (size_t)snprintf(out, APP_WEB_JSON_SIZE,
                                  "{\"t\":\"tool_result\",\"tool\":\"%s\",\"cmd\":\"%s\",\"ok\":%s",
                                  tool, cmd, ok ? "true" : "false");
    if (ok) {
        len = append_json(out, APP_WEB_JSON_SIZE, len, ",\"data\":%s",
                          data != NULL && data[0] != '\0' ? data : "null");
    } else {
        len = append_json(out, APP_WEB_JSON_SIZE, len, ",\"error\":\"%s\"",
                          error != NULL ? error : "tool");
        if (code != 0) {
            len = append_json(out, APP_WEB_JSON_SIZE, len, ",\"code\":\"%" PRIx16 "\"", code);
        }
    }
    return append_json(out, APP_WEB_JSON_SIZE, len, "}");
}

size_t app_web_format_tool_event(const char *tool, const char *text, char out[APP_WEB_JSON_SIZE])
{
    size_t len = (size_t)snprintf(out, APP_WEB_JSON_SIZE,
                                  "{\"t\":\"tool_event\",\"tool\":\"%s\",\"text\":\"", tool);
    return append_json(out, APP_WEB_JSON_SIZE, len, "%s\"}", text != NULL ? text : "");
}

size_t app_web_encode_capture_chunk(uint16_t seq, const void *payload, size_t len, uint8_t out[])
{
    out[0] = APP_WEB_BIN_CAPTURE;
    out[1] = (uint8_t)seq;
    out[2] = (uint8_t)(seq >> 8);
    if (len > 0) {
        memcpy(out + 3, payload, len);
    }
    return 3 + len;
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
