# Bench Companion Stage 1 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Turn the Mosaico into a self-contained UART adapter: it records a target's serial output and shows it on a web terminal and its own screen, and sends what the user types.

**Architecture:** `app_uart` appends received bytes to `app_record`, a PSRAM ring that is the single source of truth. The web server and the device panel are independent readers with their own cursors, so neither can block reception. All transmission goes through `app_uart_send()`. Logic without hardware dependencies is plain C with host tests.

**Tech Stack:** C on the pinned ESP-IDF, `esp_http_server` WebSocket, GSP device UI, `espressif/cjson`, `espressif/qrcode`; browser ES modules with vendored xterm.js, no bundler; Node 18 `node:test`, CMake/CTest.

**Spec:** `docs/superpowers/specs/2026-12-24-bench-companion-design.md`

## Global Constraints

- Target `esp32s31`; ESP-IDF exactly `7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe` (`~/esp/esp-idf-7b9cc1a`). Build through the `idf-low-noise-build` skill.
- Device operations only through `python3 mosaico.py`, after loading `mosaico-device-operations`. Never `idf.py flash` or `esptool`.
- Project `projects/bench_companion` is its own Git repository, branch `feat/stage-1`. Paths below are relative to it unless they start with `docs/`. Never add it to the workspace repository.
- UART TX GPIO10 (H1 pin 8), RX GPIO11 (H1 pin 6), GND H1 pin 20. Do not use GPIO58/59, 14 or 39.
- Header 3.3 V and 5 V stay unconnected; only self-powered targets are supported.
- Default `115200 8N1`; baud 300 to 5,000,000; data bits 7/8; parity N/E/O; stop bits 1/2; no flow control.
- Partition table unchanged. App state uses NVS partition `nvs`, namespace `bench`. `sysmeta` is read-only through `app_config_load_wifi()`.
- Never log Wi-Fi passwords, PINs, tokens or UART contents. The page makes no external requests.
- Components are named `app_*`, have a README and small public headers, avoid locals over 128 bytes, and never erase NVS on error. `main` only composes.
- Commit messages end with `Co-Authored-By: Claude Opus 5.6 <noreply@anthropic.com>`.

## Review Focus

1. Pasting far more text than the UART transmit buffer holds: all of it arrives in order, once (Task 7).
2. Wrong baud or an unconnected, noisy RX pin: error events must not flood out real history (Task 3).
3. The Mosaico restarts while a page is open: the page asks for the new PIN, keeps old output visible and does not resume from a stale position (Task 7).
4. Wi-Fi names and passwords containing `\ ; , " :`: the QR code still joins the network (Task 5).
5. A viewer stops reading without disconnecting, such as a sleeping phone: other viewers and recording continue (Task 6).

## File Map

| Path | Responsibility |
|---|---|
| `components/app_record/` | Ring, cursors, gap and clear reporting (portable) |
| `components/app_text/` | Bytes to wrapped plain-text rows for the screen (portable) |
| `components/app_uart/` | `app_uart_settings.c` validation/format (portable); `app_uart.c` driver, NVS, transmit |
| `components/app_auth/` | PIN, sessions, rate limit, origin check (portable) |
| `components/app_net/` | `app_net_policy.c` state machine, `app_net_qr.c` (portable); `app_net.c` Wi-Fi |
| `components/app_web/` | `app_web_proto.c` wire codec (portable); `app_web.c` HTTP; `app_web_viewer.c` stream tasks; `app_web_download.c`; `web/` page |
| `components/app_panel/` | GSP scene and controller (portable, with `host/`) |
| `components/app_config`, `app_display` | From the template, unchanged |
| `main/main.c` | Startup order and wiring |
| `tests/host/` | CTest project; `shim/esp_err.h` supplies ESP error codes |
| `tests/web/` | Node tests, mock device, browser smoke test |
| `tools/fetch_web_deps.py` | Verified download of vendored and test-only packages |

---

### Task 1: Project and the record

**Files:**
- Create: project from template; `components/app_record/{app_record.c,include/app_record.h,CMakeLists.txt,README.md}`; `tests/host/{CMakeLists.txt,shim/esp_err.h,test_util.h,test_record.c}`

**Interfaces:**
- Produces:

