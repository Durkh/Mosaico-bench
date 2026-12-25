// SPDX-License-Identifier: Apache-2.0
#include "app_auth.h"

#include <stdlib.h>
#include <string.h>

#define PIN_LEN          6
#define PIN_SPACE        1000000u /* 10^PIN_LEN */
/* Draws from here up would favour low PINs, so they are redrawn. */
#define PIN_DRAW_LIMIT   (UINT32_MAX - UINT32_MAX % PIN_SPACE)
#define PIN_MAX_DRAWS    32 /* A working source practically never needs more than two. */
#define MAX_WRONG_PINS   5
#define LOCKOUT_MS       30000
#define MAX_SESSIONS     8
#define TOKEN_BYTES      (APP_AUTH_TOKEN_LEN / 2)

struct app_auth {
    app_auth_config_t config;
    char pin[PIN_LEN + 1];
    unsigned wrong_pins;     /* Consecutive, across all clients. */
    int64_t locked_until_ms;
    /* An empty slot is all zeros, which no token of the right length matches. */
    char sessions[MAX_SESSIONS][APP_AUTH_TOKEN_LEN + 1];
    unsigned next_session;   /* Slot of the oldest session once all are used. */
};

static void auth_lock(const struct app_auth *auth)
{
    if (auth->config.lock) {
        auth->config.lock(auth->config.lock_ctx);
    }
}

static void auth_unlock(const struct app_auth *auth)
{
    if (auth->config.unlock) {
        auth->config.unlock(auth->config.lock_ctx);
    }
}

/* Volatile access keeps the compiler from dropping the stores. */
static void wipe(void *data, size_t len)
{
    volatile uint8_t *bytes = data;
    while (len--) {
        *bytes++ = 0;
    }
}

/* Takes the same time wherever the first difference is. */
static bool equal_constant_time(const char *a, const char *b, size_t len)
{
    volatile uint8_t difference = 0;
    for (size_t i = 0; i < len; i++) {
        difference |= (uint8_t)(a[i] ^ b[i]);
    }
    return difference == 0;
}

static esp_err_t generate_pin(struct app_auth *auth)
{
    for (int draw = 0; draw < PIN_MAX_DRAWS; draw++) {
        uint8_t bytes[sizeof(uint32_t)];
        auth->config.random(bytes, sizeof(bytes));
        uint32_t value = (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 |
                         (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
        if (value >= PIN_DRAW_LIMIT) {
            continue;
        }
        value %= PIN_SPACE;
        for (int i = PIN_LEN - 1; i >= 0; i--) {
            auth->pin[i] = (char)('0' + value % 10);
            value /= 10;
        }
        return ESP_OK;
    }
    return ESP_FAIL;
}

static void open_session(struct app_auth *auth, char token[APP_AUTH_TOKEN_LEN + 1])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t bytes[TOKEN_BYTES];
    auth->config.random(bytes, sizeof(bytes));
    char *session = auth->sessions[auth->next_session];
    for (size_t i = 0; i < sizeof(bytes); i++) {
        session[2 * i] = hex[bytes[i] >> 4];
        session[2 * i + 1] = hex[bytes[i] & 0x0f];
    }
    session[APP_AUTH_TOKEN_LEN] = '\0';
    auth->next_session = (auth->next_session + 1) % MAX_SESSIONS;
    memcpy(token, session, APP_AUTH_TOKEN_LEN + 1);
    wipe(bytes, sizeof(bytes));
}

esp_err_t app_auth_create(const app_auth_config_t *config, app_auth_handle_t *out)
{
    if (!config || !out || !config->random || !config->lock != !config->unlock) {
        return ESP_ERR_INVALID_ARG;
    }
    struct app_auth *auth = calloc(1, sizeof(*auth));
    if (!auth) {
        return ESP_ERR_NO_MEM;
    }
    auth->config = *config;
    const esp_err_t err = generate_pin(auth);
    if (err != ESP_OK) {
        free(auth);
        return err;
    }
    *out = auth;
    return ESP_OK;
}

const char *app_auth_pin(app_auth_handle_t auth)
{
    return auth ? auth->pin : NULL;
}

app_auth_result_t app_auth_login(app_auth_handle_t auth, const char *pin, int64_t now_ms,
                                 char token[APP_AUTH_TOKEN_LEN + 1])
{
    if (token) {
        token[0] = '\0';
    }
    if (!auth || !token) {
        return APP_AUTH_WRONG_PIN;
    }
    app_auth_result_t result = APP_AUTH_WRONG_PIN;
    auth_lock(auth);
    if (now_ms < auth->locked_until_ms) {
        result = APP_AUTH_LOCKED;
    } else if (pin && strnlen(pin, PIN_LEN + 1) == PIN_LEN &&
               equal_constant_time(pin, auth->pin, PIN_LEN)) {
        auth->wrong_pins = 0;
        open_session(auth, token);
        result = APP_AUTH_OK;
    } else if (++auth->wrong_pins == MAX_WRONG_PINS) {
        auth->wrong_pins = 0;
        auth->locked_until_ms = now_ms + LOCKOUT_MS;
    }
    auth_unlock(auth);
    return result;
}

bool app_auth_check(app_auth_handle_t auth, const char *token)
{
    if (!auth || !token || strnlen(token, APP_AUTH_TOKEN_LEN + 1) != APP_AUTH_TOKEN_LEN) {
        return false;
    }
    bool found = false;
    auth_lock(auth);
    for (size_t i = 0; i < MAX_SESSIONS; i++) {
        /* No early exit: the time must not tell which slot matched. */
        found |= equal_constant_time(token, auth->sessions[i], APP_AUTH_TOKEN_LEN);
    }
    auth_unlock(auth);
    return found;
}

bool app_auth_host_ok(const char *host, const char *device_ip)
{
    if (!host || !device_ip || device_ip[0] == '\0') {
        return false;
    }
    const size_t len = strlen(device_ip);
    if (strncmp(host, device_ip, len) != 0) {
        return false;
    }
    return host[len] == '\0' || strcmp(host + len, ":80") == 0;
}

bool app_auth_origin_ok(const char *origin, const char *host)
{
    static const char scheme[] = "http://";
    const size_t len = sizeof(scheme) - 1;
    return origin && host && host[0] != '\0' && strncmp(origin, scheme, len) == 0 &&
           strcmp(origin + len, host) == 0;
}

void app_auth_destroy(app_auth_handle_t *auth)
{
    if (!auth || !*auth) {
        return;
    }
    wipe(*auth, sizeof(**auth));
    free(*auth);
    *auth = NULL;
}
