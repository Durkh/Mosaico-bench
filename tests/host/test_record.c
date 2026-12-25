// SPDX-License-Identifier: Apache-2.0
#include <stdbool.h>
#include <string.h>

#include "app_record.h"
#include "test_util.h"

#define CAPACITY 4096
#define NUMBERED_LEN 100
#define NUMBERED_COUNT 100

static uint8_t s_ring[CAPACITY];
static uint8_t s_out[APP_RECORD_MAX_PAYLOAD];

static app_record_handle_t create_record(void)
{
    const app_record_config_t config = { .buffer = s_ring, .capacity = sizeof(s_ring) };
    app_record_handle_t record = NULL;
    CHECK(app_record_create(&config, &record) == ESP_OK);
    CHECK(record != NULL);
    return record;
}

static void append_text(app_record_handle_t record, const char *text, int64_t time_us)
{
    CHECK(app_record_append(record, APP_RECORD_SRC_UART, APP_RECORD_KIND_IN, time_us,
                            text, strlen(text)) == ESP_OK);
}

static app_record_entry_t read_ok(app_record_handle_t record, uint64_t cursor)
{
    app_record_entry_t entry;
    CHECK(app_record_read(record, cursor, &entry, s_out, sizeof(s_out)) == ESP_OK);
    return entry;
}

static esp_err_t read_status(app_record_handle_t record, uint64_t cursor)
{
    app_record_entry_t entry;
    return app_record_read(record, cursor, &entry, s_out, sizeof(s_out));
}

/* Entry #n holds NUMBERED_LEN bytes: n, n + 1, n + 2, ... */
static void fill_numbered(uint8_t *data, unsigned number)
{
    for (unsigned i = 0; i < NUMBERED_LEN; i++) {
        data[i] = (uint8_t)(number + i);
    }
}

static void append_numbered(app_record_handle_t record, unsigned number)
{
    uint8_t data[NUMBERED_LEN];
    fill_numbered(data, number);
    CHECK(app_record_append(record, APP_RECORD_SRC_UART, APP_RECORD_KIND_IN, number,
                            data, sizeof(data)) == ESP_OK);
}

static void test_append_then_read(void)
{
    app_record_handle_t record = create_record();
    append_text(record, "abc", 5);

    const app_record_entry_t entry = read_ok(record, 0);
    CHECK(entry.len == 3);
    CHECK(memcmp(s_out, "abc", 3) == 0);
    CHECK(entry.time_us == 5);
    CHECK(entry.source == APP_RECORD_SRC_UART);
    CHECK(entry.kind == APP_RECORD_KIND_IN);
    CHECK(entry.flags == 0);
    CHECK(read_status(record, entry.next) == ESP_ERR_NOT_FOUND);
    app_record_destroy(&record);
    CHECK(record == NULL);
}

static void test_splits_long_append(void)
{
    app_record_handle_t record = create_record();
    uint8_t input[2500];
    uint8_t joined[sizeof(input)];
    for (size_t i = 0; i < sizeof(input); i++) {
        input[i] = (uint8_t)(i * 7);
    }
    CHECK(app_record_append(record, APP_RECORD_SRC_SYSTEM, APP_RECORD_KIND_EVENT, 9,
                            input, sizeof(input)) == ESP_OK);

    const uint16_t expected[] = { 1024, 1024, 452 };
    uint64_t cursor = 0;
    size_t total = 0;
    for (size_t i = 0; i < 3; i++) {
        const app_record_entry_t entry = read_ok(record, cursor);
        CHECK(entry.len == expected[i]);
        CHECK(entry.time_us == 9);
        CHECK(entry.source == APP_RECORD_SRC_SYSTEM);
        CHECK(entry.kind == APP_RECORD_KIND_EVENT);
        memcpy(joined + total, s_out, entry.len);
        total += entry.len;
        cursor = entry.next;
    }
    CHECK(read_status(record, cursor) == ESP_ERR_NOT_FOUND);
    CHECK(total == sizeof(input));
    CHECK(memcmp(joined, input, sizeof(input)) == 0);
    app_record_destroy(&record);
}