```c
#define APP_RECORD_MAX_PAYLOAD 1024
typedef enum { APP_RECORD_SRC_SYSTEM = 0, APP_RECORD_SRC_UART = 1 } app_record_source_t;
typedef enum { APP_RECORD_KIND_IN = 0, APP_RECORD_KIND_EVENT = 1 } app_record_kind_t; /* event payload: UTF-8 text */
#define APP_RECORD_FLAG_GAP     (1u << 0) /* data before this entry was dropped */
#define APP_RECORD_FLAG_CLEARED (1u << 1) /* record was cleared since the cursor */
typedef struct {
    uint8_t *buffer; size_t capacity;           /* borrowed; must outlive the record */
    void (*lock)(void *); void (*unlock)(void *); void *lock_ctx; /* NULL on host */
} app_record_config_t;
typedef struct { int64_t time_us; uint64_t next; uint16_t len; uint8_t source, kind, flags; } app_record_entry_t;
typedef struct { uint64_t head, tail, dropped_bytes; } app_record_stats_t; /* dropped_bytes: payload bytes */
typedef struct app_record *app_record_handle_t;
esp_err_t app_record_create(const app_record_config_t *config, app_record_handle_t *out);
esp_err_t app_record_append(app_record_handle_t, uint8_t source, uint8_t kind, int64_t time_us, const void *data, size_t len);
esp_err_t app_record_read(app_record_handle_t, uint64_t cursor, app_record_entry_t *out, uint8_t *buf, size_t cap);
esp_err_t app_record_clear(app_record_handle_t);
app_record_stats_t app_record_stats(app_record_handle_t);
void app_record_destroy(app_record_handle_t *);
```

- Positions only grow, including across clear. Cursor 0 means "oldest available". `read` returns `ESP_ERR_NOT_FOUND` when caught up and `ESP_ERR_INVALID_SIZE` if `cap < APP_RECORD_MAX_PAYLOAD`. Continue from `out->next`. A cursor above `head` is `ESP_ERR_INVALID_ARG`. `append` splits longer data into several entries. An old cursor that is not on an entry boundary moves to the tail and sets GAP.

- [ ] **Step 1: Create the project**

Run from the workspace: `python3 mosaico.py project init bench_companion`, then in it `git switch -c feat/stage-1`, `git add -A`, commit `chore: create project from template`. Rename the CMake project and `CONFIG_ESP_IRIS_USB_PRODUCT` to `bench_companion` / `ESP-Iris Mosaico Bench`.

- [ ] **Step 2: Write `tests/host` and the failing tests** in `test_record.c`, one function each. Compile with `-Wall -Wextra -Werror -fsanitize=address,undefined`.

```c
test_append_then_read:    append "abc" at t=5 -> read(0): len 3, "abc", time_us 5, flags 0; read(next) == ESP_ERR_NOT_FOUND
test_splits_long_append:  append 2500 bytes -> entries of 1024, 1024, 452; joined bytes equal input
test_wrap_drops_oldest:   capacity 4096, append 100 x 100 numbered bytes -> read(0) has FLAG_GAP; last entry is #99;
                          stats.dropped_bytes + sum of readable payload == 10000
test_payload_crosses_end: every entry read after wrapping is byte-identical to what was appended
test_stale_cursor_gap:    save next after entry 0, overwrite it -> read(saved).flags has GAP; following read has flags 0
test_fresh_cursor_no_gap: nothing dropped -> read(0).flags == 0
test_clear:               append, save next, append, clear, append "x" -> read(saved): "x", flags == CLEARED; head never decreased
test_future_cursor:       read(head + 1) == ESP_ERR_INVALID_ARG
```

- [ ] **Step 3: Run and see it fail**

Run: `cmake -S tests/host -B build/host && cmake --build build/host -j && ctest --test-dir build/host --output-on-failure`
Expected: build fails, `app_record` functions undefined.

- [ ] **Step 4: Implement `app_record.c`.** Entries are a fixed header plus payload, stored with byte-wise wraparound copies. Position modulo capacity is the offset. Hold the lock only for copying.
- [ ] **Step 5: Run the Step 3 command.** Expected: `100% tests passed`.
- [ ] **Step 6: Commit** `feat: add timestamped record ring`.

### Task 2: Plain-text view for the screen

**Files:** Create `components/app_text/{app_text.c,include/app_text.h,CMakeLists.txt,README.md}`, `tests/host/test_text.c`

**Interfaces:**
- Produces:

```c
typedef struct app_text *app_text_handle_t;
esp_err_t app_text_create(uint16_t cols, uint16_t rows, app_text_handle_t *out);
void app_text_feed(app_text_handle_t, const uint8_t *data, size_t len);
void app_text_notice(app_text_handle_t, const char *text); /* own row, shown as "-- text --" */
const char *app_text_row(app_text_handle_t, uint16_t row);  /* 0 = top; NUL-terminated ASCII; "" if unused */
void app_text_clear(app_text_handle_t);
void app_text_destroy(app_text_handle_t *);
```

