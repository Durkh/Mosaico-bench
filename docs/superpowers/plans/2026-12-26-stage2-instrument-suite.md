# Bench Companion Stage 2: Instrument Suite Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Turn the Mosaico bench app into a multi-tool instrument suite: I2C scan/comm, SPI flash testing, ADC with capture, PWM/frequency/RMT — running concurrently under a pin arbiter, presented as a web tool suite and per-tool device scenes.

**Architecture:** A new `app_pins` component owns global run state and exclusive pin grants (the only mutable shared state). Each tool is a self-contained `app_*` singleton that records into `app_record` under its own source id and exposes its operations through protocol-v2 tool channels to the web page and through panel ports to the device UI. The web page becomes a left-rail shell; the device becomes a multi-scene GSP bundle with swipe navigation. Stage-1 UART keeps its protocol, record format and eager start; only its presentation changes.

**Tech Stack:** C on the pinned ESP-IDF (`esp_driver_i2c` `i2c_master`, `esp_driver_spi`, `esp_adc`, `esp_driver_ledc`, `esp_driver_rmt`, `esp_driver_gpio`, `esp_timer`), `esp_http_server` WebSocket (unchanged), GSP 1.12.1 multi-scene bundles, browser ES modules (no bundler, no new dependencies), Node `node:test`, CMake/CTest host tests.

**Spec:** `docs/superpowers/specs/2026-12-26-stage2-instrument-suite-design.md` (user-approved 2026-12-26)

## Global Constraints

