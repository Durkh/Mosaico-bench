// SPDX-License-Identifier: Apache-2.0
/* Runs the real download task against a fake HTTP server, while the target goes on
 * printing. Every line of the target has its number, so a hole in the file shows.
 * The stage-2 tests append finished tool records (ADC capture, I2C op, PWM marker)
 * and pin what the csv and text downloads make of them. */
#include <inttypes.h>
#include <string.h>

#include "app_record_tools.h"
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

/* --- Stage-2 tool records --- */

static void put_u16le(uint8_t *out, uint16_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
}

static void put_u32le(uint8_t *out, uint32_t value)
{
    put_u16le(out, (uint16_t)value);
    put_u16le(out + 2, (uint16_t)(value >> 16));
}

/* A finished ADC capture: two channels, three rows, the channel-major planes
 * after the 8-byte header, exactly the shape the capture engine records. */
static void append_capture(void)
{
    const app_adc_capture_header_t header = {
        .rate_hz = 100000, .channels = 2, .trigger_edge = 0, .trigger_level = 1800,
    };
    uint8_t payload[8 + 12];
    app_adc_capture_header_encode(&header, payload);
    static const uint16_t ch0[3] = { 100, 200, 300 };
    static const uint16_t ch1[3] = { 1000, 2000, 3000 };
    for (size_t i = 0; i < 3; i++) {
        put_u16le(payload + 8 + 2 * i, ch0[i]);
        put_u16le(payload + 8 + 6 + 2 * i, ch1[i]);
    }
    CHECK(app_record_append(s_record, APP_RECORD_SRC_ADC, APP_RECORD_KIND_IN, idf_time_us,
                            payload, sizeof(payload)) == ESP_OK);
}

/* One slice of a long capture: the same 8-byte header, rows rows with ch0 at
 * base, base+1, ... and ch1 at 1000 + 10 * row, so the slices stay tellable
 * apart in the downloaded file. This is the shape record_window appends per
 * slice when a capture does not fit one entry. */
static void append_capture_slice(uint16_t base, size_t rows)
{
    const app_adc_capture_header_t header = {
        .rate_hz = 100000, .channels = 2, .trigger_edge = 0, .trigger_level = 1800,
    };
    uint8_t payload[8 + 2 * 2 * 8];
    CHECK(rows <= 8);
    app_adc_capture_header_encode(&header, payload);
    for (size_t i = 0; i < rows; i++) {
        put_u16le(payload + 8 + 2 * i, (uint16_t)(base + i)); /* ch0 plane */
        put_u16le(payload + 8 + rows * 2 + 2 * i, (uint16_t)(1000 + 10 * i)); /* ch1 plane */
    }
    CHECK(app_record_append(s_record, APP_RECORD_SRC_ADC, APP_RECORD_KIND_IN, idf_time_us,
                            payload, 8 + 2 * 2 * rows) == ESP_OK);
}

/* The event record_window appends after a capture's last slice. */
static void append_capture_done(uint32_t samples)
{
    char text[40];
    const int len = snprintf(text, sizeof(text), "capture done %u samples", (unsigned)samples);
    CHECK(app_record_append(s_record, APP_RECORD_SRC_ADC, APP_RECORD_KIND_EVENT, idf_time_us,
                            (const uint8_t *)text, (size_t)len) == ESP_OK);
}

/* An I2C write operation: the 8-byte codec header plus two data bytes. */
static void append_i2c_write(void)
{
    const app_tool_op_t op = { .op = 1, .addr = 0x50, .len = 2, .result = 0 };
    uint8_t payload[8 + 2];
    app_tool_op_encode(&op, payload);
    payload[8] = 0x41;
    payload[9] = 0x42;
    CHECK(app_record_append(s_record, APP_RECORD_SRC_I2C, APP_RECORD_KIND_IN, idf_time_us,
                            payload, sizeof(payload)) == ESP_OK);
}

/* A PWM output marker: freq u32 LE plus duty in tenths of a percent (R8),
 * the payload app_signal records at start. */
static void append_pwm_output(void)
{
    uint8_t payload[6];
    put_u32le(payload, 10000);
    put_u16le(payload + 4, 500); /* 50.0% */
    CHECK(app_record_append(s_record, APP_RECORD_SRC_PWM, APP_RECORD_KIND_IN, idf_time_us,
                            payload, sizeof(payload)) == ESP_OK);
}

