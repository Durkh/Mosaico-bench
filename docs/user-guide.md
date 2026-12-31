# User guide

The bench companion turns an ESP-Mosaico into a bench instrument set: a serial adapter
with a memory, plus four measurement tools — an I2C scan and communication tool, a SPI
flash tester, an ADC voltmeter with capture, and a signal tool (PWM generator,
frequency counter and pattern playback). It records what a target board prints on its
serial console, from the moment the Mosaico starts, and shows it on its own screen and
on a web page. From the page you can type into the target and run the tools, with
nothing to install.

> **The measurement tools have not been run on hardware yet.** The serial adapter part
> was checked on a real board in December 2026 — sections 0 and 1 of the
> [hardware acceptance checklist](hardware-acceptance.md) pass, the rest is in
> progress. Everything about the tools comes from the code, tests on a PC, the
> simulator and Espressif's documents. Do section 0 of the checklist before you
> connect any wire, and section 7 before you trust a tool reading.

## What you need

- An ESP-Mosaico with this firmware, powered over USB-C.
- A target board with a **3.3 V** serial console and **its own power supply**.
- Three jumper wires, and if possible a resistor of about 1 kΩ.
- For the tools: an I2C module (an EEPROM or a sensor), a SPI NOR flash board, a
  resistor divider and a reference for the ADC, and a scope or frequency counter for
  the signal tool. Section 7 of the checklist lists them.

**3.3 V only.** Signals of 5 V can damage the Mosaico, and a 1.8 V target can be damaged
by it. Use a level shifter for either, and never connect an RS-232 port directly. The
same rule covers every tool pin.

## Wiring

The header is on the right side of the case (**H1**); a second header (**H2**) is on
the left, the SPI wiring side. The `Wiring` view on the screen (System scene) shows
the position of every hole and which tool runs on which pin. The table below lists the
tool pins; every other hole stays unconnected, above all 3V, 5V and IN.

| Mosaico | Hole | GPIO | Tool |
| --- | --- | --- | --- |
| GND | H1 20 or H2 20 | — | the common ground of every connection |
| UART TX, sends | H1 8 | 10 | serial adapter, to the target's RX |
| UART RX, receives | H1 6 | 11 | serial adapter, from the target's TX |
| I2C SDA | H1 16 or H2 16 | 0 | I2C |
| I2C SCL | H1 14 or H2 14 | 1 | I2C |
| SPI CLK | H2 1 | 55 | SPI flash |
| SPI MOSI | H2 2 | 53 | SPI flash; also ADC channel 3, optional |
| SPI MISO | H2 3 | 19 | SPI flash |
| SPI CS | H2 4 | 48 | SPI flash; also ADC channel 2, optional |
| ADC ch0 | H1 2 | 46 | ADC, always on |
| ADC ch1 | H1 4 | 47 | ADC, always on |
| PWM out | H1 11 | 38 | signal tool: PWM, frequency counter, pattern |

Leave the codec holes (H1 1, 3, 5, 7, 9), the console UART (H1 13, 15), SEL (H1 10,
H2 10), the DAC (H2 12), the USB holes (H2 13, 15) and the holes marked LA (H2 5–9
and 11 — a logic analyzer of a later stage, not built yet) alone. The Mosaico does not
power the boards you connect, and they must not power the Mosaico.

The hole positions on the screen were derived from documents. Section 0 of the
checklist confirms the header with a meter; section 7.1 confirms the tool pins. A V1.0
board has its own Espressif guide, to be compared first.

### Serial adapter

| Mosaico | Header pin | Target |
| --- | --- | --- |
| GND | 20 | GND |
| GPIO10, sends | 8 | RX |
| GPIO11, receives | 6 | TX |

### I2C

The module's VCC to 3.3 V, GND to hole 20, SDA to hole 16 and SCL to hole 14 (either
header carries both). The Mosaico enables its internal pull-ups; a module whose board
has none may still need external 4.7 kΩ resistors from SDA and SCL to 3.3 V — the
wiring help on the scene and the page says so. The scan covers addresses 0x03–0x77;
slot EEPROMs (AT24C02) may appear at 0x50–0x57.

### SPI flash

The flash board on H2: hole 1 CLK, hole 2 MOSI, hole 3 MISO, hole 4 CS, plus VCC and
GND. Keep the wires short — the bench wiring is rated to 10 MHz, and the tool's 40
MHz setting carries a wiring warning for a reason. CS is held by the Mosaico as a
plain GPIO; nothing else may drive it.

### ADC