- Target `esp32s31`; ESP-IDF exactly `7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe` (checked out at `~/esp/esp-idf`; resolve via the build runner's `--idf-path`/`IDF_PATH`/`build/project_description.json` order). Build only through the `idf-low-noise-build` skill runner; device operations only through `python3 mosaico.py` after loading `mosaico-device-operations`. Never `idf.py flash` or `esptool`.
- Work in the project's own Git repository `projects/Mosaico-bench` (currently on `main`). Start on branch `feat/stage-2`. Paths below are relative to it unless they start with `docs/` or the workspace root.
- Pin map (decided): I2C SDA GPIO0 / SCL GPIO1; SPI CLK 55, MOSI 53, MISO 19, CS 48 (all H2, `SPI3_HOST` — `SPI2_HOST` is the onboard NAND); ADC ch1 46, ch2 47, optional ch3 48 (ADC1) and ch4 53 (ADC2, Wi-Fi caveat, off by default); PWM/freq/RMT GPIO38; UART 10/11 unchanged. Avoid GPIO58/59, 33/34, 39/14, 49/52/54/37/40, 60 entirely.
- Shared pool {GPIO53, GPIO48} is granted exclusively; SPI takes it from a running ADC, which degrades to 46/47 and re-acquires automatically when SPI stops.
- Signals are 3.3 V; targets are self-powered; header 3.3 V/5 V rails stay unconnected. No 5 V/1.8 V targets without an external shifter.
- Stage-1 behaviour is preserved: UART protocol and loss accounting, record ring/cursors/download, Vibe Mode entry, ESP-Iris USB ownership, AI button boot-time roles (retained firmware), auth/origin checks, no secrets or target data in logs.
- NVS namespace `bench`; never erase NVS on error. Components are `app_*` with a README, small public headers, no locals over 128 bytes, files under 1500 lines. `main` only composes.
- Simulator before hardware (workspace rule). Mockups confirmed in brainstorming (`.superpowers/brainstorm/38722-1798313052/content/web-shell.html`, `device-ui.html`) are the visual reference; re-confirm with the user if final scenes diverge materially (Task 5, step 1).
- Tests: host `cmake -S tests/host -B build/host && cmake --build build/host -j && ctest --test-dir build/host --output-on-failure`; web `node --test tests/web/`; sim `python3 mosaico.py project sim --project projects/Mosaico-bench --headless --duration 10` from the workspace root. Load skills `mosaico-ui` and `gsp-sim` before device-UI tasks.

## Review Focus

1. Starting SPI while ADC is running takes GPIO48/53 that may be wired to a target: the requesting client must get a confirmation naming the pins, refusal must change nothing, and every other viewer must see "pins being reassigned" live (Task 1).
2. A client disconnects, reloads or loses Wi-Fi while tools run: run state is global and unaffected, the reconnecting client sees the same grants, and view selection stays local (Tasks 3–4).
3. Two clients request conflicting starts at the same moment: exactly one pending confirmation exists; the second request is refused; confirm/cancel is atomic and idempotent (Task 1).
4. An ADC capture runs while the record ring is under pressure: the capture reserves its PSRAM or refuses to start; it is never silently dropped or truncated without a "partial" flag (Task 9).
5. Stage-1 regressions from the shell restructure: UART record/terminal, downloads, login and Vibe Mode must behave exactly as before after Tasks 4–6 and again in Task 11 (regression steps).

## File Map

| Path | Responsibility |
|---|---|
| `components/app_pins/` | Pin arbiter: grants, degradations, run state, confirmations (portable core + device glue) |
| `components/app_record/` | + source ids I2C/SPI/ADC/PWM; tool chunk codec (portable) |
| `components/app_web/` | protocol v2 codec + server tool channels; `web/` suite shell, tool views, plot |
| `components/app_panel/` | multi-scene GSP bundle, strip/soft keys, system scene, per-tool scenes, chrome toggle |
| `components/app_i2c/`, `app_spi/`, `app_adc/`, `app_signal/` | one tool each: portable logic + driver + record + README |
| `main/main.c`, `main/panel_ports.c` | composition; AI button wiring |
| `tests/host/`, `tests/web/` | CTest project; Node tests + mock device + browser test |

---

### Task 1: Pin arbiter `app_pins`

> Build-order note: the spec lists shell (1) then arbiter (2); this plan puts the arbiter first
> because the spec also decides the arbiter owns run state, and the shell's run markers,
> confirmations and wiring tables all read it. Both still gate the tools, so the spec's
> dependency holds; the order within the gate is a builder call the spec reserves.

Owns global run state and the exclusive pin grants. Portable core (no IDF headers) with a device glue file, per the stage-1 component pattern.

**Files:**
- Create: `components/app_pins/{app_pins.c,app_pins_device.c,include/app_pins.h,CMakeLists.txt,README.md}`
- Test: `tests/host/test_pins.c`
- Modify: `tests/host/CMakeLists.txt`

**Interfaces:**
- Produces:

```c
typedef enum { APP_PIN_TOOL_UART = 0, APP_PIN_TOOL_I2C, APP_PIN_TOOL_SPI,
               APP_PIN_TOOL_ADC, APP_PIN_TOOL_PWM, APP_PIN_TOOL_COUNT } app_pin_tool_t;

typedef struct {                       /* one tool's current grant */
    app_pin_tool_t tool;
    bool running;
    bool degraded;                     /* optional pins not held (ADC without 48/53) */
    uint8_t pins[6]; uint8_t npins;    /* granted GPIOs, ascending */
} app_pins_grant_t;

typedef struct {                       /* one running tool blocking a start */
    app_pin_tool_t tool;
    uint8_t pins[4]; uint8_t npins;    /* pins to be taken from it */
} app_pins_conflict_t;

typedef enum { APP_PINS_START_OK, APP_PINS_START_NEED_CONFIRM, APP_PINS_START_REFUSED } app_pins_start_t;

esp_err_t app_pins_create(void (*changed)(void *), void *ctx); /* changed fires on any grant/degrade change */
app_pins_start_t app_pins_start(app_pin_tool_t tool, app_pins_conflict_t *conflicts, size_t cap, size_t *nconflicts);
esp_err_t app_pins_confirm(app_pin_tool_t tool);  /* executes the pending start; ESP_ERR_INVALID_STATE if none */
esp_err_t app_pins_cancel(app_pin_tool_t tool);   /* refuses the pending start; changes nothing */
esp_err_t app_pins_stop(app_pin_tool_t tool);     /* ESP_ERR_INVALID_STATE if not running; UART refuses */
size_t app_pins_snapshot(app_pins_grant_t *out, size_t cap);
bool app_pins_is_running(app_pin_tool_t tool);
const char *app_pins_tool_name(app_pin_tool_t tool); /* "uart","i2c","spi","adc","pwm" */
```

- Internal pin table: UART {10,11} (granted at create, `stop` refuses — UART always runs); I2C {0,1}; SPI {55,53,19,48}; ADC required {46,47} + optional {48,53}; PWM {38}. Optional pins held by a *non-running* tool's previous grant are simply free.
- Rules: `start` on a running tool → `REFUSED`. Pins of the tool's full set held by other running tools produce conflicts, except ADC's optional pins held by SPI (not a conflict for ADC — it starts degraded). SPI over a running ADC *is* a conflict (pool pins 53/48) → `NEED_CONFIRM`; `confirm` revokes them from ADC (ADC marked degraded, `changed` fires) and grants SPI; `stop(SPI)` returns the pool and a running degraded ADC re-acquires 48/53 automatically in the same call (degraded cleared, `changed` fires). One pending confirmation per tool; a second `start` for the same tool while pending → `REFUSED`. All state changes fire `changed` exactly once per operation.

- [ ] **Step 1: Write the failing tests** in `tests/host/test_pins.c` (register the file in `tests/host/CMakeLists.txt` following `test_record.c`):

```c
test_uart_granted_at_create:   snapshot: uart running, pins {10,11}, others idle
test_stop_uart_refused:        app_pins_stop(UART) == ESP_ERR_INVALID_STATE
test_start_i2c_pwm_concurrent: both OK; snapshot shows both running with their pins
test_start_twice_refused:      second start(I2C) == REFUSED
test_spi_over_running_adc:     ADC running (degraded=false after manual 48/53 hold), start(SPI)
                               == NEED_CONFIRM with conflict {tool ADC, pins {48,53}}
test_confirm_takes_pool:       after confirm(SPI): SPI running {19,48,53,55}; ADC running,
                               degraded=true, pins {46,47}; changed fired twice
test_stop_spi_returns_pool:    stop(SPI) -> ADC degraded=false pins {46,47,48,53}; changed fired
test_adc_starts_degraded:      SPI running; start(ADC) == OK with ADC degraded, pins {46,47}
test_cancel_changes_nothing:   NEED_CONFIRM then cancel -> no grant changed, snapshot identical
test_second_request_refused:   NEED_CONFIRM then start(same tool) -> REFUSED, pending kept
test_confirm_without_pending:  confirm(idle tool) == ESP_ERR_INVALID_STATE
test_changed_count:            one OK start fires changed exactly once
```

- [ ] **Step 2: Run the host tests.** Expected: FAIL — `app_pins.h` undefined.
- [ ] **Step 3: Implement the portable core** in `app_pins.c`: a static table of tool → {required pins, optional pins}, a running/degraded/pending array, and the rules above. No allocations; no IDF includes. `app_pins_device.c` holds nothing stateful (glue lives in Task 11's `main` wiring); if no device code is needed, keep only the header/CMake and note it in the README.
- [ ] **Step 4: Run the host tests.** Expected: PASS.
- [ ] **Step 5: Build the firmware** through the build skill (component not yet used; verifies CMake). Expected: `IDF LOW-NOISE BUILD: OK`.
- [ ] **Step 6: Commit** `feat: add pin arbiter with grants, degradations and confirmations`.

### Task 2: Record source ids and tool chunk codec

**Files:**
- Modify: `components/app_record/include/app_record.h` (source ids only)
- Modify: `components/app_web/app_web_download.c` (text + CSV rendering for new sources)
- Create: `components/app_record/app_record_tools.c`, `components/app_record/include/app_record_tools.h` (chunk codec + CSV renderer, portable)
- Test: `tests/host/test_record_tools.c`

**Interfaces:**
- Consumes: `app_record_entry_t`, `APP_RECORD_MAX_PAYLOAD`.
- Produces:

```c
#define APP_RECORD_SRC_I2C 2
#define APP_RECORD_SRC_SPI 3
#define APP_RECORD_SRC_ADC 4
#define APP_RECORD_SRC_PWM 5

/* 8-byte op header for I2C/SPI chunk payloads; payload follows the header */
typedef struct { uint8_t op; uint16_t addr; uint16_t len; uint16_t result; uint8_t pad[1]; } app_tool_op_t;
/* op values: I2C 1=write 2=read 3=write_reg 4=read_reg 5=scan; SPI 1=jedec 2=read 3=program
   4=erase_sector 5=erase_chip 6=verify 7=raw; result: esp_err_t code, LE u16, rendered hex
   without 0x prefix; 0 = ok */
void app_tool_op_encode(const app_tool_op_t *op, uint8_t out[8]);
bool app_tool_op_decode(const uint8_t in[8], app_tool_op_t *out);

/* ADC time-series capture chunk header (8 bytes); samples follow as u16le per channel-major plane */
typedef struct { uint32_t rate_hz; uint8_t channels; uint8_t trigger_edge; /*0 rising 1 falling*/
                 uint16_t trigger_level; uint8_t reserved[2]; } app_adc_capture_header_t;
void app_adc_capture_header_encode(const app_adc_capture_header_t *h, uint8_t out[8]);

/* renderers used by /api/download; pure functions over entry+payload */
void app_record_render_text(uint8_t source, uint8_t kind, const uint8_t *payload, size_t len,
                            char *out, size_t cap);
/* CSV: comment lines with rate/trigger, then "t_us,ch0,ch1,..." rows; returns bytes written or ESP_ERR_INVALID_SIZE */
size_t app_record_render_csv(const uint8_t *payload, size_t len, char *out, size_t cap);
```

- [ ] **Step 1: Write the failing tests:**

```c
op_roundtrip:      encode({op 3, addr 0x50, len 2, result 0}) -> decode equal; len 700 -> len stored 700
text_i2c_write:    source I2C, payload op-header{op 1, addr 0x50, len 2, ok} + "AB"
                   -> "i2c write 0x50 (2 bytes) ok: 41 42"
text_i2c_scan:     op 5 result 0 -> "i2c scan: 3 devices: 0x3C 0x50 0x68"
text_spi_jedec:    op 1 ok, payload "EF 40 18" -> "spi jedec: ef4018"
text_spi_error:    op 4 result 0x105 -> "spi erase_sector 0x0 ok" ... result != 0 -> "... failed (err 105)"
text_adc_event:    kind EVENT payload "capture done 1000 samples" -> passed through (events are text)
text_pwm:          source PWM -> "pwm 10000 Hz duty 50.0%" (payload: 4-byte freq le + 2-byte duty milli-%)
csv_capture:       header{rate 100000, channels 2, edge 0, level 1800} + 4 samples ch-major
                   -> lines "# rate 100000", "# trigger level 1800 falling?" exact format pinned in test,
                      then "0,1800,1810\n1,1801,1809\n..."
csv_undersized:    cap too small -> 0 / ESP_ERR_INVALID_SIZE per test
```

- [ ] **Step 2: Run the host tests.** Expected: FAIL — undefined symbols.
- [ ] **Step 3: Implement** the codec and renderers (pure C, no IDF). Wire `app_web_download.c`: `format=text` renders new sources through `app_record_render_text` (existing UART rendering unchanged); add `format=csv` which streams ADC capture chunks through `app_record_render_csv` and skips other entries with a `#` comment line. Filename `mosaico-record.csv`.
- [ ] **Step 4: Run the host tests** plus existing `test_web_download.c`. Expected: PASS.
- [ ] **Step 5: Commit** `feat: add tool record sources, chunk codec and CSV export`.

### Task 3: Web protocol v2 — tool channels

**Files:**
- Modify: `components/app_web/private/app_web_proto.h`, `components/app_web/app_web_proto.c`, `components/app_web/app_web.c`, `components/app_web/app_web_viewer.c`
- Modify: `components/app_web/include/app_web.h` (config gains `app_pins` handle)
- Test: `tests/host/test_web_proto.c` (extend)

**Interfaces:**
- Consumes: Task 1 (`app_pins_snapshot`, pending confirmations), Task 2 (not directly).
- Produces (wire contract; stage-1 messages keep their exact meaning):

```text
Client -> server (JSON text, unchanged stage-1 types open/set/break/clear):
  {"t":"open","proto":2,"boot":"<id>","cursor":N}     proto optional; absent means 1
  {"t":"tool","tool":"i2c|spi|adc|pwm","cmd":"start|stop|<tool-op>","args":{...}}
  {"t":"confirm","id":"<8 hex>","accept":true|false}
Server -> client:
  {"t":"hello","boot":"<16 hex>","proto":2,"resumed":bool}
  {"t":"status", ...stage-1 fields..., "tools":[{"tool":"i2c","running":true,"pins":[0,1],
      "degraded":false}, ...]}                         every 1 s and on change
  {"t":"confirm","id":"<8 hex>","tool":"spi","pins":[48,53],
      "text":"GPIO48/53 are used by ADC. Remove anything wired to them, then confirm."}
      -> sent ONLY to the client whose tool-start request is pending
  {"t":"tool_result","tool":"i2c","cmd":"scan","ok":true,"data":{...}}   one per tool command
  {"t":"tool_event","tool":"adc","text":"capture done"}
Binary (server -> client), capture streams:
  u8 type=3 (capture chunk), u16le seq, payload = ADC samples (channel-major u16le planes)
```

- `app_pins` `changed` callback wakes viewer tasks to broadcast `status`; the viewer that owns the requesting session receives the `confirm` message and its `{"t":"confirm"}` reply executes `app_pins_confirm/cancel` for that tool only.
- Tool commands map to component calls made from the viewer task (never from the httpd task); unknown tool/cmd → `{"t":"tool_result","ok":false,"error":"bad_request"}`.
- New proto constants in `app_web_proto.h`: `APP_WEB_PROTO_VERSION 2`, capture binary type `3`, message-type enum extensions. Parser rejects `proto` > 2 with `bad_request` and keeps accepting proto-1 clients.

- [ ] **Step 1: Extend the failing proto tests** in `test_web_proto.c`:

```c
parse: {"t":"tool","tool":"i2c","cmd":"scan"} -> tool channel struct; bad tool name / missing cmd rejected
parse: {"t":"confirm","id":"ab12cd34","accept":true} -> id bytes + accept; bad id length rejected
parse: open with proto 2 and proto absent both accepted; proto 3 rejected
format: hello includes "proto":2; status includes tools array from a snapshot fixture
format: confirm message contains tool, pins and text
binary: encode_capture_chunk(type 3, seq 7, payload) round-trips through the frame parser
```

- [ ] **Step 2: Run the host tests.** Expected: FAIL.
- [ ] **Step 3: Implement** the codec, then the server wiring (viewer broadcast on `changed`, per-session pending-confirm tracking, tool dispatch table with a `const` table of {tool name, start/stop/op handlers} registered by `main` via a new `app_web_register_tool()`-style hook or a config struct — pick one and document it in the README). Expected: tests PASS.
- [ ] **Step 4: Build the firmware.** Expected: OK. Stage-1 browser test still passes (`node --test tests/web/` — mock not yet updated; proto-1 clients must still work).
- [ ] **Step 5: Commit** `feat: add protocol v2 tool channels`.

### Task 4: Web suite shell

**Files:**
- Modify: `components/app_web/web/{index.html,app.css,app.js,connection.js}`
- Create: `components/app_web/web/{rail.js,tools.js,panels.js,plot.js}`
- Modify: `tests/web/{mock_device.mjs,browser.test.mjs}`; Create `tests/web/{rail.test.mjs,tools.test.mjs,plot.test.mjs}`

**Interfaces:**
- Consumes: Task 3 wire contract exactly.
- Produces (JS modules, ES modules, no dependencies):

```js
// rail.js — pure state, no DOM
createRailState({tools})            -> state with selected, running map
railSelect(state, toolId)           -> new state (view only; never touches running)
railRunning(state, toolId)          -> bool
// tools.js — registry + message shaping
TOOL_IDS = ["uart","i2c","spi","adc","pwm"]
toolCommand(toolId, cmd, args)      -> {"t":"tool",...} object
handleServerMessage(state, msg)     -> updates run state, confirmations, tool results
// plot.js — canvas capture plot (also used by stage 3)
createPlot(canvas, opts)            -> {setData(channels, rateHz, triggerIndex), zoom(f), pan(dx),
                                         setCursors(a,b), render(), destroy()}
// panels.js — shared slide-over: settings / record / wiring sections; wiring renders the
// per-tool pin tables from the latest status.tools snapshot (grants + degradations)
```

- Shell layout (decided option A): narrow always-visible left rail (UART, I2C, SPI, ADC, PWM, gear at bottom); selected tool's view fills the rest; status bar belongs to the tool view; rail collapses to icon+label on phones. Run marker (accent dot) per running tool independent of selection. Start/stop lives inside each tool view. Confirmation dialogs appear on the requesting client only. Shared slide-over holds settings/record/wiring with shared connection state, record counters and downloads (CSV button appears when ADC captures exist).
- Sleek direction (within existing palette `--tx:#FF7A3D`, `--rx:#56C8E8`, black bg): hierarchy through type scale and spacing, one control style, tabular-mono status values, 120–160 ms transitions disabled under `prefers-reduced-motion`, accent tick on the active rail item. No new dependencies.
- Tool views ship as stubs in this task (name, start/stop button, run state, "coming with its task" placeholder area); Tasks 7–10 fill them. UART view keeps the existing terminal, moved under the rail.

- [ ] **Step 1: Write failing node tests** for `rail.js`, `tools.js`, `plot.js` (plot tested headlessly against a stub canvas context):

```js
rail: select changes selected only; running map untouched by selection
tools: handleServerMessage applies status.tools running flags; confirm message stores pending
       confirmation keyed by id and exposes it to the UI layer; accept sends {"t":"confirm",...}
plot: setData with 2 channels and rate computes per-sample x step; zoom clamps to [min,max] span;
      cursors report dt from sample indices
```

- [ ] **Step 2: Run** `node --test tests/web/`. Expected: FAIL, modules missing.
- [ ] **Step 3: Implement** the modules and the shell (index.html/app.css/app.js restructure). Keep `connection.js` protocol-1 compatible: it sends `proto:2` on open and falls back if the server hello lacks it.
- [ ] **Step 4: Update `mock_device.mjs`** to serve proto v2 (status with tools, confirm flow, stub tool results) and extend `browser.test.mjs`: rail navigation switches views without sending tool commands; run marker appears from mock status; confirmation dialog renders pins and accept/cancel; shared slide-over opens from any view; wiring tables show a degraded ADC fixture; reduced-motion disables transitions; all stage-1 assertions still pass (login, boot log, typing, Ctrl-C, settings, reload, screenshots at 1280x800 and 390x844).
- [ ] **Step 5: Run** `node --test tests/web/`; view both screenshots. Expected: all PASS.
- [ ] **Step 6: Build the firmware.** Expected: OK. **Commit** `feat: add web suite shell with tool rail`.

### Task 5: Device multi-scene bundle and system scene

**Files:**
- Modify: `components/app_panel/ui/main.json` (multi-scene bundle, `"swipe": true`), `components/app_panel/app_panel.c`, `components/app_panel/include/app_panel.h`, `components/app_panel/host/platform_pc.c`
- Test: `tests/host/test_panel.c` (extend)

**Interfaces:**
- Consumes: Task 1 snapshot (strip run markers, system scene tool list); existing `app_panel_ports_t` extended below.
- Produces:

```c
typedef enum { APP_PANEL_SCENE_UART, APP_PANEL_SCENE_SYSTEM, APP_PANEL_SCENE_COUNT } app_panel_scene_t;
/* tool scenes append in Tasks 7-10, order: uart, i2c, spi, adc, pwm, system */

typedef struct {
    /* ...existing fields unchanged... */
    app_pins_grant_t tools[APP_PIN_TOOL_COUNT]; size_t ntools; /* from arbiter snapshot */
    int scene;                                               /* current scene index */
} app_panel_status_t;

typedef struct {
    /* ...existing ports unchanged... */
    esp_err_t (*scene_goto)(void *ctx, int scene);           /* swipe or programmatic */
    void (*scene_changed)(void *ctx, int scene);             /* event to controller */
} app_panel_ports_ext_t; /* merged into app_panel_ports_t */
```

- Bundle: one GSP screen with a scene per tool plus the system scene; native horizontal swipe with the default transition; `SCENE_CHANGED` drives `scene_changed`. Swiping never changes run state. Status strip on every scene: tool name, position dots, run marker, key rate/range, activity lamp, ⚙. Soft-key row per scene (UART: Pause/Enter/Ctrl-C/Break; system: none beyond nav). System scene replaces the stage-1 Connection and Wiring views: network state, QR/PIN, per-tool wiring tables with current grants and degradations, running-tool list with stop buttons, suite info.
- **Reflow check (do this first, in the simulator):** hide a strip row with `esp_gsp_component_set_visible()` and verify whether the layout reflows. If it does not, strip and soft keys become floating overlays over a full-height body (spec fallback). Record the outcome in the component README.

- [ ] **Step 1 (user gate):** Re-show the brainstorming `device-ui.html` mockup updated with the final strip, soft keys and system scene; stop until the user confirms, or confirm the divergence is immaterial. Apply requested changes.
- [ ] **Step 2: Run the reflow check** in the simulator with a scratch scene; write the outcome to the README.
- [ ] **Step 3: Write failing panel tests**: scene_goto posts the scene change; scene_changed fires with the new index; status with a degraded ADC renders "owned by SPI" in the wiring table; system-scene stop button calls the tool-stop port for that tool only.
- [ ] **Step 4: Build the bundle and controller.** Move the four stage-1 views' content into the UART scene (output/settings/wiring/power content redistributes: wiring+connection into the system scene; keep UART scene = strip + terminal rows + soft keys + settings sheet). Extend `platform_pc.c` with scripted tool grants (`BENCH_SIM_TOOLS=i2c:run,adc:degraded`) so the sim can show run markers and degradations.
- [ ] **Step 5: Run the simulator.** `python3 mosaico.py project sim --project projects/Mosaico-bench --headless --duration 10`, then `--interactive`: swipe between UART and system scenes works, strip shows run markers from the sim fixture, system scene shows grants/degradations, nothing clipped by R60 corners, stage-1 views still function. Expected: exit 0, no GSP errors.
- [ ] **Step 6: Commit** `feat: add multi-scene device UI with system scene`.

### Task 6: AI button and chrome toggle

**Files:**
- Modify: `components/app_panel/app_panel.c`, `components/app_panel/include/app_panel.h`, `main/panel_ports.c`, `main/main.c` (button init), `main/CMakeLists.txt` (BSP dep if absent)
- Create: `components/app_panel/app_panel_chrome.c`, `components/app_panel/include/app_panel_chrome.h` (portable)
- Test: `tests/host/test_panel_chrome.c`

**Interfaces:**
- Produces:

```c
typedef enum { APP_CHROME_STRIP, APP_CHROME_KEYS } app_chrome_state_t;
typedef enum { APP_CHROME_NONE, APP_CHROME_TOGGLE, APP_CHROME_UART_HOME } app_chrome_event_t;
/* iot_button delivers short/long/double; map: short -> TOGGLE, long -> UART_HOME, double -> NONE */
app_chrome_event_t app_panel_chrome_map(int button_event /* IOT_BUTTON_RELEASE-style short/long/double */);
void app_panel_chrome_apply(app_chrome_state_t *state, app_chrome_event_t ev); /* TOGGLE flips between the two states only */
```

- Device wiring: `iot_button` on `BSP_BUTTON_AI_GPIO` (GPIO7) with short+long callbacks posting to the UI loop through a panel port that returns promptly (stage-1 port discipline). `TOGGLE` shows/hides strip vs soft keys (the two confirmed states); `UART_HOME` calls `scene_goto(APP_PANEL_SCENE_UART)`. Web-raised reassignment confirmations render on the device as an in-scene notice; device-originated confirmations render as an in-scene modal. Double press unused.
- Chrome state persists per boot only (no NVS).

- [ ] **Step 1: Write the failing tests:**

```c
map: short -> TOGGLE; long -> UART_HOME; double -> NONE
toggle: STRIP --TOGGLE--> KEYS --TOGGLE--> STRIP (two states only)
apply: UART_HOME never changes chrome state
```

- [ ] **Step 2: Run the host tests.** Expected: FAIL.
- [ ] **Step 3: Implement** the portable chrome module and wire the button in `panel_ports.c`/`main.c`. Check the `gsp-sim` skill for button injection in the PC backend; if none exists, add a `BENCH_SIM_BUTTON=short|long` hook to `platform_pc.c` that posts the mapped event once per second so the simulator can show the toggle.
- [ ] **Step 4: Run the host tests** (PASS) **and the simulator** (headless 10 s + interactive: toggle and long-press behave; boot-time Vibe Mode roles untouched — verify in Task 11).
- [ ] **Step 5: Commit** `feat: add AI button chrome toggle`.

### Task 7: I2C tool

**Files:**
- Create: `components/app_i2c/{app_i2c.c,app_i2c_logic.c,include/app_i2c.h,private/app_i2c_logic.h,CMakeLists.txt,README.md}`
- Test: `tests/host/test_i2c_logic.c`
- Modify: `components/app_web/web/tools.js` (i2c view + commands), `tests/web/tools.test.mjs`, `tests/web/mock_device.mjs`, `components/app_panel/{app_panel.c,ui/main.json,host/platform_pc.c}` (I2C scene), `main/main.c` (create + register)

**Interfaces:**
- Consumes: `app_pins` (grant {0,1}), `app_record` (SRC_I2C + op codec), Task 3 tool channels, Task 5 scene pattern.
- Produces:

```c
typedef struct { uint8_t addr; } app_i2c_scan_hit_t;

/* portable validation/framing (app_i2c_logic.*) */
bool app_i2c_addr_valid(uint8_t addr);                 /* 0x03..0x77 for scan targets */
esp_err_t app_i2c_scan_frame(uint8_t *out_addrs, size_t cap); /* fills 0x03..0x77 probe order */
bool app_i2c_xfer_valid(uint8_t addr, size_t len, uint16_t reg_width); /* len 1..255, width 8|16 */

/* driver/service (app_i2c.*) */
esp_err_t app_i2c_start(void);            /* acquires pins {0,1}; ESP_ERR_INVALID_STATE if busy */
esp_err_t app_i2c_stop(void);
esp_err_t app_i2c_scan(app_i2c_scan_hit_t *out, size_t cap, size_t *n); /* address-only probe 0x03-0x77 */
esp_err_t app_i2c_write(uint8_t addr, const uint8_t *data, size_t len);
esp_err_t app_i2c_read(uint8_t addr, uint8_t *out, size_t len);
esp_err_t app_i2c_write_reg(uint8_t addr, uint8_t reg, uint16_t reg_width, const uint8_t *data, size_t len);
esp_err_t app_i2c_read_reg(uint8_t addr, uint8_t reg, uint16_t reg_width, uint8_t *out, size_t len);
void app_i2c_snapshot(app_i2c_state_t *out); /* running, rate, last result, scan hits */
```

- Driver: `i2c_master` (`driver/i2c_master.h`) bus on GPIO0/1 using the V1.2 dedicated I2C peripheral (check `bsp/subboard.h` for the port number); 100 kHz default, 400 kHz max; clock stretching per driver. Repeated start for register ops. NAK/timeout are returned as errors and recorded, never thrown. **Every transfer is recorded** (source I2C, kind IN, 8-byte op header + payload) — no Rec toggle.
- Wiring help text (web + device): slot EEPROMs (AT24C02 range 0x50–0x57) may appear in scans; the bus may need external pull-ups if the target board has none.
- Web view: scan button + result list (ACK addresses with "EEPROM?" hint for 0x50–0x57), comm panel (addr field, hex in/out, reg width 8/16, read/write/write-reg/read-reg), rate selector. Device scene: scan results list; tap an address → comm view (hex in/out, width toggle).

- [ ] **Step 1: Write the failing logic tests:**

```c
scan_frame fills 0x03..0x77 in ascending order (117 addresses), respects cap
addr_valid: 0x02 false, 0x03 true, 0x77 true, 0x78 false
xfer_valid: len 0 false, 255 true, 256 false; width 8/16 true, 12 false
op_header_for(write 0x50 "AB"): op 1, addr 0x0050, len 2, result 0
```

- [ ] **Step 2: Run the host tests.** Expected: FAIL.
- [ ] **Step 3: Implement** logic + driver; register start/stop/scan/comm commands in the web tool table and the panel scene; extend `mock_device.mjs` with a scripted I2C device (scan finds 0x50/0x68; register read/write echo).
- [ ] **Step 4: Run** host tests + `node --test tests/web/` + simulator (I2C scene with sim fixture: scan results, comm round-trip). Expected: all PASS.
- [ ] **Step 5: Build the firmware.** Expected: OK. **Commit** `feat: add I2C scan and communication tool`.

### Task 8: SPI tool

**Files:**
- Create: `components/app_spi/{app_spi.c,app_spi_flash.c,include/app_spi.h,private/app_spi_flash.h,CMakeLists.txt,README.md}`
- Test: `tests/host/test_spi_flash.c`
- Modify: web (`tools.js`, mock, tests), panel (scene), `main/main.c`

**Interfaces:**
- Consumes: `app_pins` (grant {55,53,19,48} via SPI3_HOST), `app_record` (SRC_SPI + op codec), tool channels, scene pattern.
- Produces:

```c
/* portable flash framing (app_spi_flash.*) */
typedef struct { uint32_t addr; size_t len; const uint8_t *data; } app_spi_xfer_t;
#define APP_SPI_CMD_JEDEC 0x9F
#define APP_SPI_CMD_READ 0x03
#define APP_SPI_CMD_PAGE_PROGRAM 0x02
#define APP_SPI_CMD_ERASE_SECTOR 0x20
#define APP_SPI_CMD_ERASE_CHIP 0x60
size_t app_spi_jedec_frame(uint8_t out[4]);                       /* 9F 00 00 00 */
/* splits a program at 256-byte page boundaries; returns op count, fills out */
size_t app_spi_program_split(uint32_t addr, const uint8_t *data, size_t len,
                             app_spi_xfer_t *out, size_t cap);    /* ESP_ERR_INVALID_SIZE if cap too small */
void app_spi_sector_erase_frame(uint32_t addr, uint8_t out[4]);   /* 20 + addr>>12 <<12 big-endian */
void app_spi_chip_erase_frame(uint8_t out[4]);                    /* 60 00 00 00 */

/* service (app_spi.*) */
esp_err_t app_spi_start(void);           /* acquires {55,53,19,48}; configures SPI3_HOST mode 0 */
esp_err_t app_spi_stop(void);
esp_err_t app_spi_set_clock(uint32_t hz);/* 100 kHz..40 MHz; >10 MHz sets wiring_warning flag */
esp_err_t app_spi_jedec(uint8_t out[3]);
esp_err_t app_spi_read(uint32_t addr, uint8_t *out, size_t len);
esp_err_t app_spi_program(uint32_t addr, const uint8_t *data, size_t len); /* explicit; no implicit erase */
esp_err_t app_spi_erase_sector(uint32_t addr);
esp_err_t app_spi_erase_chip(bool confirmed); /* false -> ESP_ERR_INVALID_ARG; slow, destructive */
esp_err_t app_spi_verify(uint32_t addr, const uint8_t *expect, size_t len, uint32_t *first_bad);
esp_err_t app_spi_raw(const app_spi_xfer_t *xfer); /* escape hatch */
void app_spi_snapshot(app_spi_state_t *out);
```

- Driver: `spi_master` on `SPI3_HOST`, mode 0, 8-bit lines, CS held per operation (GPIO48 manual CS through the driver's CS pin or manual — builder's choice, documented). Default 10 MHz; 40 MHz allowed with the wiring warning surfaced in web and device UI.
- Chip erase requires the `confirmed` argument from the UI layer (web dialog / device modal); `erase_chip(false)` refuses with `ESP_ERR_INVALID_ARG`.
- Every operation recorded (source SPI + op header; read/verify payloads carry the bytes, capped at `APP_RECORD_MAX_PAYLOAD`).
- Web view: JEDEC readout, hex dump with addresses, operation form (read/program/erase with addr+len), progress + result status, raw transfer. Device scene: ID readout, op soft keys (Start-Stop/ID/Read/Write/Erase/⚙), result lines. Wiring help: 3.3 V only, H2 pinout table from the arbiter grant.

- [ ] **Step 1: Write the failing framing tests:**

```c
jedec frame == 9F 00 00 00
program_split(addr 0x100, len 300) -> 2 xfers: {0x100,256} and {0x200,44}; bytes preserved
program_split(addr 0x000, len 256) -> 1 xfer; len 257 at 0x000 -> 2 xfers
sector_erase_frame(0x12345) == 20 01 20 00  (0x12345>>12<<12 = 0x12000, big-endian 01 20 00)
chip erase frame == 60 00 00 00
erase_chip without confirmation flag -> ESP_ERR_INVALID_ARG
clock: 10 MHz sets no warning; 40 MHz sets warning; 40.1 MHz / 99 kHz invalid
```

- [ ] **Step 2: Run the host tests.** Expected: FAIL.
- [ ] **Step 3: Implement** framing + driver + views (web/device/mock/sim fixture: scripted flash responding to JEDEC/read/program/erase with a fake memory model in the mock).
- [ ] **Step 4: Run** host tests + `node --test tests/web/` + simulator. Expected: all PASS.
- [ ] **Step 5: Build the firmware.** Expected: OK. **Commit** `feat: add SPI flash testing tool`.

### Task 9: ADC tool (live + capture)

**Files:**
- Create: `components/app_adc/{app_adc.c,app_adc_capture.c,include/app_adc.h,private/app_adc_capture.h,CMakeLists.txt,README.md}`
- Test: `tests/host/test_adc_capture.c`
- Modify: web (`tools.js`, `plot.js` wiring, mock, tests), panel (scene), `main/main.c`

**Interfaces:**
- Consumes: `app_pins` (ADC grant with optional 48/53), `app_record` (SRC_ADC + capture header + CSV), tool channels, Task 4 `plot.js`.
- Produces:

```c
/* portable capture/trigger math (app_adc_capture.*) */
typedef struct { uint8_t channel; uint16_t level; uint8_t edge; /*0 rising 1 falling*/
                 uint32_t pre; uint32_t post; } app_adc_trigger_t;
/* returns trigger sample index within the stream, or -1 */
int64_t app_adc_trigger_find(const uint16_t *samples, size_t n, size_t stride_channels,
                             size_t channel, const app_adc_trigger_t *t);
/* pre-trigger ring + post capture manager: feed() samples channel-major; state machine
   IDLE -> ARMED -> (trigger) CAPTURING -> DONE/PARTIAL; overflow counted, never silent */
typedef struct { uint64_t fed, captured, dropped; bool partial; } app_adc_capture_stats_t;
esp_err_t app_adc_capture_init(app_adc_capture_t *c, uint8_t *buf, size_t cap,
                               size_t channels, const app_adc_trigger_t *t);
void app_adc_capture_feed(app_adc_capture_t *c, const uint16_t *samples, size_t n);
void app_adc_capture_stats(app_adc_capture_t *c, app_adc_capture_stats_t *out);

/* service (app_adc.*) */
esp_err_t app_adc_start(void);                 /* acquires {46,47} + {48,53} if free; cal + DMA */
esp_err_t app_adc_stop(void);
esp_err_t app_adc_set_channel_enabled(uint8_t ch, bool on);  /* ch 0..3; 53 optional, Wi-Fi caveat */
esp_err_t app_adc_capture_arm(const app_adc_trigger_t *t);  /* reserves PSRAM or ESP_ERR_NO_MEM */
esp_err_t app_adc_capture_stop(void);
esp_err_t app_adc_capture_read(uint8_t *out, size_t cap, size_t *n); /* chunked; header first */
void app_adc_snapshot(app_adc_state_t *out);   /* per-channel mV, min/max/mean, hold flags, capture state */
```

- Driver: `esp_adc` on-chip SAR via `adc_oneshot`/DMA continuous (`SOC_ADC_DMA_SUPPORTED=1`); calibration through the pinned IDF's `adc_cali`/cal API; on-conversion averaging 1/4/16/64; live ~10 S/s per channel default, up to 200 S/s; capture up to ~100 kS/s combined (builder verifies on hardware, caps the UI to what is measured). Capture buffer in PSRAM, reserved at arm time or `ESP_ERR_NO_MEM` — never started under ring pressure, never dropped mid-capture.
- Live readout: per-channel voltage (bar/meter), min/max/mean over the visible window, per-channel hold, unit V/mV. Auto-logging of live values into the record at a user interval, **default off**.
- Web: capture arm/stop controls, threshold trigger config, canvas plot via `plot.js` (up to 2 channels at once), CSV download (Task 2 renderer). Device scene shows live numbers, min/max and capture state — **no plot** (decided). Wiring help: source impedance limits, never exceed 3.3 V, floating pins read noise, GPIO53 Wi-Fi caveat.

- [ ] **Step 1: Write the failing capture tests:**

```c
trigger_find rising at level 1800: samples 1700,1750,1850,1900 channel 0 -> index 2
trigger_find falling: 1900,1850,1750,1700 level 1800 -> index 2; no match -> -1
pre/post: pre 2 post 3 with trigger at index 5 of 20 -> captured window = samples 3..8, stats.captured 6
overflow: buffer full before post satisfied -> partial=true, dropped counted, state DONE not silent
ring reserve: init with cap smaller than pre+post -> ESP_ERR_INVALID_ARG
chunked read: header 8 bytes then channel-major u16le planes; second read continues
```

- [ ] **Step 2: Run the host tests.** Expected: FAIL.
- [ ] **Step 3: Implement** capture core + driver + views (web plot wired to capture stream via binary type-3 chunks; mock serves a scripted sine/square capture; sim fixture shows live values and capture state).
- [ ] **Step 4: Run** host tests + `node --test tests/web/` (plot tests extended for capture data) + simulator. Expected: all PASS.
- [ ] **Step 5: Build the firmware.** Expected: OK. **Commit** `feat: add ADC voltmeter with capture mode`.

### Task 10: PWM / frequency / RMT tool `app_signal`

**Files:**
- Create: `components/app_signal/{app_signal.c,app_signal_config.c,include/app_signal.h,private/app_signal_config.h,CMakeLists.txt,README.md}`
- Test: `tests/host/test_signal_config.c`
- Modify: web (`tools.js`, mock, tests), panel (scene), `main/main.c`

**Interfaces:**
- Consumes: `app_pins` (grant {38}), tool channels, scene pattern.
- Produces:

```c
typedef enum { APP_SIG_MODE_PWM, APP_SIG_MODE_FREQ, APP_SIG_MODE_RMT, APP_SIG_MODE_NONE = 0xFF } app_sig_mode_t;
typedef struct { uint8_t level; uint32_t duration_us; } app_sig_run_t;

/* portable validation + mode exclusivity (app_signal_config.*) */
bool app_signal_pwm_valid(uint32_t freq_hz, uint32_t duty_millipct); /* 1..100000 Hz, 0..100000 (0.1% steps) */
bool app_signal_pattern_valid(const app_sig_run_t *runs, size_t n);  /* 1..256 runs, total 10 us..10 s,
                                                                        repeat 1..10000 Hz */
/* one pin, one mode: switching to any mode (including FREQ) stops the previous output first.
   Returns the mode that must be stopped, or APP_SIG_MODE_NONE when nothing was running. */
app_sig_mode_t app_signal_mode_switch(app_sig_mode_t cur, app_sig_mode_t next);

/* service (app_signal.*) */
esp_err_t app_signal_start(void);                 /* acquires {38} */
esp_err_t app_signal_stop(void);                  /* stops output; pin idle */
esp_err_t app_signal_set_mode(app_sig_mode_t);    /* stops previous mode first */
esp_err_t app_signal_pwm_set(uint32_t freq_hz, uint32_t duty_millipct);
esp_err_t app_signal_pattern_set(const app_sig_run_t *runs, size_t n, uint32_t repeat_hz);
void app_signal_freq_read(app_signal_freq_t *out); /* hz, duty_millipct, stable bool (RMT capture + GPTIMER gate) */
void app_signal_snapshot(app_signal_state_t *out);
```

- Driver: LEDC for PWM (builder may swap to MCPWM only if measurement quality demands — record the choice in the README); RMT TX for pattern playback; RMT RX with GPTIMER gating for the frequency counter (1 Hz–5 MHz, auto-range display, stability indicator from consecutive measurements).
- Pattern format (decided here): runs of `{level 0|1, duration_us}`, 1–256 runs, repeat rate 1 Hz–10 kHz; web editor is a runs table (add/remove rows, hex duration); device scene shows pattern summary + start/stop.
- Record: mode changes and output start/stop as events (source PWM, kind EVENT); no per-cycle data.
- Web view: mode segmented control, frequency/duty fields with presets (1 kHz, 10 kHz, 100 kHz), pattern editor, frequency readout with stability dot. Device scene: Start-Stop/Mode/±freq/±duty soft keys; output state always visible in the strip while active; stopping the tool stops the output.

- [ ] **Step 1: Write the failing config tests:**

```c
pwm_valid: 1 Hz ok, 100 kHz ok, 0 false, 100001 false; duty 0 ok, 100000 ok, 100001 false
pattern: 1 run ok; 257 runs false; run duration 0 false; total > 10 s false; repeat 0 false, 10001 false
mode_switch: PWM->FREQ returns PWM (must stop); FREQ->FREQ returns NONE
stop clears output state in snapshot
```

- [ ] **Step 2: Run the host tests.** Expected: FAIL.
- [ ] **Step 3: Implement** config + driver + views (mock: frequency readout fixture; sim: mode switching fixture).
- [ ] **Step 4: Run** host tests + `node --test tests/web/` + simulator. Expected: all PASS.
- [ ] **Step 5: Build the firmware.** Expected: OK. **Commit** `feat: add PWM, frequency counter and RMT pattern tool`.

### Task 11: Integration, regression and hardware acceptance (needs the user)

**Files:**
- Modify: `main/main.c`, `main/CMakeLists.txt`, `README.md`, `docs/user-guide.md`, `docs/hardware-acceptance.md`, `docs/mosaico-cli.md` (only if commands change — they should not)

**Interfaces:**
- Consumes: everything above.

- [ ] **Step 1: Wire `main.c`:** `app_pins_create()` with a `changed` callback that wakes viewers; UART eager start unchanged (grants {10,11} at create); tool singletons created and registered with the web tool table and panel scenes; arbiter start goes through `app_pins_start` for every tool (UART pre-granted). Failure of any tool start is logged and startup continues; Vibe Mode entry and Iris stay up.
- [ ] **Step 2: Run everything off-device:** host tests, `node --test tests/web/`, simulator (all scenes, swipe order uart→i2c→spi→adc→pwm→system, chrome toggle, AI long-press, arbiter fixtures), firmware build through the build skill, and the project's quality checks (`tools/quality/`). Run independent suites in parallel. Expected: all pass; image fits `main_app`.
- [ ] **Step 3: Regression pass (stage 1):** UART terminal end-to-end against the mock (login, boot log, typing, Break, downloads raw/text, reconnect resume); verify no stage-1 message changed meaning in the v2 codec.
- [ ] **Step 4: Extend `docs/hardware-acceptance.md`** following its existing Purpose/Do/Expected/Result + evidence pattern, then ask the user to connect the board (V1.2), load `mosaico-device-operations`, and run through:
  - I2C scan against a real module (EEPROM or sensor); comm read/write round-trip; record shows transfers; text export renders them.
  - SPI flash round-trip: JEDEC ID, read, page program, sector erase, verify; chip erase behind its confirmation; 40 MHz warning visible.
  - ADC against known voltages (divider from a reference); capture of a known waveform (e.g. PWM from Task 10 on another pin) plotted on the web; CSV download round-trip.
  - PWM output measured on a scope/counter (frequency, duty); frequency counter against a known signal; RMT pattern playback measured.
  - Concurrency: SPI + ADC degradation (start ADC, start SPI → confirmation on the requesting client, ADC marked degraded in both UIs, stop SPI → re-acquire shown); LA-not-yet-built note: verify UART recording continues while every tool runs.
  - AI button: short toggles chrome (two states), long press returns to UART, boot-time Vibe Mode roles still work; Vibe Mode entry and return.
  - Stage-1 regression on hardware: boot log capture at 921600, soak short run, page reload keeps history.
- [ ] **Step 5: Update `docs/user-guide.md` and `README.md`** for the suite (tools, pins table, wiring per tool, record/CSV, concurrency and degradations).
- [ ] **Step 6: Commit** `feat: complete bench companion stage 2`. List anything untested in the commit message and the acceptance doc.
