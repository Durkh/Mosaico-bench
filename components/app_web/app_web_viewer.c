// SPDX-License-Identifier: Apache-2.0
#include "app_web_viewer.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include "app_uart.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define MAX_VIEWERS         4
#define REPLY_SLOTS         16
#define TASK_STACK_SIZE     4096
#define VIEWER_PRIORITY     4 /* Below the server task, so that input goes first. */
#define WORKER_PRIORITY     4
#define WORKER_QUEUE_LENGTH 8
/* The record has no wake-up, so a waiting viewer looks at it this often. This is
 * also the longest delay the viewer adds to an echo. */
#define POLL_MS             10
#define STATUS_MS           1000
#define CLOSE_GRACE_MS      20
/* One send() per batch. Several entries fit, for efficiency at high rates. */
#define BATCH_SIZE          4096
#define MAX_ENTRY_FRAME     (APP_WEB_FRAME_HEADER + APP_WEB_ENTRY_HEADER + APP_RECORD_MAX_PAYLOAD)
#define MAX_REPLY_FRAME     64
#define MAX_JSON_FRAME      (APP_WEB_FRAME_HEADER + APP_WEB_JSON_SIZE)
#define MAX_CONTROL_FRAME   (APP_WEB_FRAME_HEADER + APP_WEB_MAX_CONTROL)

/* hello, status and one tool frame, plus every reply slot and both control
 * frames, always fit into an empty batch. Entries go in only while one would
 * still fit, a tool command adds at most one more JSON frame per cycle, and a
 * tool's pump hook may fill whatever room is left with capture chunks; the
 * status skips a cycle rather than overrun a full batch. */
_Static_assert(3 * MAX_JSON_FRAME + REPLY_SLOTS * MAX_REPLY_FRAME +
               2 * MAX_CONTROL_FRAME <= BATCH_SIZE, "batch too small");
_Static_assert(pdMS_TO_TICKS(POLL_MS) > 0, "a waiting viewer would spin");

static const char *TAG = "app_web";

struct app_web_viewer {
    TaskHandle_t task;              /* Lives as long as the service. */
    SemaphoreHandle_t start;        /* Given by open: the task may use the fields below. */
    SemaphoreHandle_t finished;     /* Given by the task: it no longer uses the socket. */
    atomic_bool stop;

    /* Set by the server task while the viewer task waits for start. */
    int fd;                         /* -1 if unused. */
    uint64_t cursor;
    uint64_t head;                  /* Of the record when the viewer was opened. */
    bool resumed;
    uint8_t proto;                  /* From open; the tool channels need 2. */

    /* Tool handoff: the server task writes tool_cmd only while tool_ready is
     * false, then stores tool_ready; the viewer task reads both once tool_ready
     * is set and clears it after running the command. */
    atomic_bool tool_ready;
    app_web_message_t tool_cmd;

    /* Guarded by s_lock. */
    uint32_t generation;            /* Counts closes; tells late commands apart. */
    app_web_reply_t replies[REPLY_SLOTS];
    unsigned first_reply;
    unsigned queued_replies;
    unsigned reserved_replies;
    uint8_t pong[APP_WEB_MAX_CONTROL];
    uint8_t pong_len;
    bool pong_pending;

    /* Viewer task only. */
    uint8_t *batch;                 /* BATCH_SIZE bytes, in PSRAM. */
    size_t batch_len;
    app_web_status_t status;        /* As last sent. */
    TickType_t status_at;
    char json[APP_WEB_JSON_SIZE];
    char tool_data[APP_WEB_TOOL_DATA_SIZE]; /* The last op handler's "data". */
};

/* Only what the worker task needs of a command: not the whole message, so the
 * queue and the stack copy stay small. */
typedef struct {
    app_web_viewer_t *viewer;
    uint32_t generation;
    bool set;
    app_uart_settings_t settings;
} command_t;

