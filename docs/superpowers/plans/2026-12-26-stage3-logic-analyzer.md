# Bench Companion Stage 3: Six-Channel Logic Analyzer Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A passive six-channel logic analyzer (GPIO12/13/15/16/17/18) with edge and pattern triggers, a web-only scope view with I2C/SPI/UART decoding and VCD/CSV export, and an auxiliary device scene — running concurrently with the stage-2 suite.

**Architecture:** An engine-agnostic capture core (packed pre-trigger ring, trigger matcher, overflow accounting) sits behind one internal engine interface with two backends: a GPTIMER-ISR sampler that always ships, and an I2S parallel-DMA fast mode that exists only if the Task 2 spike proves throughput *and* trigger acquisition at rate. Capture data streams to the web page in chunks, where the scope plot, JavaScript decoders and exporters run; the device screen shows auxiliary state only. Stage-2 integration is adaptive: Task 3 begins by reading what stage 2 actually built (arbiter API, tool channels, scene pattern) and binds to it.

**Tech Stack:** C on the pinned ESP-IDF (`esp_driver_gpio`, `esp_timer`/GPTIMER, `esp_driver_i2s` if the spike passes), the stage-2 protocol-v2 tool channels, browser ES modules (canvas plot from stage 2's `plot.js`, no new dependencies), Node `node:test`, CMake/CTest host tests.

**Spec:** `docs/superpowers/specs/2026-12-26-stage3-logic-analyzer-design.md` (user-approved 2026-12-26)

## Global Constraints

- Target `esp32s31`; ESP-IDF exactly `7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe`. Build only through the `idf-low-noise-build` skill; device work only through `python3 mosaico.py` after loading `mosaico-device-operations`.
- Project repo `projects/Mosaico-bench`; start on branch `feat/stage-3` cut from the finished stage-2 head. Paths relative to it unless stated.
- LA pins GPIO12/13/15/16/17/18 (H2 pins 8/6/11/9/7/5) are **inputs only, never driven**; GND H2 pin 20. They also appear as subboard-slot connector GPIOs in the BSP — the arbiter grant must confirm no subboard/EEPROM path configures them (benign per spec, but check).
- Stage 3 ships after stage 2 and must not break it: UART recording, stage-2 tools, record ring, Vibe Mode and the web page's stage-1 behaviour keep working.
- No silent loss: overflow is counted and shown everywhere the capture is shown; a partial capture is flagged, never presented as complete.
- Record integration is **events only** (capture start/stop, trigger fired, overflow, engine errors); waveforms leave via VCD/CSV download, never through the record ring.
- Fast mode ships only if the Task 2 spike passed both checks; no degraded-trigger fast mode.
- NVS namespace `bench`; components `app_*` with README; no locals over 128 bytes; files under 1500 lines; `main` only composes. Simulator before hardware; load `mosaico-ui`/`gsp-sim` before device-UI tasks.
- Tests: host `cmake -S tests/host -B build/host && cmake --build build/host -j && ctest --test-dir build/host --output-on-failure`; web `node --test tests/web/`; sim `python3 mosaico.py project sim --project projects/Mosaico-bench --headless --duration 10` from the workspace root.

## Review Focus

1. A target drives one of the six pins (or the touch controller loads them) when the LA starts: channels stay inputs, the contention guard fires on reassignment, and the touch-electrode outcome from Task 1 is visible to the user during LA sessions (Tasks 1, 4, 7).
2. Capture overflows under PSRAM/Wi-Fi contention: the capture is flagged partial, dropped counts appear in the web toolbar, the device aux view and the exports' metadata — never silent (Tasks 3, 5, 7).
3. The ISR engine decodes 1 MHz I2C near its oversampling limit: decoders mark unreliable decodes instead of guessing, and the UI shows effective oversampling per bus (Task 6).
4. LA at rate plus UART recording plus ADC capture exceeds Wi-Fi bandwidth: the selectable rate is capped to measured values and the user sees the cap, not a stalled stream (Tasks 4, 8, 9).
5. An armed capture is abandoned (client disconnects mid-arm): state returns to idle cleanly, no half-captured buffer is offered for export, and re-arming works (Tasks 3, 5).

## File Map

| Path | Responsibility |
|---|---|
| `components/app_la/` | Capture core (portable), ISR engine, optional I2S engine, service API |
| `components/app_web/web/{scope.js,decoders.js,vcd.js}` | Scope plot wiring, JS decoders, VCD/CSV export |
| `components/app_web/app_web_la.c` | Capture chunk streaming (binary type 4), arm/stop/state tool channel |
| `components/app_panel/` | LA auxiliary scene + ports |
| `docs/superpowers/notes/` | Spike and touch-check evidence (committed) |
| `tests/host/test_la*.c`, `tests/web/{scope,decoders,vcd}.test.mjs` | Tests |

---

### Task 1: Touch-electrode check (gate, needs the user)

**Files:**
- Create: `docs/superpowers/notes/2026-12-26-la-touch-check.md`

**Interfaces:** none (investigation).

- [ ] **Step 1:** Read the V1.2 guide and any schematic/BSP evidence for what the CST9220 touch controller is wired to; determine whether GPIO12/13/15/16/17/18 are TOUCH *electrode* lines or merely touch-capable GPIOs broken out on H2.
- [ ] **Step 2:** With the user's board: run the bench app, open a web page, and verify display touch works normally; then (if step 1 is ambiguous) measure or compare pin loading with the LA pins configured as inputs vs. left alone, using the stage-2 build's spare capacity or a scratch build.
- [ ] **Step 3:** Write the note: conclusion, evidence, and the decision — (a) pins are free, no touch impact; or (b) LA sessions disable touch input with a visible notice (web + device); or (c) pins must be re-planned (stop and bring the decision back to the user). Commit `docs: record LA touch-electrode check`.

### Task 2: I2S spike (gate for fast mode, needs the user's board)

**Files:**
- Create (scratch, gitignored): `build/la-spike/` minimal IDF app (CMakeLists + main)
- Create: `docs/superpowers/notes/2026-12-26-la-i2s-spike-results.md`

**Interfaces:** none (throwaway; its numbers feed Tasks 8 and the spec).

- [ ] **Step 1:** Build a minimal spike app on `build/la-spike` (resolved from the workspace root so it is ignored): I2S peripheral in parallel mode sampling ≥6 GPIO lanes via DMA into a PSRAM ring, at the target rate (~20 MS/s class), with Wi-Fi connected, the GSP display running and UART recording active — the same load as a real LA session.
- [ ] **Step 2:** Measure: max sustained sample rate without drops; PSRAM contention effects; whether a pre-trigger ring + trigger-stop + post-capture path works at rate (the spec's trigger contract: edge + pattern, pre/post counts honored, trigger-position accuracy). If the straightforward trigger path fails at rate, try circular DMA + trigger scanning once; record what worked.
- [ ] **Step 3:** Flash through `mosaico.py` (load `mosaico-device-operations`), run against a known signal (stage-2 PWM tool on GPIO38, or a generator), and write the results note: go/no-go for fast mode, the measured ceilings, and the trigger mechanism that works. Delete or gitignore the spike source. Commit `docs: record I2S spike results`.
- [ ] **Step 4:** If **no-go**: mark Task 8 as dropped in the plan, shrink the spec's rate claims to the ISR engine, and continue. If **go**: Task 8 ships with the spike's numbers as the documented ceilings.

### Task 3: LA capture core (portable) + stage-2 interface discovery

**Files:**
- Create: `components/app_la/{app_la_core.c,include/app_la_core.h,CMakeLists.txt,README.md}`
- Test: `tests/host/test_la_core.c`
- Modify: `tests/host/CMakeLists.txt`

**Interfaces:**
- Consumes: **first step below** — read stage 2's landed `app_pins` API, tool-channel framing and scene pattern; the discovery result goes in the component README ("binds to stage-2 X as implemented").
- Produces:

```c
#define APP_LA_CHANNELS 6

typedef struct { uint64_t samples; } app_la_clock_t; /* monotonic sample counter */

/* packed sample: one byte per sample instant, bits 0..5 = channels 0..5 */
typedef struct {
    uint8_t *ring;        /* pre-trigger ring, capacity samples (power of two) */
    size_t ring_cap;
    uint8_t *buf;         /* capture buffer, capacity samples */
    size_t buf_cap;
} app_la_mem_t;

typedef struct { uint8_t channel; uint8_t edge; /*0 rise 1 fall 2 either*/ uint8_t level; } app_la_edge_trig_t;
typedef struct { const uint8_t *bits; const uint8_t *mask; /*0 = don't care*/ size_t nbits; } app_la_pat_trig_t;

typedef enum { APP_LA_IDLE, APP_LA_ARMED, APP_LA_TRIGGERED, APP_LA_CAPTURED, APP_LA_PARTIAL } app_la_state_t;

esp_err_t app_la_core_init(app_la_core_t *c, const app_la_mem_t *mem, uint32_t rate_hz);
esp_err_t app_la_core_arm(app_la_core_t *c, const app_la_edge_trig_t *edge, const app_la_pat_trig_t *pat,
                          uint32_t pre, uint32_t post);   /* validates pre+post <= buf_cap */
void app_la_core_push(app_la_core_t *c, uint8_t packed);  /* one sample instant; engine calls this */
/* state machine: ARMED --trigger--> CAPTURED (or PARTIAL on overflow); push after CAPTURED is ignored */
app_la_state_t app_la_core_state(const app_la_core_t *c);
void app_la_core_stats(const app_la_core_t *c, uint64_t *fed, uint64_t *captured, uint64_t *dropped);
/* readout for streaming: returns chunks of packed samples from trigger point (pre included) */
size_t app_la_core_read(const app_la_core_t *c, uint8_t *out, size_t cap);
void app_la_core_reset(app_la_core_t *c);
```

- [ ] **Step 1: Interface discovery.** Read the stage-2 tree (`components/app_pins/include/app_pins.h`, `app_web_proto.h`, `app_panel.h`, `main.c`) and write the one-paragraph binding note into the README: arbiter grant call shape, tool-channel message shape for a new "la" tool, scene registration pattern. No code changes in this step.
- [ ] **Step 2: Write the failing tests:**

```c
edge_trigger:  rising on ch2 at level 1: packed stream 0x00,0x00,0x04,0x04 -> trigger after 3rd push
pattern:       bits 1010 mask 1111 on channels 0,2,4 -> matches 0x15 only; don't-care mask 0101 ignores ch1
pre_post:      pre 100 post 50, trigger at stream pos 300 -> captured window = samples 200..350, state CAPTURED
overflow:      buf smaller than pre+post reached -> state PARTIAL, dropped > 0, read still returns what exists
arm_validation: pre+post > buf_cap -> ESP_ERR_INVALID_ARG; arm while CAPTURED -> ESP_ERR_INVALID_STATE
push_after_done: pushes ignored, state stays CAPTURED, fed counter frozen
reset:          back to IDLE, counters zeroed, ring reusable
```

- [ ] **Step 3: Run the host tests.** Expected: FAIL — undefined.
- [ ] **Step 4: Implement** the core (no IDF includes; ring is power-of-two masked; trigger matcher scans the packed stream; overflow counted in `dropped`). Expected: PASS.
- [ ] **Step 5: Commit** `feat: add LA capture core with edge and pattern triggers`.

### Task 4: ISR engine + arbiter grant

**Files:**
- Create: `components/app_la/{app_la_isr.c,app_la.c,include/app_la.h,private/app_la_isr.h}`
- Modify: `components/app_la/CMakeLists.txt`, `main/main.c` (create + register "la" tool per Task 3's binding note), `tests/host/CMakeLists.txt`
- Test: `tests/host/test_la_packing.c`

**Interfaces:**
- Consumes: Task 3 core; stage-2 `app_pins` (new grant entry for {12,13,15,16,17,18} — add the tool id and pin table row exactly where stage 2 put them); tool channels.
- Produces:

```c
esp_err_t app_la_start(void);                 /* arbiter grant; pins as inputs, no pulls unless target needs */
esp_err_t app_la_stop(void);                  /* engine idle; capture buffer kept for export until reset */
esp_err_t app_la_arm(const app_la_edge_trig_t *edge, const app_la_pat_trig_t *pat, uint32_t pre, uint32_t post);
esp_err_t app_la_set_rate(uint32_t rate_hz);  /* capped to measured ceiling; see spec bandwidth rule */
esp_err_t app_la_set_depth(size_t samples);   /* capped to the PSRAM budget: free PSRAM measured at
                                                 start minus record ring and GSP assets; UI shows the cap */
void app_la_snapshot(app_la_state_t *state_out, app_la_stats_t *stats_out, uint32_t *rate_out);
/* engine interface (one implementation ships now; I2S adds the second in Task 8): */
typedef struct { esp_err_t (*start)(void (*push)(uint8_t, void *), void *ctx, uint32_t rate_hz);
                 esp_err_t (*stop)(void); } app_la_engine_t;
```

- ISR engine: GPTIMER (or `esp_timer` at the highest reliable rate — measure) ISR reads all six GPIOs via `gpio_get_level` into one packed byte and calls the core push; the ISR stays IRAM-safe and allocation-free. Rate ceiling: builder measures the sustainable ISR rate on hardware (spec expects ~1–2 MS/s) and `app_la_set_rate` refuses above it.
- Contention guard: at start, verify none of the six pins was reassigned by another tool (arbiter check) and that no subboard path configures them; on conflict, refuse with a named-pin error like stage 2's confirmations.
- Tool channel "la": cmds `start|stop|arm|rate|state|read`; `read` streams the captured buffer as binary type-4 chunks (u8 type, u16le seq, payload) — same framing shape as stage 2's ADC capture channel.

- [ ] **Step 1: Write the failing packing tests** (host): a synthetic GPIO-level sequence pushed through `app_la_isr`'s packing helper produces the expected packed bytes and core state; rate validation rejects 0 and >ceiling.
- [ ] **Step 2: Run the host tests.** Expected: FAIL.
- [ ] **Step 3: Implement** the engine + service + arbiter grant + tool channel; extend the stage-2 mock (`mock_device.mjs`) with a scripted LA (synthetic capture stream, arm/state flow) so web tests can run before hardware.
- [ ] **Step 4: Run** host tests + `node --test tests/web/` + firmware build. Expected: all PASS/OK.
- [ ] **Step 5: On-device smoke (needs the user):** with stage 2 built, wire a known signal (stage-2 PWM output on GPIO38 → LA ch0, plus a second wire for ch1), arm with an edge trigger, capture, and verify on the web page that the plotted waveform matches the known signal and the ISR rate holds at the measured ceiling. Record the measured ceiling in the README.
- [ ] **Step 6: Commit** `feat: add LA ISR engine with trigger capture`.

### Task 5: Web scope view + exports

**Files:**
- Create: `components/app_web/web/{scope.js,vcd.js,la.js}`
- Test: `tests/web/{scope.test.mjs,vcd.test.mjs}`
- Modify: `components/app_web/web/{index.html,app.css,rail.js,tools.js}`, `tests/web/mock_device.mjs`, `tests/web/browser.test.mjs`

**Interfaces:**
- Consumes: Task 4's "la" tool channel; stage-2 `plot.js` (extend, don't fork).
- Produces:

```js
// scope.js
createScope(container, opts) -> { setCapture({packed, rateHz, channels, triggerIndex, partial, dropped}),
                                   setMasks(bits), set cursors(a,b), zoom(f), pan(dx), render(), destroy() }
// vcd.js — pure encoders
encodeVCD({packed, rateHz, channels, meta}) -> string   // $timescale 1ns, transitions per channel,
                                                         // $enddefinitions, header comment with meta
encodeCSV({packed, rateHz, channels, meta}) -> string   // comment lines (# rate, # trigger, # engine,
                                                         // # dropped), then "t_us,ch0,ch1,..." per sample
// la.js — view controller: toolbar (engine, rate, depth, trigger config incl. pattern editor as
// bit string with don't-cares ('x')), arm/stop, mask toggles, decode toggles (Task 6 hooks in),
// export buttons; streams type-4 chunks from the tool channel
```

- Scope view: six stacked lanes, auto-scaled µs/ms axis, wheel/pinch zoom, pan, drag cursors with Δt/Δfreq, trigger marker at its sample index, partial/dropped badge when set. Rail gains an LA item (after PWM, before gear) with run marker like other tools. Exports include rate, trigger, engine and overflow metadata as header comments.
- Abandoned-arm rule (Review Focus 5): client disconnect mid-arm → device returns state to IDLE on next `state` poll; the page never offers a half buffer for export (export buttons disabled unless state is CAPTURED/PARTIAL and a full `read` completed).

- [ ] **Step 1: Write the failing tests:**

```js
scope: setCapture maps packed bits to per-channel level arrays; zoom clamps; cursors report dt = (b-a)/rate
vcd:   synthetic 8-sample packed stream -> valid VCD text: $timescale, per-channel transitions with
       increasing timestamps, header comment carries rate/trigger/meta; channel count from opts
csv:   same stream -> "# rate 1000000" style comments then "0,0,0\n1,0,1\n..." rows; dropped>0 adds
       "# dropped N" comment
la.js: handleServerMessage drives state; export buttons disabled unless CAPTURED/PARTIAL and read done;
       disconnect mid-arm resets local state
```

- [ ] **Step 2: Run** `node --test tests/web/`. Expected: FAIL.
- [ ] **Step 3: Implement** modules + view; extend the mock with a scripted LA capture (known waveform) and type-4 chunk streaming.
- [ ] **Step 4: Run** `node --test tests/web/`; extend `browser.test.mjs`: rail LA item, scope renders the mock capture, zoom/pan/cursors work, exports download with correct content, partial badge shows. View screenshots. Expected: all PASS.
- [ ] **Step 5: Build the firmware.** Expected: OK. **Commit** `feat: add web scope view with VCD/CSV export`.

### Task 6: Decoders (I2C, SPI, UART)

**Files:**
- Create: `components/app_web/web/decoders.js`
- Test: `tests/web/decoders.test.mjs`
- Modify: `components/app_web/web/{la.js,scope.js}`, `tests/web/mock_device.mjs`

**Interfaces:**
- Consumes: Task 5 capture data; Task 3 core semantics (pre/post, trigger index).
- Produces:

```js
// bus -> channel mapping: user-configurable, a channel belongs to at most one bus (decided)
validateMapping(buses) -> {ok, error}   // buses: [{kind:"i2c"|"spi"|"uart", channels:{...}}];
                                        // overlap across buses -> error
// decoders: pure functions over the packed capture
decodeI2C({packed, rateHz, channels}, {sda, scl}) -> [{start, addr, rw, data:[..], ack, stop, error?}]
decodeSPI({packed, rateHz, channels}, {clk, mosi, miso, cs, mode, csActive}) -> [{frames:[{addr?,data}]}]
decodeUART({packed, rateHz, channels}, {rx, baud}) -> [{t, byte, baudEstimate?, error?}]
estimateUARTBaud({packed, rateHz, channel}) -> {baud, confident}  // from edge spacing; labelled estimate
// reliability: each decoder returns oversampling = rateHz / busRate; below 4x per bus bit it marks
// affected frames unreliable (error field) instead of guessing (spec decoder-inputs rule)
```

- UI: per-bus config panel in the LA view (channel pickers constrained by `validateMapping`, SPI mode 0–3 + CS polarity, UART baud presets + auto-detect button showing the estimate as an estimate); decoded buses render as annotated lanes under their raw lane (frames/bytes with addresses; error markers visible, never silent).
- Device side: nothing — decoding is web-only (decided).

- [ ] **Step 1: Write the failing golden-vector tests:** hand-build packed streams for: I2C 400 kHz write to 0x50 + read (with and without NAK); SPI mode-0 8-bit transfer with CS held; UART 115200 byte stream; plus unreliable cases (oversampling < 4x → error marks) and mapping validation (overlap rejected, don't-care channels allowed).
- [ ] **Step 2: Run** `node --test tests/web/`. Expected: FAIL.
- [ ] **Step 3: Implement** decoders + mapping UI; extend the mock to serve decoded-lane fixtures.
- [ ] **Step 4: Run** `node --test tests/web/` + browser test (annotated lanes render; overlap config rejected in UI). Expected: all PASS.
- [ ] **Step 5: Commit** `feat: add web-side I2C/SPI/UART decoding`.

### Task 7: Device auxiliary scene

**Files:**
- Modify: `components/app_panel/{app_panel.c,ui/main.json,host/platform_pc.c,include/app_panel.h}`
- Test: `tests/host/test_panel.c` (extend)

**Interfaces:**
- Consumes: Task 4 `app_la_snapshot`; stage-2 scene/strip/soft-key pattern (from Task 3's binding note).
- Produces: one scene in the swipe order after PWM, before system (decided), showing: per-channel lamps (level + recent-transition blink), state (IDLE/ARMED/TRIGGERED/CAPTURING/PARTIAL), engine + rate, buffer fill bar, trigger summary line, mask toggles. Soft keys: Arm/Stop, Mode (edge/pattern), Mask, ⚙. No plot (decided). Ports: `la_state` snapshot poll on the existing 50 ms/500 ms cadence, `la_arm`, `la_stop`, `la_mask`.
- Touch-electrode outcome from Task 1: if decision (b), the scene and the web LA view show a persistent "touch disabled during LA" notice while the LA is running.

- [ ] **Step 1: Write failing panel tests:** lamps reflect snapshot levels; state transitions render the five states; mask toggle posts the port; partial badge shows dropped count; touch-notice fixture renders when enabled.
- [ ] **Step 2: Build the scene** in `main.json` following the confirmed mockup language; extend `platform_pc.c` with a scripted LA fixture (`BENCH_SIM_LA=armed|captured|partial`).
- [ ] **Step 3: Run** host tests + simulator (`--headless --duration 10`, then `--interactive`: swipe order, lamps, arm/stop flow, masks, notice). Expected: all PASS, exit 0, nothing clipped by R60.
- [ ] **Step 4: Commit** `feat: add LA auxiliary device scene`.

### Task 8: I2S fast-mode backend (only if Task 2 said go)

**Files:**
- Create: `components/app_la/app_la_i2s.c`
- Modify: `components/app_la/{app_la.c,CMakeLists.txt,README.md}`, `components/app_web/web/la.js` (engine selector stops greyling fast mode)

**Interfaces:**
- Consumes: the spike's proven trigger mechanism and measured ceilings (Task 2 note); the Task 4 engine interface.
- Produces: second `app_la_engine_t` implementation; `app_la_set_rate` ceiling raised to the spike's measured fast-mode rate; UI engine selector offers ISR/fast with the fast ceiling.

- [ ] **Step 1:** Implement the I2S backend using exactly the mechanism the spike proved (parallel DMA into the packed ring; trigger path per the spike). Keep the core unchanged — if the spike showed the trigger matcher needs an engine-specific path, document the deviation in the README before writing code.
- [ ] **Step 2:** Rate cap: `app_la_set_rate` refuses above the spike-measured sustained rate with Wi-Fi/display/UART active; the UI shows the measured ceiling.
- [ ] **Step 3:** Host tests for the new validation paths; build; `node --test tests/web/` (engine selector fixture).
- [ ] **Step 4: On-device verification (needs the user):** capture a fast known signal (SPI flash clock from stage 2 at several MHz) with a pattern trigger; verify trigger position accuracy and rate against the spike numbers; re-run the concurrency check (LA fast + UART recording + ADC capture) and confirm the bandwidth cap behaviour.
- [ ] **Step 5: Commit** `feat: add I2S fast-mode LA backend` (or `docs: drop LA fast mode per spike results` if no-go, and skip this task).

### Task 9: Record events, integration and hardware acceptance (needs the user)

**Files:**
- Modify: `components/app_record/include/app_record.h` (LA events use an existing or new source id per Task 3's binding note — events only), `main/main.c`, `docs/user-guide.md`, `docs/hardware-acceptance.md`, `README.md`

**Interfaces:**
- Consumes: everything above.

- [ ] **Step 1: Record events:** capture start/stop, trigger fired, overflow, engine errors append through `app_record_append` with the LA source; no waveform data enters the ring (spec rule). Text export renders them human-readably.
- [ ] **Step 2: Run everything off-device:** host tests, `node --test tests/web/`, simulator (all scenes incl. LA aux, swipe order, chrome toggle), firmware build, quality checks. Expected: all pass.
- [ ] **Step 3: Stage-2 regression:** web page stage-1 behaviours, UART recording, one stage-2 tool running concurrently with the LA (the user's concurrency vision: UART + LA + ADC together), record download intact.
- [ ] **Step 4: Hardware acceptance (extend `docs/hardware-acceptance.md`, existing pattern):** known signals per bus (I2C 400 kHz from a real sensor board, SPI flash clock at several MHz, UART boot log, 1-Wire reset pulse), trigger accuracy both engines, rates at documented ceilings, LA concurrent with UART recording + ADC capture, overflow under deliberately starved PSRAM, contention guard, export round-trip into GTKWave/Surfer, touch-notice behaviour per Task 1's decision, and the stage-1/2 regression pass.
- [ ] **Step 5: Update docs** (user guide: LA wiring table, triggers, decoding, exports; README: suite list).
- [ ] **Step 6: Commit** `feat: complete bench companion stage 3`. List anything untested in the commit message and acceptance doc.
