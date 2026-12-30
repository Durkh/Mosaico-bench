# app_panel

The device screen: live serial output, serial settings, how to reach the web page,
and wiring. It is the same controller on the device and in the simulator. The
approved design is `docs/panel-mockup.png`.

It depends on ESP-GSP, `app_text`, `app_record`, and the public types and pure
helpers of `app_net` and `app_uart` (QR texts, settings format). It calls no
hardware: everything else comes through ports that the owner supplies.

## Usage

```c
const app_panel_ports_t ports = {
    .ctx = app, .record = record, .status = status, .send = send,
    .apply = apply, .send_break = send_break, .retry_wifi = retry_wifi,
    .use_own_network = use_own_network, .qr = qr, .scene_goto = scene_goto,
    .scene_changed = scene_changed, .stop_tool = stop_tool,
};
app_panel_handle_t panel = NULL;
esp_gsp_err_t err = app_panel_create(ui, &ports, &panel);
```

## Ownership, threading and errors

The panel copies `ports` and borrows `ui`, `ports.ctx` and the record, which must
outlive it. It takes the UI's one application event callback and one GSP timer.
The record needs lock callbacks if other tasks use it.

All state belongs to the UI loop: the timer and touch events run there and call the
ports. Call `create` from the startup task; the first tick, 50 ms later, fills the
screen. `create` returns `ESP_GSP_ERR_INVALID_ARG`, `ESP_GSP_ERR_NO_MEM` or a GSP
registration error, and leaves `*out` NULL.

Button events reach the panel through `app_panel_post_button()`, callable from the
button task: the event is queued and applied on the panel's next tick, so the caller
never waits on the UI loop. The queue holds 4 events; when it is full the event is
dropped with `ESP_GSP_ERR_INVALID_STATE` rather than blocking the caller, and events
without an action are refused with `ESP_GSP_ERR_INVALID_ARG`.

Call `destroy` from an application task while GSP still runs, never from a GSP callback.
It detaches the event callback and the timer, waits for running callbacks with
`esp_gsp_flush()`, and then frees the panel. On an error the handle stays valid but the
screen no longer updates: call it again. `ESP_GSP_ERR_INVALID_STATE` can mean that GSP is
still decoding a QR image; other errors come from GSP. `destroy` does not empty the
labels in the scene. The device keeps the panel until reboot.

## Credentials

The panel holds the network password, the PIN, the address and the QR code only while the
connection view shows them. When their network goes down or another view is opened, it
overwrites its copies, empties the labels and gives GSP a white image instead of the
code. If a code is still being decoded, the white image follows once that has ended.
Encoded images are overwritten before they are freed. What remains:

- The panel cannot overwrite memory inside GSP, such as queued label texts, decoded
  pixels that were freed, or its image cache if one is configured.
- The network's name may stay in a hidden label.
- The owner's `status` and `qr` ports are responsible for their own copies.

An update that GSP refuses, for example because its queue is full, is repeated on the
next tick.

## Ports

**Ports must return promptly.** They run on the UI loop, and the screen and touch
freeze while they do. `app_uart_apply()` can take a little over 3 s, so the owner must pass
the settings to another task and return at once.

| Port | Contract |
| --- | --- |
| `status` | Fills a zeroed snapshot; called every 500 ms and after changes. Report the settings in force. `pin` stays valid until the next call. |
| `send` | Queues all bytes or none. Any error shows `Busy: not sent`. |
| `apply` | `ESP_OK` means accepted, not done. An error shows `Busy: not changed`. |
| `send_break` | Queues the 250 ms break; must return promptly, the outcome is read back through `status`. |
| `retry_wifi` | Asks for the saved network again. |
| `use_own_network` | Asks to leave the saved network for the device's own one. |
| `qr` | Encodes text without a margin, one byte per module, up to 57 x 57 modules. |
| `scene_goto` | Switches scene, swipe or programmatic; the owner picks the transition. The panel calls it from a system-scene pin tap. |
| `scene_changed` | The panel reports every committed scene change here, swipe included. The owner keeps its scene record. |
| `stop_tool` | Stops one running tool from the system scene. `ESP_ERR_INVALID_STATE` when it is not running; UART always refuses. |

