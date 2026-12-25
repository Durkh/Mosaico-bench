# app_text

Turns raw serial bytes into a fixed grid of ASCII rows for the device screen. It
is a plain-text view, not a terminal emulator. It depends only on ESP-IDF error
types and builds unchanged on the host (`tests/host`).

## Usage

```c
app_text_handle_t view = NULL;
ESP_ERROR_CHECK(app_text_create(cols, rows, &view));
app_text_feed(view, data, len);
app_text_notice(view, "gap");
for (uint16_t row = 0; row < rows; row++) {
    draw_line(row, app_text_row(view, row));
}
app_text_destroy(&view);
```

## Ownership and threading

Single owner: the view is used only from the UI loop, so it has no lock. Do not
call it from more than one task. `create` allocates one block of about
`rows * (cols + 1)` bytes (`cols` and `rows` at least 1) and returns
`ESP_ERR_INVALID_ARG` or `ESP_ERR_NO_MEM` on failure; `destroy` frees it and
clears the pointer. A pointer from `app_text_row` points into the view and is
valid until the next `feed`, `notice`, `clear` or `destroy`.

## How bytes are shown

- Input may be split anywhere; parser state carries across `feed` calls.
- `\n` starts a new row at column 0, scrolling at the bottom. `\r` returns to
  column 0 and `\b` moves back one; later characters overwrite. `\t` moves to the
  next multiple of 8, at most to the end of the row.
- A full row wraps when the next printable character arrives, so a line of
  exactly `cols` characters followed by `\r\n` leaves no empty row.
- `CSI K` and `CSI 0K` erase from the cursor to the end of the row (shells send
  `\b ESC[K` to delete a character). Every other short escape, CSI and OSC
  sequence is removed without effect, including colors, cursor movement and the
  other erases (`1K`, `2K`, `J`). An OSC longer than 256 bytes is abandoned and what
  follows is shown as text.
- `CAN` or `SUB` cancels an escape or CSI sequence. Inside an OSC they are part of it.
- DCS, APC and PM strings are not recognised: only their introducer and terminator
  are removed, and their content is shown as text. Boot logs and shells do not
  normally send them.
- Each non-ASCII UTF-8 character, or invalid byte, shows as `?`. Other control
  bytes are ignored.
- `notice` writes `-- text --` on its own row, cut to `cols`, and later output
  starts on the next row. Non-printable bytes in `text` show as `?`. An unfinished
  escape sequence or character ends there: what follows is read as plain text, so
  data lost in the middle of a sequence does not hide later output.
- After a notice the cursor is on a new row. With a single row that scrolls the notice
  away at once, so a view that has to show notices needs at least two.
- `cursor` tells where the next character goes, so that the screen can draw it.
- `clear` empties the rows and resets everything.