- [ ] **Step 1: Write failing tests** (`cols=10, rows=3`):

```c
"a\r\nb"                              -> rows "a","b",""
"0123456789AB"                        -> "0123456789","AB",""
"1\n2\n3\n4"                          -> "2","3","4"
"50%\r100%"                           -> "100%"
"abc\b\bX"                            -> "aXc"
"a\tb"                                -> "a       b"
"\x1b[31mred\x1b[0m"                  -> "red", also when fed one byte at a time
"\x1b]0;title\x07ok" and "\x1b]0;t\x1b\\ok" -> "ok"
"\xc3\xa9x" fed whole and split       -> "?x"
"\x00\x07z"                           -> "z"
feed "ab", notice "gap"               -> "ab","-- gap --"
```

- [ ] **Step 2: Run the host tests.** Expected: FAIL, undefined functions.
- [ ] **Step 3: Implement** a byte-driven state machine (text, ESC, CSI, OSC, OSC-ESC, UTF-8 continuation). `\n` also returns to column 0. An OSC longer than 256 bytes is abandoned.
- [ ] **Step 4: Run the host tests.** Expected: PASS.
- [ ] **Step 5: Commit** `feat: add plain-text view of serial output`.

### Task 3: UART settings, reception and sending

**Files:** Create `components/app_uart/{app_uart_settings.c,app_uart.c,app_uart_events.c,include/app_uart_settings.h,include/app_uart.h,private/app_uart_events.h,CMakeLists.txt,README.md}`, `tests/host/test_uart_settings.c`, `tests/host/test_uart_events.c`

**Interfaces:**
- Consumes: `app_record_append()`.
- Produces:

```c
typedef struct { uint32_t baud; uint8_t data_bits; char parity; uint8_t stop_bits; } app_uart_settings_t; /* parity 'N','E','O' */
#define APP_UART_SETTINGS_DEFAULT ((app_uart_settings_t){115200, 8, 'N', 1})
bool app_uart_settings_valid(const app_uart_settings_t *);
void app_uart_settings_format(const app_uart_settings_t *, char out[20]); /* "115200 8N1" */

#define APP_UART_MAX_SEND 512
typedef struct { uint64_t rx_bytes, tx_bytes; uint32_t overruns, line_errors; } app_uart_stats_t;
esp_err_t app_uart_start(app_record_handle_t record);  /* loads saved settings, else default */
esp_err_t app_uart_send(const uint8_t *data, size_t len); /* all or nothing; ESP_ERR_TIMEOUT = buffer full, retry */
esp_err_t app_uart_send_break(void);                    /* 250 ms */
esp_err_t app_uart_apply(const app_uart_settings_t *);  /* ESP_ERR_INVALID_ARG leaves settings unchanged */
app_uart_settings_t app_uart_get_settings(void);
app_uart_stats_t app_uart_get_stats(void);

/* private/app_uart_events.h: merges repeated errors; *count is errors since the last report */
typedef struct { int64_t last_us; uint32_t pending; bool reported; } app_uart_error_gate_t;
bool app_uart_error_gate(app_uart_error_gate_t *, int64_t now_us, uint32_t *count);
```

- [ ] **Step 1: Write failing tests**

```c
settings: 300 and 5000000 valid; 299 and 5000001 invalid; data 7,8 valid, 6,9 invalid; parity 'N','E','O' valid, 'n',0 invalid;
          stop 1,2 valid, 0,3 invalid; format(default) == "115200 8N1"; format({5000000,7,'E',2}) == "5000000 7E2"
gate:     first error at t=0 -> true, count 1; 999 more within the next second -> false;
          next error at t=1000000 -> true, count 1000
```

- [ ] **Step 2: Run the host tests.** Expected: FAIL.
- [ ] **Step 3: Implement the portable parts and the driver.** Decisions:
  - `UART_NUM_1`, 32 KiB receive and 4 KiB transmit driver buffers, event queue of 64, RX pull-up on, a receive task at priority 18.
  - One mutex covers send, break and apply. `send` checks `uart_get_tx_buffer_free_size()` first, so it never blocks or sends part of a request.
  - Break waits for transmit completion, inverts TX for 250 ms with `uart_set_line_inverse()`, then restores it.
  - `UART_FIFO_OVF` and `UART_BUFFER_FULL` increment `overruns` and append the event `data lost: receiver overrun`. The hardware does not report how many bytes were lost, so counts are occurrences. Drain the driver buffer; never `uart_flush_input()`.
  - Parity and frame errors use the gate and append `N line errors: check baud rate and wiring`.
  - `apply` appends `settings: <format>`. NVS key `uart` stores the struct. A failed save still applies and returns `ESP_OK` with a logged warning.