typedef struct {
    app_record_handle_t record;
    const char *boot;
    const app_web_tool_t *tools;    /* Borrowed; NULL with ntools 0. */
    size_t ntools;
    QueueHandle_t commands;
    TaskHandle_t worker;
    unsigned open_viewers;          /* Guarded by s_lock. */
    /* Pending confirmations, at most one per tool, guarded by s_lock: the
     * viewer that requested the start and the id it must answer with. */
    struct {
        app_web_viewer_t *viewer;
        uint8_t id[4];
    } pending[APP_PIN_TOOL_COUNT];
    app_web_viewer_t viewers[MAX_VIEWERS];
} service_t;

static service_t *s_service;
/* Held for a few copies only, never across a call that can block. */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

/* --- Replies: any task --- */

bool app_web_viewer_reserve_reply(app_web_viewer_t *viewer)
{
    portENTER_CRITICAL(&s_lock);
    const bool ok = viewer->queued_replies + viewer->reserved_replies < REPLY_SLOTS;
    viewer->reserved_replies += ok;
    portEXIT_CRITICAL(&s_lock);
    return ok;
}

/* Uses up a reservation; without a reply it is only given back. Does nothing if
 * the viewer that made it has been closed. */
static void settle_reservation(app_web_viewer_t *viewer, uint32_t generation,
                               const app_web_reply_t *reply)
{
    portENTER_CRITICAL(&s_lock);
    if (viewer->generation == generation) {
        viewer->reserved_replies--;
        if (reply) {
            const unsigned slot = (viewer->first_reply + viewer->queued_replies) % REPLY_SLOTS;
            viewer->replies[slot] = *reply;
            viewer->queued_replies++;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    xTaskNotifyGive(viewer->task);
}

void app_web_viewer_reply(app_web_viewer_t *viewer, app_web_reply_t reply)
{
    /* The server task is the only one that changes the generation. */
    settle_reservation(viewer, viewer->generation, &reply);
}

static bool take_reply(app_web_viewer_t *viewer, app_web_reply_t *out)
{
    portENTER_CRITICAL(&s_lock);
    const bool ok = viewer->queued_replies > 0;
    if (ok) {
        *out = viewer->replies[viewer->first_reply];
        viewer->first_reply = (viewer->first_reply + 1) % REPLY_SLOTS;
        viewer->queued_replies--;
    }
    portEXIT_CRITICAL(&s_lock);
    return ok;
}

void app_web_viewer_pong(app_web_viewer_t *viewer, const uint8_t *data, size_t len)
{
    portENTER_CRITICAL(&s_lock);
    memcpy(viewer->pong, data, len);
    viewer->pong_len = (uint8_t)len;
    viewer->pong_pending = true;
    portEXIT_CRITICAL(&s_lock);
    xTaskNotifyGive(viewer->task);
}

/* --- Viewer task --- */

static void add_frame(app_web_viewer_t *viewer, app_web_opcode_t opcode, const void *data,
                      size_t len)
{
    uint8_t *out = viewer->batch + viewer->batch_len;
    const size_t header = app_web_encode_frame(opcode, len, out);
    memcpy(out + header, data, len);
    viewer->batch_len += header + len;
}

static void add_pong(app_web_viewer_t *viewer)
{
    /* Written in place: the payload is too large for a copy on the stack. */
    uint8_t *out = viewer->batch + viewer->batch_len;
    portENTER_CRITICAL(&s_lock);
    if (viewer->pong_pending) {
        const size_t header = app_web_encode_frame(APP_WEB_OP_PONG, viewer->pong_len, out);
        memcpy(out + header, viewer->pong, viewer->pong_len);
        viewer->batch_len += header + viewer->pong_len;
        viewer->pong_pending = false;
    }
    portEXIT_CRITICAL(&s_lock);
}

static void add_replies(app_web_viewer_t *viewer)
{
    app_web_reply_t reply;
    /* Bounded, since new ones can arrive meanwhile. */
    for (unsigned i = 0; i < REPLY_SLOTS && take_reply(viewer, &reply); i++) {
        const size_t len = app_web_format_reply(&reply, viewer->json);
        add_frame(viewer, APP_WEB_OP_TEXT, viewer->json, len);
    }
}

/* --- Tool streaming: a tool's pump hook, on this viewer's task --- */

bool app_web_viewer_push_capture(app_web_viewer_t *viewer, uint16_t seq,
                                 const void *payload, size_t len)
{
    const size_t chunk = 3 + len; /* u8 type + u16le seq + payload. */
    if (atomic_load(&viewer->stop) ||
            viewer->batch_len + APP_WEB_FRAME_HEADER + chunk > BATCH_SIZE) {
        return false; /* Batch full or closing: the caller keeps the chunk. */
    }
    uint8_t *out = viewer->batch + viewer->batch_len;
    const size_t n = app_web_encode_capture_chunk(seq, payload, len, out + APP_WEB_FRAME_HEADER);
    const size_t header = app_web_encode_frame(APP_WEB_OP_BINARY, n, out);
    viewer->batch_len += header + n;
    return true;
}

bool app_web_viewer_event(app_web_viewer_t *viewer, const char *tool, const char *text)
{
    if (atomic_load(&viewer->stop)) {
        return false;
    }
    const size_t len = app_web_format_tool_event(tool, text, viewer->json);
    if (viewer->batch_len + APP_WEB_FRAME_HEADER + len > BATCH_SIZE) {
        return false;
    }
    add_frame(viewer, APP_WEB_OP_TEXT, viewer->json, len);
    return true;
}

static bool same_settings(const app_uart_settings_t *a, const app_uart_settings_t *b)
{
    return a->baud == b->baud && a->data_bits == b->data_bits && a->parity == b->parity &&
           a->stop_bits == b->stop_bits;
}

/* Field by field: the structs have padding, and only the granted pins count. */
static bool same_grants(const app_pins_grant_t *a, const app_pins_grant_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        const uint8_t npins = a[i].npins < sizeof(a[i].pins) ? a[i].npins : sizeof(a[i].pins);
        if (a[i].tool != b[i].tool || a[i].running != b[i].running ||
                a[i].degraded != b[i].degraded || a[i].npins != b[i].npins ||
                memcmp(a[i].pins, b[i].pins, npins) != 0) {
            return false;
        }
    }
    return true;
}

/* Counters alone do not count as a change: they can change all the time. A pin
 * grant or a pending confirmation is one: the status shows it at once. */
static void add_status_when_due(app_web_viewer_t *viewer, bool first)
{
    const app_uart_settings_t settings = app_uart_get_settings();
    app_pins_grant_t tools[APP_PIN_TOOL_COUNT];
    const size_t ntools = app_pins_snapshot(tools, APP_PIN_TOOL_COUNT);
    portENTER_CRITICAL(&s_lock);
    const unsigned open_viewers = s_service->open_viewers;
    portEXIT_CRITICAL(&s_lock);
    const TickType_t now = xTaskGetTickCount();
    if (!first && now - viewer->status_at < pdMS_TO_TICKS(STATUS_MS) &&
            open_viewers == viewer->status.viewers && ntools == viewer->status.ntools &&
            same_grants(tools, viewer->status.tools, ntools) &&
            same_settings(&settings, &viewer->status.settings)) {
        return;
    }
    if (viewer->batch_len + MAX_JSON_FRAME > BATCH_SIZE) {
        return; /* A pump filled the batch; the status waits for the next cycle. */
    }
    viewer->status = (app_web_status_t) {
        .settings = settings,
        .uart = app_uart_get_stats(),
        .dropped = app_record_stats(s_service->record).dropped_bytes,
        .viewers = open_viewers,
    };
    memcpy(viewer->status.tools, tools, ntools * sizeof(tools[0]));
    viewer->status.ntools = ntools;
    viewer->status_at = now;
    const size_t len = app_web_format_status(&viewer->status, viewer->json);
    add_frame(viewer, APP_WEB_OP_TEXT, viewer->json, len);
}

static bool add_entry(app_web_viewer_t *viewer)
{
    /* Read behind the longest header, then close the gap if a short one will do. */
    uint8_t *out = viewer->batch + viewer->batch_len;
    uint8_t *payload = out + APP_WEB_FRAME_HEADER + APP_WEB_ENTRY_HEADER;
    app_record_entry_t entry;
    if (app_record_read(s_service->record, viewer->cursor, &entry, payload,
                        APP_RECORD_MAX_PAYLOAD) != ESP_OK) {
        return false; /* Caught up. */
    }
    const size_t len = APP_WEB_ENTRY_HEADER + entry.len;
    const size_t header = app_web_encode_frame(APP_WEB_OP_BINARY, len, out);
    app_web_encode_entry(&entry, out + header);
    if (header != APP_WEB_FRAME_HEADER) {
        memmove(out + header + APP_WEB_ENTRY_HEADER, payload, entry.len);
    }
    viewer->batch_len += header + len;
    viewer->cursor = entry.next;
    return true;
}

/* Returns whether there may be more. */
static bool add_entries(app_web_viewer_t *viewer)
{
    while (viewer->batch_len + MAX_ENTRY_FRAME <= BATCH_SIZE) {
        if (!add_entry(viewer)) {
            return false;
        }
    }
    return true;
}

static bool send_batch(app_web_viewer_t *viewer)
{
    /* Not httpd_ws_send_frame_async(): it looks the session up without a lock, does
     * not notice partial writes and needs two packets per frame. A blocking lwIP
     * send() is short only if the socket's send timeout expired, and then the
     * stream is broken inside a frame: the viewer has to go. */
    const ssize_t sent = send(viewer->fd, viewer->batch, viewer->batch_len, 0);
    const bool ok = sent >= 0 && (size_t)sent == viewer->batch_len;
    viewer->batch_len = 0;
    return ok;
}

/* --- Tool channels: the viewer task runs one command at a time --- */

/* The registered tool for an arbiter tool, or NULL when it has none. */
static const app_web_tool_t *find_tool(app_pin_tool_t tool)
{
    const char *name = app_pins_tool_name(tool);
    for (size_t i = 0; name != NULL && i < s_service->ntools; i++) {
        if (strcmp(s_service->tools[i].name, name) == 0) {
            return &s_service->tools[i];
        }
    }
    return NULL;
}

/* Adds the one tool_result a command answers with. Viewer task only. */
static void send_tool_result(app_web_viewer_t *viewer, app_pin_tool_t tool, const char *cmd,
                             bool ok, const char *data, const char *error, uint16_t code)
{
    const size_t len = app_web_format_tool_result(app_pins_tool_name(tool), cmd, ok, data, error,
                                                  code, viewer->json);
    add_frame(viewer, APP_WEB_OP_TEXT, viewer->json, len);
}

static void tool_start(app_web_viewer_t *viewer, app_pin_tool_t pin_tool,
                       const app_web_tool_t *tool)
{
    app_pins_conflict_t conflicts[APP_PIN_TOOL_COUNT];
    size_t nconflicts = 0;
    switch (app_pins_start(pin_tool, conflicts, APP_PIN_TOOL_COUNT, &nconflicts)) {
    case APP_PINS_START_OK: {
        const esp_err_t err = tool->start(tool->ctx);
        if (err != ESP_OK) {
            (void)app_pins_stop(pin_tool); /* The grant follows the tool, not the other way. */
            send_tool_result(viewer, pin_tool, "start", false, NULL, "tool", (uint16_t)err);
            return;
        }
        send_tool_result(viewer, pin_tool, "start", true, NULL, NULL, 0);
        return;
    }
    case APP_PINS_START_NEED_CONFIRM: {
        uint8_t id[4];
        const uint32_t random = esp_random();
        id[0] = (uint8_t)random;
        id[1] = (uint8_t)(random >> 8);
        id[2] = (uint8_t)(random >> 16);
        id[3] = (uint8_t)(random >> 24);
        portENTER_CRITICAL(&s_lock);
        const bool taken = s_service->pending[pin_tool].viewer != NULL;
        if (!taken) {
            s_service->pending[pin_tool].viewer = viewer;
            memcpy(s_service->pending[pin_tool].id, id, sizeof(id));
        }
        portEXIT_CRITICAL(&s_lock);
        if (taken) {
            /* Cannot happen: app_pins refuses a start while one is pending. */
            (void)app_pins_cancel(pin_tool);
            send_tool_result(viewer, pin_tool, "start", false, NULL, "refused", 0);
            return;
        }
        /* Only the viewer that asked sees it, and only it may answer. */
        const size_t len =
            app_web_format_confirm(id, pin_tool, conflicts, nconflicts, viewer->json);
        add_frame(viewer, APP_WEB_OP_TEXT, viewer->json, len);
        return;
    }
    default: /* APP_PINS_START_REFUSED */
        send_tool_result(viewer, pin_tool, "start", false, NULL, "refused", 0);
        return;
    }
}

static void tool_stop(app_web_viewer_t *viewer, app_pin_tool_t pin_tool,
                      const app_web_tool_t *tool)
{
    /* Stop the tool before releasing the grant: the driver's stop waits for an
     * in-flight operation (a chip erase holds the bus for minutes) before the
     * pins go idle. Releasing the grant first would let another client take it
     * while this tool still drives the pins — the arbiter's one hard rule. A
     * failed stop keeps the grant: failing closed beats a double start. */
    const esp_err_t herr = tool->stop(tool->ctx);
    if (herr != ESP_OK) {
        ESP_LOGW(TAG, "stop of %s failed: %s", app_pins_tool_name(pin_tool),
                 esp_err_to_name(herr));
        send_tool_result(viewer, pin_tool, "stop", false, NULL, "tool", (uint16_t)herr);
        return;
    }
    const esp_err_t err = app_pins_stop(pin_tool);
    if (err == ESP_ERR_INVALID_STATE) {
        send_tool_result(viewer, pin_tool, "stop", false, NULL, "refused", 0);
        return;
    }
    if (err != ESP_OK) {
        send_tool_result(viewer, pin_tool, "stop", false, NULL, "tool", (uint16_t)err);
        return;
    }
    send_tool_result(viewer, pin_tool, "stop", true, NULL, NULL, 0);
}

static void tool_op(app_web_viewer_t *viewer, const app_web_message_t *message,
                    const app_web_tool_t *tool)
{
    if (tool->op == NULL) {
        send_tool_result(viewer, message->tool, message->cmd, false, NULL, "bad_request", 0);
        return;
    }
    viewer->tool_data[APP_WEB_TOOL_DATA_SIZE - 1] = '\0';
    const esp_err_t err = tool->op(message->cmd, message->args, tool->ctx, viewer->tool_data,
                                   APP_WEB_TOOL_DATA_SIZE, viewer);
    if (err == ESP_OK) {
        send_tool_result(viewer, message->tool, message->cmd, true, viewer->tool_data, NULL, 0);
    } else if (err == ESP_ERR_NOT_FOUND) {
        send_tool_result(viewer, message->tool, message->cmd, false, NULL, "bad_request", 0);
    } else {
        send_tool_result(viewer, message->tool, message->cmd, false, NULL, "tool", (uint16_t)err);
    }
}

/* A confirm answer: only the viewer that requested the pending start, and only
 * while that start is still pending, may run it. */
static void run_confirm(app_web_viewer_t *viewer, const app_web_message_t *message)
{
    int slot = -1;
    portENTER_CRITICAL(&s_lock);
    for (size_t i = 0; i < APP_PIN_TOOL_COUNT && slot < 0; i++) {
        if (s_service->pending[i].viewer != NULL &&
                memcmp(s_service->pending[i].id, message->confirm_id,
                       sizeof(message->confirm_id)) == 0) {
            slot = (int)i;
        }
    }
    const bool owned = slot >= 0 && s_service->pending[slot].viewer == viewer;
    if (owned) {
        s_service->pending[slot].viewer = NULL;
        memset(s_service->pending[slot].id, 0, sizeof(s_service->pending[slot].id));
    }
    portEXIT_CRITICAL(&s_lock);
    if (!owned) {
        /* Wrong session, stale or unknown: the stage-1 error, and a pending
         * start stays with its own viewer. */
        if (app_web_viewer_reserve_reply(viewer)) {
            app_web_viewer_reply(viewer, (app_web_reply_t) {
                .code = APP_WEB_REPLY_BAD_REQUEST
            });
        }
        return;
    }
    const app_pin_tool_t pin_tool = (app_pin_tool_t)slot;
    if (!message->accept) {
        (void)app_pins_cancel(pin_tool);
        send_tool_result(viewer, pin_tool, "start", false, NULL, "refused", 0);
        return;
    }
    const esp_err_t err = app_pins_confirm(pin_tool);
    const app_web_tool_t *tool = err == ESP_OK ? find_tool(pin_tool) : NULL;
    if (err != ESP_OK || tool == NULL) {
        /* The pending start went away another way; nothing was granted. */
        send_tool_result(viewer, pin_tool, "start", false, NULL, "refused", 0);
        return;
    }
    const esp_err_t herr = tool->start(tool->ctx);
    if (herr != ESP_OK) {
        (void)app_pins_stop(pin_tool); /* Roll back the grant the confirm made. */
        send_tool_result(viewer, pin_tool, "start", false, NULL, "tool", (uint16_t)herr);
        return;
    }
    send_tool_result(viewer, pin_tool, "start", true, NULL, NULL, 0);
}

static void run_tool_command(app_web_viewer_t *viewer, const app_web_message_t *message)
{
    if (message->type == APP_WEB_MSG_CONFIRM) {
        run_confirm(viewer, message);
        return;
    }
    const app_web_tool_t *tool = find_tool(message->tool);
    if (tool == NULL) {
        send_tool_result(viewer, message->tool, message->cmd, false, NULL, "bad_request", 0);
        return;
    }
    if (strcmp(message->cmd, "start") == 0) {
        tool_start(viewer, message->tool, tool);
    } else if (strcmp(message->cmd, "stop") == 0) {
        tool_stop(viewer, message->tool, tool);
    } else {
        tool_op(viewer, message, tool);
    }
}

/* Runs the one tool command a viewer may have at a time, if any. Viewer task
 * only; the server task cannot write tool_cmd while tool_ready is set. */
static void take_tool_command(app_web_viewer_t *viewer)
{
    if (atomic_load(&viewer->tool_ready)) {
        run_tool_command(viewer, &viewer->tool_cmd);
        atomic_store(&viewer->tool_ready, false);
    }
}

/* Returns when the socket is no longer used, but still open. */
static void stream(app_web_viewer_t *viewer)
{
    viewer->batch_len = 0;
    const size_t len = app_web_format_hello(s_service->boot, viewer->resumed, viewer->head,
                                            viewer->json);
    add_frame(viewer, APP_WEB_OP_TEXT, viewer->json, len);
    bool first = true;
    while (true) {
        const bool stop = atomic_load(&viewer->stop); /* Before the replies: none is missed. */
        add_replies(viewer);
        add_pong(viewer);
        if (stop) {
            add_frame(viewer, APP_WEB_OP_CLOSE, "", 0);
            (void)send_batch(viewer);
            return;
        }
        take_tool_command(viewer);
        for (size_t i = 0; i < s_service->ntools; i++) {
            if (s_service->tools[i].pump != NULL) {
                (void)s_service->tools[i].pump(viewer, s_service->tools[i].ctx);
            }
        }
        add_status_when_due(viewer, first);
        first = false;
        const bool more = add_entries(viewer);
        if (viewer->batch_len && !send_batch(viewer)) {
            ESP_LOGI(TAG, "viewer gone or too slow; closing it");
            /* Makes the server task see the end of the connection and close it. */
            (void)shutdown(viewer->fd, SHUT_RDWR);
            return;
        }
        if (!more) {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(POLL_MS));
        }
    }
}

