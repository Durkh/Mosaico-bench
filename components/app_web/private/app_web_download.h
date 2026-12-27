// SPDX-License-Identifier: Apache-2.0
/* Sends the record as a file, one download at a time, on a task of its own. */
#pragma once

#include "app_record.h"
#include "esp_err.h"
#include "esp_http_server.h"

/* raw: the received bytes; text: timestamped lines for every source; csv:
 * ADC capture chunks as CSV, other entries as comments. */
typedef enum { APP_WEB_DOWNLOAD_RAW, APP_WEB_DOWNLOAD_TEXT, APP_WEB_DOWNLOAD_CSV }
    app_web_download_format_t;

/* Called by the starting task, before the server runs and after it has stopped.
 * destroy accepts a partial or missing create. */
esp_err_t app_web_download_create(app_record_handle_t record);
void app_web_download_destroy(void);

/* HTTP server task only. After ESP_OK the download task answers the request.
 * ESP_ERR_INVALID_STATE: another download is running. */
esp_err_t app_web_download_begin(httpd_req_t *req, app_web_download_format_t format);
/* HTTP server task only. Call before closing any socket: returns when the
 * download task no longer uses it. */
void app_web_download_release(int fd);