static void test_wrap_drops_oldest(void)
{
    app_record_handle_t record = create_record();
    for (unsigned n = 0; n < NUMBERED_COUNT; n++) {
        append_numbered(record, n);
    }

    app_record_entry_t entry = read_ok(record, 0);
    CHECK(entry.flags == APP_RECORD_FLAG_GAP);
    size_t readable = entry.len;
    while (read_status(record, entry.next) == ESP_OK) {
        entry = read_ok(record, entry.next);
        CHECK(entry.flags == 0);
        readable += entry.len;
    }
    CHECK(entry.time_us == NUMBERED_COUNT - 1);
    const app_record_stats_t stats = app_record_stats(record);
    CHECK(stats.dropped_bytes + readable == NUMBERED_COUNT * NUMBERED_LEN);
    CHECK(stats.head == entry.next);
    CHECK(stats.capacity == CAPACITY && stats.head - stats.tail <= CAPACITY);
    app_record_destroy(&record);
}

static void test_payload_crosses_end(void)
{
    app_record_handle_t record = create_record();
    uint8_t expected[NUMBERED_LEN];
    uint64_t cursor = 0;
    /* Read each entry as written, over several laps of the ring. */
    for (unsigned n = 0; n < 3 * NUMBERED_COUNT; n++) {
        append_numbered(record, n);
        const app_record_entry_t entry = read_ok(record, cursor);
        fill_numbered(expected, n);
        CHECK(entry.len == NUMBERED_LEN);
        CHECK(entry.time_us == n);
        CHECK(memcmp(s_out, expected, NUMBERED_LEN) == 0);
        cursor = entry.next;
    }
    /* And everything still retained. */
    cursor = 0;
    unsigned count = 0;
    while (read_status(record, cursor) == ESP_OK) {
        const app_record_entry_t entry = read_ok(record, cursor);
        fill_numbered(expected, (unsigned)entry.time_us);
        CHECK(memcmp(s_out, expected, NUMBERED_LEN) == 0);
        cursor = entry.next;
        count++;
    }
    CHECK(count > 1);
    app_record_destroy(&record);
}

static void test_stale_cursor_gap(void)
{
    app_record_handle_t record = create_record();
    append_numbered(record, 0);
    const uint64_t saved = read_ok(record, 0).next;
    for (unsigned n = 1; n < NUMBERED_COUNT; n++) {
        append_numbered(record, n);
    }

    const app_record_entry_t entry = read_ok(record, saved);
    CHECK(entry.flags == APP_RECORD_FLAG_GAP);
    CHECK(read_ok(record, entry.next).flags == 0);
    app_record_destroy(&record);
}

static void test_cursor_at_tail_no_gap(void)
{
    app_record_handle_t record = create_record();
    for (unsigned n = 0; n < NUMBERED_COUNT; n++) {
        append_numbered(record, n);
    }
    /* Older entries are gone, but not the one this cursor was waiting for. */
    const uint64_t tail = app_record_stats(record).tail;
    CHECK(tail > 0);
    const app_record_entry_t oldest = read_ok(record, 0);
    const app_record_entry_t entry = read_ok(record, tail);
    CHECK(entry.flags == 0);
    CHECK(entry.time_us == oldest.time_us);
    CHECK(entry.next == oldest.next);
    app_record_destroy(&record);
}

static void test_fresh_cursor_no_gap(void)
{
    app_record_handle_t record = create_record();
    append_text(record, "one", 1);
    append_text(record, "two", 2);
    CHECK(read_ok(record, 0).flags == 0);
    app_record_destroy(&record);
}

static void test_mid_entry_cursor_gap(void)
{
    app_record_handle_t record = create_record();
    append_text(record, "first", 1);
    append_text(record, "second", 2);

    const app_record_entry_t entry = read_ok(record, 1);
    CHECK(entry.flags == APP_RECORD_FLAG_GAP);
    CHECK(entry.time_us == 1);
    const uint64_t head = app_record_stats(record).head;
    CHECK(read_ok(record, head - 1).flags == APP_RECORD_FLAG_GAP);
    app_record_destroy(&record);
}

