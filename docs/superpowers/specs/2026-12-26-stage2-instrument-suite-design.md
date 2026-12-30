# Bench companion stage 2: instrument suite design

"Decided" marks the user's choices. "Our call" marks proposals or defaults the
user can still change. Continues
[`2026-12-24-bench-companion-design.md`](2026-12-24-bench-companion-design.md)
(stage 1: UART terminal, record, web page, device panel — built and hardware
accepted 2026-12-25). Revised 2026-12-26 after a builder review and a scope
discussion: concurrent tools, the mutual-exclusion pin map, ADC capture, and
the stage-3/4 pin concessions are all in.

## Intent and why

Stage 1 made the Mosaico a UART adapter. Stage 2 turns the page and the screen
into a small bench-instrument suite: I2C scan and communication, SPI master for
testing flash chips, ADC voltmeter with capture, and a PWM/frequency tool —
running concurrently like the tools on a real bench, presented as one coherent
instrument instead of a terminal page that grew tabs. The user is on board V1.2
only (decided); V1.0 support and its I2C/touch caveats are out.

## Goals (stage 2)

- I2C: bus scan, and read/write communication with a found or typed address.
- SPI: master-mode transactions aimed at testing external SPI flash (JEDEC ID,
  read, page program, sector erase, chip erase, verify).
