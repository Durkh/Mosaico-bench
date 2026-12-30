# Bench companion stage 3: six-channel logic analyzer design

"Decided" marks the user's choices. "Our call" marks proposals or defaults the
user can still change. Continues
[`2026-12-24-bench-companion-design.md`](2026-12-24-bench-companion-design.md)
(stage 1) and
[`2026-12-26-stage2-instrument-suite-design.md`](2026-12-26-stage2-instrument-suite-design.md)
(stage 2). Stage 3 assumes the stage-2 suite shell, run-state model and pin
arbiter exist; stage 2 is built first, stage 3 after.

## Intent and why

A passive digital capture tool for the bench: six channels on the left header
that record whatever signal lands on them, aimed mainly at **sensor buses**
(I2C up to 1 MHz, SPI up to ~10–20 MHz, UART sensors, 1-Wire edge timing) and
usable for anything else on the header. Stage 2's tools talk to targets
actively; the analyzer watches without participating. The user's vision
(decided): while the LA runs, UART, ADC and (stage 4) DAC may run beside it —
the pins are disjoint, so the arbiter just grants them.

## Goals (stage 3)

- 6-channel simultaneous digital capture: GPIO12/13/15/16/17/18 (H2 pins
  8/6/11/9/7/5; decided), 3.3 V, common ground with the target.
- **Two sampling engines (decided: engine C):**
  - **Baseline:** GPTIMER ISR reads all six GPIOs into a packed ring — always
    ships, ~1–2 MS/s realistic (builder verifies), sufficient for I2C/1-Wire/
    UART/slow SPI.
  - **Fast mode:** I2S parallel-DMA sampling, ~20 MS/s class, **gated on a
    spike** (see Verification) that proves S31 I2S parallel sampling works on
    the pinned IDF with Wi-Fi and the display running — **and that trigger
    acquisition meets the full contract at the target rate** (pre/post counts
    honored, trigger-position accuracy), not just throughput (decided). If the
    spike fails either check, fast mode is dropped and the doc's rate claims
    shrink to the ISR engine; no degraded-trigger fast mode ships.
- Triggers (decided): per-channel **edge** trigger (rising/falling/either,
  level-selectable) and **N-bit pattern** trigger across channels, each with
  configurable pre-/post-trigger sample counts; arm → wait → capture → stop.
- Capture buffer in PSRAM, user-selectable depth (our call: default ~1 MSa per
  channel packed, ceiling set by the PSRAM budget shared with the stage-1/2
  record ring; builder tunes).
- **Web scope view (decided: web only):** six stacked lanes on a canvas,
  zoom/pan, time cursor, trigger-position marker, channel masks, engine/rate/
  depth controls, run/stop/arm. No new dependencies.
- **Web-side decoding (decided):** I2C, SPI and UART decoders in JavaScript
  over the captured samples, shown as annotated lanes with error markers.
  **Bus→channel assignment is user-configurable on the web page, and a channel
  belongs to at most one bus at a time (decided):** I2C(2) + SPI(4) + UART(2)
  is 8 wires on 6 pins, so the user partitions channels per capture; the
  decoder data model keys annotations off this partition.
  **VCD and CSV export** of the capture (decoded annotations included in the
  web view; VCD carries transitions, CSV carries samples or transitions —
  builder's format, documented).
- **Device screen: auxiliary view only (decided):** channel activity/level
  lamps, arm/trigger/capture state, engine mode and rate, buffer fill, trigger
  summary, channel masks — no waveform plot on the 480×480 screen.
- Concurrency (decided): LA runs beside UART and any stage-2 tools; the arbiter
  grants {12,13,15,16,17,18} exclusively to the LA and nothing in stage 2 uses
  them. Bandwidth is verified, not assumed (see Verification).
- Record integration is **events only** (our call): capture start/stop, trigger
  fired, overflow, engine errors append to the record like other tools'; the
  waveform data itself lives in the capture buffer and leaves via VCD/CSV
  download, never through the record ring.

## Non-goals (stage 3)

- Protocol-aware triggers ("I2C START to 0x50"), state/sequence triggers,
  glitch capture, setup/hold analysis.
- On-device decoding or plotting.
- More than 6 channels, rates above the fast engine's verified ceiling,
  analog/threshold display, mixed-signal capture.
- 5 V or 1.8 V targets without an external level shifter (3.3 V only, as in
  stages 1–2); powering the target from the header.
- Signal *generation* of any kind (stage 2 tools and stage 4 own that).
- Infinite/deep-memory scope behaviour: captures are bounded by the buffer.
- V1.0 boards.

## Anti-goals

- Silent sample loss: every overflow is counted and shown, with the same
  discipline as stage-1 UART loss accounting.
- A capture that overwrites its own trigger point or reports success on a
  truncated buffer without saying so.
- Driving or loading a pin that onboard circuitry (or a target) is driving —
  the contention guard from stage 2 applies to LA start when pins were
  reassigned; channel pins are inputs only, never driven.
- Breaking stage-2 concurrency: starting the LA must not stop UART recording,
  ADC capture, I2C/SPI runs or the display; Wi-Fi bandwidth loss beyond the
  verified budget is reported, not absorbed silently.
- Degrading the display's touch input without telling the user (see the
  verification gate below).

