// SPDX-License-Identifier: Apache-2.0
/* Runs the device screen's controller against a fake GSP that keeps what it is told. */
#define _GNU_SOURCE /* memmem(), malloc_usable_size() */
#include <malloc.h>
#include <stdbool.h>
#include <string.h>

#include "app_panel.h"
#include "app_panel_qr.h"
#define GSP_BUNDLE_ENABLE_RAW_IDS 1
#include "bundle_gsp.h"
#include "test_util.h"

#define TICK_MS       50
#define STATUS_TICKS  10 /* Between two status calls. */
#define ALERT_TICKS   40
#define NET_GUARD_TICKS 20 /* A changed network button does not work for so long. */
#define REQUEST_TICKS 100 /* How long a requested setting is the base of the next one. */
#define BIND_LIMIT    128
#define TEXT_LIMIT    64
#define BLOCK         "\xe2\x96\x88" /* The cursor. */

#define BIND(name)    GSP_PANEL_BIND_##name
#define TEXT(name)    gsp.texts[BIND(name)]
#define ROW(n)        TEXT(ROW_##n)
#define VISIBLE(name) gsp.visible[BIND(name)]
#define PRESS(name)   press(GSP_PANEL_ACT_ID_##name, 0)
#define CHOOSE(name, value) press(GSP_PANEL_ACT_ID_##name, value)

#define CHECK_TEXT(actual, expected) check_text(__LINE__, actual, expected)

#define PASSWORD      "pw23456789"
#define PASSWORD_TAIL "w23456789" /* Survives if only the first byte is cleared. */
#define PIN           "271828"
#define PIN_TAIL      "71828"
#define QR_SIZE       21
#define QR_BLACK      0xA5 /* Distinct, to find the modules in memory. */

/* ---- The fake GSP ---- */

static struct {
    char texts[BIND_LIMIT][TEXT_LIMIT];
    bool visible[BIND_LIMIT];
    int text_updates, visible_updates;
    int refuse; /* So many of the next label updates fail. */

    esp_gsp_timer_cb_t tick;
    esp_gsp_event_cb_t event;
    void *tick_ctx, *event_ctx;
    int flushes;
    bool flush_fails;

    int codes, blanks;          /* Accepted images. */
    bool shows_code;            /* The last decoded image is not blank. */
    bool decoding, decoding_code;
    esp_gsp_err_t image_error;
    esp_gsp_image_options_t image;
} gsp;

static int instance;
#define UI ((esp_gsp_handle_t)(void *)&instance)

esp_gsp_err_t esp_gsp_set_text(esp_gsp_handle_t ui, uint16_t bind, const char *text)
{
    CHECK(ui == UI && bind < BIND_LIMIT && strlen(text) < TEXT_LIMIT);
    if (gsp.refuse > 0) {
        gsp.refuse--;
        return ESP_GSP_ERR_TIMEOUT;
    }
    gsp.text_updates++;
    strcpy(gsp.texts[bind], text);
    return ESP_GSP_OK;
}

esp_gsp_err_t esp_gsp_set_visible(esp_gsp_handle_t ui, uint16_t bind, bool visible)
{
    CHECK(ui == UI && bind < BIND_LIMIT);
    if (gsp.refuse > 0) {
        gsp.refuse--;
        return ESP_GSP_ERR_TIMEOUT;
    }
    gsp.visible_updates++;
    gsp.visible[bind] = visible;
    return ESP_GSP_OK;
}

static bool is_blank(const void *data, size_t size)
{
    uint8_t *blank = malloc(app_panel_qr_bound(0));
    CHECK(blank != NULL);
    const bool same = size == app_panel_qr_encode(NULL, 0, blank) && memcmp(data, blank, size) == 0;
    free(blank);
    return same;
}

esp_gsp_err_t esp_gsp_set_image_ex(esp_gsp_handle_t ui, uint16_t bind, const void *data, size_t size,
                                   const esp_gsp_image_options_t *options)
{
    CHECK(ui == UI && bind == BIND(QR));
    CHECK(!gsp.decoding);
    CHECK(options->ownership == ESP_GSP_IMAGE_TAKE && options->on_complete);
    if (gsp.image_error != ESP_GSP_OK) {
        return gsp.image_error;
    }
    gsp.decoding = true;
    gsp.decoding_code = !is_blank(data, size);
    if (gsp.decoding_code) {
        gsp.codes++;
    } else {
        gsp.blanks++;
    }
    gsp.image = *options;
    if (options->on_release) {
        options->on_release(options->release_ctx);
    } else {
        free((void *)data);
    }
    return ESP_GSP_OK;
}

static void finish_image(gsp_err_t result)
{
    CHECK(gsp.decoding);
    gsp.decoding = false;
    if (result == GSP_OK) {
        gsp.shows_code = gsp.decoding_code;
    }
    gsp.image.on_complete(UI, BIND(QR), result, gsp.image.complete_ctx);
}

