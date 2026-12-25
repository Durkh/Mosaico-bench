// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "app_auth.h"
#include "app_record.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    app_record_handle_t record; /* Borrowed; created with lock callbacks. */
    app_auth_handle_t auth;     /* Borrowed; created with lock callbacks. */
} app_web_config_t;

/* One web server per device, on port 80. The HTTP and WebSocket contract,
 * lifetime and threading are in the component README. */
esp_err_t app_web_start(const app_web_config_t *config);

#ifdef __cplusplus
}
#endif
