# Bench companion for ESP-Mosaico: stage 1 design

"Decided" marks the user's choices. "Our call" marks proposals or defaults the
user can still change. Working project name (our call): `projects/bench_companion`.

## Intent and why

The user was debugging a board and needed its UART output, but had no UART
device or USB-UART adapter, so could neither see output nor send anything.
The Mosaico should be the adapter they do not have with them, and grow into a
pocket bench tool for embedded engineers.

Success for stage 1: with only a Mosaico, three wires and a phone or laptop,
the user reads a target's boot log and types commands to it.

## Goals (stage 1)

- Read and write a target UART from a web page served by the device.
- Read the same output on the Mosaico screen without another computer.
- Record from app start, whether or not a browser is open.
- Reach the page through a known Wi-Fi network or the device's own network.

## Non-goals (stage 1)

- Powering targets from the header, or power-cycling them.
- I2C, ADC, PWM and frequency counter (stage 2), logic analyzer (stage 3),
  signal generator (stage 4). No placeholder tabs for them.
- USB serial adapter mode; it conflicts with ESP-Iris ownership of USB.
- Internet or cloud access, sound, battery-first operation.
- History that survives a power cycle.
- Several UARTs at once, or auto-detecting the baud rate.

## Anti-goals

- Losing the target's boot log because nobody was watching.
- Dropping bytes silently. Every loss is counted and shown.
- Requiring software installation or internet on the viewing computer.
- Sending Mosaico's own logs to the target.

## Approaches

1. **Device keeps the record; browser and screen are viewers. Picked by the
   user.** Late opens, reloads and Wi-Fi drops keep history. Costs more
   firmware, and memory limits the history.
2. Device passes bytes through; browser keeps the record. Smaller firmware,
   but output before the page opens is lost.
3. USB serial adapter. Works with picocom/PuTTY, but excludes most phones,
   takes USB from ESP-Iris and still needs a page for the other tools.

## Hardware constraints

- ESP32-S31, board V1.0 and V1.2 (V1.1 uses the V1.2 mapping), through the BSP.
- UART on the right header H1 (decided): TX GPIO10 (pin 8), RX GPIO11 (pin 6),
  GND pin 20. V1.2 guide pinout; confirm the V1.0 header before claiming support.
- Do not use GPIO58/59: they are UART0, which carries the Mosaico console.
- Signals are 3.3 V. VIH is 0.75 x VDD (about 2.5 V), so 1.8 V targets need a
  level shifter, as do 5 V targets. The page's wiring help says so.
- GPIO60 (active low) switches header 3.3 V, header 5 V and the display
  together. The rails stay on while the app runs (decided).
- Stage 1 supports only targets with their own power supply (decided). The
  retained bootloader turns the header rails on before the app loads, so a
  header-powered target would boot before recording starts. Wiring help shows
  only TX, RX and GND, says to leave the 3.3 V and 5 V pins unconnected, and
  says to start the Mosaico before the target to capture its whole boot log.
- GPIO14 and GPIO39 are module address selects; leave them alone. Reserved for
  later: GPIO0/1 I2C (on V1.0 this bus is shared with onboard parts, including
  touch, so stage 2 must treat V1.0 separately); 46/47/48/53 ADC; 4/5 DAC; 38 PWM or frequency;
  12/13/15/16/17/18/19/55 logic analyzer. No expansion module is supported in
  either slot while bench wiring is attached.

## Behaviour

### UART
- Default 115200 8N1, no flow control. Settings: baud (presets plus custom,
  300 to 5,000,000), data bits 7/8, parity, stop bits 1/2. Changes apply at
  once, are saved in the app's `nvs` partition and restored at start (our call).
- Break is a control on the page (our call), for targets that use SysRq.
- Lossless target: sustained reception at 921600 baud with one browser and the
  screen active. Higher rates are best effort, with losses counted.

### Record
- One owner stores raw bytes in a PSRAM ring of at least 2 MiB, in
  arrival-timestamped chunks (microseconds since app start). Oldest drops first.
- Bytes are kept exactly, including escape sequences and non-UTF-8 data.
- Each chunk has a source and direction, so stage 2 tools can join the record.
  Stage 1 records UART RX, plus event entries: settings changed, bytes lost,
  UART errors. Sent bytes are not recorded (our call): shells echo them, and a
  record of keystrokes would capture passwords.
- Monotonic positions let a viewer resume where it stopped. If that data was
  already dropped, the viewer shows a visible gap marker.
