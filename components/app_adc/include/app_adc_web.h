// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>

#include "esp_err.h"

/* Opaque; the requesting viewer of the tool channel (app_web.h owns it). */
struct app_web_viewer;

#ifdef __cplusplus
extern "C" {
#endif

/* The web tool commands of app_adc, in the app_web_tool_t shapes the app_web
 * README documents: start and stop run on the requesting viewer's task after the
 * {46,47}(+{48,53} when free) pin grant is in place, and op answers one command
 * with its JSON "data" value (NUL-terminated, at most cap bytes; writing nothing
 * means null). The handlers never throw: a driver error comes back as its
 * esp_err. Only an unknown command is ESP_ERR_NOT_FOUND, which the viewer maps
 * to bad_request.
 *
 * pump is the ADC's streaming hook: after a capture_read command it sends the
 * finished window to the requesting viewer as type-3 binary chunks — the 8-byte
 * capture header first, then the channel-major planes — and a tool_event
 * "capture done ..." once the stream is exhausted. One stream runs at a time; a
 * capture_read from another viewer takes the stream over. */

esp_err_t app_adc_web_start(void *ctx);
esp_err_t app_adc_web_stop(void *ctx);
esp_err_t app_adc_web_op(const char *cmd, const char *args, void *ctx,
                         char *data, size_t cap, struct app_web_viewer *viewer);
esp_err_t app_adc_web_pump(struct app_web_viewer *viewer, void *ctx);

#ifdef __cplusplus
}
#endif
