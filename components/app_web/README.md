# app_web

The web server: it serves the page, guards it with `app_auth`, and streams the
record to up to 4 browsers while accepting typed input and the device's
measurement tools. It depends on `app_record`, `app_uart`, `app_pins` (the pin
arbiter of the tools), `app_auth`, `app_net` (the device address),
`esp_http_server`, lwIP sockets, `esp_timer`, Mbed TLS zeroization and cJSON.

## Usage

```c
/* app_uart_start(record), app_pins_create() and app_net_start() come first;
 * auth and record were created with lock and unlock. */
static const app_web_tool_t tools[] = {
    { .name = "i2c", .start = i2c_start, .stop = i2c_stop, .op = i2c_op, .ctx = &i2c },
    /* One entry per tool the device has; see Tool channels. */
};
const app_web_config_t config = { .record = record, .auth = auth,
                                  .tools = tools, .ntools = 1 };
ESP_ERROR_CHECK(app_web_start(&config));
```

A singleton on port 80 that lives until reboot; there is no stop. Call
`app_web_start` once, from one task. It borrows both handles and the tool table,
which must outlive the server. A failed start releases everything and may be
retried. `ESP_ERR_INVALID_STATE` means already started, `ESP_ERR_INVALID_ARG` a
missing handle or an incomplete tool entry; other errors come from memory or the
HTTP server.

## HTTP

Every request must name the device's current address as `Host`. A missing,
oversized or wrong `Host` or `Origin` is answered with 403, a missing or invalid
session with 401. The order is host, origin, session. Refusals have no body, except that
for the host one line of plain text says to open the address shown on the Mosaico.

| Request | Needs | Result |
| --- | --- | --- |
| `GET /`, `GET /<file>` | | Gzipped file, or 404 |
| `POST /api/login`, `{"pin":"000042"}` | origin | 204 and cookie `sid`; 403 wrong PIN; 429 with `Retry-After: 30`; 400 malformed |
| `GET /api/session` | session | 204 |
| `GET /api/download?format=raw\|text\|csv` | session | Attachment; 400 other format; 503 while another download runs |
| `GET /ws` | origin, session | WebSocket, checked before the handshake; 426 without an upgrade |

Other methods get 405, bodies over 128 bytes 413.

`raw` holds the received bytes only. `text` starts each line with a timestamp
such as `[    0.412345] ` and shows events and dropped output as `-- text --` on
lines of their own; a tool record renders as one stamped line of its own. `csv`
sends `mosaico-record.csv`: a finished ADC capture becomes comment lines with
the rate and trigger, then one row per sample with the 0-based row index first
(the row is n * 1e6/rate_hz microseconds into the capture), and every other
entry a comment, so a hole in the data stays visible. A capture recorded as
several slices (a long capture is one entry per slice) is stitched back into
one table: one pair of comment lines and continuous row indices across its
slices. A download ends where the
record ended when it began. It is cut off, which browsers report as an
interrupted download, if that end is cleared or overwritten before it was sent.

A raw file cannot mark a hole, so it is also cut off when new output overwrites what it
still has to send. To make that unlikely it needs 768 KiB of the ring (half of a ring under
1.5 MiB) that can be overwritten first, and leaves out as much of the oldest output as is missing from that:
nothing until the ring is that close to full, then up to 768 KiB. That is enough for a send
that blocks for 5 s, the longest that the server allows, at 921600 baud. A client that
reads more slowly than the target prints for long enough is still cut off.

## WebSocket

Client text frames, at most 1024 bytes, one flat JSON object each:

```text
{"t":"open","proto":2,"boot":"<id or empty>","cursor":N}   first message, once
{"t":"set","baud":115200,"data":8,"parity":"N","stop":1}
{"t":"break"}  {"t":"clear"}
{"t":"tool","tool":"i2c|spi|adc|pwm","cmd":"start|stop|<tool-op>","args":{...}}
{"t":"confirm","id":"<8 hex>","accept":true|false}
```

`proto` is optional and absent means 1; anything above 2 is refused with
`bad_request`. `tool` and `confirm` need version 2: a version-1 client that
sends them gets the stage-1 `error` reply. `args` is an object or array, or
absent, and reaches the handler as normalized text; only `args` may nest.