## Constraints and open hardware risks

- **Touch-electrode check (gate before hardware work):** the six LA pins carry
  the TOUCH label on H2. The stage-1 spec reserved them for the LA, but their
  wiring to the onboard CST9220 touch controller is **unverified**. Before any
  hardware acceptance: confirm from the V1.2 guide/schematic, or by measurement
  with the user's board, that these GPIOs are not loaded by the touch
  controller while the bench app runs (our call: if they are, either disable
  touch input during LA sessions with a visible notice, or re-plan the pins —
  a decision that comes back to the user).
- **I2S spike (gate for fast mode):** a throwaway build that samples 6+ lanes
  via I2S DMA on `SPI`-free GPIOs at the target rate with Wi-Fi, display and
  UART recording active, measuring sustained throughput and PSRAM contention
  **and demonstrating trigger acquisition** (edge + pattern, pre/post counts
  honored, trigger-position accuracy at rate — decided). No fast-mode code
  ships unless the spike passes both checks; the spike's numbers become the
  documented ceilings. At ~20 MS/s the trigger path may differ from the ISR
  engine's ring model (e.g. circular DMA + trigger scanning); the spike finds
  out, and the capture-core interface adapts.
- **Subboard connector overlap (benign, confirmed by reading):** the BSP's
  subboard code lists GPIO12/13/15/16/17/18 as subboard-slot connector GPIOs.
  The LA only reads them (inputs, never driven) and the bench app never talks
  to a subboard, so this is inert — but the arbiter grant must confirm no
  subboard/EEPROM path configures them before LA start.
- **PSRAM budget:** stage 1/2 record ring is 2–4 MiB; the capture buffer adds
  up to a few MiB. Total must fit alongside GSP assets and Wi-Fi buffers — the
  builder sets the depth ceiling from measured free PSRAM, and the UI shows it.
- **Decoder inputs:** decoding runs on oversampled samples; at the ISR engine's
  rate, 1 MHz I2C is near the limit — the UI shows the effective oversampling
  per bus and the decoder marks unreliable decodes rather than guessing
  (our call).
- UART decoding needs a baud rate: user-set with common presets plus an
  auto-detect estimate from edge spacing (our call; estimate labelled as such).
- SPI decoding needs CS polarity and mode: per-bus user settings (mode 0–3,
  CS active level), no auto-detect in stage 3.
- Pins to avoid remain avoided (stage-2 list); LA pins are inputs only.
- Everything stage 1/2 said about panel ports, UI loop, GSP scenes, AI button,
  auth, and no-secrets logging carries over.

## Behaviour

### Capture pipeline

- Arm → engine samples into a pre-trigger ring (continuously overwritten);
  trigger condition met → capture post-trigger samples into the capture buffer
  until full or stopped → buffer frozen for viewing/export, engine idle.
- Stop returns to idle; starting a new capture discards the old one after a
  confirmation if it holds unsaved data (our call).
- Single-shot and continuous re-arm modes (our call: single-shot default,
  continuous for clock-line watching, with the buffer marked per pass).
- Channel mask: any channel can be disabled to save buffer and screen space;
  masked channels still show their live level as a lamp.
- Overflow during capture: counting continues, capture is flagged "partial",
  and the loss count is shown everywhere the capture is shown.

### Web scope view

- Six stacked lanes, time axis in µs/ms auto-scaled, zoom (wheel/pinch) and
  pan, drag cursors with Δt/Δfreq readout, trigger marker at its sample
  position.