void *esp_gsp_timer_create(esp_gsp_handle_t ui, uint32_t period_ms, esp_gsp_timer_cb_t tick, void *ctx)
{
    CHECK(ui == UI && period_ms == TICK_MS && !gsp.tick);
    gsp.tick = tick;
    gsp.tick_ctx = ctx;
    return &gsp.tick;
}

esp_gsp_err_t esp_gsp_timer_delete(esp_gsp_handle_t ui, void *timer)
{
    CHECK(ui == UI && timer == &gsp.tick && gsp.tick); /* A handle must not be deleted twice. */
    gsp.tick = NULL;
    return ESP_GSP_OK;
}

esp_gsp_err_t esp_gsp_on_event(esp_gsp_handle_t ui, esp_gsp_event_cb_t event, void *ctx)
{
    CHECK(ui == UI);
    gsp.event = event;
    gsp.event_ctx = ctx;
    return ESP_GSP_OK;
}

esp_gsp_err_t esp_gsp_flush(esp_gsp_handle_t ui, uint32_t timeout_ms)
{
    CHECK(ui == UI && timeout_ms > 0);
    CHECK(!gsp.tick && !gsp.event); /* Only a flush after detaching is a barrier. */
    gsp.flushes++;
    return gsp.flush_fails ? ESP_GSP_ERR_TIMEOUT : ESP_GSP_OK;
}

/* ---- The pretend device ---- */

static struct {
    app_panel_status_t status;
    uint8_t sent;
    esp_err_t send_result, apply_result, qr_result;
    app_uart_settings_t asked;
    bool apply_later; /* Accepted settings do not reach the status by themselves. */
    int retries, own_requests, qr_calls;
} device;

static uint8_t ring[1 << 20];
static app_record_handle_t record;
static app_panel_handle_t panel;

static void port_status(void *ctx, app_panel_status_t *out)
{
    CHECK(ctx == &device);
    *out = device.status;
}

static esp_err_t port_send(void *ctx, const uint8_t *data, size_t len)
{
    CHECK(ctx == &device && len == 1);
    device.sent = data[0];
    return device.send_result;
}

static esp_err_t port_apply(void *ctx, const app_uart_settings_t *settings)
{
    CHECK(ctx == &device);
    device.asked = *settings;
    if (device.apply_result == ESP_OK && !device.apply_later) {
        device.status.uart = *settings;
    }
    return device.apply_result;
}

static void port_retry_wifi(void *ctx)
{
    CHECK(ctx == &device);
    device.retries++;
}

static void port_use_own_network(void *ctx)
{
    CHECK(ctx == &device);
    device.own_requests++;
}

static esp_err_t port_qr(void *ctx, const char *text, uint8_t *modules, size_t cap, int *size)
{
    CHECK(ctx == &device && text[0] != '\0' && cap >= QR_SIZE * QR_SIZE);
    device.qr_calls++;
    memset(modules, QR_BLACK, QR_SIZE * QR_SIZE);
    *size = QR_SIZE;
    return device.qr_result;
}

static void start(size_t record_size)
{
    memset(&gsp, 0, sizeof(gsp));
    memset(&device, 0, sizeof(device));
    device.status.uart = (app_uart_settings_t)APP_UART_SETTINGS_DEFAULT;
    device.status.pin = PIN;
    const app_record_config_t config = { .buffer = ring, .capacity = record_size };
    CHECK(app_record_create(&config, &record) == ESP_OK);
    const app_panel_ports_t ports = {
        .ctx = &device, .record = record, .status = port_status, .send = port_send,
        .apply = port_apply, .retry_wifi = port_retry_wifi, .use_own_network = port_use_own_network,
        .qr = port_qr,
    };
    CHECK(app_panel_create(UI, &ports, &panel) == ESP_GSP_OK);
}

static void stop(void)
{
    if (gsp.decoding) {
        finish_image(GSP_ERR_CANCELLED);
    }
    CHECK(app_panel_destroy(&panel) == ESP_GSP_OK);
    CHECK(panel == NULL && !gsp.tick && !gsp.event);
    app_record_destroy(&record);
}

static void ticks(int count)
{
    while (count-- > 0) {
        gsp.tick(UI, gsp.tick_ctx);
    }
}

static void press(uint16_t action, uint32_t value)
{
    const esp_gsp_event_t event = {
        .type = ESP_GSP_EVENT_CALL, .action_id = action, .arg = value
    };
    gsp.event(UI, &event, gsp.event_ctx);
}

static void receive(const char *text)
{
    app_record_append(record, APP_RECORD_SRC_UART, APP_RECORD_KIND_IN, 0, text, strlen(text));
}

static void report(const char *text)
{
    app_record_append(record, APP_RECORD_SRC_SYSTEM, APP_RECORD_KIND_EVENT, 0, text, strlen(text));
}