- [ ] **Step 4: Run the host tests.** Expected: PASS.
- [ ] **Step 5: Commit** `feat: add UART service`.

### Task 4: Access control

**Files:** Create `components/app_auth/{app_auth.c,include/app_auth.h,CMakeLists.txt,README.md}`, `tests/host/test_auth.c`

**Interfaces:**
- Produces:

```c
#define APP_AUTH_TOKEN_LEN 32 /* lowercase hex, 128 bits */
typedef enum { APP_AUTH_OK, APP_AUTH_WRONG_PIN, APP_AUTH_LOCKED } app_auth_result_t;
typedef struct { void (*random)(void *buf, size_t len); void (*lock)(void *); void (*unlock)(void *); void *lock_ctx; } app_auth_config_t;
typedef struct app_auth *app_auth_handle_t;
esp_err_t app_auth_create(const app_auth_config_t *, app_auth_handle_t *out);
const char *app_auth_pin(app_auth_handle_t); /* exactly 6 digits */
app_auth_result_t app_auth_login(app_auth_handle_t, const char *pin, int64_t now_ms, char token[APP_AUTH_TOKEN_LEN + 1]);
bool app_auth_check(app_auth_handle_t, const char *token);
bool app_auth_host_ok(const char *host, const char *device_ip);
bool app_auth_origin_ok(const char *origin, const char *host); /* origin must be "http://" + host */
```

- [ ] **Step 1: Write failing tests** with an injected deterministic `random`:

```c
random value 42 -> pin "000042"
correct pin -> OK and token checks true; "", NULL, short, long and altered tokens check false
5 wrong pins -> WRONG_PIN each; 6th, even correct, -> LOCKED for 30000 ms; correct pin at +30000 -> OK
success resets the wrong count; sessions issued before a lockout stay valid
9th login evicts the oldest of 8 sessions
host_ok: "192.168.4.1" and "192.168.4.1:80" for that IP true; "evil.example", NULL false
origin_ok: "http://192.168.4.1" for host "192.168.4.1" true; "https://...", "http://evil", "null", NULL false
```

- [ ] **Step 2: Run the host tests.** Expected: FAIL.
- [ ] **Step 3: Implement.** Compare PINs and tokens in constant time. Avoid modulo bias by rejection sampling. The host check blocks DNS rebinding.
- [ ] **Step 4: Run the host tests.** Expected: PASS.
- [ ] **Step 5: Commit** `feat: add PIN sessions`.

### Task 5: Network

**Files:** Create `components/app_net/{app_net_policy.c,app_net_qr.c,app_net.c,include/app_net.h,private/app_net_policy.h,CMakeLists.txt,README.md}`, `tests/host/test_net_policy.c`, `tests/host/test_net_qr.c`

**Interfaces:**
- Consumes: `app_config_load_wifi()`.
- Produces:

```c
typedef enum { APP_NET_STARTING, APP_NET_JOINING, APP_NET_JOINED, APP_NET_RETRYING, APP_NET_OWN, APP_NET_FAILED } app_net_state_t;
typedef struct { app_net_state_t state; char ssid[33]; char password[65]; char ip[16]; } app_net_info_t; /* password only in OWN */
esp_err_t app_net_start(void);
esp_err_t app_net_retry(void);
void app_net_get_info(app_net_info_t *out);
esp_err_t app_net_wifi_qr(const char *ssid, const char *password, char *out, size_t cap);
esp_err_t app_net_page_qr(const char *ip, const char *pin, char *out, size_t cap); /* http://IP/#pin=PIN */

/* private/app_net_policy.h */
typedef enum { NET_EV_START_SAVED, NET_EV_START_NONE, NET_EV_GOT_IP, NET_EV_LOST, NET_EV_TICK, NET_EV_RETRY } app_net_event_t;
typedef enum { NET_DO_NOTHING, NET_DO_JOIN, NET_DO_START_OWN } app_net_action_t;
typedef struct { app_net_state_t state; int64_t deadline_ms; bool has_saved; } app_net_policy_t;
app_net_action_t app_net_policy_step(app_net_policy_t *, app_net_event_t, int64_t now_ms);
```

- [ ] **Step 1: Write failing tests**

