// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_AUTH_TOKEN_LEN 32 /* lowercase hex, 128 bits */

typedef enum { APP_AUTH_OK, APP_AUTH_WRONG_PIN, APP_AUTH_LOCKED } app_auth_result_t;

typedef struct {
    void (*random)(void *buf, size_t len);     /* Required; cryptographically secure. */
    void (*lock)(void *); void (*unlock)(void *); void *lock_ctx; /* Both or neither. */
} app_auth_config_t;

typedef struct app_auth *app_auth_handle_t;

/* PIN, lockout, session and threading rules are in the component README. */
esp_err_t app_auth_create(const app_auth_config_t *config, app_auth_handle_t *out);
const char *app_auth_pin(app_auth_handle_t auth); /* exactly 6 digits */
app_auth_result_t app_auth_login(app_auth_handle_t auth, const char *pin, int64_t now_ms,
                                 char token[APP_AUTH_TOKEN_LEN + 1]);
bool app_auth_check(app_auth_handle_t auth, const char *token);
bool app_auth_host_ok(const char *host, const char *device_ip);
bool app_auth_origin_ok(const char *origin, const char *host); /* origin must be "http://" + host */
void app_auth_destroy(app_auth_handle_t *auth);

#ifdef __cplusplus
}
#endif