static void receive_lines(const char *line, int count)
{
    while (count-- > 0) {
        receive(line);
    }
}

static void check_text(int line, const char *actual, const char *expected)
{
    if (strcmp(actual, expected) != 0) {
        fprintf(stderr, "line %d: expected \"%s\", got \"%s\"\n", line, expected, actual);
        CHECK(!"text");
    }
}

/* ---- Output ---- */

static void test_rows(void)
{
    start(sizeof(ring));
    receive("one\r\ntwo");
    ticks(1);
    CHECK_TEXT(ROW(0), "one");
    CHECK_TEXT(ROW(1), "two" BLOCK);
    receive("\b\b\b");
    ticks(1);
    CHECK_TEXT(ROW(1), BLOCK "wo");
    receive("\r\n\t");
    ticks(1);
    CHECK_TEXT(ROW(2), "        " BLOCK);
    report("break received");
    ticks(1);
    CHECK_TEXT(ROW(2), "-- break received --");
    stop();
}

static void test_full_row_hides_cursor(void)
{
    start(sizeof(ring));
    receive("12345678901234567890123456789012345678901");
    ticks(1);
    CHECK_TEXT(ROW(0), "12345678901234567890123456789012345678901");
    stop();
}

static void test_only_changes_are_sent(void)
{
    start(sizeof(ring));
    receive("one\r\ntwo");
    ticks(1);
    const int texts = gsp.text_updates;
    const int marks = gsp.visible_updates;
    ticks(3 * STATUS_TICKS);
    CHECK(gsp.text_updates == texts && gsp.visible_updates == marks);
    receive("X");
    ticks(1);
    CHECK(gsp.text_updates == texts + 1 && gsp.visible_updates == marks);
    stop();
}

static void test_refused_updates_are_repeated(void)
{
    start(sizeof(ring));
    receive("hello");
    gsp.refuse = 1000;
    ticks(1);
    CHECK(gsp.text_updates == 0 && gsp.visible_updates == 0);
    gsp.refuse = 7;
    ticks(2);
    CHECK_TEXT(ROW(0), "hello" BLOCK);
    CHECK_TEXT(TEXT(OUTPUT_TITLE), "115200 8N1");
    CHECK(VISIBLE(VIEW_OUTPUT) && !VISIBLE(TABS));
    stop();
}

static void test_cleared(void)
{
    start(sizeof(ring));
    receive("old");
    ticks(1);
    app_record_clear(record); /* With nothing after it. */
    ticks(1);
    CHECK_TEXT(ROW(0), BLOCK);
    receive("new");
    ticks(1);
    CHECK_TEXT(ROW(0), "new" BLOCK);
    app_record_clear(record);
    report("record cleared");
    ticks(1);
    CHECK_TEXT(ROW(0), "-- record cleared --");
    CHECK_TEXT(ROW(1), BLOCK);
    stop();
}

static void test_pause(void)
{
    start(sizeof(ring));
    receive("a");
    ticks(1);
    CHECK(VISIBLE(RX_LIVE) && !VISIBLE(PAUSED));
    PRESS(PAUSE);
    CHECK(VISIBLE(PAUSED) && !VISIBLE(RX_LIVE));
    receive("b");
    ticks(3);
    CHECK_TEXT(ROW(0), "a" BLOCK);
    PRESS(PAUSE);
    ticks(1);
    CHECK(VISIBLE(RX_LIVE) && !VISIBLE(PAUSED));
    CHECK_TEXT(ROW(0), "ab" BLOCK);
    CHECK_TEXT(TEXT(OUTPUT_ALERT), "");

    PRESS(PAUSE);
    app_record_clear(record);
    ticks(1);
    CHECK_TEXT(ROW(0), "ab" BLOCK);
    PRESS(PAUSE);
    ticks(1);
    CHECK_TEXT(ROW(0), BLOCK);
    stop();
}

/* The text after a gap must show even if the lost part held a sequence's end. */
static void test_gap_notice(void)
{
    static char newlines[APP_RECORD_MAX_PAYLOAD];
    memset(newlines, '\n', sizeof(newlines));
    start(1060); /* Room for the large entry and one small one. */
    receive("a\x1b]0;cut");
    ticks(1);
    app_record_append(record, APP_RECORD_SRC_UART, APP_RECORD_KIND_IN, 0, newlines, sizeof(newlines));
    receive("2mok");
    ticks(1);
    CHECK_TEXT(ROW(1), "-- earlier output was dropped --");
    CHECK_TEXT(ROW(2), "2mok" BLOCK);
    stop();
}