```c
no saved network      -> START_OWN, state OWN
saved, GOT_IP at 3 s  -> JOIN then state JOINED
saved, LOST at 2 s    -> JOIN again, original deadline kept; TICK at 14999 NOTHING; TICK at 15000 START_OWN
JOINED, LOST          -> JOIN, RETRYING; GOT_IP within 30 s -> JOINED; otherwise TICK at +30000 START_OWN
OWN, TICK an hour on  -> NOTHING; OWN, RETRY -> JOIN with a new 15 s deadline; OWN without saved network, RETRY -> NOTHING
wifi_qr("Mosaico-AB12","pass") == "WIFI:T:WPA;S:Mosaico-AB12;P:pass;;"
wifi_qr("a;b,c\\d\"e:f","x;y") == "WIFI:T:WPA;S:a\\;b\\,c\\\\d\\\"e\\:f;P:x\\;y;;"
page_qr("192.168.4.1","000042") == "http://192.168.4.1/#pin=000042"
undersized buffer -> ESP_ERR_INVALID_SIZE
```

- [ ] **Step 2: Run the host tests.** Expected: FAIL.
- [ ] **Step 3: Implement.** Use `WIFI_STORAGE_RAM`; clear credential buffers after use. Space repeated joins 1 s apart. The own network is WPA2-PSK, channel 6, up to 4 stations, SSID `Mosaico-` plus the last two MAC bytes in uppercase hex. Its 10-character password uses `abcdefghjkmnpqrstuvwxyz23456789` and is saved in NVS key `ap_pass`; if saving fails, use it for this run only. Wi-Fi errors set `APP_NET_FAILED` and never abort.
- [ ] **Step 4: Run the host tests.** Expected: PASS.
- [ ] **Step 5: Commit** `feat: add network selection`.

### Task 6: Web server

**Files:** Create `components/app_web/{app_web.c,app_web_viewer.c,app_web_download.c,app_web_proto.c,include/app_web.h,private/app_web_proto.h,private/app_web_viewer.h,CMakeLists.txt,README.md}`, `components/app_web/embed_gz.py`, `components/app_web/web/index.html` (placeholder heading), `tests/host/test_web_proto.c`. Modify `main/idf_component.yml` (`espressif/cjson: "==1.7.19~2"`, `espressif/qrcode: "==0.2.0"`), `sdkconfig.defaults`.

**Interfaces:**
- Consumes: Tasks 1 and 3 to 5.
- Produces: `typedef struct { app_record_handle_t record; app_auth_handle_t auth; } app_web_config_t;` and `esp_err_t app_web_start(const app_web_config_t *);`
- HTTP: `GET /` and static assets are public. `POST /api/login` with `{"pin":"000042"}` returns 204 and `Set-Cookie: sid=<token>; HttpOnly; SameSite=Strict; Path=/`, 403 for a wrong PIN, or 429 with `Retry-After: 30`. `GET /api/session` returns 204 or 401. `GET /api/download?format=raw|text` returns an attachment.
- WebSocket `/ws`:

```text
Client text:   {"t":"open","boot":"<id or empty>","cursor":N}   first message
               {"t":"set","baud":115200,"data":8,"parity":"N","stop":1}
               {"t":"break"}  {"t":"clear"}
Client binary: 1..512 bytes for the UART; exactly one reply each, in order
Server text:   {"t":"hello","boot":"<16 hex>","resumed":true|false}
               {"t":"status","baud":..,"data":..,"parity":"N","stop":1,"rx":..,"tx":..,"overruns":..,"line_errors":..,"dropped":..,"viewers":..}   every 1 s and on change
               {"t":"sent","n":N}  {"t":"busy"}  {"t":"error","code":"bad_request"|"bad_settings"|"full"|"uart"}
Server binary: u8 version=1, u8 source, u8 kind, u8 flags, u64le next, i64le time_us, payload
```

- [ ] **Step 1: Write failing tests** for `app_web_proto`

```c
encode_entry(source 1, kind 0, flags 1, next 0x0102030405060708, time 5, "hi")
   == 01 01 00 01 | 08 07 06 05 04 03 02 01 | 05 00 00 00 00 00 00 00 | 68 69
parse each client message above -> matching struct
reject: truncated JSON, unknown "t", baud 1.5, baud "115200", parity "NN", negative cursor, cursor > 2^53, 2 KB message
text_line(412345 us, "abc") == "[    0.412345] abc"
download text of entries "ab","c\nd" -> one timestamp per line start: "[..] abc\n[..] d"; events as "[..] -- text --"
```