A divider from a stable reference to hole 2 (channel 0) and hole 4 (channel 1). Keep
the source impedance low — the SAR wants a stiff drive — and keep the input at or
below 2.0 V for readings the tool can stand behind; never exceed 3.3 V on any ADC pin.
A floating pin reads noise, so connect unused channels to a known level. Channels 2
and 3 (H2 holes 4 and 2) are optional and off by default: they share the pins with
the SPI flash tool, and channel 3 is GPIO53, an ADC2 input that interferes with the
always-on Wi-Fi — the tool never enables it by default and it yields to SPI.

### Signal tool

GPIO38 (H1 hole 11) is the single output pin, and the frequency counter measures the
same pin. The counter input is 3.3 V logic; never exceed 3.3 V, and keep leads short
above 1 MHz. A floating input reads "no signal" rather than hanging.

### An unpowered target

GPIO10 rests at 3.3 V whenever the Mosaico runs. Connected to a target without power, it
pushes current into the target's RX pin. That can keep the target partly powered, so that it
does not start cleanly, and can damage it over time. Therefore:

- **Connect the wire from GPIO10 last, with the target already on.** Reading a boot log needs
  only GND and the target's TX. Add the third wire when you want to type.
- Take it off before you switch the target off, and leave it off until the target is on again.
- About 1 kΩ in series with that wire limits the current and does not disturb common baud
  rates. It does not replace the other points.

## Start order

1. With both boards off, connect GND, then the target's TX to GPIO11.
2. Start the Mosaico and wait for the output view.
3. Set the baud rate if it is not 115200 8N1. The settings are kept.
4. Power the target.
5. To type, connect GPIO10 to the target's RX.

To stop a bootloader, connect GPIO10 while the target is on, then restart the target without
cutting its power: with its reset button or a command such as `reboot`.

Recording starts before the screen and Wi-Fi do, and needs no browser. Whatever the target
sent before the Mosaico was running is not recorded. The tools are started and stopped
from their own scene or from the page's tool view, whenever you want them; the
recording goes on throughout.

## The screen

The screen has six scenes, which you swipe between: **UART** (the serial adapter),
**I2C**, **SPI**, **ADC** and **PWM** (the tools), and **System** (status, the wiring
grid and the Wi-Fi buttons). On the System scene, tapping a lit pin jumps to its tool
scene.

The AI button runs the chrome and the scene shortcuts: a **short press** flips between
the two chrome states — the status strip visible with the soft keys hidden, and the
reverse — and a **long press** returns to the UART scene without changing the chrome.
Holding the AI button while powering on enters Vibe Mode (below).

| View | What it does |
| --- | --- |
| Output | The latest output, 41 columns by 14 rows. `Pause` freezes the view, not the recording. `Enter` and `Ctrl-C` are sent to the target. |
| Serial | Baud rate, data bits, parity and stop bits. A press applies at once. |
| Connect | How to open the web page, with QR codes, address and PIN. |
| Wiring | The connections and the pin grid. |

`Settings` opens the last three, and `Output` goes back. The line under the title shows
how much was received and whether data was lost.