static void test_gap_after_pause(void)
{
    start(4096);
    receive("a");
    ticks(1);
    PRESS(PAUSE);
    receive_lines("0123456789\r\n", 400);
    receive("end");
    PRESS(PAUSE);
    ticks(4);
    CHECK_TEXT(ROW(13), "end" BLOCK);
    CHECK_TEXT(TEXT(OUTPUT_ALERT), "Earlier output was dropped");
    CHECK_TEXT(TEXT(OUTPUT_NOTE), "");
    ticks(ALERT_TICKS);
    CHECK_TEXT(TEXT(OUTPUT_ALERT), "");
    CHECK_TEXT(TEXT(OUTPUT_NOTE), "0 B received, no data lost");
    stop();
}

/* Pauses while over 256 KiB arrive, then resumes: the last lines must be there. */
static void pause_through_flood(void)
{
    char line[32];
    PRESS(PAUSE);
    for (int i = 0; i < 12000; i++) {
        snprintf(line, sizeof(line), "line %07d\r\n", i);
        receive(line);
        if (i % 200 == 0) {
            ticks(1);
        }
    }
    receive("login: ");
    ticks(1);
    PRESS(PAUSE);
    ticks(1);
}

static void test_skip(void)
{
    start(sizeof(ring));
    receive("old");
    ticks(1);
    pause_through_flood();
    CHECK_TEXT(TEXT(OUTPUT_ALERT), "Skipped to recent output");
    ticks(12);
    CHECK_TEXT(ROW(12), "line 0011999");
    CHECK_TEXT(ROW(13), "login: " BLOCK);
    stop();
}

/* 921600 baud for 30 s, in the pieces of 64 bytes in which the UART driver delivers it. */
static void test_keeps_up_with_the_fastest_output(void)
{
    char line[65];
    start(sizeof(ring));
    for (int tick = 0, number = 0; tick < 600; tick++) {
        for (int i = 0; i < 921600 / 10 / 64 / (1000 / TICK_MS); i++) {
            snprintf(line, sizeof(line), "line %07d%50s\r\n", number++, "");
            receive(line);
        }
        ticks(1);
        CHECK_TEXT(TEXT(OUTPUT_ALERT), "");
    }
    receive("last");
    ticks(1);
    CHECK_TEXT(ROW(13), "last" BLOCK);
    stop();
}

/* No tick saw a position inside the burst, so there is nowhere to skip to. */
static void test_burst_without_marks(void)
{
    start(sizeof(ring));
    ticks(1);
    receive_lines("burst\r\n", 12000);
    receive("done");
    ticks(400);
    CHECK_TEXT(ROW(13), "done" BLOCK);
    stop();
}

static void test_alert_waits_for_output_view(void)
{
    start(sizeof(ring));
    ticks(1);
    pause_through_flood();
    PRESS(SETTINGS);
    ticks(3 * ALERT_TICKS);
    PRESS(SHOW_OUTPUT);
    CHECK_TEXT(TEXT(OUTPUT_ALERT), "Skipped to recent output");
    ticks(ALERT_TICKS);
    CHECK_TEXT(TEXT(OUTPUT_ALERT), "");
    stop();
}

static void test_failed_send_waits_for_loss_alert(void)
{
    start(sizeof(ring));
    ticks(1);
    pause_through_flood();
    device.send_result = ESP_ERR_TIMEOUT;
    PRESS(ENTER);
    CHECK_TEXT(TEXT(OUTPUT_ALERT), "Skipped to recent output");
    ticks(ALERT_TICKS);
    CHECK_TEXT(TEXT(OUTPUT_ALERT), "Busy: not sent");
    ticks(ALERT_TICKS);
    CHECK_TEXT(TEXT(OUTPUT_ALERT), "");
    stop();
}

static void test_send(void)
{
    start(sizeof(ring));
    ticks(1);
    PRESS(ENTER);
    CHECK(device.sent == 0x0D);
    PRESS(CTRL_C);
    CHECK(device.sent == 0x03);
    CHECK_TEXT(TEXT(OUTPUT_ALERT), "");
    device.send_result = ESP_ERR_TIMEOUT;
    PRESS(ENTER);
    CHECK_TEXT(TEXT(OUTPUT_ALERT), "Busy: not sent");
    /* It is about that press only, so it does not wait like a loss. */
    PRESS(SETTINGS);
    PRESS(SHOW_OUTPUT);
    CHECK_TEXT(TEXT(OUTPUT_ALERT), "");
    stop();
}

/* ---- Status ---- */

static void check_note(uint64_t rx_bytes, uint32_t overruns, const char *expected)
{
    device.status.rx_bytes = rx_bytes;
    device.status.overruns = overruns;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(OUTPUT_NOTE), expected);
}