- [ ] **Step 2: Run the host tests.** Expected: FAIL. cJSON sources come from `managed_components/espressif__cjson`, so first run a reconfigure through the build skill.
- [ ] **Step 3: Implement the codec, then run the host tests.** Expected: PASS.
- [ ] **Step 4: Implement the server.** Decisions:
  - Set `CONFIG_HTTPD_WS_SUPPORT=y`, `CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT=y`, `CONFIG_LWIP_MAX_SOCKETS=16` and `# CONFIG_ESP_IRIS_TRANSPORT_TCP is not set`; remove the dependent `ESP_IRIS_TCP_*` lines. Server `max_open_sockets` is 10.
  - Every request checks the host. `/ws`, `/api/download` and `/api/session` need a session. `/ws` and login also need a matching origin. The `/ws` check happens before the handshake.
  - `boot` is random per app start. If it matches and the cursor is valid, resume; otherwise start at 0 with `resumed:false`.
  - Each of up to 4 viewers has its own task, record cursor and reply queue. Only that task sends on its socket. Send timeout is 5 s, after which that viewer is closed. A fifth viewer gets `full` and is closed.
  - The socket close callback shuts the socket down, waits for the viewer task to finish, then closes it, so a reused descriptor never receives old data.
  - Downloads use `httpd_req_async_handler_begin()` and their own task, one at a time (503 otherwise), and end at the head position captured at the start.
  - Static files are gzipped at build time with a fixed timestamp and embedded. Send `Cache-Control: no-cache`, `X-Content-Type-Options: nosniff` and `Content-Security-Policy: default-src 'self'; style-src 'self' 'unsafe-inline'; connect-src 'self' ws:`.
- [ ] **Step 5: Build the firmware** through the build skill. Expected: success, no warnings from `app_*`. A stalled viewer is tested on hardware in Task 10.
- [ ] **Step 6: Commit** `feat: add web server and stream protocol`.

### Task 7: Web page

**Files:** Create `components/app_web/web/{index.html,app.css,app.js,protocol.js,sender.js,input.js,timestamps.js,connection.js}`, `components/app_web/web/vendor/` (xterm, fit addon, licenses), `tools/fetch_web_deps.py`, `tests/web/{mock_device.mjs,protocol.test.mjs,sender.test.mjs,input.test.mjs,timestamps.test.mjs,connection.test.mjs,browser.test.mjs}`

**Interfaces:**
- Consumes: Task 6's HTTP and WebSocket contract, exactly.
- Produces:

```js
// protocol.js
decodeEntry(arrayBuffer) -> {source, kind, flags, next, timeUs, data /* Uint8Array */}
// sender.js: one chunk of at most 512 bytes in flight; on "busy" resend it after 50 ms
class Sender { constructor(sendFn, setTimeoutFn); push(bytes); onReply(message); reset(); get pending() }
// input.js
encodeLine(text, ending /* "cr" | "lf" | "crlf" */) -> Uint8Array
keyBytes(name /* "ctrl-c" | "esc" | "tab" | "up" | "down" | "right" | "left" */) -> Uint8Array
// timestamps.js: inserts "[    0.412345] " at line starts, across chunk boundaries
class Timestamper { feed(bytes, timeUs) -> Uint8Array }
// connection.js: states "login" | "connecting" | "open" | "lost"; backoff 0.5, 1, 2, 4, then 5 s
class Connection { constructor({WebSocketImpl, fetchImpl, setTimeoutImpl, onEntry, onMessage, onState}); start(); send(bytes) -> boolean; command(object) -> boolean }
```

- [ ] **Step 1: Add dependencies.** `fetch_web_deps.py` verifies the npm SHA-512 integrity values before extracting: `@xterm/xterm` 6.0.0 (`sha512-TQwDdQGtwwDt+2cgKDLn0IRaSxYu1tSUjgKarSDkUM0ZNiSRXFpjxEsvc/Zgc5kq5omJ+V0a8/kIM2WD3sMOYg==`) and `@xterm/addon-fit` 0.11.0 (`sha512-jYcgT6xtVYhnhgxh3QgYDnnNMYTcf8ElbxxFzX0IZo+vabQqSPAjC3c1wJrKB5E19VwQei89QCiZZP86DCPF7g==`) into `web/vendor`, committed; `ws` 8.23.4 (`sha512-fCvBW950sCPQdxt9hnxMvBNfEuoVX+yoX47AfFV1lrNkH2UVa51ek9M44MbNYqJ8yL6akB3JNdzSYGjeDv3DMw==`) into ignored `tests/web/node_modules`.
- [ ] **Step 2: Write failing unit tests**

