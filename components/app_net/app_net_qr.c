// SPDX-License-Identifier: Apache-2.0
#include <stdbool.h>
#include <string.h>

#include "app_net.h"

/* Appends to a caller's buffer; once something does not fit, it stays failed. */
typedef struct {
    char *out;
    size_t cap;
    size_t length;
    bool overflow;
} writer_t;

static void put(writer_t *writer, char c)
{
    if (writer->length + 1 < writer->cap) {
        writer->out[writer->length++] = c;
    } else {
        writer->overflow = true;
    }
}

static void put_text(writer_t *writer, const char *text)
{
    while (*text) {
        put(writer, *text++);
    }
}

/* The Wi-Fi QR format reserves these characters inside a value. */
static void put_escaped(writer_t *writer, const char *text)
{
    for (; *text; text++) {
        if (strchr("\\;,:\"", *text)) {
            put(writer, '\\');
        }
        put(writer, *text);
    }
}

static esp_err_t finish(writer_t *writer)
{
    if (writer->overflow) {
        /* A cut text is useless and may hold part of a secret. */
        memset(writer->out, 0, writer->cap);
        return ESP_ERR_INVALID_SIZE;
    }
    writer->out[writer->length] = '\0';
    return ESP_OK;
}

esp_err_t app_net_wifi_qr(const char *ssid, const char *password, char *out, size_t cap)
{
    if (!ssid || !password || !out || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    writer_t writer = { .out = out, .cap = cap };
    put_text(&writer, "WIFI:T:WPA;S:");
    put_escaped(&writer, ssid);
    put_text(&writer, ";P:");
    put_escaped(&writer, password);
    put_text(&writer, ";;");
    return finish(&writer);
}

esp_err_t app_net_page_qr(const char *ip, const char *pin, char *out, size_t cap)
{
    if (!ip || !pin || !out || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    writer_t writer = { .out = out, .cap = cap };
    put_text(&writer, "http://");
    put_text(&writer, ip);
    put_text(&writer, "/#pin=");
    put_text(&writer, pin);
    return finish(&writer);
}