static void test_clear(void)
{
    app_record_handle_t record = create_record();
    append_text(record, "old", 1);
    const uint64_t saved = read_ok(record, 0).next;
    append_text(record, "older", 2);
    const uint64_t head_before = app_record_stats(record).head;
    CHECK(app_record_clear(record) == ESP_OK);
    CHECK(app_record_stats(record).head >= head_before);
    CHECK(read_status(record, saved) == ESP_ERR_NOT_FOUND);
    append_text(record, "x", 3);

    const app_record_entry_t entry = read_ok(record, saved);
    CHECK(entry.len == 1);
    CHECK(s_out[0] == 'x');
    CHECK(entry.flags == APP_RECORD_FLAG_CLEARED);
    CHECK(read_ok(record, 0).flags == 0);
    CHECK(app_record_stats(record).dropped_bytes == 0);
    app_record_destroy(&record);
}

static void test_clear_reaches_caught_up_cursor(void)
{
    app_record_handle_t record = create_record();
    append_text(record, "old", 1);
    const uint64_t caught_up = read_ok(record, 0).next;
    CHECK(app_record_clear(record) == ESP_OK);
    append_text(record, "x", 2);
    CHECK(read_ok(record, caught_up).flags == APP_RECORD_FLAG_CLEARED);
    app_record_destroy(&record);
}

static void test_drop_after_clear(void)
{
    app_record_handle_t record = create_record();
    append_text(record, "old", 1);
    const uint64_t saved = read_ok(record, 0).next;
    CHECK(app_record_clear(record) == ESP_OK);
    for (unsigned n = 0; n < NUMBERED_COUNT; n++) {
        append_numbered(record, n);
    }
    /* Both happened since the cursor: cleared, then newer data dropped. */
    CHECK(read_ok(record, saved).flags == (APP_RECORD_FLAG_CLEARED | APP_RECORD_FLAG_GAP));
    CHECK(read_ok(record, 0).flags == APP_RECORD_FLAG_GAP);
    app_record_destroy(&record);
}

static void test_future_cursor(void)
{
    app_record_handle_t record = create_record();
    append_text(record, "abc", 1);
    CHECK(read_status(record, app_record_stats(record).head + 1) == ESP_ERR_INVALID_ARG);
    app_record_destroy(&record);
}

/* Payload bytes that happen to spell their own position must not yield an oversized entry. */
static void test_forged_header_rejected(void)
{
    app_record_handle_t record = create_record();
    append_text(record, "a", 1);
    const uint64_t second = read_ok(record, 0).next;
    const uint64_t header_size = second - 1;

    uint8_t forged[64];
    memset(forged, 0xff, sizeof(forged));
    const uint64_t forged_pos = second + header_size;
    memcpy(forged, &forged_pos, sizeof(forged_pos));
    CHECK(app_record_append(record, APP_RECORD_SRC_UART, APP_RECORD_KIND_IN, 2,
                            forged, sizeof(forged)) == ESP_OK);

    const app_record_entry_t entry = read_ok(record, forged_pos);
    CHECK(entry.flags == APP_RECORD_FLAG_GAP);
    CHECK(entry.len == 1);
    app_record_destroy(&record);
}

/* A forged header without a payload would yield an entry of length 0. */
static void test_forged_empty_header_rejected(void)
{
    app_record_handle_t record = create_record();
    append_text(record, "a", 1);
    const uint64_t second = read_ok(record, 0).next;
    const uint64_t header_size = second - 1;

    uint8_t forged[64] = { 0 };
    const uint64_t forged_pos = second + header_size;
    memcpy(forged, &forged_pos, sizeof(forged_pos));
    CHECK(app_record_append(record, APP_RECORD_SRC_UART, APP_RECORD_KIND_IN, 2,
                            forged, sizeof(forged)) == ESP_OK);

    const app_record_entry_t entry = read_ok(record, forged_pos);
    CHECK(entry.flags == APP_RECORD_FLAG_GAP);
    CHECK(entry.len == 1);
    app_record_destroy(&record);
}

