// SPDX-License-Identifier: Apache-2.0
#include "app_record.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* Stored in the ring before each payload. */
typedef struct {
    uint64_t pos;       /* The entry's own position; tells a real boundary from payload bytes. */
    int64_t time_us;
    uint16_t len;
    uint8_t source;
    uint8_t kind;
} entry_header_t;

struct app_record {
    app_record_config_t config;
    /* Positions count bytes and never decrease; position % capacity is the offset. */
    uint64_t head;          /* Where the next entry starts. */
    uint64_t tail;          /* Oldest entry; equals head when empty. */
    uint64_t cleared_pos;   /* head after the last clear, 0 if never cleared. */
    uint64_t dropped_bytes; /* Payload bytes overwritten. */
};

static void record_lock(const struct app_record *record)
{
    if (record->config.lock) {
        record->config.lock(record->config.lock_ctx);
    }
}

static void record_unlock(const struct app_record *record)
{
    if (record->config.unlock) {
        record->config.unlock(record->config.lock_ctx);
    }
}

static void ring_write(struct app_record *record, uint64_t pos, const void *data, size_t len)
{
    const size_t offset = pos % record->config.capacity;
    const size_t to_end = record->config.capacity - offset;
    const size_t first = len < to_end ? len : to_end;
    memcpy(record->config.buffer + offset, data, first);
    memcpy(record->config.buffer, (const uint8_t *)data + first, len - first);
}

static void ring_read(const struct app_record *record, uint64_t pos, void *data, size_t len)
{
    const size_t offset = pos % record->config.capacity;
    const size_t to_end = record->config.capacity - offset;
    const size_t first = len < to_end ? len : to_end;
    memcpy(data, record->config.buffer + offset, first);
    memcpy((uint8_t *)data + first, record->config.buffer, len - first);
}

static void drop_oldest(struct app_record *record)
{
    entry_header_t header;
    ring_read(record, record->tail, &header, sizeof(header));
    record->tail += sizeof(header) + header.len;
    record->dropped_bytes += header.len;
}

static void push_entry(struct app_record *record, const entry_header_t *header,
                       const uint8_t *payload)
{
    const size_t size = sizeof(*header) + header->len;
    while (record->head - record->tail + size > record->config.capacity) {
        drop_oldest(record);
    }
    ring_write(record, record->head, header, sizeof(*header));
    ring_write(record, record->head + sizeof(*header), payload, header->len);
    record->head += size;
}

/* Loads the header at pos if a retained entry starts there. */
static bool load_entry(const struct app_record *record, uint64_t pos, entry_header_t *header)
{
    if (pos < record->tail || record->head - pos < sizeof(*header)) {
        return false;
    }
    ring_read(record, pos, header, sizeof(*header));
    /* Payload bytes can mimic a position. The upper bound then protects the caller's
     * buffer; no real entry is empty. */
    return header->pos == pos && header->len > 0 && header->len <= APP_RECORD_MAX_PAYLOAD &&
           header->len <= record->head - pos - sizeof(*header);
}

esp_err_t app_record_create(const app_record_config_t *config, app_record_handle_t *out)
{
    if (!config || !out || !config->buffer ||
            config->capacity < sizeof(entry_header_t) + APP_RECORD_MAX_PAYLOAD ||
            !config->lock != !config->unlock) {
        return ESP_ERR_INVALID_ARG;
    }
    struct app_record *record = calloc(1, sizeof(*record));
    if (!record) {
        return ESP_ERR_NO_MEM;
    }
    record->config = *config;
    *out = record;
    return ESP_OK;
}

esp_err_t app_record_append(app_record_handle_t record, uint8_t source, uint8_t kind,
                            int64_t time_us, const void *data, size_t len)
{
    if (!record || (!data && len)) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t *bytes = data;
    record_lock(record);
    while (len) {
        const size_t chunk = len < APP_RECORD_MAX_PAYLOAD ? len : APP_RECORD_MAX_PAYLOAD;
        const entry_header_t header = {
            .pos = record->head,
            .time_us = time_us,
            .len = (uint16_t)chunk,
            .source = source,
            .kind = kind,
        };
        push_entry(record, &header, bytes);
        bytes += chunk;
        len -= chunk;
    }
    record_unlock(record);
    return ESP_OK;
}

/* Finds the entry a cursor refers to and the flags describing what it missed. */
static esp_err_t resolve_cursor(const struct app_record *record, uint64_t cursor,
                                entry_header_t *header, uint8_t *flags)
{
    if (cursor > record->head) {
        return ESP_ERR_INVALID_ARG;
    }
    if (cursor == record->head || record->tail == record->head) {
        return ESP_ERR_NOT_FOUND;
    }
    *flags = 0;
    if (cursor != 0 && cursor < record->cleared_pos) {
        *flags |= APP_RECORD_FLAG_CLEARED;
        cursor = 0; /* Continue as a new reader of the record since the clear. */
    }
    if (cursor != 0 && load_entry(record, cursor, header)) {
        return ESP_OK;
    }
    /* A new reader missed data only if some was dropped since the last clear. */
    if (cursor != 0 || record->tail > record->cleared_pos) {
        *flags |= APP_RECORD_FLAG_GAP;
    }
    return load_entry(record, record->tail, header) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t app_record_read(app_record_handle_t record, uint64_t cursor, app_record_entry_t *out,
                          uint8_t *buf, size_t cap)
{
    if (!record || !out || !buf) {
        return ESP_ERR_INVALID_ARG;
    }
    if (cap < APP_RECORD_MAX_PAYLOAD) {
        return ESP_ERR_INVALID_SIZE;
    }
    entry_header_t header;
    uint8_t flags;
    record_lock(record);
    const esp_err_t err = resolve_cursor(record, cursor, &header, &flags);
    if (err == ESP_OK) {
        ring_read(record, header.pos + sizeof(header), buf, header.len);
        *out = (app_record_entry_t) {
            .time_us = header.time_us,
            .next = header.pos + sizeof(header) + header.len,
            .len = header.len,
            .source = header.source,
            .kind = header.kind,
            .flags = flags,
        };
    }
    record_unlock(record);
    return err;
}

esp_err_t app_record_clear(app_record_handle_t record)
{
    if (!record) {
        return ESP_ERR_INVALID_ARG;
    }
    record_lock(record);
    /* Skip one position so that even a caught-up cursor is older than the clear. */
    record->head++;
    record->tail = record->head;
    record->cleared_pos = record->head;
    record_unlock(record);
    return ESP_OK;
}

app_record_stats_t app_record_stats(app_record_handle_t record)
{
    app_record_stats_t stats = { 0 };
    if (record) {
        record_lock(record);
        stats.head = record->head;
        stats.tail = record->tail;
        stats.dropped_bytes = record->dropped_bytes;
        stats.capacity = record->config.capacity;
        record_unlock(record);
    }
    return stats;
}

void app_record_destroy(app_record_handle_t *record)
{
    if (record && *record) {
        free(*record);
        *record = NULL;
    }
}