Client binary frames: 1 to 512 bytes for the UART.

Server text frames:

```text
{"t":"hello","boot":"<16 hex>","proto":2,"resumed":true|false,"head":N}
{"t":"status","baud":..,"data":..,"parity":"N","stop":1,"rx":..,"tx":..,
 "overruns":..,"line_errors":..,"dropped":..,"viewers":..,
 "tools":[{"tool":"i2c","running":true,"pins":[0,1],"degraded":false}, ...]}
{"t":"sent","n":N}  {"t":"busy"}
{"t":"error","code":"bad_request"|"bad_settings"|"full"|"uart"}
{"t":"tool_result","tool":"i2c","cmd":"scan","ok":true,"data":{...}}
{"t":"tool_event","tool":"adc","text":"capture done"}
{"t":"confirm","id":"<8 hex>","tool":"spi","pins":[48,53],
 "text":"GPIO48/53 are used by ADC. Remove anything wired to them, then confirm."}
```

Server binary frames carry record entries, one per entry: `u8 version=1, u8
source, u8 kind, u8 flags, u64le next, i64le time_us, payload`. The values are
those of `app_record`; `next` is the cursor to resume from. Capture chunks of a
running tool travel the same way: `u8 type=3, u16le seq, payload`, the payload
opaque to this component.

- `boot` is random per start. With a matching `boot` and a cursor the record has
  reached, the stream continues there; otherwise it starts at 0 with
  `resumed:false`.
- `head` is where the record ended when the viewer was opened. Entries with
  `next` up to `head` are history, all others arrived afterwards. If the stream
  starts at `head`, there is no history.
- `status` is sent every second, and at once when the settings, the number of
  viewers or a tool's pin grant change. Changed counters wait for the next one.
- **Each binary frame gets exactly one reply, in order**: `sent`, `busy` (nothing
  was queued; retry later) or `error`. A reply is never dropped: its place is
  reserved before the data goes to the UART, and a viewer with 16 replies pending
  is closed instead, with nothing sent.
- `set` and `break` are answered only on failure: `bad_settings`, or `uart` with
  an additional `"op":"set"` or `"op":"break"`, which tells it apart from the reply
  to a binary frame. A successful `set` shows in the next `status`.
- `clear` also appends the event `record cleared`, since readers learn of a clear
  with the next entry.
- Malformed text is answered with `bad_request`. Oversized and fragmented frames,
  unknown frame types, and anything but `open` as the first message also close the
  connection. The rest of such a frame is not read, so TCP may reset the
  connection before the client has read the reason.
- A fifth viewer gets `full` and is closed.

## Tool channels

Protocol v2 lets a viewer run the device's measurement tools over the
WebSocket. Registration is by config at start, with no runtime mutator: the
`tools` table of the config is borrowed and must outlive the server, and
`NULL` with `ntools` 0 leaves the channels off. The wire knows the names
`i2c`, `spi`, `adc` and `pwm`; a command to a tool the device did not register
answers `bad_request`. Each entry needs `name`, `start` and `stop`; `op` may be
`NULL` when the tool has no extra commands.

```c
typedef struct {
    const char *name; /* "i2c", "spi", "adc" or "pwm". */
    esp_err_t (*start)(void *ctx);
    esp_err_t (*stop)(void *ctx);
    esp_err_t (*op)(const char *cmd, const char *args, void *ctx,
                    char *data, size_t cap, app_web_viewer_t *viewer);
    /* Optional; see "Tool streaming" below. */
    esp_err_t (*pump)(app_web_viewer_t *viewer, void *ctx);
    void *ctx;
} app_web_tool_t;
```

The handlers run on the requesting viewer's task, never on the HTTP server
task, so they may block. A slow op, an SPI chip erase say, stalls that viewer's
own stream while it runs; the other viewers continue.

- `start` and `stop` arbitrate the pins themselves through `app_pins`: the
  server takes the grant first and calls the handler only after it is in
  place, rolling it back with `app_pins_stop` when the handler fails. A start
  of a tool that already runs or has a pending start is `refused`; a `stop` of
  a tool that does not run is `refused` too. A start that finds pins held by a
  running tool becomes the pending confirmation below.