static void viewer_task(void *arg)
{
    app_web_viewer_t *viewer = arg;
    while (true) {
        xSemaphoreTake(viewer->start, portMAX_DELAY);
        stream(viewer);
        xSemaphoreGive(viewer->finished);
    }
}

/* --- Worker task: UART calls that can wait for seconds --- */

static void worker_task(void *arg)
{
    const service_t *service = arg;
    while (true) {
        command_t command;
        xQueueReceive(service->commands, &command, portMAX_DELAY);
        const bool set = command.set;
        const esp_err_t err = set ? app_uart_apply(&command.settings) : app_uart_send_break();
        const app_web_reply_t failure = {
            .code = !set ? APP_WEB_REPLY_UART_BREAK : err == ESP_ERR_INVALID_ARG ?
            APP_WEB_REPLY_BAD_SETTINGS : APP_WEB_REPLY_UART_SET,
        };
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "%s failed: %s", set ? "settings" : "break", esp_err_to_name(err));
        }
        settle_reservation(command.viewer, command.generation, err == ESP_OK ? NULL : &failure);
    }
}

bool app_web_viewer_command(app_web_viewer_t *viewer, const app_web_message_t *command)
{
    if (!app_web_viewer_reserve_reply(viewer)) {
        return false;
    }
    const command_t item = {
        .viewer = viewer,
        .generation = viewer->generation,
        .set = command->type == APP_WEB_MSG_SET,
        .settings = command->settings,
    };
    if (xQueueSend(s_service->commands, &item, 0) != pdTRUE) {
        app_web_viewer_reply(viewer, (app_web_reply_t) {
            .code = command->type == APP_WEB_MSG_SET ? APP_WEB_REPLY_UART_SET :
                    APP_WEB_REPLY_UART_BREAK,
        });
    }
    return true;
}