- Toolbar: engine (ISR/fast, fast greyed until the spike passes), sample rate,
  depth, trigger config (channel, edge/level, pattern editor as hex/bit string
  with don't-cares), arm/stop, decode toggles per bus with their settings.
- Decoded buses render as annotated lanes under their raw lane: frames/bytes
  with addresses, checksums marked when the protocol has them; decode errors
  are visible markers, never silent.
- Export: VCD (transitions, with decoded names as signals) and CSV (samples or
  transitions per the documented format); exports include rate, trigger
  settings, engine and overflow metadata in a header comment.

### Device auxiliary view

- One scene in the swipe order (after PWM, before the system scene), following
  the stage-2 strip/soft-key/chrome-toggle patterns.
- Shows: per-channel lamps (level + recent-transition blink), state (idle /
  armed / triggered / capturing / partial), engine + rate, buffer fill bar,
  trigger summary line, mask toggles.
- Soft keys: Arm/Stop, Mode (edge/pattern), Mask, ⚙ (rate, depth, trigger
  detail — the detail lands on the web page if the screen can't show it
  comfortably; builder's call within the mockup).
- No plot, no scrolling waveforms: the screen reports state, the web shows
  data (decided).

### Concurrency and arbiter

- LA start acquires {12,13,15,16,17,18}; no stage-2 tool uses them, so LA
  runs beside everything. The contention guard still fires if any of those
  pins were previously reassigned by a future tool (none today).
- Bandwidth: fast-mode capture at the ceiling plus Wi-Fi plus display refresh
  plus UART recording is verified in the spike and re-verified in hardware
  acceptance; if sustained rates fall short, the UI caps the selectable rate
  to what is measured (our call).

## Structure

- New component `app_la`: engine-agnostic capture core (ring, trigger matcher,
  buffer manager, state machine, overflow accounting) with two engine
  backends (`la_isr`, `la_i2s`) behind one internal interface; the I2S backend
  exists only if the spike passes.
- Arbiter extension: LA grant entry; run state stays owned where stage 2 put
  it.
- `app_web`: scope module (canvas plot, decoders, exporters) as separate JS
  files with host tests; protocol channels for arm/stop/state/trigger/capture
  data (capture data streams in chunks; the web page never blocks the device).
- `app_panel`: auxiliary scene + ports (state snapshot, arm/stop/mask,
  trigger summary); the record gains an LA source id for events only.
- `main` composes; LA starts only on user request, like stage-2 tools.
- Component READMEs and host tests follow the existing pattern; files under
  1500 lines.
- **Integration is adaptive, not contract-pinned (our call):** stage 2's
  arbiter API, run-state ports, web channel framing and record source ids are
  stage-2 builder decisions that don't exist in code yet. Because stage 3 is
  planned and built immediately after stage 2 in the same pipeline, its plan
  wires itself to whatever stage 2 actually landed rather than freezing an
  interface now; interface discovery is an explicit first task of stage 3.

## Verification

- **Spike (first, throwaway):** I2S parallel sampling on S31 with the pinned
  IDF — feasibility, max sustained rate with Wi-Fi/display/UART active, PSRAM
  contention, **and trigger acquisition at rate** (edge + pattern with pre/post
  counts, trigger-position accuracy). Outcome decides fast mode; numbers go
  into this doc.
- **Touch-electrode check (gate):** guide/schematic reading plus measurement
  with the user's board before hardware acceptance; outcome decides whether LA
  sessions disable touch.
- Host tests: trigger matching (edge, pattern, don't-cares, pre/post counts),
  ring/overflow accounting, packed-buffer layout, VCD/CSV encoding, decoder
  golden vectors (hand-built waveforms per bus, including error cases),
  rate/depth validation.
- Web: mock-device tests for the scope view (zoom/pan/cursors, lane rendering),
  decoder annotations, chunked capture streaming, exports.
- Device UI: GSP simulator — auxiliary scene, arm/trigger state transitions,
  masks, chrome toggle, swipe order; simulator-first per workspace rule.
- Hardware (through `mosaico.py` only, existing acceptance pattern): known
  signals per bus (I2C 400 kHz from a real sensor board, SPI flash clock at
  several MHz, UART boot log, 1-Wire reset pulse), trigger accuracy, both
  engines at their documented rates, LA concurrent with UART recording and
  ADC capture (the user's concurrency vision), overflow behaviour under a
  deliberately starved PSRAM, contention guard, export round-trip into
  GTKWave/Surfer, and a stage-1/2 regression pass.

## Build order (our call)

0. Spike (I2S) and touch-electrode check — both gates, both cheap.
1. Capture core + ISR engine + trigger + arbiter grant (host-tested).
2. Web scope view + exports.
3. Decoders (I2C, SPI, UART) + annotated lanes.
4. Device auxiliary scene.
5. I2S fast-mode backend, if the spike passed.
6. Hardware acceptance per the gates above.

## Left to the builder

Packed buffer format, exact ISR path and rate ceiling, pattern-editor format,
CSV layout details, decoder heuristics within the reliability rules, lane
rendering and interaction ergonomics, continuous-mode buffer marking, error
wording, and whether the trigger config UI splits between screen and web.

## Sources

- Stage-1 and stage-2 specs (same directory).
- ESP-Mosaico V1.2 user guide, H2 pin table (fetched 2026-12-26).
- Pinned ESP-IDF `7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe`: `soc_caps.h`
  (I2S HW v2 + ETM, RMT, PCNT, GPTIMER, LEDC supported), `esp_driver_i2s`
  headers.
- BSP: `bsp/subboard.h` (slot pins), stage-1 spec pin reservations.
