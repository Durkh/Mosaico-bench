// SPDX-License-Identifier: Apache-2.0
#include "app_web_download.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include "app_record_tools.h"
#include "app_web_proto.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define TASK_STACK_SIZE     4096
#define TASK_PRIORITY       3 /* Below the live viewers. */
#define CHUNK_SIZE          4096
/* A raw file has no place to mark a hole, so it must stay ahead of the entries that new
 * output overwrites. This much of the ring can be overwritten before the first byte sent
 * is. The longest pause to outlast is a send that blocks for 5 s, after which the server
 * gives up. Meanwhile 921600 baud fills 634 KB: 92160 bytes/s, with a header of 24 bytes
 * for as few as 64. The rest is to spare. */
#define RAW_HEADROOM        (768u * 1024u)
/* Scratch for one rendered entry: the widest CSV is a single channel of 1016
 * sample bytes, 508 rows of at most 10 bytes plus the comment lines; the
 * widest text dump is three characters per payload byte. */
#define TOOL_RENDER_SIZE    (6u * 1024u)

static const char *TAG = "app_web";

typedef struct {
    httpd_req_t *req;               /* Asynchronous copy; owned by the download task. */
    int fd;
    app_web_download_format_t format;
    uint64_t start;                 /* Entries that end up to here are left out. */
    uint64_t end;                   /* Head of the record when the download began. */
} job_t;

typedef struct {
    app_record_handle_t record;
    TaskHandle_t task;
    QueueHandle_t jobs;
    SemaphoreHandle_t socket_idle;  /* Available while the task uses no socket. */
    int fd;                         /* Server task only: socket of the latest download. */

    /* Download task only. */
    job_t job;
    bool failed;
    size_t chunk_len;
    /* Rows written of the capture being stitched; 0 means the next ADC chunk
     * is its first, comment header and all. Reset per download and by the
     * "capture done" event. */
    uint32_t csv_rows;
    uint8_t *chunk;                 /* CHUNK_SIZE bytes, in PSRAM. */
    char *render;                   /* TOOL_RENDER_SIZE bytes, one rendered entry. */
    uint8_t payload[APP_RECORD_MAX_PAYLOAD];
} download_t;

static download_t *s_download;

static void flush(download_t *download)
{
    if (download->chunk_len && !download->failed) {
        /* Blocks for at most the socket's send timeout without progress. */
        download->failed = httpd_resp_send_chunk(download->job.req, (const char *)download->chunk,
                                                 (ssize_t)download->chunk_len) != ESP_OK;
    }
    download->chunk_len = 0;
}

static void write_out(void *ctx, const void *data, size_t len)
{
    download_t *download = ctx;
    const uint8_t *bytes = data;
    while (len && !download->failed) {
        const size_t space = CHUNK_SIZE - download->chunk_len;
        const size_t part = len < space ? len : space;
        memcpy(download->chunk + download->chunk_len, bytes, part);
        download->chunk_len += part;
        bytes += part;
        len -= part;
        if (download->chunk_len == CHUNK_SIZE) {
            flush(download);
        }
    }
}

/* Where a file begins: at the oldest entry, or for a raw one with RAW_HEADROOM. */
static uint64_t first_position(const app_record_stats_t *stats, app_web_download_format_t format)
{
    const uint64_t half = stats->capacity / 2; /* Of a small ring, leave the rest to send. */
    const uint64_t headroom = half < RAW_HEADROOM ? half : RAW_HEADROOM;
    const uint64_t unused = stats->capacity - (stats->head - stats->tail);
    if (format != APP_WEB_DOWNLOAD_RAW || unused >= headroom) {
        return stats->tail;
    }
    return stats->tail + headroom - unused;
}

/* Tool entries render through app_record_render_text; the stamp comes from
 * app_web_text_entry, so the file keeps its one shape. A rendered record is
 * one complete line without its terminator, so the download adds it: without
 * it the entry after a tool record would continue this line instead of
 * starting its own stamped one. An empty render (an unknown source) writes
 * nothing at all. */