- `op` receives the `cmd`, the normalized `args` text (`""` when absent) and the
  requesting `viewer`, and writes the JSON `data` value of the result into
  `data`, NUL-terminated, at most `cap` (512) bytes; writing nothing means
  `null`. `ESP_ERR_NOT_FOUND` answers `bad_request`; any other failure answers
  `tool` with its `esp_err` code as hex without a prefix, as the record op
  headers do. The args values are scalars; the args container itself does not
  nest deeper. Tools that answer everything in the result ignore the `viewer`.
- Each tool command gets exactly one `tool_result`, and a viewer runs one at a
  time: a second command while one is in flight closes the connection, as the
  reply overflow does.

A pending confirmation lives in the viewer that asked for the start: only that
viewer receives its `confirm` message, and only that viewer's reply with the
given id may confirm or cancel it. Any other or later reply gets the stage-1
`error` `bad_request` and changes nothing. The pending start dies with the
viewer that asked: closing it cancels through `app_pins`.

`app_web_pins_changed()` wakes every viewer, so that the next `status` shows a
pin change at once; the `app_pins` changed callback should call it. Viewers
compare their snapshots within about 10 ms anyway, so it only makes the
broadcast immediate.

A tool's own notices go out as `tool_event` text frames, and captured samples
as binary frames of type 3; this component frames and sends them, the tools
fill them.

### Tool streaming

A tool that streams its own data — the ADC's capture window, say — registers an
optional `pump` hook. The viewer task runs it every stream cycle, after that
viewer's tool command and before its record entries, and the hook queues data
with two public calls: `app_web_viewer_push_capture(viewer, seq, payload, len)`
frames one type-3 chunk (`u8 type=3, u16le seq, payload`), and
`app_web_viewer_event(viewer, tool, text)` frames a `tool_event`. Both return
false when the 4 KiB batch is full or the viewer is closing; the hook keeps the
chunk and retries on the next cycle, so a stream never loses a byte and never
overruns the batch. The hook runs on the viewer's task like every tool handler:
it must not block, and it sends nothing when it has nothing to send. The viewer
polls it about every 10 ms, so a stream starts and ends within one poll of the
event it waits for.

## Tasks

| Task | Work | Priority |
| --- | --- | --- |
| HTTP server | All requests and incoming frames, opening and closing viewers | 5 |
| `web_viewer`, 4 | Everything sent to one viewer, and the tool commands it asked for | 4 |
| `web_worker` | `app_uart_apply()` and `app_uart_send_break()`, which can take a little over 3 s | 4 |
| `web_download` | One download | 3 |

A viewer sends its replies, a due status and as many entries as fit in one batch
of 4 KiB, with one `send()`. When it has caught up it sleeps until a reply wakes it
or 10 ms have passed, then looks at the record again, which has no wake-up of its
own. An echo is therefore delayed by at most 10 ms here, plus sending. At 90 KB/s
this makes about 100 sends of 1 KB per second. `TCP_NODELAY` is set on every
connection.

`app_uart_send()` runs on the server task and can hold it for 20 ms while a break
or settings change is in progress.

## Lifetime of a viewer

The server task alone opens and closes viewers and closes descriptors. The viewer
task alone sends on the socket, with `send()` and its own framing:
`httpd_ws_send_frame_async()` looks sessions up without a lock and does not notice
partial writes. The server's own sends on such a socket are disabled and control
frames are passed to this component, since otherwise the server task would answer
pings itself, possibly blocking. No task holds a lock while it sends, and a viewer
never calls the HTTP server, so the server task can wait for it.

1. **Open.** The `open` message takes a free slot, sets its descriptor and cursor
   and starts the waiting task, which sends `hello` first.
2. **Send failure or 5 s without room for a batch.** The viewer shuts the socket
   down, reports that it is finished and does not touch it again. The descriptor
   stays open. The server task reads the end of the connection and goes to 4. lwIP
   checks the timeout about once a second, so it can take a little over 5 s.
3. **Client close or lost connection.** The server reports both as a close frame
   and calls the close callback.