The highlighted settings are always those from `status`, so a change that failed is
seen as no change. Each press reads `status` again and changes one setting of what is in
force. Earlier presses not yet in force are included too, for 5 s after the last one, so
quick presses do not undo each other.

A request holds all four settings as they were at the press, and `apply` may carry it out
later. A change made elsewhere before the press is kept, but one made while the request
waits is reverted, also if it is to another setting. In this application that is usually an
instant. A Break and output still being sent can stretch it to about 2.5 s, and a second
request behind a first one waits about twice that. If a setting is changed and changed back
before the first change is in force, the next quick press on another setting can bring the
first change back.

## Behaviour

- Every 50 ms up to 128 record entries go through `app_text` to 14 rows of 41
  columns. Only elements that changed are sent to GSP.
- Pause stops reading; recording goes on. Resume continues at the same place.
- `GAP` shows `earlier output was dropped`. `CLEARED` empties the view, also when
  nothing has been recorded since. Events are shown as notices, cut to the row.
- More than 256 KiB behind, the view jumps to an entry at least 8 KiB before the newest
  one and shows `skipped to recent output`. Entries can only be read from positions
  seen before, so the panel remembers a few of the newest ones, also while paused.
- Fast output pushes notices off the screen, so both messages, like `Busy: not
  sent`, also take the place of the line below the title for 2 s. That time counts only
  while the output view is open. `Busy: not sent` waits for a loss message to end, and is
  dropped when another view is opened.
- `data lost N times` counts occurrences: the hardware does not count bytes.
- The RX dot is lit if bytes arrived since the previous status, also while other
  views are open.
- A QR code, address, password or PIN is shown only while its network is up. A new QR
  image is made only when its text changes, and stays hidden until GSP has decoded
  it. It is 259 x 259 pixels, black on white, with a margin of at least 4 modules.
- The fonts hold printable ASCII. Other characters, for example in network names,
  show as `?`; the QR code has the real name.
- `Use own network` is offered on the saved network and `Retry Wi-Fi` on the own one, in
  the same place. Neither works for 1 s after the network has changed, so that a double tap
  does not undo itself.
- The own network says `Chosen instead of saved Wi-Fi` if `own_chosen` is set. Otherwise it
  says `No saved Wi-Fi reached`, because the status does not tell whether one is saved.
- The AI button toggles the chrome between the two confirmed states: the status strip
  visible with the soft-key row hidden (the boot default), or the strip hidden with the
  keys visible. A long press goes to the UART scene and never changes the chrome state;
  double press is unused. The state lives in RAM only and resets at reboot. The system
  scene has no soft-key row, so there the keys state hides the strip and shows nothing
  in its place.

## System scene

The system scene replaces the stage-1 Connection and Wiring views: network state,
QR and PIN, the wiring table, the running-tool list with stop buttons and the
suite info. It is shown on boot together with the UART scene; the status strip
is visible on boot as well.

The wiring table has 40 cells, two rows per header. H1 and H2 are both 2x10P
2.54 mm: odd positions 1..19 on the top row, even 2..20 on the bottom row, pin 1
top-left, and H1 is drawn rotated 180 degrees. A cell's pin callback arg is
`header * 32 + position`.

Cell colors come from the arbiter snapshot and are pre-converted to RGB565 in C:
pins of a running tool are accent (`#FF7A3D`), pins held by another tool are
warning (`#F2C94C`), idle instrument pins are outlined, and unused or
codec-muxed pins are dim. Power pins are dashed in the design; GSP has no
dashed outline, so they are approximated with the dim color. A tool whose grant
is degraded renders `owned by <tool>` on the held pins and recovers its authored
label when the holder stops.

