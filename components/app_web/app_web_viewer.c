// SPDX-License-Identifier: Apache-2.0
#include "app_web_viewer.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include "app_uart.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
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

/* Everything but entries always fits into an empty batch, with room for an entry. */
_Static_assert(2 * MAX_JSON_FRAME + REPLY_SLOTS * MAX_REPLY_FRAME + 2 * MAX_CONTROL_FRAME +
               MAX_ENTRY_FRAME <= BATCH_SIZE, "batch too small");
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
};

typedef struct {
    app_web_viewer_t *viewer;
    uint32_t generation;
    app_web_message_t message;
} command_t;

typedef struct {
    app_record_handle_t record;
    const char *boot;
    QueueHandle_t commands;
    TaskHandle_t worker;
    unsigned open_viewers;          /* Guarded by s_lock. */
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

static bool same_settings(const app_uart_settings_t *a, const app_uart_settings_t *b)
{
    return a->baud == b->baud && a->data_bits == b->data_bits && a->parity == b->parity &&
           a->stop_bits == b->stop_bits;
}

/* Counters alone do not count as a change: they can change all the time. */
static void add_status_when_due(app_web_viewer_t *viewer, bool first)
{
    const app_uart_settings_t settings = app_uart_get_settings();
    portENTER_CRITICAL(&s_lock);
    const unsigned open_viewers = s_service->open_viewers;
    portEXIT_CRITICAL(&s_lock);
    const TickType_t now = xTaskGetTickCount();
    if (!first && now - viewer->status_at < pdMS_TO_TICKS(STATUS_MS) &&
            open_viewers == viewer->status.viewers &&
            same_settings(&settings, &viewer->status.settings)) {
        return;
    }
    viewer->status = (app_web_status_t) {
        .settings = settings,
        .uart = app_uart_get_stats(),
        .dropped = app_record_stats(s_service->record).dropped_bytes,
        .viewers = open_viewers,
    };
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
        const bool set = command.message.type == APP_WEB_MSG_SET;
        const esp_err_t err = set ? app_uart_apply(&command.message.settings) :
                              app_uart_send_break();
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
        .viewer = viewer, .generation = viewer->generation, .message = *command,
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
    portEXIT_CRITICAL(&s_lock);
    viewer->fd = -1;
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

esp_err_t app_web_viewers_create(app_record_handle_t record, const char *boot)
{
    service_t *service = calloc(1, sizeof(*service));
    if (!service) {
        return ESP_ERR_NO_MEM;
    }
    service->record = record;
    service->boot = boot;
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