4. **Close callback**, on the server task for every session that ends. It asks the
   viewer to stop and waits up to 20 ms. A healthy viewer sends its last replies and
   a close frame and is finished. Otherwise its send is blocked: the callback shuts
   the socket down, which aborts that send at once and makes later ones fail, and
   waits for the task. Only then is the descriptor closed. A pending confirmation
   the viewer asked for is canceled here. A stalled viewer thus holds the server
   task for about 20 ms, once.
5. **Slot reuse.** Closing empties the reply queue and changes the slot's
   generation, so the result of a command still running on the worker is discarded.
6. **Descriptor reuse.** A descriptor is closed after its viewer or download has
   finished with it, so a new connection never receives old data.
7. **Server stop** happens only if starting fails. Requests are refused until every
   handler is registered, so there are no viewers then. The callback would close
   them as in 4.

A viewer that vanishes without closing is noticed when the send buffer is full,
which takes up to about half a minute while the target is silent.

## Limits

- 10 connections. The least recently used one is closed to make room. Viewers are
  marked as used on every new connection and request, before any check, so clients
  that are not logged in cannot push them out.
- The HTTP server handles one request at a time. Receiving a request with its body,
  or a frame, may take 3 s in total from its first byte; then the connection is
  closed. Idle connections are not limited. Viewers keep receiving meanwhile, but
  typed input waits. The limit is per request: a client that keeps sending slow
  ones, even without logging in, delays typing again each time.
- A client that stops reading a page file holds the server for 5 s or more.
- One download at a time; others get 503. A stalled download ends, but a slow and
  steady one keeps the only slot until it is complete.
- Traffic is not encrypted.
- PINs, tokens and UART contents are not logged here. `esp_http_server` logs
  request headers at debug level, so keep `CONFIG_LOG_MAXIMUM_LEVEL` at info.

## Page

Plain ES modules in `web/`, with no build step besides compression.

| File | Work |
| --- | --- |
| `app.js` | Controls, preferences, login and what connects the rest |
| `connection.js` | Session, WebSocket, reconnecting and resuming |
| `terminal.js` | Order of output and own lines in the terminal, touch scrolling |
| `sender.js` | One chunk of input at a time; retry, cancel |
| `protocol.js`, `input.js`, `timestamps.js` | Entries, typed bytes, arrival times |
| `vendor/` | xterm.js and its fit addon, unchanged, with licenses |

- **Answers to queries.** A target can ask the terminal for the cursor position and
  the like. The page answers only while it shows new output: an answer to a replayed
  query would be typed into whatever runs now. New is what lies beyond `head` of
  `hello`, once xterm.js has parsed all of the history, in key and line mode alike.
  With several viewers, only the page that has the focus answers. Reports of the terminal
  gaining or losing the focus are never sent, even if a program asks for them.
- **Clearing** resets the terminal, including the modes a running program has set. A
  full-screen program then has to redraw its screen.
- **Links** in the output are shown but lead nowhere.
- **Own lines** (events, dropped output, restarts) wait for the end of an escape
  sequence, and while a full-screen program runs appear as a message instead and in
  the terminal afterwards.
- The terminal keeps 20,000 lines; the text download has everything still recorded.
- Preferences are kept in the browser, the PIN is not.

`embed_gz.py` compresses `web/**/*.{html,css,js,svg}` at build time, with a fixed
timestamp, into a header with their paths and types. New files of these types need no
other change. `tools/fetch_web_deps.py` fetches the pinned files in `vendor/`.

## Tests

`python3 tools/fetch_web_deps.py` once, then `node --test tests/web/` (Node 18 or
later) tests the modules, and the page in headless Chrome against
`tests/web/mock_device.mjs`. Screenshots go to `build/web/`. To work on the page, run
`node tests/web/mock_device.mjs` and open the address it prints. A change to the
contract above has to be made in the mock too.

The wire format, message checks and the downloads are host tested (`tests/host`);
cJSON comes from `managed_components`, so configure the firmware first. The other tasks
need the device. Checks to do there:

- Stop one viewer from reading at 90 KB/s: the others continue, typing stays quick,
  and it is closed after 5 to 6 s.
- Reload the page repeatedly during output.
- Send a break while typing from another viewer.
- Look at the free stack of all tasks.