/* --- Opening and closing: server task --- */

/* Keeps the server's own frames, such as its protocol error reply, off a socket
 * that belongs to a viewer task. */
static int refuse_server_send(httpd_handle_t server, int fd, const char *data, size_t len, int flags)
{
    return HTTPD_SOCK_ERR_FAIL;
}

app_web_viewer_t *app_web_viewer_find(int fd)
{
    for (size_t i = 0; s_service && i < MAX_VIEWERS; i++) {
        if (s_service->viewers[i].fd == fd) {
            return &s_service->viewers[i];
        }
    }
    return NULL;
}

app_web_viewer_t *app_web_viewer_open(httpd_handle_t server, int fd,
                                      const app_web_message_t *open)
{
    app_web_viewer_t *viewer = app_web_viewer_find(-1);
    if (!viewer || httpd_sess_set_send_override(server, fd, refuse_server_send) != ESP_OK) {
        return NULL;
    }
    viewer->fd = fd;
    viewer->head = app_record_stats(s_service->record).head;
    viewer->resumed = strcmp(open->boot, s_service->boot) == 0 && open->cursor <= viewer->head;
    viewer->cursor = viewer->resumed ? open->cursor : 0;
    viewer->proto = open->proto;
    atomic_store(&viewer->stop, false);
    portENTER_CRITICAL(&s_lock);
    s_service->open_viewers++;
    portEXIT_CRITICAL(&s_lock);
    xSemaphoreGive(viewer->start);
    return viewer;
}