static void test_note(void)
{
    start(sizeof(ring));
    ticks(1);
    CHECK(!VISIBLE(RX_ACTIVE));
    check_note(999, 1, "999 B received, data lost 1 time");
    CHECK(VISIBLE(RX_ACTIVE));
    check_note(1000, 2, "1.0 KB received, data lost 2 times");
    check_note(48249, 0, "48.2 KB received, no data lost");
    check_note(999999, 0, "999.9 KB received, no data lost");
    check_note(1000000, 0, "1.0 MB received, no data lost");
    check_note(UINT64_MAX, UINT32_MAX, "18446744.0 TB received, data lost 4294967295 times");
    ticks(STATUS_TICKS);
    CHECK(!VISIBLE(RX_ACTIVE));
    stop();
}

static void test_settings_shown_are_those_in_force(void)
{
    start(sizeof(ring));
    ticks(1);
    PRESS(SETTINGS);
    CHECK(VISIBLE(VIEW_SERIAL) && VISIBLE(TABS) && !VISIBLE(VIEW_OUTPUT));
    CHECK(VISIBLE(ON_BAUD_115200) && VISIBLE(ON_PARITY_NONE));
    device.apply_later = true;
    CHOOSE(BAUD, 9600);
    CHECK(device.asked.baud == 9600);
    CHECK(VISIBLE(ON_BAUD_115200) && !VISIBLE(ON_BAUD_9600));
    CHECK_TEXT(TEXT(SERIAL_TITLE), "115200 8N1");

    /* A second press builds on the first, although that is not in force yet. */
    CHOOSE(PARITY, 'E');
    CHECK(device.asked.baud == 9600 && device.asked.parity == 'E');
    device.status.uart = device.asked;
    ticks(STATUS_TICKS);
    CHECK(VISIBLE(ON_BAUD_9600) && VISIBLE(ON_PARITY_EVEN) && !VISIBLE(ON_BAUD_115200));
    CHECK_TEXT(TEXT(SERIAL_TITLE), "9600 8E1");

    /* Once in force, the request no longer hides changes made on the web page. */
    device.status.uart.baud = 250000;
    ticks(STATUS_TICKS);
    CHECK(!VISIBLE(ON_BAUD_9600));
    CHOOSE(STOP_BITS, 2);
    CHECK(device.asked.baud == 250000 && device.asked.stop_bits == 2);
    stop();
}

/* The web page changes settings too, and the screen polls them only now and then. */
static void test_settings_from_the_page_are_kept(void)
{
    start(sizeof(ring));
    ticks(1);
    PRESS(SETTINGS);

    /* The page first, not polled yet. */
    device.status.uart.parity = 'E';
    CHOOSE(BAUD, 9600);
    CHECK(device.asked.baud == 9600 && device.asked.parity == 'E');

    /* The screen first, still being applied; then the page. */
    device.apply_later = true;
    CHOOSE(BAUD, 19200);
    device.status.uart.parity = 'O';
    CHOOSE(STOP_BITS, 2);
    CHECK(device.asked.baud == 19200 && device.asked.parity == 'O' && device.asked.stop_bits == 2);

    /* One change is seen in force; the page then changes it, while another is pending. */
    device.status.uart.baud = 19200;
    ticks(STATUS_TICKS);
    device.status.uart.baud = 57600;
    CHOOSE(DATA_BITS, 7);
    CHECK(device.asked.baud == 57600 && device.asked.stop_bits == 2 && device.asked.data_bits == 7);
    CHECK(device.asked.parity == 'O');
    stop();
}

static void test_failed_settings_are_forgotten(void)
{
    start(sizeof(ring));
    ticks(1);
    PRESS(SETTINGS);
    device.apply_later = true;
    CHOOSE(STOP_BITS, 2);
    ticks(REQUEST_TICKS + 1); /* Accepted, but never in force. */
    CHOOSE(DATA_BITS, 7);
    CHECK(device.asked.stop_bits == 1 && device.asked.data_bits == 7);

    device.apply_result = ESP_ERR_TIMEOUT;
    CHOOSE(BAUD, 19200);
    CHECK_TEXT(TEXT(SERIAL_ALERT), "Busy: not changed");
    device.apply_result = ESP_OK;
    CHOOSE(PARITY, 'O');
    CHECK(device.asked.baud == 115200 && device.asked.parity == 'O');
    stop();
}

/* ---- Connection ---- */

static void set_net(app_net_state_t state, const char *ssid, const char *password, const char *ip)
{
    app_net_info_t *net = &device.status.net;
    memset(net, 0, sizeof(*net));
    net->state = state;
    snprintf(net->ssid, sizeof(net->ssid), "%s", ssid);
    snprintf(net->password, sizeof(net->password), "%s", password);
    snprintf(net->ip, sizeof(net->ip), "%s", ip);
}

/* Shows the own network's first step with its code drawn. */
static void show_own_network(void)
{
    set_net(APP_NET_OWN, "Mosaico-AB12", PASSWORD, "192.168.4.1");
    ticks(STATUS_TICKS);
    PRESS(SHOW_CONNECT);
    CHECK(!VISIBLE(QR_BOX));
    finish_image(GSP_OK);
    ticks(1);
    CHECK(VISIBLE(QR_BOX) && gsp.shows_code);
    CHECK_TEXT(TEXT(NET_PASSWORD), PASSWORD);
}