- ADC: live multi-channel voltage readout **plus a capture mode** that records
  a time series into a PSRAM buffer with a threshold trigger, plots it on the
  web page and saves it for CSV export (decided request: "a little
  time series, similar to an oscilloscope").
- PWM/frequency counter on GPIO38, **plus RMT pattern playback** for arbitrary
  digital waveforms on the same pin (our call — cheap, and it makes the tool
  more than a 555 replacement until stage 4's DAC arrives).
- **Tools run concurrently** (decided): several stage-2 tools may be active at
  once, arbitrated per pin; conflicting pins degrade rather than block.
- Web page restructured as a multi-tool suite (left tool rail, decided) with a
  sleeker visual language.
- Device screen restructured as per-tool GSP scenes with swipe navigation, a
  shared status strip, per-tool soft keys, and a two-state chrome toggle on the
  AI button (decided).
- Every tool's data joins the existing record, so one download shows what all
  tools saw, in time order.

## Non-goals (stage 2)

- Logic analyzer (stage 3) and signal generator / true analog output (stage 4).
- A full oscilloscope: no FFT, no advanced/multi-condition triggering, no
  channel isolation, no deep-memory scope features. Capture is modest by
  design.
- I2C slave mode, SPI slave mode, protocol decoding/anomaly capture.
- Quad/dual-IO SPI modes; 5 V or 1.8 V targets without an external level
  shifter (3.3 V only, as in stage 1); powering or level-shifting through the
  header.
- V1.0 boards, expansion modules in either slot while bench wiring is attached,
  USB serial adapter mode.
- Rewriting stage-1 UART behaviour: its protocol, loss accounting and record
  format stay; only its UI presentation changes.

## Anti-goals

- Silent pin conflicts: no two tools may drive the same pin at once, and a
  reassignment or degradation must never happen without the user seeing what it
  means.
- Driving a pin that external circuitry is driving during a mode change
  (contention); the arbiter warns before granting conflicting pins.
- Breaking stage 1: UART recording, Vibe Mode entry, ESP-Iris ownership of USB
  and the AI button's boot-time roles must keep working.
- Losing the record or the boot log while starting, stopping or reconfiguring
  tools.

## Constraints (verified against the pinned IDF `7b9cc1ac` and the V1.2 guide)

- **SPI host (revised 2026-12-28 after Task-8 review evidence):** external
  instrument SPI uses `SPI2_HOST`. The original ban was based on the board's
  SPI NAND sitting on `SPI2_HOST` (`BSP_NAND_SPI_HOST`, dedicated pins
  GPIO20-25), but this app never initializes that NAND (`MOSAICO_NAND_STORAGE`
  off; no BSP callers), while `SPI3_HOST` is genuinely taken — the CO5300 LCD
  calls `spi_bus_initialize` on it unconditionally (`BSP_LCD_SPI_HOST`,
  `display.c`). Boot flash/octal-PSRAM run on `SPI1_HOST` (MSPI), which
  `app_spi` never touches, and GPSPI2 transfers do not go through the cache
  path. Residual risk: a future NAND feature would collide with the instrument
  bus; the failure mode is a clean `ESP_ERR_INVALID_STATE` rollback, not
  corruption. The chip's `spi_ll.h` defines both GPSPI2 and GPSPI3, so the
  `spi_master` driver works unmodified. No custom driver needed.
- **ADC:** GPIO46/47/48 are ADC1 (channels 4/5/6) and are safe with Wi-Fi on.
  GPIO53 is **ADC2**, which interferes with Wi-Fi activity on this class of
  chip; the bench app always runs Wi-Fi, so 53 is an explicitly-labelled
  optional 4th channel, not a default (our call). GPIO55/19 go to SPI (decided,
  see stage-3 note below). `SOC_ADC_DMA_SUPPORTED` is 1, so capture can be
  DMA-fed.
- **DAC (stage 4 groundwork):** the chip appears to have a DAC (the guide
  labels GPIO4/5 as DAC), but the pinned IDF has **no DAC support for it**:
  `SOC_DAC_SUPPORTED` exists only for esp32/esp32s2, there is no `dac_ll.h`
  for the S31, and `esp_driver_dac` compiles nothing for this target. Stage 4
  therefore starts with a spike: port the S2 DAC LL if the peripheral matches
  (register headers `dac_reg.h`/`dac_struct.h` do exist for the S31), which
  would enable true arbitrary analog waveforms (sine/triangle/sawtooth via DMA
  sample loops). Stage 2 waveforms are digital only (PWM + RMT).
- **I2C:** GPIO0 (SDA) / GPIO1 (SCL) are on both headers (H1 pins 16/14, H2
  pins 16/14) and on V1.2 are driven by a dedicated I2C1 — no touch conflict.
  The bus is shared with the subboard-slot EEPROMs (AT24C02 family) used for
  module discovery; a scan may legitimately find them. The new `i2c_master`
  driver (`driver/i2c_master.h`) exists in the pinned IDF.
- **Pins to avoid entirely:** GPIO58/59 (console UART0, H1 13/15), GPIO33/34
  (USB, H2 13/15), GPIO39/14 (slot address selects, H1 10 / H2 10), GPIO49/52/
  54/37/40 (multiplexed with the onboard ES8311 codec I2S bus), GPIO60 (rail
  switch).
- **PWM/capture:** LEDC, MCPWM, PCNT, RMT and GPTIMER are all supported on the
  S31 (our call: LEDC for generation, RMT for frequency capture and pattern
  playback; the builder may swap if measurement quality demands it).
- **Display:** 480×480, R60 corners; GSP multi-scene bundles give native
  horizontal-swipe scene navigation with transitions and a `SCENE_CHANGED`
  event; there is no built-in vertical gesture. `esp_gsp_set_visible()` /
  `esp_gsp_component_set_visible()` toggle components at runtime; whether
  hiding a row reflows the layout must be verified in the simulator early,
  with floating overlays as the fallback.
- **AI button:** GPIO7, free in the app; `iot_button` short/long/double events.
  Boot-time Vibe Mode roles live in the retained firmware and are untouched.
- Panel ports must return promptly; button and touch events run on the UI loop.
- Stage 1 hardware rules persist: 3.3 V signals, target self-powered, header
  rails stay on, nothing logs PINs/passwords/target data.

## Pin map (decided: mutual-exclusion option 2)

Shared pool {GPIO53, GPIO48}: granted to one owner at a time, arbitrated
(see below).

| Function | Pin | Header pos | Mode notes |
| --- | --- | --- | --- |
| I2C SDA | GPIO0 | H1 16 (also H2 16) | always |
| I2C SCL | GPIO1 | H1 14 (also H2 14) | always |
| SPI CLK | GPIO55 | H2 1 | SPI only |
| SPI MOSI | GPIO53 | H2 2 | SPI: MOSI; idle: optional ADC (ADC2, Wi-Fi caveat) |
| SPI MISO | GPIO19 | H2 3 | SPI only |
| SPI CS | GPIO48 | H2 4 | SPI: CS; idle: ADC ch3 (ADC1) |
| ADC ch1 | GPIO46 | H1 2 | always (ADC1) |
| ADC ch2 | GPIO47 | H1 4 | always (ADC1) |
| ADC ch3 | GPIO48 | H2 4 | ADC mode (ADC1); yields to SPI CS |
| PWM / freq / RMT | GPIO38 | H1 11 | one output mode at a time |
| UART TX/RX | GPIO10/11 | H1 8/6 | unchanged from stage 1 |

- **Stage-3 note (decided):** stage 1 had reserved GPIO12/13/15/16/17/18/19/55
  for the logic analyzer. Giving 19/55 to SPI shrinks stage 3 to a **6-channel
  LA on GPIO12/13/15/16/17/18** — accepted. The user's stage-3 concurrency
  vision (UART + LA + ADC + DAC running together) is pin-compatible with this
  map: all four groups are disjoint.
- SPI wiring lives entirely on H2 (one header, one ground reference).

### Pin arbiter and concurrency model (decided)

- **Run state is global; viewing is local.** Any tool may be started or stopped
  explicitly by any authenticated client; several stage-2 tools run at once;
  all clients see the same run state. Which tool's *view* a client looks at
  (web rail selection, device scene) is that client's own choice and never
  changes run state. UART always runs (stage-1 eager start) and records in the
  background regardless.
- The arbiter grants pins per tool: I2C {0,1}; SPI {55,53,19,48}; ADC {46,47}
  plus {48,53} **if free**; PWM/RMT {38}. Grants are exclusive per pin.
- **SPI + ADC together (decided): allowed, degraded.** Starting SPI while ADC
  runs takes 48/53; ADC continues on 46/47 and its UI marks 48/53 as "owned by
  SPI". Stopping SPI returns the pool and a running ADC re-acquires them
  automatically, shown in its UI.
- **Contention guard:** any start that takes pins another running tool uses
  (SPI over a running ADC) first shows a confirmation on the **client that
  made the request** — phone dialog or device screen — naming the pins and
  asking the user to have removed anything wired to them. All other viewers
  see "pins being reassigned" live. The device is not a mandatory gate
  (decided), so remote switching works. Refusal changes nothing.
- A tool that is running keeps its pins and its record source until explicitly
  stopped; navigating away from its view does not stop it.

## Behaviour per tool

All tools write into `app_record` with their own source id (stage 1 already
stamps source and direction); transactions are recorded as chunks/events so a
single download shows interleaved tool activity. Exact chunk payloads are the
builder's, within: bytes are exact, losses and errors are counted and shown,
never silent.

### I2C (`app_i2c`, new component)

- `i2c_master` driver on GPIO0/1, up to 400 kHz (100 kHz default), clock
  stretching as the driver allows. No static slave addresses; every transfer
  names an address typed or picked from a scan.
- Scan: 0x03–0x77, address-only probing, results listed with ACK/NAK. The
  wiring help notes that slot EEPROMs may appear (AT24C02 range) and that the
  bus may need external pull-ups if the target board has none.
- Comm: read/write single bytes or byte sequences, and read-modify-write
  register style (register address + length) — enough for EEPROMs, sensors and
  RTCs. Repeated start supported. Timeouts and NAK are reported, not thrown.
- Transfers are **always recorded** (decided; no Rec toggle). Device scene
  lists scan results; tap an address to open a small comm view (hex in/out,
  register width 8/16). Web tool panel mirrors it.

### SPI (`app_spi`, new component)

- `spi_master` driver on `SPI2_HOST` (revised 2026-12-28 — see the SPI-host
  constraint above; SPI3 belongs to the LCD), mode 0, pins per the table. Clock:
  default 10 MHz, adjustable to 40 MHz with a warning that wiring quality is
  uncontrolled (our call). 8-bit transactions; CS held per operation.
- Flash-oriented operations (the tool's purpose is testing flash): read JEDEC
  ID, read (with address+length), page program (256-byte aligned, explicit
  operations only — no implicit erase), sector erase (4 KiB), chip erase
  (confirmation dialog; slow and destructive), read-back verify. Raw transfer
  as an escape hatch.
- 3.3 V only warning in wiring help; no support for 1.8 V/5 V flash without a
  shifter. No dual/quad IO mode in stage 2.
- Web and device views: ID readout, hex dump with address, operation form,
  progress and result status.

### ADC (`app_adc`, new component)

- `esp_adc` on-chip SAR, continuous sampling with on-conversion averaging
  options (1/4/16/64), default ~10 samples/s per channel, up to 200 S/s
  (builder tunes for noise; calibration via the pinned IDF's `esp_adc` cal API
  — `adc_cali`/`adc_oneshot` calibration mode).
- Live readout: per-channel voltage with bar/meter, min/max/mean over the
  visible window, hold (freeze) per channel, unit V/mV.
- **Capture mode (decided request):** samples go into a PSRAM buffer,
  DMA-fed, up to ~100 kS/s combined across enabled channels (builder verifies
  on hardware). Simple **threshold trigger**: level, rising/falling edge,
  pre- and post-trigger sample counts. Plot on the **web page** (canvas, time
  axis, up to 2 channels at once); the device screen shows live numbers,
  min/max and capture state, not a plot. A finished or live capture can be
  saved into the record as a time-series chunk and exported as **CSV** beside
  the other downloads. Optional auto-logging of the live readout into the
  record at a user-chosen interval (our call: default off).
- Input guidance in wiring help: source impedance limits, never exceed 3.3 V,
  floating pins read noise.

### PWM / frequency / RMT (`app_signal`, new component)

- One pin (GPIO38), three exclusive output modes with a visible switch;
  starting one stops the previous mode (our call — two generators on one pin
  is nonsense, and a leftover active output is a bench hazard).
- PWM (LEDC): frequency 1 Hz–100 kHz (builder may extend), duty 0–100 % in
  0.1 % steps, optional fixed presets (1 kHz, 10 kHz...). Output state always
  shown in the strip while active; stopping the tool stops the output.
- Frequency counter (RMT capture with GPTIMER gating): range ~1 Hz–5 MHz
  (builder verifies on hardware), reports frequency, duty and a stability
  indicator; auto-range display.
- RMT pattern playback: an arbitrary bit pattern (editable as hex or a short
  list of on/off durations, builder's format) replayed on the pin at a chosen
  repeat rate, for custom digital waveforms and pulse trains.

## Web page: instrument suite

- **Shell (decided: option A, left tool rail):** narrow always-visible rail
  (UART, I2C, SPI, ADC, PWM, gear at the bottom); the selected tool's view
  fills the rest; the status bar belongs to the tool view. On phones the rail
  collapses to compact icon+short-label items. Rail selection switches the
  visible view only — it never starts or stops a tool.
- **Run state on the rail:** each running tool shows a small run marker
  (accent dot) independent of the selected view; start/stop lives inside each
  tool's view. Confirmation dialogs for pin reassignment appear on the
  requesting client (decided).
- **Shared panels:** settings/record/wiring move into one slide-over with
  sections; the connection state, record counters and download stay shared.
  The wiring section becomes per-tool pin tables reflecting the arbiter's
  current grants and degradations.
- **Sleek direction (our call, within the existing palette):** keep the black
  background and the orange-TX/blue-RX accent discipline; add hierarchy
  through type scale and spacing rather than more borders; one consistent
  control style (segmented, button, field); status values in tabular mono;
  subtle 120–160 ms transitions for panel/sheet motion, all disabled under
  `prefers-reduced-motion`; tool identity by a small accent tick on the active
  rail item rather than new colours. No new dependencies beyond what stage 1
  vendors. The capture plot is a small hand-rolled canvas component.
- **Protocol:** extend the existing WebSocket/HTTP protocol with per-tool
  channels (start/stop, state broadcast, confirmations, capture data) and a
  version negotiation; stage-1 messages keep their meaning. Auth, origin
  checks, rate limits and the no-secrets-in-logs rules carry over unchanged.
  The web tests in `tests/web` keep passing; new tests cover tool channels,
  arbiter state, confirmations and the wiring tables.

## Device screen: instrument scenes

- **Scenes:** one GSP scene per tool plus a shared system scene (connection,
  wiring, suite settings). Multi-scene bundle → native horizontal swipe with
  the default transition; swipe order follows the rail (UART first). Swiping
  between scenes never changes run state.
- **Status strip (every scene):** tool name, position dots, a run marker when
  that tool is active, the tool's key rate/range, activity lamp(s), ⚙.
  Rendered inside the scene (not an overlay) unless the reflow check fails, in
  which case strip and keys become floating overlays over a full-height body.
- **Soft-key row (every scene):** per-tool actions and start/stop (UART:
  Pause/Enter/Ctrl-C/Break; I2C: Start-Stop/Scan/Comm/⚙; SPI: Start-Stop/ID/
  Read/Write/Erase/⚙; ADC: Start-Stop/Hold/Capture/⚙; PWM: Start-Stop/Mode/
  ±freq/±duty). GSP has no vertical gesture; keys live here.
- **AI button (decided):** short press toggles chrome between strip-visible
  (keys hidden) and keys-visible (strip hidden) — two states only. Long press
  jumps to the UART scene. Tool change is swipe-only (decided). Double press
  unused for now. Button events post to the UI loop through a panel port that
  returns promptly. Reassignment confirmations raised from the web appear on
  the device as a notice, and the device's own confirmations render as a modal
  in-scene view.
- **Per-tool ⚙ / settings:** each tool's settings view follows the stage-1
  settings-view patterns (highlighted in-force values, `status` port re-read
  per press, quick-press merge).
- **System scene** replaces the stage-1 Connection and Wiring views: network,
  QR/PIN, per-tool wiring tables with current grants, suite info, and the
  running-tool list with stop controls. Reached by swipe past the last tool or
  from ⚙.
- The approved stage-1 mockup's visual language carries over (fonts, corner
  clearance, text density); new scenes follow it. Mockups of the final scenes
  get user confirmation before UI code, per workspace rules.

## Record integration

- New `app_record` source ids: I2C, SPI, ADC, PWM. Transfers/measurements are
  appended as timestamped chunks/events; the record ring, drop policy, resume
  positions and download paths are unchanged.
- I2C/SPI payloads are stored as bytes with a small header (operation,
  address, length, result); text export renders them human-readably.
- ADC captures are appended as time-series chunks (rate, trigger info,
  samples) and export as CSV; the live-readout logger (default off) appends
  periodic sample chunks.
- `app_record` capacity (2–4 MiB) is unchanged; heavy loggers and captures
  warn when the ring fills, same as UART overflow does today. A capture in
  progress is never dropped by ring pressure — it reserves its buffer or
  refuses to start (our call).

## Structure

- New components: `app_i2c`, `app_spi`, `app_adc`, `app_signal`, and the pin
  arbiter (own component `app_pins` or in `main`, builder's call). Each is a
  singleton with the stage-1 ownership shape: start-once, prompt-safe calls,
  explicit error surface, NVS for settings where stage 1 does the same.
- Run state lives in one place (our call: the arbiter owns it, since grants
  and runs change together); clients observe it through the existing status
  ports and the web protocol.
- `app_panel` grows scenes and ports (chrome toggle, tool start/stop,
  confirmations); `panel_ports` wires the AI button. `app_web` gains tool
  channels and the new shell; `app_record` gains source ids only.
- `main` composes: arbiter start, UART eager start (unchanged), stage-2 tools
  start only on user request.
- Component READMEs and host tests follow the existing per-component pattern;
  files stay under 1500 lines.

## Verification

- Host tests: arbiter grant/degrade/reassign rules and the concurrency matrix,
  flash command framing (JEDEC/erase/program address math), capture buffer and
  trigger math, PWM/frequency/RMT settings validation, record chunk encoding
  for the new sources.
- Web: existing mock-server tests plus tool-channel, run-state, confirmation,
  rail-navigation, wiring-table and capture-plot tests.
- Device UI: full GSP simulator run — swipe navigation, chrome toggle, reflow
  check, all scenes, start/stop, arbiter confirmations — before any hardware
  work (workspace rule: simulator first).
- Hardware (through `mosaico.py` only, with the user's board): the existing
  `hardware-acceptance.md` pattern extended per tool — I2C scan against a real
  module, SPI flash read/program/erase/verify round-trip, ADC against known
  voltages plus a captured waveform against a known signal, PWM/RMT output
  measured on a scope and frequency counter against a known signal, concurrent
  SPI+ADC degradation, AI button behaviour, and a regression pass of stage-1
  UART acceptance. Pin-level checks first (orientation, no contention on
  switch), per the existing gate structure.

## Build order (our call)

1. Suite shell: web rail + device scenes + system view + AI button/chrome,
   with stage-1 UART moved into the new shell and the run-state model in place
   (no new tools yet).
2. Pin arbiter (`app_pins`) with grants, degradations and confirmations.
3. I2C, then SPI, then ADC (live + capture), then PWM/frequency/RMT — each one
   component + one web view + one scene, verified in simulator,
   hardware-accepted in that order.

Each step lands with its tests; the shell (1) and arbiter (2) gate the tools.

## Left to the builder

Visual details within the confirmed direction and mockups, exact sample rates
and ranges, hex-dump and comm-view ergonomics, the RMT pattern format, chunk
header formats and CSV layout, task layout, error wording, whether the arbiter
is its own component, and LEDC vs MCPWM choice for PWM.

## Sources

- Stage-1 spec: `2026-12-24-bench-companion-design.md` (same directory).
- ESP-Mosaico V1.2 user guide, H1/H2 pin tables (fetched 2026-12-26).
- Pinned ESP-IDF `7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe`: `soc_caps.h`,
  `adc_channel.h`, `esp_hal_gpspi/esp32s31/spi_ll.h`, `esp_driver_spi`,
  `esp_driver_i2c`, `esp_driver_dac` (target support check), `esp_gsp`
  headers.
- BSP: `bsp/button.h`, `bsp/esp_mosaico.h` (NAND host, AI button),
  `bsp/subboard.h` (slot I2C sharing).