void app_web_viewer_close(app_web_viewer_t *viewer)
{
    /* A healthy viewer sends its last replies and a close frame, and is done. */
    atomic_store(&viewer->stop, true);
    xTaskNotifyGive(viewer->task);
    if (xSemaphoreTake(viewer->finished, pdMS_TO_TICKS(CLOSE_GRACE_MS)) != pdTRUE) {
        /* Its send is blocked. This aborts it, and any later one fails at once, so
         * the wait is short. The viewer waits for nothing the server task holds. */
        (void)shutdown(viewer->fd, SHUT_RDWR);
        xSemaphoreTake(viewer->finished, portMAX_DELAY);
    }
    portENTER_CRITICAL(&s_lock);
    viewer->generation++; /* Commands still running no longer concern this slot. */
    viewer->first_reply = 0;
    viewer->queued_replies = 0;
    viewer->reserved_replies = 0;
    viewer->pong_pending = false;
    s_service->open_viewers--;
    /* Confirmations this viewer asked for die with it. */
    app_pin_tool_t abandoned[APP_PIN_TOOL_COUNT];
    size_t nabandoned = 0;
    for (size_t i = 0; i < APP_PIN_TOOL_COUNT; i++) {
        if (s_service->pending[i].viewer == viewer) {
            abandoned[nabandoned++] = (app_pin_tool_t)i;
            s_service->pending[i].viewer = NULL;
            memset(s_service->pending[i].id, 0, sizeof(s_service->pending[i].id));
        }
    }
    portEXIT_CRITICAL(&s_lock);
    viewer->fd = -1;
    atomic_store(&viewer->tool_ready, false);
    for (size_t i = 0; i < nabandoned; i++) {
        (void)app_pins_cancel(abandoned[i]);
    }
}

