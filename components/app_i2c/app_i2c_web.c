// SPDX-License-Identifier: Apache-2.0
/* The I2C tool's web commands: the normalized args text in, the JSON data value
 * out, in the shapes the app_web README documents. Parsing accepts the scalars
 * the page sends (a number or a string holding one, hex data as a string) and
 * nothing else; every failure is an esp_err, and only an unknown command is
 * ESP_ERR_NOT_FOUND, which the viewer answers with bad_request. */
#include "app_i2c_web.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "app_i2c.h"
#include "cJSON.h"

/* The viewer's data buffer is 512 bytes. The {"data":"..."} wrapper and the NUL
 * leave room for 500 hex characters, so a web read answers at most 250 bytes;
 * the driver itself allows APP_I2C_MAX_LEN. */
#define WEB_READ_MAX_LEN 250u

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

/* One scalar arg as a number: a JSON number, or a string holding one ("0x50"). */
static esp_err_t get_number(const cJSON *root, const char *key, long *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsNumber(item)) {
        *out = item->valueint;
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

/* A register width of 8 or 16; absent means 8. */
static esp_err_t get_width(const cJSON *root, uint16_t *out)
{
    long width = 8;
    if (cJSON_GetObjectItemCaseSensitive(root, "width") != NULL) {
        const esp_err_t err = get_number(root, "width", &width);
        if (err != ESP_OK) {
            return err;
        }
    }
    if (width != 8 && width != 16) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = (uint16_t)width;
    return ESP_OK;
}

/* The target address; the driver checks the 0x03..0x77 range, here only that it
 * fits a byte. */
static esp_err_t get_addr(const cJSON *root, uint8_t *out)
{
    long addr = -1;
    const esp_err_t err = get_number(root, "addr", &addr);
    if (err != ESP_OK || addr < 0 || addr > 0xFF) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = (uint8_t)addr;
    return ESP_OK;
}

/* A register address within the full 16-bit space; the driver refuses an 8-bit
 * width with a register above 0xFF rather than truncating it. */
static esp_err_t get_reg(const cJSON *root, uint16_t *out)
{
    long reg = -1;
    const esp_err_t err = get_number(root, "reg", &reg);
    if (err != ESP_OK || reg < 0 || reg > 0xFFFF) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = (uint16_t)reg;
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

/* scan: the first hits in probe order, the total found, and whether the list is
 * truncated. The scan itself holds the bus; the viewer task may block on it. */
static esp_err_t web_scan(char *data, size_t cap)
{
    app_i2c_scan_hit_t hits[APP_I2C_SCAN_MAX_HITS];
    size_t n = 0;
    const esp_err_t err = app_i2c_scan(hits, APP_I2C_SCAN_MAX_HITS, &n);
    if (err != ESP_OK) {
        return err;
    }
    size_t len = 0;
    data[0] = '\0';
    DATA_OR_RETURN(data_append(data, cap, &len, "{\"nhits\":%u,\"hits\":[", (unsigned)n));
    for (size_t i = 0; i < n && i < APP_I2C_SCAN_MAX_HITS; i++) {
        DATA_OR_RETURN(
            data_append(data, cap, &len, "%s\"0x%02x\"", i == 0 ? "" : ",", hits[i].addr));
    }
    DATA_OR_RETURN(data_append(data, cap, &len, "],\"truncated\":%s}",
                               n > APP_I2C_SCAN_MAX_HITS ? "true" : "false"));
    return ESP_OK;
}

/* set_rate: the rate in force after the change. */
static esp_err_t web_set_rate(const char *args, char *data, size_t cap)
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
    const esp_err_t applied = app_i2c_set_rate((uint32_t)hz);
    if (applied != ESP_OK) {
        return applied;
    }
    size_t len = 0;
    data[0] = '\0';
    DATA_OR_RETURN(data_append(data, cap, &len, "{\"hz\":%ld}", hz));
    return ESP_OK;
}

/* write: the bytes go out, the answer is null. */
static esp_err_t web_write(const cJSON *root)
{
    uint8_t addr = 0;
    if (get_addr(root, &addr) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t buf[APP_I2C_MAX_LEN];
    size_t len = 0;
    const esp_err_t err = get_hex(root, "data", buf, sizeof(buf), &len);
    if (err != ESP_OK) {
        return err;
    }
    return app_i2c_write(addr, buf, len);
}

/* read: {"data":"a1b2"}, at most WEB_READ_MAX_LEN bytes. */
static esp_err_t web_read(const cJSON *root, char *data, size_t cap)
{
    uint8_t addr = 0;
    if (get_addr(root, &addr) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t len = 0;
    if (get_read_len(root, &len) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t buf[WEB_READ_MAX_LEN];
    const esp_err_t err = app_i2c_read(addr, buf, len);
    if (err != ESP_OK) {
        return err;
    }
    return data_read_result(buf, len, data, cap);
}

/* write_reg: the register address leads the data on the wire; the answer is null. */
static esp_err_t web_write_reg(const cJSON *root)
{
    uint8_t addr = 0;
    uint16_t reg = 0;
    if (get_addr(root, &addr) != ESP_OK || get_reg(root, &reg) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    uint16_t width = 8;
    if (get_width(root, &width) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t buf[APP_I2C_MAX_LEN];
    size_t len = 0;
    const esp_err_t err = get_hex(root, "data", buf, sizeof(buf), &len);
    if (err != ESP_OK) {
        return err;
    }
    return app_i2c_write_reg(addr, reg, width, buf, len);
}

/* read_reg: {"data":"a1b2"}, at most WEB_READ_MAX_LEN bytes. */
static esp_err_t web_read_reg(const cJSON *root, char *data, size_t cap)
{
    uint8_t addr = 0;
    uint16_t reg = 0;
    if (get_addr(root, &addr) != ESP_OK || get_reg(root, &reg) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    uint16_t width = 8;
    if (get_width(root, &width) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t len = 0;
    if (get_read_len(root, &len) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t buf[WEB_READ_MAX_LEN];
    const esp_err_t err = app_i2c_read_reg(addr, reg, width, buf, len);
    if (err != ESP_OK) {
        return err;
    }
    return data_read_result(buf, len, data, cap);
}

esp_err_t app_i2c_web_start(void *ctx)
{
    (void)ctx;
    /* The server granted the {0,1} pins before this call; start() takes the grant
     * itself only when nobody holds it yet. */
    return app_i2c_start();
}

esp_err_t app_i2c_web_stop(void *ctx)
{
    (void)ctx;
    return app_i2c_stop();
}

esp_err_t app_i2c_web_op(const char *cmd, const char *args, void *ctx, char *data, size_t cap,
                         struct app_web_viewer *viewer)
{
    (void)ctx;
    (void)viewer; /* I2C answers everything in the op result; it never streams. */
    if (cmd == NULL || data == NULL || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    data[0] = '\0';
    if (strcmp(cmd, "scan") == 0) {
        return web_scan(data, cap);
    }
    if (strcmp(cmd, "set_rate") == 0) {
        return web_set_rate(args, data, cap);
    }
    /* The transfer commands need their args object; start and stop never reach op. */
    cJSON *root = args != NULL && args[0] != '\0' ? cJSON_Parse(args) : NULL;
    if (root == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err;
    if (strcmp(cmd, "write") == 0) {
        err = web_write(root);
    } else if (strcmp(cmd, "read") == 0) {
        err = web_read(root, data, cap);
    } else if (strcmp(cmd, "write_reg") == 0) {
        err = web_write_reg(root);
    } else if (strcmp(cmd, "read_reg") == 0) {
        err = web_read_reg(root, data, cap);
    } else {
        err = ESP_ERR_NOT_FOUND; /* The viewer answers bad_request. */
    }
    cJSON_Delete(root);
    return err;
}
