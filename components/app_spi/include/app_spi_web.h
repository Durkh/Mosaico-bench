// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>

#include "esp_err.h"

/* Opaque; the requesting viewer of the tool channel (app_web.h owns it). SPI
 * ignores it — it answers everything in the op result and never streams. */
struct app_web_viewer;

#ifdef __cplusplus
extern "C" {
#endif

/* The web tool commands of app_spi, in the app_web_tool_t shapes the app_web
 * README documents: start and stop run on the requesting viewer's task after the
 * {55,53,19,48} pin grant is in place, and op answers one command with its JSON
 * "data" value (NUL-terminated, at most cap bytes; writing nothing means null).
 * The handlers never throw: a driver error comes back as its esp_err. Only an
 * unknown command is ESP_ERR_NOT_FOUND, which the viewer maps to bad_request. */

esp_err_t app_spi_web_start(void *ctx);
esp_err_t app_spi_web_stop(void *ctx);
esp_err_t app_spi_web_op(const char *cmd, const char *args, void *ctx,
                         char *data, size_t cap, struct app_web_viewer *viewer);

#ifdef __cplusplus
}
#endif