/* The finished capture downloads as CSV: comment lines, then one row per
 * sample. The first column is the 0-based row index (R9; sample n is
 * n * 1e6/rate_hz microseconds into the capture, as app_record_tools.h
 * documents), and the channel-major planes are interleaved back into rows.
 * Everything that is not an ADC capture stays visible as a comment. */
static void test_csv_download_of_a_finished_capture(void)
{
    start();
    print_entry();        /* uart IN     -> a comment */
    report("note");       /* system EVENT -> a comment */
    append_i2c_write();   /* i2c IN      -> a comment */
    append_pwm_output();  /* pwm IN      -> a comment */
    append_capture();     /* adc IN      -> the CSV */
    download(APP_WEB_DOWNLOAD_CSV, NULL);
    CHECK(http.complete);
    static const char expected[] =
        "# skipped source uart kind in 64 bytes\n"
        "# skipped source system kind event 4 bytes\n"
        "# skipped source i2c kind in 10 bytes\n"
        "# skipped source pwm kind in 6 bytes\n"
        "# rate 100000\n"
        "# trigger level 1800 rising\n"
        "0,100,1000\n"
        "1,200,2000\n"
        "2,300,3000\n";
    CHECK(http.len == sizeof(expected) - 1);
    CHECK(memcmp(http.file, expected, sizeof(expected) - 1) == 0);
    stop();
}

/* A long capture is recorded as one entry per slice. The download stitches
 * the slices into one table: one pair of comment lines, then continuous row
 * indices across them; the trailing "capture done" event stays a comment. */
static void test_csv_download_stitches_capture_slices(void)
{
    start();
    append_capture_slice(100, 3); /* rows 0..2 */
    append_capture_slice(200, 2); /* rows 3..4 */
    append_capture_done(5);
    download(APP_WEB_DOWNLOAD_CSV, NULL);
    CHECK(http.complete);
    static const char expected[] =
        "# rate 100000\n"
        "# trigger level 1800 rising\n"
        "0,100,1000\n"
        "1,101,1010\n"
        "2,102,1020\n"
        "3,200,1000\n"
        "4,201,1010\n"
        "# skipped source adc kind event 22 bytes\n";
    CHECK(http.len == sizeof(expected) - 1);
    CHECK(memcmp(http.file, expected, sizeof(expected) - 1) == 0);
    stop();
}

/* The "capture done" event ends a capture: the next one's rows start at 0
 * again, under their own pair of comment lines. */
static void test_csv_download_restarts_between_captures(void)
{
    start();
    append_capture_slice(10, 2);
    append_capture_done(2);
    append_capture_slice(90, 1);
    download(APP_WEB_DOWNLOAD_CSV, NULL);
    CHECK(http.complete);
    static const char expected[] =
        "# rate 100000\n"
        "# trigger level 1800 rising\n"
        "0,10,1000\n"
        "1,11,1010\n"
        "# skipped source adc kind event 22 bytes\n"
        "# rate 100000\n"
        "# trigger level 1800 rising\n"
        "0,90,1000\n";
    CHECK(http.len == sizeof(expected) - 1);
    CHECK(memcmp(http.file, expected, sizeof(expected) - 1) == 0);
    stop();
}

/* The text export renders each tool record through app_record_render_text and
 * keeps its one shape: one stamped line per entry. The PWM marker carries the
 * R8 duty unit through to the rendered line, and the I2C operation renders by
 * the codec contract. */
static void test_text_export_of_tool_records(void)
{
    start();
    append_i2c_write();
    append_pwm_output();
    download(APP_WEB_DOWNLOAD_TEXT, NULL);
    CHECK(http.complete);
    CHECK(count_text("i2c write 0x50 (2 bytes) ok: 41 42") == 1);
    CHECK(count_text("pwm 10000 Hz duty 50.0%") == 1);
    /* Each record gets its own stamped line, not a continuation of the one
     * before it: the stamp ends "] ", so the pwm line carries one of its own. */
    CHECK(count_text("] i2c write 0x50 (2 bytes) ok: 41 42") == 1);
    CHECK(count_text("] pwm 10000 Hz duty 50.0%") == 1);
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
    RUN_TEST(test_csv_download_of_a_finished_capture);
    RUN_TEST(test_csv_download_stitches_capture_slices);
    RUN_TEST(test_csv_download_restarts_between_captures);
    RUN_TEST(test_text_export_of_tool_records);
    return 0;
}
