// SPDX-License-Identifier: Apache-2.0
/* Runs the real download task against a fake HTTP server, while the target goes on
 * printing. Every line of the target has its number, so a hole in the file shows. */
#include <inttypes.h>
#include <string.h>

#include "app_web_download.h"
#include "idf_shim.h"
#include "test_util.h"

#define RING_SIZE       (4u << 20) /* As on the device. */
#define HEADER_SIZE     24u        /* Per entry in the ring. */
#define LINE_SIZE       8u         /* "0000001\n" */
#define ENTRY_SIZE      64u        /* What the UART driver delivers at a time. */
#define SOCKET          7

static uint8_t s_ring[RING_SIZE];
static app_record_handle_t s_record;
static uint32_t s_line;             /* Number of the next line printed. */

static struct {
    uint8_t file[2 * RING_SIZE];
    size_t len;
    int chunks;
    bool complete, connection_ended;
    void (*during_send)(void);
} http;

static void print_entry(void)
{
    char data[ENTRY_SIZE + 1];
    for (size_t used = 0; used < ENTRY_SIZE; used += LINE_SIZE) {
        snprintf(data + used, LINE_SIZE + 1, "%07" PRIu32 "\n", s_line++);
    }
    CHECK(app_record_append(s_record, APP_RECORD_SRC_UART, APP_RECORD_KIND_IN, idf_time_us,
                            data, ENTRY_SIZE) == ESP_OK);
}

/* bytes of the ring, not of the target's output. */
static void print_ring_bytes(size_t bytes)
{
    for (size_t used = 0; used < bytes; used += HEADER_SIZE + ENTRY_SIZE) {
        print_entry();
    }
}

static void report(const char *text)
{
    CHECK(app_record_append(s_record, APP_RECORD_SRC_SYSTEM, APP_RECORD_KIND_EVENT, idf_time_us,
                            text, strlen(text)) == ESP_OK);
}

/* --- The fake server --- */

int httpd_req_to_sockfd(httpd_req_t *req)
{
    return req->fd;
}

esp_err_t httpd_req_async_handler_begin(httpd_req_t *req, httpd_req_t **out)
{
    *out = req;
    return ESP_OK;
}

esp_err_t httpd_req_async_handler_complete(httpd_req_t *req)
{
    CHECK(req->fd == SOCKET);
    return ESP_OK;
}

esp_err_t httpd_resp_set_type(httpd_req_t *req, const char *type)
{
    (void)req, (void)type;
    return ESP_OK;
}

esp_err_t httpd_resp_set_hdr(httpd_req_t *req, const char *name, const char *value)
{
    (void)req, (void)name, (void)value;
    return ESP_OK;
}

esp_err_t httpd_resp_send_chunk(httpd_req_t *req, const char *data, ssize_t len)
{
    CHECK(req->fd == SOCKET && !http.complete && !http.connection_ended);
    if (len == 0) {
        http.complete = true;
        return ESP_OK;
    }
    CHECK(http.len + (size_t)len <= sizeof(http.file));
    memcpy(http.file + http.len, data, (size_t)len);
    http.len += (size_t)len;
    http.chunks++;
    if (http.during_send) {
        http.during_send();
    }
    return ESP_OK;
}

/* Takes the place of the C library's. */
int shutdown(int fd, int how)
{
    (void)how;
    CHECK(fd == SOCKET);
    http.connection_ended = true;
    return 0;
}

/* --- Helpers --- */

static void start_with(size_t capacity)
{
    const app_record_config_t config = { .buffer = s_ring, .capacity = capacity };
    CHECK(app_record_create(&config, &s_record) == ESP_OK);
    CHECK(app_web_download_create(s_record) == ESP_OK);
    s_line = 0;
}

static void start(void)
{
    start_with(sizeof(s_ring));
}

static void stop(void)
{
    app_web_download_destroy();
    app_record_destroy(&s_record);
}

static void download(app_web_download_format_t format, void (*during_send)(void))
{
    httpd_req_t req = { .fd = SOCKET };
    memset(&http, 0, sizeof(http));
    http.during_send = during_send;
    CHECK(app_web_download_begin(&req, format) == ESP_OK);
    CHECK(app_web_download_begin(&req, format) == ESP_ERR_INVALID_STATE); /* One at a time. */
    idf_run_task("web_download");
    CHECK(http.complete != http.connection_ended); /* What the browser can tell apart. */
}

/* The file is lines without a hole up to end. Returns the number of the first one. */
static uint32_t check_lines(uint32_t end)
{
    CHECK(http.len > 0 && http.len % LINE_SIZE == 0);
    char expected[LINE_SIZE + 1];
    const uint32_t count = (uint32_t)(http.len / LINE_SIZE);
    for (uint32_t i = 0; i < count; i++) {
        snprintf(expected, sizeof(expected), "%07" PRIu32 "\n", end - count + i);
        CHECK(memcmp(http.file + i * LINE_SIZE, expected, LINE_SIZE) == 0);
    }
    return end - count;
}

/* --- Raw --- */

static void test_empty_record(void)
{
    start();
    download(APP_WEB_DOWNLOAD_RAW, NULL);
    CHECK(http.complete && http.len == 0);
    app_record_clear(s_record);
    download(APP_WEB_DOWNLOAD_RAW, NULL);
    CHECK(http.complete && http.len == 0);
    stop();
}