static bool panel_holds(const void *data, size_t len)
{
    return memmem(panel, malloc_usable_size(panel), data, len) != NULL;
}

/* Neither the panel nor GSP may keep anything that lets someone in. */
static void check_forgotten(void)
{
    static const uint8_t modules[] = { QR_BLACK, QR_BLACK, QR_BLACK, QR_BLACK };
    CHECK(!VISIBLE(QR_BOX));
    CHECK_TEXT(TEXT(NET_VALUE_0), "");
    CHECK_TEXT(TEXT(NET_ADDRESS_LONG), "");
    CHECK_TEXT(TEXT(NET_PASSWORD), "");
    CHECK_TEXT(TEXT(NET_PIN), "");
    CHECK(!panel_holds(PASSWORD_TAIL, strlen(PASSWORD_TAIL)));
    CHECK(!panel_holds(PIN_TAIL, strlen(PIN_TAIL)));
    CHECK(!panel_holds(modules, sizeof(modules)));
    CHECK(!gsp.shows_code);
}

static void test_code_is_drawn_once(void)
{
    start(sizeof(ring));
    ticks(1);
    CHECK(VISIBLE(NET_MESSAGE) && !VISIBLE(NET_DETAILS) && !VISIBLE(NET_RETRY));
    set_net(APP_NET_OWN, "Mosaico-AB12", PASSWORD, "192.168.4.1");
    ticks(STATUS_TICKS);
    CHECK(gsp.codes == 0); /* Not while another view is shown. */
    show_own_network();
    CHECK(VISIBLE(NET_DETAILS) && VISIBLE(NET_RETRY) && VISIBLE(NET_STEP));
    ticks(5 * STATUS_TICKS);
    CHECK(device.qr_calls == 1 && gsp.codes == 1 && gsp.blanks == 0);
    stop();
}

static void test_code_changes_while_decoding(void)
{
    start(sizeof(ring));
    ticks(1);
    show_own_network();
    PRESS(STEP);
    CHECK(!VISIBLE(QR_BOX) && gsp.codes == 2);
    CHECK_TEXT(TEXT(NET_PASSWORD), "");
    CHECK_TEXT(TEXT(NET_PIN), PIN);
    PRESS(STEP); /* Back, while the page's code is still being decoded. */
    CHECK(!VISIBLE(QR_BOX) && gsp.codes == 2);
    finish_image(GSP_OK);
    ticks(1);
    CHECK(!VISIBLE(QR_BOX) && gsp.codes == 3); /* The page's code is never shown. */
    finish_image(GSP_OK);
    ticks(1);
    CHECK(VISIBLE(QR_BOX));
    stop();
}

static void test_credentials_go_with_their_network(void)
{
    start(sizeof(ring));
    ticks(1);
    show_own_network();
    ticks(NET_GUARD_TICKS);
    set_net(APP_NET_JOINING, "Caf\xc3\xa9", "", "");
    PRESS(RETRY);
    CHECK(device.retries == 1);
    CHECK(VISIBLE(NET_MESSAGE) && !VISIBLE(NET_DETAILS) && !VISIBLE(NET_RETRY));
    CHECK_TEXT(TEXT(NET_NAME), "Caf?");
    CHECK(gsp.blanks == 1);
    finish_image(GSP_OK);
    check_forgotten();
    ticks(5 * STATUS_TICKS);
    CHECK(gsp.blanks == 1 && gsp.codes == 1);

    set_net(APP_NET_JOINED, "Caf\xc3\xa9", "", "192.168.178.123");
    ticks(STATUS_TICKS);
    CHECK(gsp.codes == 2 && !VISIBLE(NET_STEP) && !VISIBLE(NET_RETRY));
    CHECK_TEXT(TEXT(NET_ADDRESS_LONG), "192.168.178.123");
    CHECK_TEXT(TEXT(NET_PIN), PIN);
    finish_image(GSP_OK);
    ticks(1);
    CHECK(VISIBLE(QR_BOX));
    set_net(APP_NET_RETRYING, "Caf\xc3\xa9", "", "");
    ticks(STATUS_TICKS);
    finish_image(GSP_OK);
    check_forgotten();
    stop();
}