static void write_tool_text(download_t *download, const app_record_entry_t *entry,
                            app_web_text_t *text)
{
    app_record_render_text(entry->source, entry->kind, download->payload, entry->len,
                           download->render, TOOL_RENDER_SIZE);
    size_t rendered = strlen(download->render);
    if (rendered != 0 && rendered + 1 < TOOL_RENDER_SIZE &&
            download->render[rendered - 1] != '\n') {
        download->render[rendered++] = '\n';
        download->render[rendered] = '\0';
    }
    app_record_entry_t tool = *entry;
    tool.len = (uint16_t)rendered;
    app_web_text_entry(text, &tool, (const uint8_t *)download->render, write_out, download);
}

static const char *const SOURCE_NAMES[] = { "system", "uart", "i2c", "spi", "adc", "pwm" };
static const char GAP_NOTE[] = "# gap: earlier entries were dropped\n";

/* ADC capture chunks become CSV; everything else is a comment, so a hole in
 * the data stays visible and never silent. A long capture is recorded as one
 * entry per slice (app_adc's record_window), so the slices are stitched into
 * one table: the first carries the comment header and row 0, later ones
 * continue the indices, and the "capture done" event ends the capture so the
 * next starts over at 0. Where a gap dropped entries, its note above marks
 * that the indices no longer match the capture's true sample times. */
static void write_csv_entry(download_t *download, const app_record_entry_t *entry)
{
    if (entry->flags & APP_RECORD_FLAG_GAP) {
        write_out(download, GAP_NOTE, sizeof(GAP_NOTE) - 1);
    }
    if (entry->source == APP_RECORD_SRC_ADC && entry->kind == APP_RECORD_KIND_EVENT) {
        download->csv_rows = 0;
    }
    if (entry->kind == APP_RECORD_KIND_IN && entry->source == APP_RECORD_SRC_ADC) {
        /* The row count follows the wire contract in app_record_tools.h,
         * (len - 8) / (2 * channels); a successful render has checked the
         * header, so channels is nonzero and the rows are whole. */
        const size_t written = app_record_render_csv_at(download->payload, entry->len,
                                                        download->csv_rows,
                                                        download->csv_rows == 0,
                                                        download->render, TOOL_RENDER_SIZE);
        if (written != (size_t)ESP_ERR_INVALID_SIZE && written != (size_t)ESP_ERR_INVALID_ARG) {
            write_out(download, download->render, written);
            download->csv_rows += (uint32_t)((entry->len - 8) / ((size_t)download->payload[4] * 2));
            return;
        }
    }
    char note[96];
    const char *name = entry->source < sizeof(SOURCE_NAMES) / sizeof(SOURCE_NAMES[0])
                       ? SOURCE_NAMES[entry->source]
                       : "tool";
    int len = snprintf(note, sizeof(note), "# skipped source %s kind %s %u bytes\n", name,
                       entry->kind == APP_RECORD_KIND_EVENT ? "event" : "in",
                       (unsigned)entry->len);
    if (len < 0 || (size_t)len >= sizeof(note)) {
        len = (int)sizeof(note) - 1;
    }
    write_out(download, note, (size_t)len);
}

/* Fails the download unless the file has everything from the start to the end of the job,
 * or text that says where it does not. */
static void write_entries(download_t *download)
{
    const job_t *job = &download->job;
    const bool raw = job->format == APP_WEB_DOWNLOAD_RAW;
    const bool csv = job->format == APP_WEB_DOWNLOAD_CSV;
    app_web_text_t text = { 0 };
    app_record_entry_t entry;
    uint64_t cursor = 0;
    bool started = false;
    while (!download->failed && job->start < job->end && cursor < job->end) {
        /* The end is where an entry ended. If it cannot be reached exactly, the rest was
         * cleared or overwritten. */
        if (app_record_read(download->record, cursor, &entry, download->payload,
                            sizeof(download->payload)) != ESP_OK || entry.next > job->end ||
                (raw && started && (entry.flags & APP_RECORD_FLAG_GAP))) {
            ESP_LOGW(TAG, "recording cleared or overwritten during a download");
            download->failed = true;
            return;
        }
        cursor = entry.next;
        if (cursor <= job->start) {
            continue;
        }
        started = true;
        if (raw) {
            if (entry.kind == APP_RECORD_KIND_IN) {
                write_out(download, download->payload, entry.len);
            }
        } else if (csv) {
            write_csv_entry(download, &entry);
        } else if (entry.kind == APP_RECORD_KIND_IN && entry.source >= APP_RECORD_SRC_I2C) {
            write_tool_text(download, &entry, &text);
        } else {
            app_web_text_entry(&text, &entry, download->payload, write_out, download);
        }
    }
}

