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
    .apply = apply, .retry_wifi = retry_wifi, .qr = qr,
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
| `retry_wifi` | Asks for the saved network again. |
| `use_own_network` | Asks to leave the saved network for the device's own one. |
| `qr` | Encodes text without a margin, one byte per module, up to 57 x 57 modules. |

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

## Scene and fonts

`ui/main.json` is authored by hand; bindings and the bundle are generated by the
build. Fonts are DejaVu Sans Mono and DejaVu Sans Condensed, license in
`ui/fonts/LICENSE`. All four views are containers of one scene. Keep text and keys
clear of the display's 60-pixel corners.

## Simulator

```sh
python3 mosaico.py project sim --project projects/bench_companion --interactive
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

The simulator does not show device timing, touch accuracy or real legibility.