static void test_own_network_can_be_chosen(void)
{
    start(sizeof(ring));
    ticks(1);
    PRESS(SHOW_CONNECT);
    set_net(APP_NET_JOINING, "Guests", "", "");
    ticks(STATUS_TICKS);
    CHECK(!VISIBLE(NET_USE_OWN) && !VISIBLE(NET_RETRY));
    set_net(APP_NET_JOINED, "Guests", "", "192.168.1.7");
    ticks(STATUS_TICKS);
    CHECK(VISIBLE(NET_USE_OWN) && !VISIBLE(NET_RETRY));
    CHECK_TEXT(TEXT(NET_NAME), "Guests");
    finish_image(GSP_OK);
    ticks(NET_GUARD_TICKS);
    PRESS(USE_OWN);
    CHECK(device.own_requests == 1);

    set_net(APP_NET_OWN, "Mosaico-AB12", PASSWORD, "192.168.4.1");
    device.status.net.own_chosen = true;
    ticks(STATUS_TICKS);
    CHECK(!VISIBLE(NET_USE_OWN) && VISIBLE(NET_RETRY));
    CHECK_TEXT(TEXT(NET_NOTE), "Chosen instead of saved Wi-Fi");
    CHECK(device.retries == 0);
    stop();
}

/* Retry takes the place of the button just pressed: a second tap must not undo it. */
static void test_second_tap_does_not_undo_the_first(void)
{
    start(sizeof(ring));
    ticks(1);
    set_net(APP_NET_JOINED, "Guests", "", "192.168.1.7");
    PRESS(SHOW_CONNECT);
    finish_image(GSP_OK);
    ticks(NET_GUARD_TICKS);
    PRESS(USE_OWN);
    set_net(APP_NET_OWN, "Mosaico-AB12", PASSWORD, "192.168.4.1");
    device.status.net.own_chosen = true;
    PRESS(USE_OWN); /* Shows the change. */
    CHECK(VISIBLE(NET_RETRY));
    PRESS(RETRY);
    ticks(NET_GUARD_TICKS - 1);
    PRESS(RETRY);
    CHECK(device.retries == 0);
    ticks(1);
    PRESS(RETRY);
    CHECK(device.retries == 1);
    stop();
}

static void test_credentials_go_when_leaving_view(void)
{
    static const uint16_t views[] = {
        GSP_PANEL_ACT_ID_SHOW_OUTPUT, GSP_PANEL_ACT_ID_SHOW_SERIAL, GSP_PANEL_ACT_ID_SHOW_WIRING
    };
    for (size_t i = 0; i < sizeof(views) / sizeof(views[0]); i++) {
        start(sizeof(ring));
        ticks(1);
        show_own_network();
        press(views[i], 0);
        CHECK(gsp.blanks == 1);
        finish_image(GSP_OK);
        check_forgotten();
        ticks(3 * STATUS_TICKS); /* Later status calls do not bring them back. */
        check_forgotten();
        PRESS(SHOW_CONNECT);
        CHECK_TEXT(TEXT(NET_PASSWORD), PASSWORD);
        CHECK(gsp.codes == 2);
        finish_image(GSP_OK);
        ticks(1);
        CHECK(VISIBLE(QR_BOX));
        stop();
    }
}

static void test_leaving_while_decoding(void)
{
    start(sizeof(ring));
    ticks(1);
    set_net(APP_NET_OWN, "Mosaico-AB12", PASSWORD, "192.168.4.1");
    PRESS(SHOW_CONNECT);
    PRESS(SHOW_OUTPUT);
    CHECK(gsp.codes == 1 && gsp.blanks == 0); /* One image at a time. */
    finish_image(GSP_OK);
    ticks(1);
    CHECK(gsp.blanks == 1);
    PRESS(SHOW_CONNECT); /* Back, while the blank image is being decoded. */
    finish_image(GSP_OK);
    CHECK(!VISIBLE(QR_BOX));
    ticks(1);
    CHECK(gsp.codes == 2 && !VISIBLE(QR_BOX));
    finish_image(GSP_OK);
    ticks(1);
    CHECK(VISIBLE(QR_BOX) && gsp.shows_code);
    stop();
}

static void test_blank_image_is_repeated(void)
{
    start(sizeof(ring));
    ticks(1);
    show_own_network();
    gsp.image_error = ESP_GSP_ERR_TIMEOUT;
    PRESS(SHOW_OUTPUT);
    CHECK(gsp.blanks == 0);
    gsp.image_error = ESP_GSP_OK;
    ticks(STATUS_TICKS);
    CHECK(gsp.blanks == 1);
    finish_image(GSP_ERR_LIMIT_EXCEEDED);
    ticks(STATUS_TICKS);
    CHECK(gsp.blanks == 2);
    finish_image(GSP_OK);
    check_forgotten();
    ticks(3 * STATUS_TICKS);
    CHECK(gsp.blanks == 2);
    stop();
}