Each tool scene has its own controls — a `Start-Stop` key, the tool's readings and a
`Wiring` help page — and shows the tool's pins and state. A tool that cannot get all
its pins says so on the scene (the ADC running against the SPI tool runs *degraded*:
see [Concurrency](#concurrency-and-pin-sharing)).

## Opening the page

**On your own Wi-Fi.** If a network was saved in Vibe Mode, the Mosaico joins it.
`Connect` then shows one QR code, which opens the page and enters the PIN. By hand, open
the address shown, starting with `http://`, and type the PIN.

To save a network, enter Vibe Mode: hold the AI button while you power the Mosaico on.
Use its Wi-Fi settings, then restart.

**On the Mosaico's network.** Without a saved network, or if it is not reached in 15
seconds, the Mosaico starts its own, named `Mosaico-` and four characters.

1. Scan the first code to join it, or type the password shown.
2. Press `2. Open page` and scan the second code, or open `http://192.168.4.1` and type
   the PIN.

This network has no internet access. A phone may ask whether to stay connected: stay.

**If the network is joined but the page does not open.** Guest networks often keep their
devices apart, and your computer may be on another network. Press `Use own network`, at the
top right of `Connect`. The Mosaico leaves the saved network and starts its own, and stays
there until you press `Retry Wi-Fi` or restart it. After a restart it joins the saved network
again.

If a joined network is lost, the Mosaico tries for 30 seconds and then starts its own. It
does not go back by itself: press `Retry Wi-Fi`. Either button disconnects whoever uses the
page. Recording goes on throughout. Just after a change of network the buttons do not react
for a second, so that a double tap does not undo itself.

The PIN is new at every start of the Mosaico. Five wrong PINs lock the login for 30 seconds.

## The page

The page keeps the stage-1 terminal and adds a **tool rail** on the left: UART, I2C,
SPI, ADC and PWM. The UART view is the terminal below; each tool's view has the tool's
controls and its live state (running, pins, degraded).

- **Key** mode sends every key as you type. **Line** mode sends a line when you press Enter
  or `Send`, which suits a phone. `Ctrl-C`, `Esc` and `Tab` have buttons.
- **Break** holds the line low for 250 ms, for example for Linux SysRq.
- **Settings** has the serial settings, including other baud rates, what Enter sends, local
  echo, arrival times and the downloads. Serial settings apply to every viewer. What was
  typed before a change is sent first, for up to a second; at a very low baud rate the rest
  leaves with the new settings.
- **Clear** erases the recording on the Mosaico for every viewer.
- Up to 4 pages can be open, and all of them can type and run tools.
- Reloading the page brings back the recorded output. Nothing is typed into the target by
  opening or reloading it.
- After a lost connection the page reconnects and continues where it stopped. Text typed
  meanwhile is not sent. After a restart of the Mosaico it asks for the new PIN.

**Download text** is the whole recording, with an arrival time on each line, and says where
output is missing; a tool record renders as one stamped line of its own. **Download raw**
is only what was received from the target. **Download CSV** (`mosaico-record.csv`) appears
once an ADC capture exists: a finished capture becomes comment lines with the rate and
the trigger, then one row per sample with the **0-based row index first** — the row is
n · 1e6/rate_hz microseconds into the capture — and every other entry a comment, so a
hole in the data stays visible. A long capture, recorded as several slices, downloads as
one table: the comment lines once and the row indices continuous across the slices.
When the recording is nearly full, raw leaves out the
oldest part, up to 768 KiB of the memory, so that new output does not overtake the
download. If that happens all the same, or somebody clears the recording meanwhile, the
page says that the download was interrupted: try again.

### The I2C view

Scan the bus (addresses 0x03–0x77), then read and write a found or typed address:
plain reads and writes, and register reads and writes with the device's address width.
The bus rate is 100 kHz by default, 400 kHz at most; a change applies to the next
transfer. Every transfer is recorded and shows in the text download.

### The SPI view

Read the JEDEC ID, read, program a page, erase a sector, verify, or erase the whole
chip — the chip erase asks for a confirmation first, and refuses without it. Program
never erases first: writing over set bits needs a sector erase before it. The bus
clock is 10 MHz by default; 40 MHz works but carries a wiring warning, because the
bench wiring is rated to 10 MHz. Every op is recorded, a driver error or a verify
mismatch included.

### The ADC view

A live voltmeter on the channels you enable, 1–200 samples per second (10 by
default) with 1/4/16/64-conversion averaging, and a triggered capture: choose the
channel, the trigger edge and level, and the pre/post window. The capture rate is
10 kHz by default and the view caps it at 80 kS/s. When the capture finishes it is
plotted on the page and recorded; the CSV download then appears. **The millivolts are
the documented model, not calibrated silicon** — the view says `calibrated` is false —
so treat them as indicative and the recorded raw counts as exact.

### The PWM view

One pin, three exclusive modes. **PWM**: 1 Hz–100 kHz, duty 0–100 % in 0.1 % steps
(above 78.4 kHz the step is 0.2 % — the LEDC divider cannot do finer there).
**Frequency counter**: about 1 Hz–5 MHz on the same pin, with a stability indicator.
**Pattern**: 1–256 runs of a level and a microsecond duration, repeated at 1 Hz–10
kHz; patterns load from the web editor. Every output start and stop is recorded.

### When scrolling in less overwrites text

The browser fits the terminal to its window. The serial link does not tell Linux when
that size changes. Exit the pager and run `stty size` on the target to see the rows and
columns Linux expects. To measure the browser grid from a Bash-capable target, keep
only that viewer open and run this at the shell prompt.

```bash
bash -c 'printf "\0337\033[999;999H\033[6n\0338"; IFS=";" read -rs -t 2 -d R rows cols && echo "${rows:2} $cols"'
```

If it prints two numbers, use them in order. For example, for `52 218`, run
`stty rows 52 cols 218` and reopen the pager. Repeat after resizing the window.
All viewers share the target's terminal size, so choose the window where you use
full-screen programs.

## Concurrency and pin sharing

The tools share the header through a pin arbiter. The UART always holds GPIO10/11;
each tool takes its pins when it starts and releases them when it stops, and a start
that would take pins another running tool holds is refused or, for one case below,
asked about.

- **I2C** ({0, 1}), **SPI** ({55, 53, 19, 48}), **ADC** ({46, 47} required, {48, 53}
  optional) and **PWM** ({38}) do not overlap, so all four can run at once, beside
  the recording.
- The one overlap is the ADC's optional pins with SPI: **starting the SPI tool while
  the ADC runs asks for a confirmation** (GPIO48/53 are used by the ADC), and only
  the viewer that asked sees it. After you confirm, the SPI tool takes the pins and
  the ADC turns **degraded**: it keeps channels 0 and 1 and loses 2 and 3, and both
  the page and the scene show it. Starting the ADC against a running SPI is not a
  conflict — it simply starts degraded.
- Stopping the SPI tool gives the pins back: the degraded ADC takes them again and
  the mark clears.
- A tool that fails to start logs the reason and leaves the rest of the device up;
  the page says which tool refused.

## Limits of the recording

- It is kept in memory and is **lost when the Mosaico restarts** or loses power.
- It has room for 4 MiB, or 2 MiB if less memory is free. The UART output and the tool
  records share it; then the oldest entries are dropped.
  Many small pieces need more room than their text. At a steady 921600 baud, 4 MiB last
  well under a minute; an ordinary boot log fits many times. Tool records are small
  (an op header plus its data), so a busy session of tool commands costs little.
- A finished ADC capture also lives in its own PSRAM window (256 KiB) until the next
  capture replaces it; the record holds the same samples.
- The terminal on the page keeps 20,000 lines. `Download text` has all that is still
  recorded.
- What you type is recorded only if the target echoes it.

**`data lost N times` counts occurrences, not bytes.** The hardware reports that it could
not keep up, not how much it missed. One long problem can count more than once, and a
wrong baud rate can raise the number although nothing was lost.

`line errors` usually mean a wrong baud rate or a loose wire.

## Who can see what

The page uses **HTTP without encryption**. Someone on the same network who can capture
the traffic can read all output and everything you type, **including passwords typed into
the target**, and can also capture the PIN or the session and then type into the target.
The PIN only keeps out those who merely open the address. The tool commands and their
results are on the same unencrypted channel.

- Prefer the Mosaico's own network, or one whose users you trust. Never forward its port
  to the internet.
- Anyone who can see the `Connect` view can get in.
- Any device on the same network can keep the login locked by entering wrong PINs again and
  again. Pages that are already open go on working. The Mosaico's own network avoids this.
- The Mosaico's own network keeps its password across restarts.

## If something is wrong

| You see | Try |
| --- | --- |
| No output, RX dot dark | Is the target's TX on GPIO11? Is GND connected? Is the target on? |
| Garbage or line errors | Another baud rate, then the GND wire |
| Output but no reaction to typing | Target RX on GPIO10? Is its console waiting for input? |
| `break received` again and again | The target is off or its TX is held low |
| `serial port failed to start` | Restart the Mosaico |
| The page does not open | Same network? Does the address start with `http://`? If so, press `Use own network` on `Connect` and join that. |
| `Open the address shown on the Mosaico` | The address in the browser is an old one or a name. Type the one on `Connect`. |
| `Too many wrong PINs`, but you entered none | Another device on the network did. Press `Use own network` on `Connect`. |
| `No network` | `Retry Wi-Fi`. The screen keeps working without it. |
| A dark screen | The page may still work. Vibe Mode can still be entered with the AI button. |
| The I2C scan finds nothing | The module's VCC and GND? SDA and SCL the right way round? Its board has no pull-ups of its own? |
| The SPI verify fails | Shorter wires, the 10 MHz clock, CS on H2 hole 4. A verify mismatch after a program usually means the sector was not erased first. |
| The ADC reads noise on a channel | The pin floats: connect it to a known level. Channel 3 with Wi-Fi on? It is ADC2 and interferes; use 46, 47 or 48. |
| The ADC reads a wrong but steady voltage | The documented model is not calibrated silicon; compare with a meter and note the deviation (acceptance 7.4). |
| The PWM has no output | Is a mode other than PWM selected? The modes are exclusive; starting one stops the others. |
| The ADC shows degraded | Expected while the SPI tool runs: it lost the optional pins 48/53. Stop the SPI tool to give them back. |