static void send_file(download_t *download)
{
    httpd_req_t *req = download->job.req;
    const char *type;
    const char *name;
    switch (download->job.format) {
    case APP_WEB_DOWNLOAD_CSV:
        type = "text/csv; charset=utf-8";
        name = "mosaico-record.csv";
        break;
    case APP_WEB_DOWNLOAD_TEXT:
        type = "text/plain; charset=utf-8";
        name = "mosaico-uart.txt";
        break;
    default:
        type = "application/octet-stream";
        name = "mosaico-uart.bin";
        break;
    }
    char disposition[64];
    snprintf(disposition, sizeof(disposition), "attachment; filename=\"%s\"", name);
    download->failed = false;
    download->chunk_len = 0;
    download->csv_rows = 0;
    httpd_resp_set_type(req, type);
    httpd_resp_set_hdr(req, "Content-Disposition", disposition);
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    write_entries(download);
    flush(download);
    if (!download->failed) {
        download->failed = httpd_resp_send_chunk(req, NULL, 0) != ESP_OK;
    }
}

static void download_task(void *arg)
{
    download_t *download = arg;
    while (true) {
        xQueueReceive(download->jobs, &download->job, portMAX_DELAY);
        send_file(download);
        if (download->failed) {
            ESP_LOGW(TAG, "download not completed");
            /* An unfinished file must end the connection; the server task closes it. */
            (void)shutdown(download->job.fd, SHUT_RDWR);
        }
        xSemaphoreGive(download->socket_idle);
        (void)httpd_req_async_handler_complete(download->job.req);
    }
}

esp_err_t app_web_download_begin(httpd_req_t *req, app_web_download_format_t format)
{
    download_t *download = s_download;
    if (xSemaphoreTake(download->socket_idle, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    const app_record_stats_t stats = app_record_stats(download->record);
    job_t job = {
        .fd = httpd_req_to_sockfd(req),
        .format = format,
        .start = first_position(&stats, format),
        .end = stats.head,
    };
    const esp_err_t err = httpd_req_async_handler_begin(req, &job.req);
    if (err != ESP_OK) {
        xSemaphoreGive(download->socket_idle);
        return err;
    }
    download->fd = job.fd;
    /* Does not wait: the task took the previous job before the socket became idle. */
    xQueueSend(download->jobs, &job, portMAX_DELAY);
    return ESP_OK;
}

void app_web_download_release(int fd)
{
    download_t *download = s_download;
    if (!download || download->fd != fd) {
        return;
    }
    (void)shutdown(fd, SHUT_RDWR); /* Aborts a blocked send, so the wait is short. */
    xSemaphoreTake(download->socket_idle, portMAX_DELAY);
    xSemaphoreGive(download->socket_idle);
    download->fd = -1;
}

esp_err_t app_web_download_create(app_record_handle_t record)
{
    download_t *download = calloc(1, sizeof(*download));
    if (!download) {
        return ESP_ERR_NO_MEM;
    }
    s_download = download;
    download->record = record;
    download->fd = -1;
    download->chunk = heap_caps_malloc(CHUNK_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    download->render = heap_caps_malloc(TOOL_RENDER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    download->jobs = xQueueCreate(1, sizeof(job_t));
    download->socket_idle = xSemaphoreCreateBinary();
    if (!download->chunk || !download->render || !download->jobs || !download->socket_idle) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(download->socket_idle);
    return xTaskCreate(download_task, "web_download", TASK_STACK_SIZE, download, TASK_PRIORITY,
                       &download->task) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void app_web_download_destroy(void)
{
    download_t *download = s_download;
    if (!download) {
        return;
    }
    if (download->task) {
        vTaskDelete(download->task); /* No download has begun, so it holds nothing. */
    }
    if (download->socket_idle) {
        vSemaphoreDelete(download->socket_idle);
    }
    if (download->jobs) {
        vQueueDelete(download->jobs);
    }
    heap_caps_free(download->chunk);
    heap_caps_free(download->render);
    s_download = NULL;
    free(download);
}
