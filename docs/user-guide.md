# User guide

The bench companion turns an ESP-Mosaico into a serial adapter with a memory. It records
what a target board prints on its serial console, from the moment the Mosaico starts,
and shows it on its own screen and on a web page. From the page you can type into the
target from a laptop or a phone, with nothing to install.

> **This firmware has not been run on hardware yet.** Everything here comes from the
> code, tests on a PC and Espressif's documents. Do section 0 of the
> [hardware acceptance checklist](hardware-acceptance.md) before you connect any wire.

## What you need

- An ESP-Mosaico with this firmware, powered over USB-C.
- A target board with a **3.3 V** serial console and **its own power supply**.
- Three jumper wires, and if possible a resistor of about 1 kΩ.

**3.3 V only.** Signals of 5 V can damage the Mosaico, and a 1.8 V target can be damaged
by it. Use a level shifter for either, and never connect an RS-232 port directly.

## Wiring

The header is on the right side of the case. The `Wiring` view on the screen shows the
position of the holes.

| Mosaico | Header pin | Target |
| --- | --- | --- |
| GND | 20 | GND |
| GPIO10, sends | 8 | RX |
| GPIO11, receives | 6 | TX |

Leave everything else unconnected, above all 3V, 5V, IN and the holes marked UART. The
Mosaico does not power the target, and the target must not power the Mosaico.

The hole positions on the screen were derived from documents. Section 0 of the checklist
confirms them with a meter. A V1.0 board has its own Espressif guide, to be compared first.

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
sent before the Mosaico was running is not recorded.

## The screen

| View | What it does |
| --- | --- |
| Output | The latest output, 41 columns by 14 rows. `Pause` freezes the view, not the recording. `Enter` and `Ctrl-C` are sent to the target. |
| Serial | Baud rate, data bits, parity and stop bits. A press applies at once. |
| Connect | How to open the web page, with QR codes, address and PIN. |
| Wiring | The three connections. |

`Settings` opens the last three, and `Output` goes back. The line under the title shows
how much was received and whether data was lost.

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

- **Key** mode sends every key as you type. **Line** mode sends a line when you press Enter
  or `Send`, which suits a phone. `Ctrl-C`, `Esc` and `Tab` have buttons.
- **Break** holds the line low for 250 ms, for example for Linux SysRq.
- **Settings** has the serial settings, including other baud rates, what Enter sends, local
  echo, arrival times and the downloads. Serial settings apply to every viewer. What was
  typed before a change is sent first, for up to a second; at a very low baud rate the rest
  leaves with the new settings.
- **Clear** erases the recording on the Mosaico for every viewer.
- Up to 4 pages can be open, and all of them can type.
- Reloading the page brings back the recorded output. Nothing is typed into the target by
  opening or reloading it.
- After a lost connection the page reconnects and continues where it stopped. Text typed
  meanwhile is not sent. After a restart of the Mosaico it asks for the new PIN.

**Download text** is the whole recording, with an arrival time on each line, and says where
output is missing. **Download raw** is only what was received from the target. When the
recording is nearly full, raw leaves out the oldest part, up to 768 KiB of the memory, so that
new output does not overtake the download. If that happens all the same, or somebody clears the
recording meanwhile, the page says that the download was interrupted: try again.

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

## Limits of the recording

- It is kept in memory and is **lost when the Mosaico restarts** or loses power.
- It has room for 4 MiB, or 2 MiB if less memory is free. Then the oldest output is dropped.
  Many small pieces need more room than their text. At a steady 921600 baud, 4 MiB last
  well under a minute; an ordinary boot log fits many times.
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
The PIN only keeps out those who merely open the address.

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
