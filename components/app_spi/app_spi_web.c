// SPDX-License-Identifier: Apache-2.0
/* The SPI tool's web commands: the normalized args text in, the JSON data value
 * out, in the shapes the app_web README documents. Parsing accepts the scalars
 * the page sends (a number or a string holding one, hex data as a string) and
 * nothing else; every failure is an esp_err, and only an unknown command is
 * ESP_ERR_NOT_FOUND, which the viewer answers with bad_request. */
#include "app_spi_web.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "app_spi.h"
#include "app_spi_flash.h" /* APP_SPI_ADDR_MAX. */
#include "cJSON.h"

/* The viewer's data buffer is 512 bytes. The {"data":"..."} wrapper and the NUL
 * leave room for 500 hex characters, so a web read answers at most 250 bytes;
 * the driver itself allows APP_SPI_MAX_LEN. */
#define WEB_READ_MAX_LEN 250u

/* The incoming JSON frame is 768 bytes; the message envelope leaves room for
 * about 640 hex characters, so a web program/verify/raw carries at most 320
 * data bytes. The driver itself allows APP_SPI_MAX_LEN. */
#define WEB_DATA_MAX_LEN 320u

/* The data appends below are bounded by their inputs, so a failure is a bug;
 * this keeps the call sites short without pulling in a logging macro. */
#define DATA_OR_RETURN(expr)          \
    do {                              \
        const esp_err_t data_err_ = (expr); \
        if (data_err_ != ESP_OK) {    \
            return data_err_;         \
        }                             \
    } while (0)

/* ---- Args ---- */