bool app_web_viewer_tool(app_web_viewer_t *viewer, const app_web_message_t *message)
{
    if (viewer->proto < APP_WEB_PROTO_VERSION) {
        /* Tool channels need protocol 2: the stage-1 error reply. */
        if (!app_web_viewer_reserve_reply(viewer)) {
            return false;
        }
        app_web_viewer_reply(viewer, (app_web_reply_t) {
            .code = APP_WEB_REPLY_BAD_REQUEST
        });
        return true;
    }
    if (atomic_load(&viewer->tool_ready)) {
        return false; /* One tool command at a time; the caller closes the viewer. */
    }
    viewer->tool_cmd = *message;
    atomic_store(&viewer->tool_ready, true);
    xTaskNotifyGive(viewer->task);
    return true;
}

void app_web_pins_changed(void)
{
    if (!s_service) {
        return;
    }
    /* A viewer that closed meanwhile just wakes for nothing; one that opened
     * late sees the change within the poll anyway. */
    for (size_t i = 0; i < MAX_VIEWERS; i++) {
        if (s_service->viewers[i].fd >= 0) {
            xTaskNotifyGive(s_service->viewers[i].task);
        }
    }
}

void app_web_viewers_keep(httpd_handle_t server)
{
    for (size_t i = 0; i < MAX_VIEWERS; i++) {
        if (s_service->viewers[i].fd >= 0) {
            (void)httpd_sess_update_lru_counter(server, s_service->viewers[i].fd);
        }
    }
}

