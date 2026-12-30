// SPDX-License-Identifier: Apache-2.0
/* The signal tool's web commands: the normalized args text in, the JSON data value
 * out, in the shapes app_signal_web.h documents. Parsing accepts the scalars the
 * page sends (a number or a string holding one) and the pattern's runs array, and
 * nothing else; every failure is an esp_err, and only an unknown command is
 * ESP_ERR_NOT_FOUND, which the viewer answers with bad_request.
 *
 * The tool streams nothing, so there is no pump hook and no stream table. The
 * frequency readout is a polled op and the pattern editor sends its whole runs
 * table with each pattern_set; the runs array is heap-allocated because it can
 * reach 2 KiB, far too much for the viewer task's stack. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_signal.h"
#include "app_signal_web.h"
#include "cJSON.h"

/* The data appends below are bounded by their inputs, so a failure is a bug;
 * this keeps the call sites short without pulling in a logging macro. */
#define DATA_OR_RETURN(expr)                 \
    do {                                     \
        const esp_err_t data_err_ = (expr);  \
        if (data_err_ != ESP_OK) {           \
            return data_err_;                \
        }                                    \
    } while (0)

/* ---- Args ---- */

/* One scalar arg as a number: a JSON number, or a string holding one. */
static esp_err_t get_number(const cJSON *root, const char *key, long *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (item == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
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

/* The whole tool state: the one shape "state" and every changing command answer
 * with, so the page re-renders from a single parse. The output fields follow the
 * snapshot contract — they read 0 while the tool is stopped. */
static esp_err_t data_state(const app_signal_state_t *st, char *data, size_t cap, size_t *len)
{
    DATA_OR_RETURN(data_append(data, cap, len,
                               "{\"running\":%s,\"mode\":%d,\"freq_hz\":%lu,\"duty_millipct\":%lu,"
                               "\"pattern_runs\":%lu,\"pattern_total_us\":%lu,\"pattern_repeat_hz\":%lu,"
                               "\"freq\":{",
                               st->running ? "true" : "false", (int)st->mode,
                               (unsigned long)st->freq_hz, (unsigned long)st->duty_millipct,
                               (unsigned long)st->pattern_runs,
                               (unsigned long)st->pattern_total_us,
                               (unsigned long)st->pattern_repeat_hz));
    return data_append(data, cap, len,
                       "\"hz\":%lu,\"duty_millipct\":%lu,\"stable\":%s}}",
                       (unsigned long)st->freq.hz, (unsigned long)st->freq.duty_millipct,
                       st->freq.stable ? "true" : "false");
}

/* ---- Commands ---- */

/* set_mode: the service validates and switches; switching stops the previous
 * mode's output first (the device scene records the change as a text EVENT). */
static esp_err_t web_set_mode(const cJSON *root, char *data, size_t cap)
{
    long mode = -1;
    if (get_number(root, "mode", &mode) != ESP_OK || mode < APP_SIG_MODE_PWM ||
            mode > APP_SIG_MODE_RMT) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t err = app_signal_set_mode((app_sig_mode_t)mode);
    if (err != ESP_OK) {
        return err;
    }
    app_signal_state_t st;
    app_signal_snapshot(&st);
    size_t len = 0;
    return data_state(&st, data, cap, &len);
}

/* set_pwm: the service validates the ranges; the answer is the whole state. */
static esp_err_t web_set_pwm(const cJSON *root, char *data, size_t cap)
{
    long freq = -1, duty = -1;
    if (get_number(root, "freq_hz", &freq) != ESP_OK ||
            get_number(root, "duty_millipct", &duty) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t err = app_signal_pwm_set((uint32_t)freq, (uint32_t)duty);
    if (err != ESP_OK) {
        return err;
    }
    app_signal_state_t st;
    app_signal_snapshot(&st);
    size_t len = 0;
    return data_state(&st, data, cap, &len);
}

/* pattern_set: the runs table in raw form, the service validates the totals and
 * the repeat rate; the answer is the whole state. The runs array can reach 2 KiB,
 * so it lives on the heap, not the viewer task's stack. */
static esp_err_t web_pattern_set(const cJSON *root, char *data, size_t cap)
{
    long repeat = -1;
    if (get_number(root, "repeat_hz", &repeat) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    const cJSON *runs = cJSON_GetObjectItemCaseSensitive(root, "runs");
    if (!cJSON_IsArray(runs)) {
        return ESP_ERR_INVALID_ARG;
    }
    const int n = cJSON_GetArraySize(runs);
    if (n < (int)APP_SIG_PATTERN_RUNS_MIN || n > (int)APP_SIG_PATTERN_RUNS_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    app_sig_run_t *parsed = calloc((size_t)n, sizeof(*parsed));
    if (parsed == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ESP_OK;
    for (int i = 0; i < n; i++) {
        const cJSON *item = cJSON_GetArrayItem(runs, i);
        long level = -1, us = -1;
        if (!cJSON_IsObject(item) || get_number(item, "level", &level) != ESP_OK ||
                get_number(item, "us", &us) != ESP_OK || level < 0 || level > 1 ||
                us < 1 || us > 0x7FFFFFFFL) {
            err = ESP_ERR_INVALID_ARG;
            break;
        }
        parsed[i] = (app_sig_run_t) {
            .level = (uint8_t)level,
            .duration_us = (uint32_t)us,
        };
    }
    if (err == ESP_OK) {
        err = app_signal_pattern_set(parsed, (size_t)n, (uint32_t)repeat);
    }
    free(parsed);
    if (err != ESP_OK) {
        return err;
    }
    app_signal_state_t st;
    app_signal_snapshot(&st);
    size_t len = 0;
    return data_state(&st, data, cap, &len);
}

/* freq_read: the latest measurement; hz 0 while the counter has not measured. */
static esp_err_t web_freq_read(char *data, size_t cap)
{
    app_signal_freq_t f;
    app_signal_freq_read(&f);
    size_t len = 0;
    return data_append(data, cap, &len, "{\"hz\":%lu,\"duty_millipct\":%lu,\"stable\":%s}",
                       (unsigned long)f.hz, (unsigned long)f.duty_millipct,
                       f.stable ? "true" : "false");
}

/* ---- Lifecycle and dispatch ---- */

esp_err_t app_signal_web_start(void *ctx)
{
    (void)ctx;
    /* The server granted the {38} pin before this call; start() takes the grant
     * itself only when nobody holds it yet (the device scene path). */
    return app_signal_start();
}

esp_err_t app_signal_web_stop(void *ctx)
{
    (void)ctx;
    return app_signal_stop();
}

esp_err_t app_signal_web_op(const char *cmd, const char *args, void *ctx, char *data, size_t cap,
                            struct app_web_viewer *viewer)
{
    (void)ctx;
    (void)viewer; /* The tool streams nothing; no viewer state to keep. */
    if (cmd == NULL || data == NULL || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    data[0] = '\0';
    if (strcmp(cmd, "state") == 0) {
        app_signal_state_t st;
        app_signal_snapshot(&st);
        size_t len = 0;
        return data_state(&st, data, cap, &len);
    }
    if (strcmp(cmd, "freq_read") == 0) {
        return web_freq_read(data, cap);
    }
    /* The remaining commands need their args object; start and stop never reach op. */
    cJSON *root = args != NULL && args[0] != '\0' ? cJSON_Parse(args) : NULL;
    if (root == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err;
    if (strcmp(cmd, "set_mode") == 0) {
        err = web_set_mode(root, data, cap);
    } else if (strcmp(cmd, "set_pwm") == 0) {
        err = web_set_pwm(root, data, cap);
    } else if (strcmp(cmd, "pattern_set") == 0) {
        err = web_pattern_set(root, data, cap);
    } else {
        err = ESP_ERR_NOT_FOUND; /* The viewer answers bad_request. */
    }
    cJSON_Delete(root);
    return err;
}
