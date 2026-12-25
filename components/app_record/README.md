# app_record

Timestamped byte record in a fixed ring, and the single source of truth for what
crossed the bench: every consumer reads it through its own cursor. It depends only
on ESP-IDF error types and builds unchanged on the host (`tests/host`).

## Usage

```c
app_record_handle_t record = NULL;
const app_record_config_t config = { .buffer = ring, .capacity = sizeof(ring) };
ESP_ERROR_CHECK(app_record_create(&config, &record));
app_record_append(record, APP_RECORD_SRC_UART, APP_RECORD_KIND_IN, time_us, data, len);

app_record_entry_t entry;
uint64_t cursor = 0;
while (app_record_read(record, cursor, &entry, payload, APP_RECORD_MAX_PAYLOAD) == ESP_OK) {
    /* use entry and payload[0 .. entry.len) */
    cursor = entry.next;
}
app_record_destroy(&record);
```

## Ownership and threading

The caller owns `buffer`, which must outlive the record and hold at least one
full entry (`APP_RECORD_MAX_PAYLOAD` plus a header of about 24 bytes), and owns
the object behind `lock_ctx`. Supply both `lock` and `unlock` to share a record
between tasks, or neither for single-task use. The lock is held only while
copying; calls never block otherwise. `create` allocates the handle; `destroy`
frees it and clears the pointer, and must not race other calls. One `append`
holds the lock for its whole copy, so split chunks stay contiguous.

## Entries and cursors

- `append` stores data longer than `APP_RECORD_MAX_PAYLOAD` as consecutive
  entries with the same time, source and kind. A zero length stores nothing.
  When space runs out the oldest entries are dropped.
- Cursors are positions that only grow, including across `clear`. Start with 0
  (oldest available) and continue from `entry.next`.
- `read` returns `ESP_ERR_NOT_FOUND` when caught up, `ESP_ERR_INVALID_SIZE` if
  `cap < APP_RECORD_MAX_PAYLOAD` and `ESP_ERR_INVALID_ARG` for a cursor above
  `head`. Keep the cursor after any error.
- Payload bytes can spell a valid-looking header. Cursors taken from `entry.next`
  never point into a payload, so only a made-up cursor can reach one. It then yields
  one wrong entry of 1 to `APP_RECORD_MAX_PAYLOAD` bytes from inside the record, never
  an access outside it; the next read continues after that or reports a gap.
- `APP_RECORD_FLAG_GAP`: data before this entry was dropped. Set for a cursor
  that fell behind or does not start an entry (the read resumes at the oldest
  one), and for cursor 0 if data was dropped since the last clear.
- `APP_RECORD_FLAG_CLEARED`: the record was cleared since a non-zero cursor,
  including a caught-up one. GAP accompanies it only if data written after the
  clear was dropped too.
- `stats.head` is a cursor behind the newest entry, and `stats.tail` one at the oldest.
- `stats.dropped_bytes` counts payload bytes lost to overwriting over the life of
  the record; cleared data is not counted.