/* --- Creation and rollback --- */

static bool create_viewer(app_web_viewer_t *viewer)
{
    viewer->start = xSemaphoreCreateBinary();
    viewer->finished = xSemaphoreCreateBinary();
    viewer->batch = heap_caps_malloc(BATCH_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return viewer->start && viewer->finished && viewer->batch &&
           xTaskCreate(viewer_task, "web_viewer", TASK_STACK_SIZE, viewer, VIEWER_PRIORITY,
                       &viewer->task) == pdPASS;
}

esp_err_t app_web_viewers_create(app_record_handle_t record, const char *boot,
                                 const app_web_tool_t *tools, size_t ntools)
{
    service_t *service = calloc(1, sizeof(*service));
    if (!service) {
        return ESP_ERR_NO_MEM;
    }
    service->record = record;
    service->boot = boot;
    service->tools = tools;
    service->ntools = ntools;
    for (size_t i = 0; i < MAX_VIEWERS; i++) {
        service->viewers[i].fd = -1;
    }
    s_service = service;
    service->commands = xQueueCreate(WORKER_QUEUE_LENGTH, sizeof(command_t));
    bool ok = service->commands &&
              xTaskCreate(worker_task, "web_worker", TASK_STACK_SIZE, service, WORKER_PRIORITY,
                          &service->worker) == pdPASS;
    for (size_t i = 0; ok && i < MAX_VIEWERS; i++) {
        ok = create_viewer(&service->viewers[i]);
    }
    return ok ? ESP_OK : ESP_ERR_NO_MEM;
}

void app_web_viewers_destroy(void)
{
    service_t *service = s_service;
    if (!service) {
        return;
    }
    /* No viewer has been opened yet, so every task waits for work and holds nothing. */
    for (size_t i = 0; i < MAX_VIEWERS; i++) {
        app_web_viewer_t *viewer = &service->viewers[i];
        if (viewer->task) {
            vTaskDelete(viewer->task);
        }
        if (viewer->start) {
            vSemaphoreDelete(viewer->start);
        }
        if (viewer->finished) {
            vSemaphoreDelete(viewer->finished);
        }
        heap_caps_free(viewer->batch);
    }
    if (service->worker) {
        vTaskDelete(service->worker);
    }
    if (service->commands) {
        vQueueDelete(service->commands);
    }
    s_service = NULL;
    free(service);
}