static unsigned s_lock_depth;
static unsigned s_lock_count;

static void fake_lock(void *ctx)
{
    CHECK(ctx == &s_lock_depth);
    CHECK(s_lock_depth == 0);
    s_lock_depth++;
    s_lock_count++;
}

static void fake_unlock(void *ctx)
{
    CHECK(ctx == &s_lock_depth);
    CHECK(s_lock_depth == 1);
    s_lock_depth--;
}

static void test_lock_is_balanced(void)
{
    const app_record_config_t config = {
        .buffer = s_ring, .capacity = sizeof(s_ring),
        .lock = fake_lock, .unlock = fake_unlock, .lock_ctx = &s_lock_depth,
    };
    app_record_handle_t record = NULL;
    CHECK(app_record_create(&config, &record) == ESP_OK);
    append_text(record, "abc", 1);
    (void)read_ok(record, 0);
    CHECK(read_status(record, 1000) == ESP_ERR_INVALID_ARG);
    CHECK(app_record_clear(record) == ESP_OK);
    CHECK(read_status(record, 0) == ESP_ERR_NOT_FOUND);
    (void)app_record_stats(record);
    CHECK(s_lock_depth == 0);
    CHECK(s_lock_count == 6);
    app_record_destroy(&record);
}

static void test_rejects_invalid_arguments(void)
{
    app_record_handle_t record = NULL;
    app_record_config_t config = { .buffer = s_ring, .capacity = APP_RECORD_MAX_PAYLOAD };
    CHECK(app_record_create(&config, &record) == ESP_ERR_INVALID_ARG);
    config.capacity = sizeof(s_ring);
    config.lock = fake_lock;
    CHECK(app_record_create(&config, &record) == ESP_ERR_INVALID_ARG);
    config.lock = NULL;
    config.buffer = NULL;
    CHECK(app_record_create(&config, &record) == ESP_ERR_INVALID_ARG);
    CHECK(app_record_create(NULL, &record) == ESP_ERR_INVALID_ARG);
    CHECK(record == NULL);

    record = create_record();
    app_record_entry_t entry;
    CHECK(app_record_append(record, 0, 0, 0, NULL, 1) == ESP_ERR_INVALID_ARG);
    CHECK(app_record_append(record, 0, 0, 0, NULL, 0) == ESP_OK);
    CHECK(app_record_stats(record).head == 0);
    CHECK(app_record_read(record, 0, &entry, s_out, sizeof(s_out) - 1) == ESP_ERR_INVALID_SIZE);
    CHECK(app_record_read(record, 0, NULL, s_out, sizeof(s_out)) == ESP_ERR_INVALID_ARG);
    CHECK(app_record_read(record, 0, &entry, NULL, sizeof(s_out)) == ESP_ERR_INVALID_ARG);
    CHECK(app_record_clear(NULL) == ESP_ERR_INVALID_ARG);
    app_record_destroy(&record);
    app_record_destroy(&record);
    app_record_destroy(NULL);
}

int main(void)
{
    RUN_TEST(test_append_then_read);
    RUN_TEST(test_splits_long_append);
    RUN_TEST(test_wrap_drops_oldest);
    RUN_TEST(test_payload_crosses_end);
    RUN_TEST(test_stale_cursor_gap);
    RUN_TEST(test_cursor_at_tail_no_gap);
    RUN_TEST(test_fresh_cursor_no_gap);
    RUN_TEST(test_mid_entry_cursor_gap);
    RUN_TEST(test_clear);
    RUN_TEST(test_clear_reaches_caught_up_cursor);
    RUN_TEST(test_drop_after_clear);
    RUN_TEST(test_future_cursor);
    RUN_TEST(test_forged_header_rejected);
    RUN_TEST(test_forged_empty_header_rejected);
    RUN_TEST(test_lock_is_balanced);
    RUN_TEST(test_rejects_invalid_arguments);
    return 0;
}