static void test_everything_while_there_is_room(void)
{
    start();
    print_ring_bytes(RING_SIZE / 2);
    report("break received"); /* Not from the target, so not in this file. */
    print_ring_bytes(1000);
    const uint32_t end = s_line;
    download(APP_WEB_DOWNLOAD_RAW, print_entry);
    CHECK(http.complete);
    CHECK(check_lines(end) == 0); /* What arrived meanwhile is not included. */
    stop();
}

/* 46 KB arrived during each send of 4 KB: the record overtakes the download. */
static void print_much(void)
{
    print_ring_bytes(46 * 1024);
}

static void test_overtaken_download_fails(void)
{
    start();
    print_ring_bytes(2 * RING_SIZE);
    download(APP_WEB_DOWNLOAD_RAW, print_much);
    CHECK(!http.complete);
    stop();
}

/* 921600 baud during a send that stands still for as long as the server allows. */
static void print_five_seconds_once(void)
{
    if (http.chunks == 1) {
        for (uint32_t bytes = 0; bytes < 5 * 92160; bytes += ENTRY_SIZE) {
            print_entry();
        }
    }
}

static void test_full_record_survives_a_stall(void)
{
    start();
    print_ring_bytes(2 * RING_SIZE);
    const uint32_t end = s_line;
    download(APP_WEB_DOWNLOAD_RAW, print_five_seconds_once);
    CHECK(http.complete);
    (void)check_lines(end);
    CHECK(http.len > RING_SIZE / 2); /* Most of what is recorded. */
    stop();
}

/* Not full yet, but it would be after a few sends. */
static void test_nearly_full_record_survives_a_stall(void)
{
    start();
    print_ring_bytes(RING_SIZE - 4096);
    const uint32_t end = s_line;
    download(APP_WEB_DOWNLOAD_RAW, print_five_seconds_once);
    CHECK(http.complete);
    (void)check_lines(end);
    stop();
}

/* A ring that is smaller than the headroom for the full-size one. */
static void test_small_record(void)
{
    start_with(256 * 1024);
    print_ring_bytes(100 * 1024);
    download(APP_WEB_DOWNLOAD_RAW, NULL);
    CHECK(http.complete && check_lines(s_line) == 0);
    print_ring_bytes(512 * 1024);
    download(APP_WEB_DOWNLOAD_RAW, print_entry);
    CHECK(http.complete && http.len > 64 * 1024);
    stop();
}

/* --- Clearing --- */

static void clear_once(void)
{
    if (http.chunks == 3) {
        app_record_clear(s_record);
    }
}

static void clear_and_report_once(void)
{
    if (http.chunks == 3) {
        app_record_clear(s_record);
        report("record cleared");
    }
}

static void test_cleared_download_fails(void)
{
    static void (*const clears[])(void) = { clear_once, clear_and_report_once };
    for (size_t i = 0; i < sizeof(clears) / sizeof(clears[0]); i++) {
        start();
        print_ring_bytes(RING_SIZE / 4);
        download(APP_WEB_DOWNLOAD_RAW, clears[i]);
        CHECK(!http.complete);
        download(APP_WEB_DOWNLOAD_TEXT, NULL);
        CHECK(http.complete); /* The next one is not affected. */
        print_ring_bytes(RING_SIZE / 4);
        download(APP_WEB_DOWNLOAD_TEXT, clears[i]);
        CHECK(!http.complete);
        stop();
    }
}

/* --- Text --- */

static size_t count_text(const char *text)
{
    size_t count = 0;
    const uint8_t *from = http.file;
    while ((from = memmem(from, (size_t)(http.file + http.len - from), text, strlen(text)))) {
        from += strlen(text);
        count++;
    }
    return count;
}

/* Text says where something is missing, so it may go on, and it starts at the oldest. */
static void test_text_marks_what_is_missing(void)
{
    start();
    print_ring_bytes(2 * RING_SIZE);
    const uint32_t oldest = s_line - (uint32_t)(RING_SIZE / (HEADER_SIZE + ENTRY_SIZE) *
                                                (ENTRY_SIZE / LINE_SIZE));
    download(APP_WEB_DOWNLOAD_TEXT, print_five_seconds_once);
    CHECK(http.complete);
    CHECK(count_text("-- earlier output was dropped --\n") == 2);
    char first[LINE_SIZE + 1];
    snprintf(first, sizeof(first), "%07" PRIu32 "\n", oldest);
    CHECK(count_text(first) == 1);
    stop();
}

/* All that was left of it was overwritten, so there is nothing to mark. */
static void print_a_whole_record_once(void)
{
    if (http.chunks == 1) {
        print_ring_bytes(RING_SIZE);
    }
}

static void test_text_without_its_end_fails(void)
{
    start();
    print_ring_bytes(RING_SIZE / 4);
    download(APP_WEB_DOWNLOAD_TEXT, print_a_whole_record_once);
    CHECK(!http.complete);
    stop();
}

int main(void)
{
    RUN_TEST(test_empty_record);
    RUN_TEST(test_everything_while_there_is_room);
    RUN_TEST(test_overtaken_download_fails);
    RUN_TEST(test_full_record_survives_a_stall);
    RUN_TEST(test_nearly_full_record_survives_a_stall);
    RUN_TEST(test_small_record);
    RUN_TEST(test_cleared_download_fails);
    RUN_TEST(test_text_marks_what_is_missing);
    RUN_TEST(test_text_without_its_end_fails);
    return 0;
}