static void test_code_failures(void)
{
    start(sizeof(ring));
    ticks(1);
    set_net(APP_NET_JOINED, "Workshop", "", "192.168.1.7");
    PRESS(SHOW_CONNECT);
    finish_image(GSP_ERR_LIMIT_EXCEEDED);
    ticks(ALERT_TICKS);
    CHECK(gsp.codes == 1 && !VISIBLE(QR_BOX));
    CHECK_TEXT(TEXT(QR_NOTE), "No code: type the details");
    CHECK_TEXT(TEXT(NET_VALUE_0), "192.168.1.7");
    PRESS(SHOW_WIRING); /* Coming back tries again. */
    if (gsp.decoding) {
        finish_image(GSP_OK);
    }
    PRESS(SHOW_CONNECT);
    CHECK(gsp.codes == 2);
    finish_image(GSP_OK);
    ticks(1);
    CHECK(VISIBLE(QR_BOX));

    gsp.image_error = ESP_GSP_ERR_TIMEOUT; /* A full queue is not a failure. */
    device.status.pin = "111111";
    ticks(STATUS_TICKS + 2);
    CHECK(gsp.codes == 2 && !VISIBLE(QR_BOX));
    CHECK_TEXT(TEXT(QR_NOTE), "Drawing the code");
    gsp.image_error = ESP_GSP_OK;
    ticks(1);
    CHECK(gsp.codes == 3);
    finish_image(GSP_OK);
    ticks(1);
    CHECK(VISIBLE(QR_BOX));

    device.qr_result = ESP_FAIL;
    device.status.pin = "222222";
    ticks(STATUS_TICKS);
    CHECK(gsp.codes == 3 && !VISIBLE(QR_BOX));
    CHECK_TEXT(TEXT(QR_NOTE), "No code: type the details");
    stop();
}

/* ---- Lifecycle ---- */

static void test_arguments(void)
{
    const app_panel_ports_t ports = { 0 };
    app_panel_handle_t handle = (app_panel_handle_t)&instance;
    CHECK(app_panel_create(UI, &ports, &handle) == ESP_GSP_ERR_INVALID_ARG);
    CHECK(handle == NULL);
    CHECK(app_panel_create(UI, &ports, NULL) == ESP_GSP_ERR_INVALID_ARG);
    CHECK(app_panel_destroy(NULL) == ESP_GSP_ERR_INVALID_ARG);
    CHECK(app_panel_destroy(&handle) == ESP_GSP_OK);
}

static void test_destroy_flushes_first(void)
{
    start(sizeof(ring));
    ticks(1);
    gsp.flush_fails = true;
    CHECK(app_panel_destroy(&panel) == ESP_GSP_ERR_TIMEOUT);
    CHECK(panel != NULL && gsp.flushes == 1);
    gsp.flush_fails = false;
    CHECK(app_panel_destroy(&panel) == ESP_GSP_OK);
    CHECK(panel == NULL && gsp.flushes == 2);
    app_record_destroy(&record);
}

static void test_destroy_waits_for_image(void)
{
    start(sizeof(ring));
    ticks(1);
    set_net(APP_NET_JOINED, "Workshop", "", "192.168.1.7");
    PRESS(SHOW_CONNECT);
    CHECK(app_panel_destroy(&panel) == ESP_GSP_ERR_INVALID_STATE);
    CHECK(panel != NULL && !gsp.tick && !gsp.event && gsp.flushes == 1);
    finish_image(GSP_ERR_CANCELLED);
    CHECK(app_panel_destroy(&panel) == ESP_GSP_OK);
    CHECK(panel == NULL);
    app_record_destroy(&record);
}

int main(void)
{
    RUN_TEST(test_rows);
    RUN_TEST(test_full_row_hides_cursor);
    RUN_TEST(test_only_changes_are_sent);
    RUN_TEST(test_refused_updates_are_repeated);
    RUN_TEST(test_cleared);
    RUN_TEST(test_pause);
    RUN_TEST(test_gap_notice);
    RUN_TEST(test_gap_after_pause);
    RUN_TEST(test_skip);
    RUN_TEST(test_keeps_up_with_the_fastest_output);
    RUN_TEST(test_burst_without_marks);
    RUN_TEST(test_alert_waits_for_output_view);
    RUN_TEST(test_failed_send_waits_for_loss_alert);
    RUN_TEST(test_send);
    RUN_TEST(test_note);
    RUN_TEST(test_settings_shown_are_those_in_force);
    RUN_TEST(test_settings_from_the_page_are_kept);
    RUN_TEST(test_failed_settings_are_forgotten);
    RUN_TEST(test_code_is_drawn_once);
    RUN_TEST(test_code_changes_while_decoding);
    RUN_TEST(test_credentials_go_with_their_network);
    RUN_TEST(test_own_network_can_be_chosen);
    RUN_TEST(test_second_tap_does_not_undo_the_first);
    RUN_TEST(test_credentials_go_when_leaving_view);
    RUN_TEST(test_leaving_while_decoding);
    RUN_TEST(test_blank_image_is_repeated);
    RUN_TEST(test_code_failures);
    RUN_TEST(test_arguments);
    RUN_TEST(test_destroy_flushes_first);
    RUN_TEST(test_destroy_waits_for_image);
    return 0;
}
