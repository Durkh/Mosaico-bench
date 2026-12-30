// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>

#include "esp_err.h"

/* Opaque; the requesting viewer of the tool channel (app_web.h owns it). */
struct app_web_viewer;

#ifdef __cplusplus
extern "C" {
#endif

/* The web tool commands of app_signal, in the app_web_tool_t shapes the app_web
 * README documents: start and stop run on the requesting viewer's task after the
 * {38} pin grant is in place, and op answers one command with its JSON "data"
 * value (NUL-terminated, at most cap bytes; writing nothing means null). The
 * handlers never throw: a validation or driver error comes back as its esp_err.
 * Only an unknown command is ESP_ERR_NOT_FOUND, which the viewer maps to
 * bad_request.
 *
 * Commands:
 *   state        the whole tool state (running, mode, PWM output, pattern summary,
 *                latest frequency measurement)
 *   freq_read    the latest frequency-counter measurement
 *   set_mode     {"mode": 0|1|2} — PWM, FREQ or RMT
 *   set_pwm      {"freq_hz": N, "duty_millipct": N}
 *   pattern_set  {"runs": [{"level": 0|1, "us": N}, ...], "repeat_hz": N}
 * Every command that changes state answers with the whole tool state, the same
 * shape "state" returns, so the page re-renders from one answer.
 *
 * The tool has no streaming hook (no pump): a PWM output streams nothing and the
 * frequency readout is polled with freq_read. */

esp_err_t app_signal_web_start(void *ctx);
esp_err_t app_signal_web_stop(void *ctx);
esp_err_t app_signal_web_op(const char *cmd, const char *args, void *ctx,
                            char *data, size_t cap, struct app_web_viewer *viewer);

#ifdef __cplusplus
}
#endif