- A slow viewer never blocks UART reception or other viewers.
- Clear empties the record for all viewers, after confirmation.

### Web page
- Served entirely from firmware, with no external requests. Works on current
  Chrome, Firefox and Safari, on desktop and phone.
- Terminal with ANSI support. **Key mode** (default) sends each key as pressed,
  including Ctrl-C, Escape, Tab and arrows. **Line mode** edits locally and
  sends on Enter. Line ending CR (default), LF or CRLF. Optional local echo, off.
- Phone layout has buttons for Ctrl-C, Escape, Tab and arrows.
- Optional timestamps, relative to app start; autoscroll that pauses on scroll-up.
- Download the record as raw bytes or as text with timestamps.
- Shows the connection, UART settings, byte and loss counters, and wiring help.
- Reconnects by itself and resumes from its last position. Input typed while
  disconnected is rejected visibly, never queued for later.
- Up to 4 viewers; all authenticated viewers may send, interleaved by arrival.

### Device screen
```
UART  115200 8N1          ● RX
------------------------------
[0.412] mmc0: new HS200 card
[0.530] Starting kernel ...
login: _
------------------------------
[Pause]  [Enter]  [Ctrl-C]  [⚙]
```
- Follows live output as plain text: escape sequences removed, long lines
  wrapped. It is not a full terminal emulator. Pause freezes only this view.
- Settings: baud presets and frame format, plus a connection view with network
  name, address, PIN and QR code. Custom baud is set on the page.
- A wiring view shows H1 pins 8, 6 and 20.
- Respect the R60 corners. The mockup needs user confirmation before UI code.

### Network and access
- At start, read the one Wi-Fi network saved by Vibe Mode, read-only. Try it for
  15 s. If absent or failing, start the device's own network (our call).
- If a joined network later drops, retry for 30 s, then start the own network.
  Stay on it until restart or a "Retry Wi-Fi" button on the device.
- Own network: WPA2, SSID `Mosaico-XXXX`, random password generated once, saved
  and shown on screen. The QR joins the network; a second QR opens the page.
- On a joined network, the QR opens the page by IP address. mDNS is optional.
- A random 6-digit PIN, new each app start, unlocks the page and yields a
  session cookie. The page QR may carry the PIN in the URL fragment. Repeated
  wrong PINs are rate limited. Every data and control endpoint, including
  WebSocket and downloads, needs a session, and checks request origin.
- Traffic is plain HTTP (our call): local certificates cause browser warnings.
  State in the user docs that others on the same network could observe it.
- Disable the template's ESP-Iris TCP transport (our call), so joining Wi-Fi
  opens no second service. Iris stays on USB.
- Do not log passwords, PINs or UART contents on the Mosaico console.

## Failure behaviour

- UART and recording work without Wi-Fi, a browser or a working display.
- Wi-Fi, web or UI failure is shown where possible and never stops recording.
- Vibe Mode entry and ESP-Iris over USB remain available throughout.

## Structure

`python mosaico.py project init` from the Hello World template, following
`projects/AGENTS.md`. Separate components for UART, record, network, web server
and device UI; `main` only composes them. UART writes to the record; web and UI
read from it. Sending goes through a single UART transmit entry point.
The device UI uses GSP. The web server uses `esp_http_server` with WebSocket.
The template's partition table is unchanged; `main_app` is about 13 MB.

## Verification

- Host tests: ring wrap, resume positions, gap markers, escape stripping split
  across chunks, settings validation.
- Browser page run against a mock server; device UI run in the GSP simulator.
- On hardware, through `mosaico.py` only: read the full boot log of a
  self-powered target, started after the Mosaico, with no browser open, interrupt a bootloader, use a shell, run 921600
  baud for 10 minutes against a known pattern, reload mid-stream, exercise both
  Wi-Fi paths, and enter Vibe Mode afterwards.
- Hardware tests need the user's board, wiring and a 3.3 V UART target.

## Left to the builder

Message format, terminal library, web tooling, buffer sizes above the minimum,
task layout, visual style within the confirmed mockup, and error wording.

## Later stages (decided order)

2: I2C, ADC, PWM/frequency counter. 3: logic analyzer. 4: signal generator,
which needs a new DAC driver because the pinned ESP-IDF has none for this chip.
Each gets its own design.

## Sources

- [ESP-Mosaico V1.2 guide](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s31/esp-mosaico/user_guide.html)
- [ESP32-S31 datasheet](https://documentation.espressif.com/esp32-s31_datasheet_en.pdf)
