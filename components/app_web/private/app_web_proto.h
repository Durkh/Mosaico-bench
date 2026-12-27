// SPDX-License-Identifier: Apache-2.0
/* Wire format of the web server, and the text form of the record. No I/O and no
 * server types, so that it can be host tested. The contract is in the README. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_pins.h"
#include "app_record.h"
#include "app_uart.h"

#define APP_WEB_MAX_BINARY      APP_UART_MAX_SEND /* Bytes per client binary frame. */
#define APP_WEB_MAX_TEXT        1024 /* Bytes per client text frame. */
#define APP_WEB_MAX_LOGIN       128  /* Bytes per login body. */
#define APP_WEB_BOOT_LEN        16   /* Lowercase hex. */
#define APP_WEB_PIN_SIZE        8    /* Six digits, NUL and a spare. */
#define APP_WEB_ENTRY_HEADER    20   /* Bytes before the payload of an entry. */
#define APP_WEB_FRAME_HEADER    4    /* Longest header written here. */
/* Holds any server text message: the longest is a status with all tools, or a
 * tool result with full data. */
#define APP_WEB_JSON_SIZE       768
#define APP_WEB_REPLY_SIZE      64   /* Longest formatted stage-1 reply text, with its NUL. */
/* Protocol version this server speaks. Clients announce it in open (absent
 * means 1); a larger one is refused. Tool channels need version 2. */
#define APP_WEB_PROTO_VERSION   2
#define APP_WEB_CMD_SIZE        16   /* A tool cmd, with its NUL. */
#define APP_WEB_ARGS_SIZE       1024 /* The normalized args text of a tool command. */
/* Bytes an op handler may write for the "data" value of a tool result. */
#define APP_WEB_TOOL_DATA_SIZE  512

/* First byte of a server binary frame's payload. Record entries keep their
 * version byte (1); capture chunks are u8 type=3, u16le seq, then an opaque
 * payload (ADC sample planes). */
#define APP_WEB_BIN_CAPTURE     3

typedef enum {
    APP_WEB_MSG_OPEN,
    APP_WEB_MSG_SET,
    APP_WEB_MSG_BREAK,
    APP_WEB_MSG_CLEAR,
    APP_WEB_MSG_TOOL,
    APP_WEB_MSG_CONFIRM,
} app_web_message_type_t;

typedef struct {
    app_web_message_type_t type;
    char boot[APP_WEB_BOOT_LEN + 1];    /* OPEN; may be empty. */
    uint64_t cursor;                    /* OPEN; at most 2^53. */
    uint8_t proto;                      /* OPEN; 1 or 2, absent means 1. */
    app_uart_settings_t settings;       /* SET; types are checked, ranges are not. */
    app_pin_tool_t tool;                /* TOOL; one of i2c, spi, adc, pwm. */
    char cmd[APP_WEB_CMD_SIZE];         /* TOOL; "start", "stop" or a tool op. */
    char args[APP_WEB_ARGS_SIZE];       /* TOOL; normalized "args" text, "" if absent. */
    uint8_t confirm_id[4];              /* CONFIRM; decoded from eight hex digits. */
    bool accept;                        /* CONFIRM; true accepts the pending start. */
} app_web_message_t;

typedef enum {
    APP_WEB_REPLY_SENT,
    APP_WEB_REPLY_BUSY,
    APP_WEB_REPLY_BAD_REQUEST,
    APP_WEB_REPLY_BAD_SETTINGS,
    APP_WEB_REPLY_FULL,
    APP_WEB_REPLY_UART,         /* Sending failed. */
    APP_WEB_REPLY_UART_SET,     /* Changing settings failed. */
    APP_WEB_REPLY_UART_BREAK,   /* The break failed. */
} app_web_reply_code_t;

typedef struct {
    app_web_reply_code_t code;
    uint16_t sent;              /* APP_WEB_REPLY_SENT: bytes. */
} app_web_reply_t;

typedef struct {
    app_uart_settings_t settings;
    app_uart_stats_t uart;
    uint64_t dropped;
    unsigned viewers;
    app_pins_grant_t tools[APP_PIN_TOOL_COUNT]; /* The arbiter's snapshot; ntools used. */
    size_t ntools;
} app_web_status_t;

typedef enum {
    APP_WEB_OP_TEXT = 0x1,
    APP_WEB_OP_BINARY = 0x2,
    APP_WEB_OP_CLOSE = 0x8,
    APP_WEB_OP_PONG = 0xA,
} app_web_opcode_t;

/* Client messages. text needs no terminator; false leaves out unspecified. */
bool app_web_parse_message(const char *text, size_t len, app_web_message_t *out);
/* A PIN of the wrong length becomes "", so that it counts as a wrong PIN. */
bool app_web_parse_login(const char *text, size_t len, char pin[APP_WEB_PIN_SIZE]);

/* Header of an unfragmented server frame; len is at most 65535. Returns 2 or 4. */
size_t app_web_encode_frame(app_web_opcode_t opcode, size_t len,
                            uint8_t out[APP_WEB_FRAME_HEADER]);
/* The payload follows the header unchanged. */
void app_web_encode_entry(const app_record_entry_t *entry, uint8_t out[APP_WEB_ENTRY_HEADER]);

/* Server text messages. Return the length without the terminator. */
size_t app_web_format_hello(const char *boot, bool resumed, uint64_t head,
                            char out[APP_WEB_JSON_SIZE]);
size_t app_web_format_status(const app_web_status_t *status, char out[APP_WEB_JSON_SIZE]);
size_t app_web_format_reply(const app_web_reply_t *reply, char out[APP_WEB_JSON_SIZE]);
/* The confirmation of a pending start, for the client that requested it: the
 * pins to be taken and the tools holding them, in conflict order. */
size_t app_web_format_confirm(const uint8_t id[4], app_pin_tool_t tool,
                              const app_pins_conflict_t *conflicts, size_t nconflicts,
                              char out[APP_WEB_JSON_SIZE]);
/* One per tool command. ok: data is the handler's JSON value, or null when it
 * wrote none. Failure: error is "bad_request", "refused" or "tool", and a
 * "tool" failure carries its esp_err code as hex without a prefix, as the
 * record op headers do. */
size_t app_web_format_tool_result(const char *tool, const char *cmd, bool ok,
                                  const char *data, const char *error, uint16_t code,
                                  char out[APP_WEB_JSON_SIZE]);
/* A tool's own notice, e.g. a finished capture. text must not need escaping. */
size_t app_web_format_tool_event(const char *tool, const char *text,
                                 char out[APP_WEB_JSON_SIZE]);

/* A capture chunk: u8 type=3, u16le seq, then the payload unchanged. Returns
 * the total length. */
size_t app_web_encode_capture_chunk(uint16_t seq, const void *payload, size_t len,
                                    uint8_t out[]);

/* Text download: a timestamp at each line start, events on lines of their own. */
typedef struct {
    bool mid_line;              /* Start with false. */
} app_web_text_t;
typedef void (*app_web_sink_t)(void *ctx, const void *data, size_t len);
void app_web_text_entry(app_web_text_t *text, const app_record_entry_t *entry,
                        const uint8_t *payload, app_web_sink_t sink, void *ctx);