Tapping a lit instrument pin calls `scene_goto` for the owning tool's scene: the
running snapshot's holder first, then a static fallback map (GPIO 10/11 UART,
0/1 I2C, 19/48/53/55 SPI). Only the UART and system scenes exist so far, so
taps on pins of the other tools do nothing yet.

A stop button stops exactly its own tool through `stop_tool`; slots beyond the
four run rows are ignored, and the UART always refuses.

## Scenes and fonts

The bundle is a multi-scene JSON authored by hand: `ui/uart.json` and
`ui/system.json`, both with `"swipe": true`, packed in scene order (UART 0,
system 1). Tool scenes append in the order of `app_panel_scene_t`; the system
scene stays last. Bindings and the bundle are generated by the build.

The bundle is deployable, not embedded in the app binary: the build packs the
scenes into `build/ui_apps.bin`, delivered on the device's `ui_apps` partition
and opened at runtime. Scene JSON changes therefore reach the board only
through `iris system-update`; `iris app-update` writes the app partition alone
and leaves the old bundle on the device.

Scenes switch by native horizontal swipe with the default transition; a swipe
never changes run state. Every committed change, swipe or programmatic, is
reported to the `scene_changed` port, and the current scene index is in the
status snapshot. Programmatic switches go through the `scene_goto` port.
Leaving a scene scrubs the labels that carried credentials or tool text, so a
bind reused by the next scene never shows the previous scene's leftovers.

Reflow check outcome: hiding a component with `esp_gsp_component_set_visible()`
does not reflow the layout. The strip and the soft keys are therefore floating
overlays over a full-height scene body, and the layout does not rely on reflow.

The strip's run marker (`runmk`) is hidden by default in every scene, including
UART: the panel never drives it, and it hides with the strip container in the
keys state. It was previously authored visible in UART, which lit a second
orange marker beside `dot_0` — the "two dots lit" bug — and the fix hides it
in `ui/uart.json`.

The strip is one bound container (`strip`, a visibility bind) in both scenes, so a
single `esp_gsp_set_visible()` toggles the whole strip. The panel drives that
container and the `softkeys` container from the chrome state; hiding either does not
reflow the scene body, as above.

Fonts are DejaVu Sans Mono and DejaVu Sans Condensed, license in
`ui/fonts/LICENSE`. Soft-key fonts scale with the label length. Keep text and
keys clear of the display's 60-pixel corners.

## Simulator

```sh
python3 mosaico.py project sim --project projects/Mosaico-bench --interactive
```

`host/` holds a pretend device: a boot log, a prompt that answers Enter and Ctrl-C, and
a network that starts as the device's own. Retry Wi-Fi joins the saved one, which is
lost after 30 s. Environment variables select other situations:

| Variable | Effect |
| --- | --- |
| `BENCH_SIM_FLOOD=1` | 90 KB/s of lines that start with their position in the stream |
| `BENCH_SIM_BUSY=1` | Sends and settings changes are refused |
| `BENCH_SIM_LOSSES=N` | Reports N receive losses |
| `BENCH_SIM_NET=S` | Stays in state S until `Retry Wi-Fi` or `Use own network`: `starting`, `joining`, `joined`, `retrying`, `own`, `failed` |
| `BENCH_SIM_RING_KB=N` | Size of the record, 1024 by default |
| `BENCH_SIM_TOOLS=L` | Comma-separated `name:mode` grants started at boot, e.g. `i2c:run,adc:degraded`. `degraded` starts the SPI holding the ADC's optional pins first; the UART always runs and is refused here |
| `BENCH_SIM_BUTTON=S` | Scripts the AI button, posting the mapped event once per second from the first second on: `short` toggles the chrome, `long` goes to the UART scene |

The simulator does not show device timing, touch accuracy or real legibility.
