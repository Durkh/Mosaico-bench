// SPDX-License-Identifier: Apache-2.0
/* Stream tasks: one per connected viewer, the only sender on its socket. The
 * lifetime of a viewer is described in the README. Unless noted otherwise, call
 * these functions from the HTTP server task only. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_record.h"
#include "app_web.h"
#include "app_web_proto.h"
#include "esp_err.h"
#include "esp_http_server.h"

#define APP_WEB_MAX_CONTROL 125 /* Payload bytes of a WebSocket control frame. */

typedef struct app_web_viewer app_web_viewer_t;

/* Called by the starting task, before the server runs and after it has stopped.
 * boot must outlive the viewers. tools (ntools entries) must outlive them too;
 * NULL with ntools 0 leaves the tool channels off. destroy accepts a partial
 * or missing create. */
esp_err_t app_web_viewers_create(app_record_handle_t record, const char *boot,
                                 const app_web_tool_t *tools, size_t ntools);
void app_web_viewers_destroy(void);

/* Starts streaming on a WebSocket; NULL if all viewers are in use. */
app_web_viewer_t *app_web_viewer_open(httpd_handle_t server, int fd,
                                      const app_web_message_t *open);
/* NULL if the socket has no viewer. */
app_web_viewer_t *app_web_viewer_find(int fd);
/* Returns when the viewer no longer uses its socket, which the caller closes next. */
void app_web_viewer_close(app_web_viewer_t *viewer);
/* Marks the viewers' sessions as recently used, so that others are purged first. */
void app_web_viewers_keep(httpd_handle_t server);

/* Every reply needs a reservation, made before acting on the request: the reply
 * can then always be queued. False: too many replies pending, close the viewer. */
bool app_web_viewer_reserve_reply(app_web_viewer_t *viewer);
void app_web_viewer_reply(app_web_viewer_t *viewer, app_web_reply_t reply);

/* Answers a ping; a newer one replaces an unanswered one. */
void app_web_viewer_pong(app_web_viewer_t *viewer, const uint8_t *data, size_t len);

/* Runs APP_WEB_MSG_SET or APP_WEB_MSG_BREAK on the worker task, which replies
 * only on failure. False: too many replies pending, close the viewer. */
bool app_web_viewer_command(app_web_viewer_t *viewer, const app_web_message_t *command);

/* Hands an APP_WEB_MSG_TOOL or APP_WEB_MSG_CONFIRM to the viewer task, which
 * answers it on the socket. False: a tool command is already in flight, or the
 * reply could not be reserved; close the viewer. */
bool app_web_viewer_tool(app_web_viewer_t *viewer, const app_web_message_t *message);