```js
decodeEntry(Task 6 example bytes) -> source 1, flags 1, timeUs 5, data "hi"
Sender: push 20000 bytes with every third reply "busy" -> received bytes equal input, never two chunks in flight
Sender: reset() drops pending input; nothing is sent afterwards
encodeLine("ls","cr") -> "ls\r"; "lf" -> "ls\n"; "crlf" -> "ls\r\n"
keyBytes: ctrl-c 03, esc 1b, tab 09, up 1b5b41, down 1b5b42, right 1b5b43, left 1b5b44
Timestamper: "ab" then "c\nd" -> exactly 2 stamps; CRLF split across chunks -> no extra stamp
Connection: drop -> reopens with last boot and cursor; send() while lost -> false and nothing sent later
Connection: session 401 after a device restart -> state "login"; after login, resumed:false -> cursor restarts at 0
```

- [ ] **Step 3: Run** `node --test tests/web/`. Expected: FAIL, modules missing.
- [ ] **Step 4: Implement the modules and run it again.** Expected: unit tests PASS.
- [ ] **Step 5: Build the page.** Terminal fills the page; a settings side panel becomes a bottom sheet below 700 px. Controls: Key/Line mode, line ending, local echo (off), timestamps (off), settings with baud presets 9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600, 1500000 and custom, Break, Clear with confirmation, both downloads, wiring help, and Ctrl-C/Esc/Tab/arrow buttons on touch devices. Details:
  - Read `#pin=` once, log in, then remove it with `history.replaceState`.
  - Autoscroll pauses on scroll-up and shows "Jump to latest".
  - GAP shows `-- earlier output was dropped --`; CLEARED empties the terminal; `resumed:false` after a reconnect shows `-- Mosaico restarted --` and keeps old text.
  - Rejected input shows "Not connected: nothing was sent".
  - The timestamps switch replays from cursor 0. Preferences live in `localStorage`; the PIN does not.
  - Wiring copy: `Target TX → right header pin 6 (GPIO11)`, `Target RX → pin 8 (GPIO10)`, `Target GND → pin 20`, `Leave the 3.3 V and 5 V pins unconnected. Your target needs its own power supply.`, `Signals are 3.3 V. Use a level shifter for 1.8 V or 5 V targets.`, `Start the Mosaico before your target to catch the whole boot log.`
- [ ] **Step 6: Write `mock_device.mjs` and `browser.test.mjs`.** The mock implements the full contract with a scripted boot log and an echo. The browser test drives `~/.cache/ms-playwright/chromium_headless_shell-1228/chrome-headless-shell-linux64/chrome-headless-shell` over CDP with `ws` and checks: wrong PIN shows an error; `#pin=` logs in and leaves the address bar; the boot log appears; typing `ls` echoes; Ctrl-C sends `03`; settings change updates the header; reload restores history; no request leaves the mock's origin; no console errors at 1280x800 and 390x844. It saves both screenshots to `build/web/`.
- [ ] **Step 7: Run** `node --test tests/web/`. Expected: all PASS. Look at both screenshots, and open the mock in Firefox.
- [ ] **Step 8: Rebuild the firmware.** Expected: success. **Commit** `feat: add web terminal`.

### Task 8: Device screen mockup (needs the user)

**Files:** Create `docs/panel-mockup.html`, `docs/panel-mockup.png`

- [ ] **Step 1: Load `mosaico-ui`.** Render all three views at 480x480 with the R60 corner mask: live output (settings, activity dot, about 14 rows of monospace text, Pause, Enter, Ctrl-C, settings), settings (baud presets, frame format), and connection (state, network, password for its own network, address, PIN, Wi-Fi and page QR codes, Retry Wi-Fi) with the wiring view for pins 6, 8 and 20. Touch targets are at least 56 px.
- [ ] **Step 2: Show the picture to the user and stop until they confirm it.** Apply their changes and show it again. This task can run any time after Task 1.
- [ ] **Step 3: Commit** `docs: add confirmed device screen design`.

### Task 9: Device screen

**Files:** Create `components/app_panel/{app_panel.c,include/app_panel.h,ui/main.json,ui/fonts/,host/CMakeLists.txt,host/platform_pc.c,CMakeLists.txt,README.md}`; delete `components/app_hello`

**Interfaces:**
- Consumes: `app_record_*`, `app_text_*`, `app_uart_settings_t`, the confirmed mockup.
- Produces:

```c
typedef struct {
    app_net_info_t net; app_uart_settings_t uart; uint64_t rx_bytes; uint32_t overruns;
    const char *pin;
} app_panel_status_t;
typedef struct {
    void *ctx; app_record_handle_t record;
    void (*status)(void *ctx, app_panel_status_t *out);
    esp_err_t (*send)(void *ctx, const uint8_t *data, size_t len);
    esp_err_t (*apply)(void *ctx, const app_uart_settings_t *);
    void (*retry_wifi)(void *ctx);
    esp_err_t (*qr)(void *ctx, const char *text, uint8_t *modules, size_t cap, int *size); /* one byte per module */
} app_panel_ports_t;
typedef struct app_panel *app_panel_handle_t;
esp_gsp_err_t app_panel_create(esp_gsp_handle_t ui, const app_panel_ports_t *, app_panel_handle_t *out);
esp_gsp_err_t app_panel_destroy(app_panel_handle_t *);
```

- [ ] **Step 1: Build the scene** from the mockup. Use a monospace font (DejaVu Sans Mono, with its license) and `font_charset` covering all printable ASCII. Each output row is one label.
- [ ] **Step 2: Implement the controller.** A 50 ms GSP timer reads up to 64 record entries, feeds `app_text` and updates changed rows only. Pause stops reading; resume continues from the paused cursor, with `earlier output was dropped` on GAP. If it falls more than 256 KiB behind, it skips to near the head and says so. Status refreshes every 500 ms. QR images are regenerated only when their text changes, black on white with a 4-module margin. Enter sends `0d`, Ctrl-C sends `03`. A failed send shows `Busy: not sent`.
- [ ] **Step 3: Write the PC adapter** with a scripted boot log, a mode producing 90 KB/s (`BENCH_SIM_FLOOD=1`), and changing network states.
- [ ] **Step 4: Run** `python3 mosaico.py project sim --project projects/bench_companion --headless --duration 10`, normally and with flood, then `--interactive`. Expected: exits 0, no GSP errors; all views, Pause, sends and settings work; nothing important is clipped by R60. Compare with the mockup.
- [ ] **Step 5: Commit** `feat: add device screen`.

### Task 10: Integration and hardware acceptance (needs the user)

**Files:** Modify `main/main.c`, `main/CMakeLists.txt`, `README.md`; create `docs/user-guide.md`, `docs/hardware-acceptance.md`, `tools/soak.mjs`

- [ ] **Step 1: Wire `main.c` in this order:** `esp_iris_boot_probe`; NVS init; record in PSRAM (4 MiB, falling back to 2 MiB); `app_uart_start`; `iris_ota_support_start`; auth; `app_net_start`; `app_web_start`; display, GSP, screen mirror and panel. Only record or UART failure is fatal to function, and even then Iris and Vibe Mode entry stay up. NVS init failure means defaults, never an erase. Every other failure is logged and startup continues.
- [ ] **Step 2: Run everything off-device:** host tests, `node --test tests/web/`, both simulator runs, the project's quality checks, and the firmware build. Run independent suites in parallel. Expected: all pass, and the image fits `main_app`.
- [ ] **Step 3: Write `tools/soak.mjs`.** `node tools/soak.mjs --url http://IP --pin PIN --minutes 10` receives over `/ws` and checks that lines from `seq -w 1 99999999` are consecutive. It exits 1 on a missing or altered line, GAP, or an increase in `overruns`. Add `--stall`, which opens a second viewer that never reads. Test it against the mock.
- [ ] **Step 4: Write the user guide:** wiring, start order, both Wi-Fi paths, page and screen use, 3.3 V limit, unencrypted HTTP and what others on the network could see, history limits, overruns counted as occurrences.
- [ ] **Step 5: Ask the user** to connect the board and confirm its revision, then load `mosaico-device-operations`. Install with `recover` only if needed, then `python3 mosaico.py iris system-update --project projects/bench_companion`. For V1.0, check pins 6, 8 and 20 against its own guide before wiring.
- [ ] **Step 6: Run and record in `docs/hardware-acceptance.md`,** with evidence for each:
  - Full boot log of a self-powered target started after the Mosaico, no browser open, then page opened late.
  - Bootloader countdown interrupted; shell used from the page and from a phone; Break works.
  - `soak.mjs` at 921600 baud for 10 minutes with the screen live, then again with `--stall`. Expected: exit 0 both times.
  - Reload mid-stream keeps history; restarting the Mosaico asks for the new PIN.
  - Saved network, wrong saved password, lost access point, own network by QR, Retry Wi-Fi.
  - Unconnected RX and wrong baud do not flood the record.
  - Enter Vibe Mode and return to the app.
- [ ] **Step 7: Commit** `feat: complete bench companion stage 1`. List anything untested, including Safari if no Apple device was available.