static bool hex_digit(char c)
{
    return isdigit((unsigned char)c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static unsigned hex_value(char c)
{
    return isdigit((unsigned char)c) ? (unsigned)(c - '0')
                                     : (unsigned)(tolower((unsigned char)c) - 'a' + 10);
}

/* An even-length hex string into bytes; anything else is ESP_ERR_INVALID_ARG. */
static esp_err_t parse_hex(const char *text, size_t text_len, uint8_t *out, size_t cap,
                           size_t *len)
{
    if (text == NULL || text_len == 0 || (text_len & 1u) != 0 || text_len / 2 > cap) {
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < text_len; i++) {
        if (!hex_digit(text[i])) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    for (size_t i = 0, o = 0; i < text_len; i += 2, o++) {
        out[o] = (uint8_t)((hex_value(text[i]) << 4) | hex_value(text[i + 1]));
    }
    *len = text_len / 2;
    return ESP_OK;
}

/* One scalar arg as a number: a JSON number, or a string holding one ("0x1000"). */
static esp_err_t get_number(const cJSON *root, const char *key, long *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsNumber(item)) {
        *out = (long)item->valuedouble;
        return ESP_OK;
    }
    if (cJSON_IsString(item) && item->valuestring != NULL) {
        char *end = NULL;
        const long value = strtol(item->valuestring, &end, 0);
        if (end == item->valuestring || *end != '\0') {
            return ESP_ERR_INVALID_ARG;
        }
        *out = value;
        return ESP_OK;
    }
    return ESP_ERR_INVALID_ARG;
}

/* The data arg as bytes. */
static esp_err_t get_hex(const cJSON *root, const char *key, uint8_t *out, size_t cap,
                         size_t *len)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsString(item) || item->valuestring == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return parse_hex(item->valuestring, strlen(item->valuestring), out, cap, len);
}

/* The flash address: 0..0xFFFFFF, the whole 24-bit space. */
static esp_err_t get_addr(const cJSON *root, uint32_t *out)
{
    long addr = -1;
    const esp_err_t err = get_number(root, "addr", &addr);
    if (err != ESP_OK || addr < 0 || addr > (long)APP_SPI_ADDR_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = (uint32_t)addr;
    return ESP_OK;
}

/* A read length within what the data buffer and the driver allow. */
static esp_err_t get_read_len(const cJSON *root, size_t *out)
{
    long len = 0;
    if (get_number(root, "len", &len) != ESP_OK || len < 1 || len > (long)WEB_READ_MAX_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = (size_t)len;
    return ESP_OK;
}

/* ---- Data output ---- */

/* Appends one piece to the data buffer; fails when it would not fit. */
static esp_err_t data_append(char *data, size_t cap, size_t *len, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static esp_err_t data_append(char *data, size_t cap, size_t *len, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    const int written = vsnprintf(data + *len, cap - *len, fmt, args);
    va_end(args);
    if (written < 0 || (size_t)written >= cap - *len) {
        return ESP_ERR_INVALID_SIZE;
    }
    *len += (unsigned)written;
    return ESP_OK;
}

/* The {"data":"a1b2"} answer of the read commands. */
static esp_err_t data_read_result(const uint8_t *buf, size_t len, char *data, size_t cap)
{
    size_t used = 0;
    data[0] = '\0';
    DATA_OR_RETURN(data_append(data, cap, &used, "{\"data\":\""));
    for (size_t i = 0; i < len; i++) {
        DATA_OR_RETURN(data_append(data, cap, &used, "%02x", buf[i]));
    }
    DATA_OR_RETURN(data_append(data, cap, &used, "\"}"));
    return ESP_OK;
}

/* ---- Commands ---- */

/* jedec: the ID bytes the read returned, lower case like the record renderer. */
static esp_err_t web_jedec(char *data, size_t cap)
{
    uint8_t id[3] = { 0 };
    const esp_err_t err = app_spi_jedec(id);
    if (err != ESP_OK) {
        return err;
    }
    size_t len = 0;
    data[0] = '\0';
    DATA_OR_RETURN(data_append(data, cap, &len, "{\"id\":\"%02x%02x%02x\"}",
                               id[0], id[1], id[2]));
    return ESP_OK;
}

/* read: {"data":"a1b2"}, at most WEB_READ_MAX_LEN bytes. */
static esp_err_t web_read(const cJSON *root, char *data, size_t cap)
{
    uint32_t addr = 0;
    if (get_addr(root, &addr) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t len = 0;
    if (get_read_len(root, &len) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t buf[WEB_READ_MAX_LEN];
    const esp_err_t err = app_spi_read(addr, buf, len);
    if (err != ESP_OK) {
        return err;
    }
    return data_read_result(buf, len, data, cap);
}

/* program: the bytes go in, the answer is null. Explicit — no implicit erase. */
static esp_err_t web_program(const cJSON *root)
{
    uint32_t addr = 0;
    if (get_addr(root, &addr) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t buf[WEB_DATA_MAX_LEN];
    size_t len = 0;
    const esp_err_t err = get_hex(root, "data", buf, sizeof(buf), &len);
    if (err != ESP_OK) {
        return err;
    }
    return app_spi_program(addr, buf, len);
}

/* erase_sector: the sector base the service rounds down; the answer is null. */
static esp_err_t web_erase_sector(const cJSON *root)
{
    uint32_t addr = 0;
    if (get_addr(root, &addr) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    return app_spi_erase_sector(addr);
}

/* erase_chip: only a true "confirmed" gets through; the page asks first. The
 * answer is null. The op holds the bus while the flash erases. */
static esp_err_t web_erase_chip(const cJSON *root)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "confirmed");
    return app_spi_erase_chip(cJSON_IsTrue(item));
}

/* verify: {"match":bool,"first_bad":N}. A mismatch is the answer, not an error:
 * the service returns ESP_ERR_INVALID_RESPONSE, which carries the offset here. */
static esp_err_t web_verify(const cJSON *root, char *data, size_t cap)
{
    uint32_t addr = 0;
    if (get_addr(root, &addr) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t buf[WEB_DATA_MAX_LEN];
    size_t len = 0;
    const esp_err_t err = get_hex(root, "data", buf, sizeof(buf), &len);
    if (err != ESP_OK) {
        return err;
    }
    uint32_t first_bad = 0;
    const esp_err_t result = app_spi_verify(addr, buf, len, &first_bad);
    if (result != ESP_OK && result != ESP_ERR_INVALID_RESPONSE) {
        return result;
    }
    size_t used = 0;
    data[0] = '\0';
    DATA_OR_RETURN(data_append(data, cap, &used, "{\"match\":%s,\"first_bad\":%lu}",
                               result == ESP_OK ? "true" : "false",
                               (unsigned long)first_bad));
    return ESP_OK;
}

/* set_clock: the clock in force after the change, and the warning state. */
static esp_err_t web_set_clock(const char *args, char *data, size_t cap)
{
    cJSON *root = args != NULL && args[0] != '\0' ? cJSON_Parse(args) : NULL;
    if (root == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    long hz = 0;
    const esp_err_t parsed = get_number(root, "hz", &hz);
    cJSON_Delete(root);
    if (parsed != ESP_OK) {
        return parsed;
    }
    const esp_err_t applied = app_spi_set_clock((uint32_t)hz);
    if (applied != ESP_OK) {
        return applied;
    }
    app_spi_state_t state;
    app_spi_snapshot(&state);
    size_t len = 0;
    data[0] = '\0';
    DATA_OR_RETURN(data_append(data, cap, &len, "{\"hz\":%ld,\"warning\":%s}", hz,
                               state.wiring_warning ? "true" : "false"));
    return ESP_OK;
}

/* raw: one frame verbatim out; the answer is null. A raw read goes through read. */
static esp_err_t web_raw(const cJSON *root)
{
    uint32_t addr = 0;
    if (get_addr(root, &addr) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t buf[WEB_DATA_MAX_LEN];
    size_t len = 0;
    const esp_err_t err = get_hex(root, "data", buf, sizeof(buf), &len);
    if (err != ESP_OK) {
        return err;
    }
    const app_spi_xfer_t xfer = { .addr = addr, .len = len, .data = buf };
    return app_spi_raw(&xfer);
}

/* state: what the views show while no op runs — the clock, the warning, and the
 * last JEDEC ID when there is one. */
static esp_err_t web_state(char *data, size_t cap)
{
    app_spi_state_t state;
    app_spi_snapshot(&state);
    size_t len = 0;
    data[0] = '\0';
    DATA_OR_RETURN(data_append(data, cap, &len,
                               "{\"running\":%s,\"clock_hz\":%lu,\"warning\":%s",
                               state.running ? "true" : "false",
                               (unsigned long)state.clock_hz,
                               state.wiring_warning ? "true" : "false"));
    if (state.have_jedec) {
        DATA_OR_RETURN(data_append(data, cap, &len, ",\"id\":\"%02x%02x%02x\"",
                                   state.jedec[0], state.jedec[1], state.jedec[2]));
    }
    DATA_OR_RETURN(data_append(data, cap, &len, "}"));
    return ESP_OK;
}

esp_err_t app_spi_web_start(void *ctx)
{
    (void)ctx;
    /* The server granted the {55,53,19,48} pins before this call; start() takes
     * the grant itself only when nobody holds it yet. */
    return app_spi_start();
}

esp_err_t app_spi_web_stop(void *ctx)
{
    (void)ctx;
    return app_spi_stop();
}

esp_err_t app_spi_web_op(const char *cmd, const char *args, void *ctx, char *data, size_t cap,
                         struct app_web_viewer *viewer)
{
    (void)ctx;
    (void)viewer; /* SPI answers everything in the op result; it never streams. */
    if (cmd == NULL || data == NULL || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    data[0] = '\0';
    if (strcmp(cmd, "jedec") == 0) {
        return web_jedec(data, cap);
    }
    if (strcmp(cmd, "set_clock") == 0) {
        return web_set_clock(args, data, cap);
    }
    if (strcmp(cmd, "state") == 0) {
        return web_state(data, cap);
    }
    /* The transfer commands need their args object; start and stop never reach op. */
    cJSON *root = args != NULL && args[0] != '\0' ? cJSON_Parse(args) : NULL;
    if (root == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err;
    if (strcmp(cmd, "read") == 0) {
        err = web_read(root, data, cap);
    } else if (strcmp(cmd, "program") == 0) {
        err = web_program(root);
    } else if (strcmp(cmd, "erase_sector") == 0) {
        err = web_erase_sector(root);
    } else if (strcmp(cmd, "erase_chip") == 0) {
        err = web_erase_chip(root);
    } else if (strcmp(cmd, "verify") == 0) {
        err = web_verify(root, data, cap);
    } else if (strcmp(cmd, "raw") == 0) {
        err = web_raw(root);
    } else {
        err = ESP_ERR_NOT_FOUND; /* The viewer answers bad_request. */
    }
    cJSON_Delete(root);
    return err;
}