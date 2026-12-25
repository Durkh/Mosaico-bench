# Hardware acceptance

**Sections 0 and 1 are complete. Section 2 is partially tested (2026-12-25).** What has been checked on a PC is described in
the component READMEs.

The checks are ordered so that a mistake costs little: first a meter, then the bare board,
one wire, a real target, and load last. Go in order. If one fails, stop and note what
happened; later sections assume that the earlier ones passed.

**Do not connect any wire to the header until all of section 0 has passed.** The hole
positions on the `Wiring` view were derived from documents, not from a board.

## How to use it

- An agent loads the skill `mosaico-device-operations` first and follows its rules on
  ownership and evidence. Steps that need hands, eyes or a meter are for the user.
- Run commands from the workspace root. Use only `python3 mosaico.py` to reach the
  Mosaico, never `idf.py flash` or `esptool`.
- Replace `not run` with `pass` or `fail`, the date and a short note. Log files and
  screenshots go to `.codex-runs/acceptance/`, which git ignores.
- Never put the PIN, a Wi-Fi password or a screenshot of the `Connect` view in the
  evidence.

```sh
export IDF_PATH=~/esp/esp-idf-7b9cc1a
P=projects/bench_companion
A=$P/.codex-runs/acceptance
mkdir -p $A
# Error and warning lines of ESP-IDF, with or without a colour code in front.
ERRORS=$'^(\033\\[[0-9;]*m)*E \\('
WARNINGS=$'^(\033\\[[0-9;]*m)*W \\('
```

These lines need bash or zsh. A `grep` that finds nothing prints nothing. The saved logs
come from the PC's history and can hold **earlier starts and Vibe Mode** as well. The number
in brackets is the time since the start in milliseconds: where it falls back, a new start
begins, and only the last one counts. The history returns the last 3000 records, so a long
run can push older lines out.

| Record here | Value |
| --- | --- |
| Date, person | |
| Board revision (0.1) | V1.2 |
| Device ID | `4553502d4952495301001c2904d0f84e` |
| Application commit | 7450729, plus uncommitted PIN layout fix after reinstall |
| Target board or USB serial adapter | Banana Pi M5 (CON2, 115200 baud planned) and 3.3 V USB serial adapter available |

Needed: a multimeter, resistors of 10 kΩ and 1 kΩ, three jumper wires, a USB-C data cable, a phone, a
self-powered target with a 3.3 V console, and for section 5 a USB serial adapter with
3.3 V signals.

---

## 0. Before any wiring

For probing, put a jumper wire into one hole and touch its other end with the meter. Bare
probes in the header can bridge neighbours: GND is next to 5V and 3V.

Expected positions, looking at the right side of the case with its top edge up. The right
column, top to bottom: **GND (20)**, 5V (18), 0 (16), 1 (14), 5 (12), 39 (10), **10 (8)**,
**11 (6)**, 47 (4), 46 (2). The left column starts with 3V (19) and IN (17).

### 0.1 Board revision

- **Purpose:** the pin table used is the one for V1.2.
- **Do:** read the revision printed on the mainboard, if it can be seen without force.
  Compare the header table (H1) with pins 6, 8, 18, 19 and 20 in Espressif's guide:
  [V1.2](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s31/esp-mosaico/user_guide.html),
  [V1.0](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s31/esp-mosaico/user_guide_v1.0.html).
  After 1.3 confirm it with the log line `Hardware version: v1.x`.
- **Expected:** V1.2 or V1.0, and in its own guide pin 6 is GPIO11, 8 is GPIO10, 20 is GND.
  With another table, stop: the firmware and the `Wiring` view must change first.
- **Result:** pass, 2026-12-25. User confirmed V1.2, matching first-start.log. Espressif H1 table confirms 6 GPIO11, 8 GPIO10, 18 5V_OUT, 19 VCC_3V3 and 20 GND.

### 0.2 Ground, unpowered

- **Purpose:** find GND without risk, and which way round the header is.
- **Setup:** USB unplugged, Mosaico off, nothing in the header. If a battery is fitted,
  the board must be switched off.
- **Do:** measure continuity between the metal shell of the USB-C socket and the hole
  expected to be GND, then its neighbours below (5V) and beside it (3V).
- **Expected:** GND has continuity. The other two do not; a short beep while a capacitor
  charges is normal.
- **Result:** pass, 2026-12-25. Board off, battery connected. User measured 0 V and sustained continuity from pin 20 to the USB-C shell, with no continuity at pins 18 or 19.

### 0.3 Supply pins, powered

- **Purpose:** confirm the orientation by the two pins that must stay unconnected.
- **Setup:** Mosaico powered over USB-C. Black probe on the USB-C shell.
- **Do:** measure DC voltage at GND, then at 5V (18) and 3V (19), one at a time.
- **Expected:** 0 V at GND, about 5 V at pin 18, about 3.3 V at pin 19. The firmware can
  switch these supplies: if both are 0 V, repeat after 1.3. Any other pattern means that
  the drawing is wrong: stop.
- **Result:** pass, 2026-12-25. User measured 5 V on pin 18 (below top-right pin 20) and 3.3 V on pin 19 (left of pin 20) powered on. Orientation matches H1. User confirmed 0 V from pin 20 to the USB-C shell on battery power with USB unplugged.

### 0.4 GPIO10 and GPIO11 (after section 1)

- **Purpose:** tell the two signals from their neighbours and from each other.
- **Setup:** this firmware runs, no target. Output view on the screen. Web page open
  (2.4 or 2.5). Connect only through the 10 kΩ resistor in this check, never directly.
- **Do and expect:**
  1. Expected GPIO10, voltage to GND: steady 3.3 V. With 10 kΩ from it to GND: still above
     3 V, because it is driven.
  2. Press `Break` on the page while measuring GPIO10: it drops for a quarter of a second.
     No other hole does.
  3. Expected GPIO11, voltage to GND: about 3.3 V. With 10 kΩ from it to GND: well below
     1 V, because it is only pulled up. **The output view shows `break received`.** No other
     hole causes that.
- **Result:** pass, 2026-12-25. User measured 3.3 V on pin 8 relative to pin 20 unloaded and 3.28 V with 10 kΩ to pin 20. User confirmed a brief dip on Break and return to 3.28 V. Pin 6 measured approximately 3.3 V unloaded and 0.7 V with 10 kΩ to pin 20. User confirmed only pin 8 dipped during Break and only pin 6 triggered `break received` on Output.

**Gate: 0.1 to 0.4 all passed, so wires may be connected:** pass, 2026-12-25. H1 orientation and UART pins verified.

---

## 1. Installation

### 1.1 State before any change

```sh
python3 mosaico.py doctor
python3 mosaico.py iris status --all --json
python3 mosaico.py iris list --details --json --project $P
```

- **Expected:** `doctor` finds no blocking problem, no other project owns the device, and
  exactly one device is listed. If another client owns it, coordinate; do not stop its
  Gateway. Note the Device ID.
- **Result:** pass, 2026-12-25. `doctor` ready, one device, no other owner.

### 1.2 Base firmware, only if needed

- **Purpose:** provision a blank, unverified or unreachable board. Skip this if 1.1 shows a
  reachable device with working Vibe Mode.

```sh
python3 mosaico.py recover --project $P
```

- **Expected:** it ends with Vibe Mode verified. Hold the BOOT button only if the command
  asks for it. An offline device alone is no reason to run it: check cable and ownership.
- **Result:** not needed, 2026-12-25. Vibe Mode 0.5.1 was running and reachable.

### 1.3 Install

```sh
python3 mosaico.py iris system-update --project $P
python3 mosaico.py iris device-status --json --project $P | tee $A/status.json
python3 mosaico.py iris logs --snapshot --project $P > $A/first-start.log
wc -l $A/first-start.log
grep -anE "$ERRORS" $A/first-start.log
grep -anE "$WARNINGS" $A/first-start.log
grep -aniE "hardware version" $A/first-start.log
grep -anE "bench_companion:|app_[a-z]+:|panel_ports:" $A/first-start.log
```

- **Expected:** the same Device ID as before with a new Boot ID, the application healthy.
  The log is not empty. For this start it has `recording into 4096 KiB`,
  `Hardware version: v1.x`, `started; free memory` and **no error line**. Explain each warning
  in the note. The log holds no PIN and no password.
- **If an early line is missing:** that alone is inconclusive. The device keeps 16 KiB of log
  until USB is connected and then drops the oldest. Run
  `python3 mosaico.py iris restart --project $P` with USB connected and save the log again. If
  it is still missing, confirm otherwise: the page or the screen shows received data only if
  the record exists, a picture on the screen means that the hardware version was accepted, and
  more than 4 MiB of free PSRAM in `iris memory` means that the 4 MiB recording had room.
- **Note:** if the display reports `Unsupported hardware version`, the screen stays dark
  while recording and the page should still work.
- **Result:** pass with one explained error line, 2026-12-25. Same Device ID, new Boot ID, project
  `bench_companion`, no crash. The log has `recording into 4096 KiB`, `Hardware version: v1.2`
  and `joined the saved network`. No line mentions a PIN or a password.
  - Error: `gpio_install_isr_service(568): GPIO isr service already installed`. The display and
    touch libraries both install it, and both accept this answer. By the order of the log it is
    the touch library; that touch works is for 2.1 to show.
  - Warnings of this start: no USB qualifier descriptor, full RF calibration for lack of saved
    data, Wi-Fi power table and link details, and a display command replaced by the driver's own
    setup. The `present_te` warnings in the saved log are from Vibe Mode, before this start.

### 1.4 Free memory

- **Do:** note the free memory from `started; free memory`, then run
  `python3 mosaico.py iris memory --project $P`.
- **Expected:** at least 40 KiB of internal memory and 1 MiB of PSRAM free. No restarts.
- **Result:** pass, 2026-12-25. At start 63 KiB internal and 25463 KiB PSRAM free; when idle
  81935 B internal (least so far 33068 B) and 26072576 B PSRAM.
  - For 5.6: task 1 already has only 464 B of stack never used, below the limit of 512, and
    task 2 has 700 B. By their numbers they are probably ESP-IDF's two `ipc` tasks, with
    1024 B each; not confirmed.

---

## 2. The bare Mosaico

No wire in the header.

### 2.1 Screen and touch

- **Do:** open all four views, press every key, and look from a normal working distance.
- **Expected:** text is legible, nothing is cut by the round corners, and each press hits the
  key under the finger. Changing single rows leaves no shifted or torn lines, which would
  point to the alignment of partial updates. `Wiring` matches what section 0 found.
- **Result:** pass, 2026-12-25. User reported all four views looked and behaved correctly, including touch, display updates and Wiring pin positions.

### 2.2 Unconnected receiver

- **Purpose:** an open input must not fill the recording with noise.
- **Do:** leave the board alone for 10 minutes at 115200, then touch the case around the
  header.
- **Expected:** no data, no stream of `break received` or line errors. The page shows
  0 B received, or close to it.
- **Result:** pass, 2026-12-25. User confirmed 115200 baud and 1 B received both before and after 10 minutes idle. Touching the case near the empty header left the count unchanged with no new output.

### 2.3 First start of Wi-Fi

- **Purpose:** the firmware stops the Wi-Fi driver before first starting it, which has never
  been tried on a chip. If that call fails, the firmware logs `radio stop failed` and goes on.
- **Do:** open `Connect` after a start without a saved network, and after one with it.
- **Expected:** the own network or the saved one appears within 20 s, not `No network`.
- **If not:** save the log as in 1.3 and run
  `grep -anE "app_net:|wifi:|wifi_init:" $A/first-start.log`. The line
  that ends in `failed` names the step, in `components/app_net/app_net.c`.
- **Result:** partial, remaining Wi-Fi checks skipped, 2026-12-25. Saved Wi-Fi joined at 8.143 s and 8.321 s (first-start.log and pin-start.log). No radio stop failure in first-start.log. User saw Saved network on Connect. Startup without saved credentials skipped at user request.

### 2.4 Own network and both QR codes

- **Setup:** no saved network, or its access point out of reach.
- **Do:** scan the first code with a phone, join, press `2. Open page`, scan the second.
  Repeat by typing password, address and PIN on a laptop.
- **Expected:** both ways reach the terminal; the QR code needs no PIN typed. The network is
  WPA2 and named `Mosaico-XXXX`.
- **Result:** skipped, 2026-12-25. User requested skipping remaining Wi-Fi tests.

### 2.5 Saved network

- **Do:** save the network in Vibe Mode, on its screen or with the command below, which asks
  for the password. Then return to the application.

```sh
python3 mosaico.py iris test enter-recovery --project $P
python3 mosaico.py iris test recovery-wifi --ssid "NAME" --project $P
python3 mosaico.py iris run-app --project $P
```

- **Expected:** `Connect` shows `Saved network` and one code, which opens the page.
- **Result:** partial, remaining Wi-Fi checks skipped, 2026-12-25. User confirmed Saved network and one QR code on Connect. User scanned the code and the page opened without a prompt, as expected. Used the existing network. Re-saving credentials in Vibe Mode skipped to preserve the saved network.

### 2.6 Wrong password

- **Do:** save a wrong password as in 2.5, or change that of the access point; restart.
- **Expected:** after about 15 s the own network starts. Restore the password afterwards.
- **Result:** skipped, 2026-12-25. User requested skipping remaining Wi-Fi tests.

### 2.7 Lost access point

- **Do:** while joined, switch the access point off and on again within 30 s. Then switch it
  off for over a minute.
- **Expected:** the first time the Mosaico joins again and an open page continues by itself.
  The second time it starts its own network after about 30 s and stays there.
- **Result:** skipped, 2026-12-25. User requested skipping remaining Wi-Fi tests.

### 2.8 Retry Wi-Fi

- **Do:** from the own network press `Retry Wi-Fi`, once with the saved network in reach and
  once without.
- **Expected:** it joins, or is back on its own network after about 15 s.
- **Result:** skipped, 2026-12-25. User requested skipping remaining Wi-Fi tests.

### 2.9 Older access point

- **Do:** if one can be set to WPA only, join it. Otherwise mark this `not available`.
- **Expected:** it is joined.
- **Result:** skipped, 2026-12-25. User requested skipping remaining Wi-Fi tests.

### 2.10 PIN

- **Do:** enter five wrong PINs, then the right one at once and again after 30 s. Restart the
  Mosaico with the page open, using
  `python3 mosaico.py iris restart --project $P`.
- **Expected:** the login is locked for 30 s. After the restart the PIN on the screen is a new
  one and the page asks for it. Two restarts never show the same PIN.
- **Result:** pass, 2026-12-25. Manual address prompted for a PIN and login succeeded. Horizontal scrollbar on a portrait phone and 16:10 computer. Chromium reproduced overflow at 390 and 1440 px. The PIN input imposed a 382 px width. See pin-layout-20261225.log. CSS fix passed 13 host and 112 web tests, including both viewport checks. App-only reinstall succeeded 2026-12-25 (operation 34c34597-65a1-4ebf-8fdd-f71b46c98d7d). Same device through Vibe Mode, new app boot 3973455936488659969, ELF hash matched, zero crashes, saved network rejoined. See pin-install.json and pin-after.json. Desktop retest passed 2026-12-25. User confirmed no horizontal scrolling in the PIN dialog. Portrait phone retest passed 2026-12-25. User confirmed the PIN dialog fits without horizontal scrolling. User confirmed a countdown after five incorrect PIN attempts. User confirmed the correct PIN was blocked during the countdown and accepted after expiry. First restart verified on the same board, boot 15897378686851845802 to 14383403834543960053, normal app with zero crashes (pin-rotation1-after.json). User confirmed the browser prompted again, the PIN changed and login succeeded. Second restart verified on the same device, boot 4750936007400789577, normal app with zero crashes (pin-rotation2-after.json). User confirmed another PIN change and a fresh browser prompt.

### 2.11 Vibe Mode and back

```sh
python3 mosaico.py iris device-status --json --project $P
python3 mosaico.py iris test enter-recovery --project $P
python3 mosaico.py iris run-app --project $P
python3 mosaico.py iris device-status --json --project $P
```

- **Do:** also once by hand: power on with the AI button held, then restart without it.
- **Expected:** the same Device ID throughout, a new Boot ID each time, and the application
  healthy at the end. Serial settings and the own network's password are unchanged.
- **Result:** partial, 2026-12-25. User confirmed 115200 8N1 before the transition. CLI round trip succeeded on the same device. Boot IDs 4750936007400789577 → 3524329347659487021 (Vibe Mode) → 10446298689802623196 (Bench Companion), zero crashes. See vibe211-*.json. User confirmed 115200 8N1 after the CLI round trip. User confirmed manual AI-button entry. Live status verified Vibe Mode on the same device, boot 13553746780628589078, zero crashes (vibe211-manual-status.json). User confirmed normal manual startup. Same device, Bench Companion boot 17256689526474568869, zero crashes (vibe211-manual-return-status.json). User confirmed 115200 8N1 after manual return. Both boot and serial checks passed. Own-network password check skipped with Wi-Fi tests.

### 2.12 A joined network that is of no use

- **Purpose:** there is a way in when the page cannot be reached through the saved network.
- **Setup:** a guest network with client isolation (also called AP isolation), saved as in
  2.5. If there is none, use any saved network and leave the phone outside it.
- **Do:** wait for `Saved network` on `Connect` and try to open the page from a phone on that
  network. Then press `Use own network` with a quick double tap. Join the own network, open
  the page and wait 5 minutes with the saved network in reach. Press `Retry Wi-Fi`. Press
  `Use own network` once more and restart the Mosaico.
- **Expected:** with isolation the page does not open at first. After the double tap the own
  network comes up and stays, with `Chosen instead of saved Wi-Fi` below the title, and the page
  opens. `Retry Wi-Fi` joins the saved network again, and so does the restart.
- **Result:** skipped, 2026-12-25. User requested skipping remaining Wi-Fi tests.

---

## 3. Loopback

Only after the gate in section 0. Switch the Mosaico off, connect **GPIO10 (pin 8) to
GPIO11 (pin 6)** with one wire, and switch it on.

### 3.1 Sending and receiving

- **Do:** type on the page in key mode and in line mode, and press `Enter` and `Ctrl-C` on the
  screen. Paste about 10 KB of text.
- **Expected:** everything typed appears once, on the page and on the screen. The pasted text
  is complete and in order: compare it with `Download raw`.
- **Result:** pass, 2026-12-25. User confirmed `Hello123` appeared exactly once on both the web terminal and the Mosaico Output view in Key mode. In Line mode, `Loopback456` appeared once on both displays only after Enter. User confirmed the on-device Enter key increased the web received-byte counter. On-device Ctrl-C increased it by exactly 1 B. Raw download contained the 10,240-byte payload exactly once at offset 0, followed by one extra line-ending byte of unknown origin (loopback-compare.log).

### 3.2 Break

- **Do:** press `Break`. If an oscilloscope or logic analyser is at hand, measure GPIO10.
- **Expected:** `break received` once. Low (0 V) for about 250 ms, then high again, and typing
  works afterwards.
- **Result:** pass, 2026-12-25. User confirmed exactly one `break received` message. User confirmed `AfterBreak` appeared correctly on both displays. Pulse duration unmeasured.

### 3.3 Settings

- **Do:** from the screen and from the page, set 9600 8N1, 115200 7E1, 921600 8N2,
  1500000 8N1 and one custom rate, typing a line at each. Press several rates quickly.
  Then change the baud rate on the screen and, within 3 s, the parity on the page and the stop
  bits on the screen; repeat beginning on the page. Restart.
- **Expected:** the line appears each time, screen and page always agree, the last press wins,
  changes from one side do not undo those from the other, and the last settings survive the
  restart.
- **Result:** not run

### 3.4 Typing delay

- **Do:** type quickly in key mode at 115200, on the own network and on the saved one.
- **Expected:** characters appear without a delay that disturbs. In the browser's network
  tools the echo is typically back within 100 ms.
- **Result:** not run

Remove the wire with the Mosaico switched off.

---

## 4. A real target

A self-powered board with a 3.3 V console. With both off, connect GND to pin 20 and target TX
to pin 6 (GPIO11). **Leave the wire to target RX off for now.**

The Mosaico's TX (GPIO10, pin 8) rests at 3.3 V while it runs. Connected to a target without
power it pushes current into it and can keep it partly powered. Connect that wire last, with
the target already on, only when a check needs it and preferably through about 1 kΩ. Take it
off before the target is switched off.

### 4.1 Whole boot log with no browser

- **Setup:** only GND and target TX connected.
- **Do:** start the Mosaico, set the target's baud rate, close every page, then power the
  target. Open the page only when it has finished booting.
- **Expected:** the page and `Download text` begin with the very first line of the target's
  boot. No `data lost`.
- **Result:** pass, 2026-12-25. User confirmed receive-only wiring from Banana Pi M5 CON2 GND and TX to Mosaico H1 pins 20 and 6. Target RX disconnected. User confirmed 115200 8N1 with browser tabs closed and saw readable boot messages on Output. User confirmed browser replay reached the first boot messages without a data lost warning. Verified mosaico-uart.txt (23,198 bytes). An initial break, NUL and replacement character precede SM1:BL, then BL2, BL31, U-Boot, kernel start and Armbian welcome. No data lost marker. Target later logs meson-drm timeouts. [On-device scrollback](output-scrollback-plan.md) deferred.

### 4.2 Opening the page types nothing

- **Setup:** from here to 4.4, target RX also connected to pin 8 (GPIO10), with the target on.
- **Purpose:** terminals answer certain queries from a program; replayed ones must not be
  answered.
- **Do:** run `printf '\033[6n\033[c'` on the target. The focused terminal answers live queries, so reply fragments can appear at the shell prompt. Press Ctrl-C to clear them without executing them. Reload the page several times without running the command again.
- **Expected:** nothing is typed at the target's prompt by any reload.
- **Result:** pass, 2026-12-25. User saw `;1R1;2c` immediately after the live query. Enter submitted the fragments to zsh. Live replies are expected. User confirmed no replies were sent again on reload.

### 4.3 Stopping the bootloader

- **Do:** restart the target with its reset button or `reboot`, without cutting its power, and
  press its key during the countdown, once from the page and
  once with `Enter` on the screen, if the bootloader accepts that.
- **Expected:** the countdown stops.
- **Result:** pass, 2026-12-25. User confirmed the web terminal stopped U-Boot autoboot after systemd shutdown. User confirmed Enter on the Mosaico also stopped autoboot after U-Boot reset.

### 4.4 Shell from a laptop and a phone

- **Do:** log in, run commands, use tab completion, `Ctrl-C`, a pager and a full-screen editor
  on the laptop. Use line mode and the buttons on a phone. Have both open at once.
- **Expected:** both work and show the same.
- **Result:** in progress, 2026-12-25. User reported tab completion, Ctrl-C and vi worked. In less on the laptop, scrolling down worked but scrolling up jumped to mid-screen and overwrote text. Device screen appeared fine. Target reported `stty size` = 24 80 and `TERM=linux`. Browser reported 52 rows and 218 columns. User confirmed scrolling worked after `stty rows 52 cols 218` with TERM unchanged. Laptop retest passed. Phone and simultaneous viewer checks pending.

### 4.5 Target switched off and on

- **Setup:** **first take off the wire between GPIO10 and target RX**, or the Mosaico feeds the
  unpowered target through it.
- **Do:** switch the target off for a minute, then on, with the Mosaico running.
- **Expected:** at most one `break received` or error report a second while it is off, and the
  next boot log is complete.
- **Result:** not run

---

## 5. Load and robustness

The target must send without pause at 921600 baud. Either a Linux target:

```sh
stty 921600; seq -w 1 99999999
```

or a USB serial adapter with **3.3 V** signals on the PC, wired like a target. Check its
device name first, so that it is not the Mosaico's own port:

```sh
stty -F /dev/ttyUSB0 921600 raw -echo cs8 -cstopb -parenb
seq -w 1 99999999 > /dev/ttyUSB0
```

Set the Mosaico to 921600 8N1. Keep the output view open on its screen. For the tool, run
`python3 $P/tools/fetch_web_deps.py` once. `IP` and `PIN` are on the `Connect` view.

With a target board, only GND and its TX are needed here, except to type the command. For
that, connect target RX last, with the target on.

At 921600 8N1 the line carries at most 92,160 bytes/s. `--min-rate 80000` demands 87% of that:
enough to prove real load, with room for short pauses of the sender. If only the rate is too
low, the sender is too slow: use the USB serial adapter rather than a lower limit.

### 5.1 Ten minutes at 921600 baud

```sh
node $P/tools/soak.mjs --url http://IP --pin PIN --minutes 10 --min-rate 80000
echo "exit $?"
```

- **Expected:** `PASS`, exit 0, about 90 KB/s. The screen keeps updating and reacts to touch.
- **Result:** not run

### 5.2 The same with a stalled viewer (required)

- **Purpose:** a PC harness for the web server showed rare hangs that were never fully
  explained. They were put down to the PC's version of the operating system; only the
  chip's two cores can confirm that.

```sh
python3 mosaico.py iris logs --snapshot --project $P > $A/before-stall.log
python3 mosaico.py iris logs --timeout 660 --project $P > $A/stall.log &
node $P/tools/soak.mjs --url http://IP --pin PIN --minutes 10 --min-rate 80000 --stall
echo "exit $?"
wait
grep -ac "viewer gone or too slow" $A/before-stall.log
grep -ac "viewer gone or too slow" $A/stall.log
grep -anE "$ERRORS" $A/stall.log
```

- **Expected:** `PASS`, exit 0. The tool connects a new stalled viewer every 10 s, and the
  device closes each about 5 to 6 s after it stops reading. The second count minus the first is
  therefore about 60, like the number of stalled viewers that the tool prints. The error
  search shows nothing new.
- **Result:** not run

### 5.3 Reloads and connections under load (required)

- **Purpose:** as in 5.2.
- **Do:** run the command of 5.1 again. Meanwhile reload a second page at least 50 times, some of them
  before it has finished loading; open and close pages up to the limit of 4 viewers; run a
  download; switch a phone's Wi-Fi off with the page open.
- **Expected:** the tool still ends with `PASS`. Every reload brings back the history, a page
  over the limit is told so, and new pages can be opened to the end.
- **Result:** not run

### 5.4 Wrong baud rate

- **Do:** let the target send at 115200 with the Mosaico at 9600, and the reverse.
- **Expected:** `N line errors: check baud rate and wiring`, at most once a second, and the
  page keeps working. `data lost` may rise too; that is documented.
- **Result:** not run

### 5.5 Overflow

- **Purpose:** a loss must be reported, and the last bytes must still arrive.
- **Setup:** this needs a build with a deliberate stall. The application is a repository of its
  own, so `git` must be pointed at it. Start only from a clean state.
  The check leaves out this file, which has changed as soon as a result is written into it:

  ```sh
  git -C $P status --short
  git -C $P diff --exit-code HEAD -- . ':(exclude)docs/hardware-acceptance.md' && echo CLEAN
  ```

  In `receive_task()` of `$P/components/app_uart/app_uart.c`, as the first line of the loop, add

  ```c
  vTaskDelay(pdMS_TO_TICKS(1000)); /* TEMPORARY: acceptance check 5.5 */
  ```

  and install it: `python3 mosaico.py iris app-update --project $P`.
- **Do:** at 921600 baud send `seq -w 1 100000; echo LAST`.
- **Expected:** `data lost: receiver overrun` appears, the count of losses on the screen and
  page rises, `LAST` is the last thing received, and nothing restarts.
- **Result:** not run

#### 5.5a Remove the stall (required, also if 5.5 failed)

1. Delete the added line. Both commands must confirm it. The first leaves out this file,
   where results have been written:

   ```sh
   git -C $P diff --exit-code HEAD -- . ':(exclude)docs/hardware-acceptance.md' && echo CLEAN
   grep -c "TEMPORARY" $P/components/app_uart/app_uart.c
   ```

   Expected: `CLEAN`, and `0`. **Result:** not run
2. Install the clean build: `python3 mosaico.py iris app-update --project $P`.
   Expected: success, and `iris device-status` shows a new Boot ID and a healthy application.
   **Result:** not run
3. Run the command of 5.1 with `--minutes 1`. Expected: `PASS`, which a build with the stall
   cannot reach. **Result:** not run

### 5.6 Stacks and memory

- **Do:** right after 5.3, without a restart in between and not during a soak run:

```sh
python3 mosaico.py iris memory --project $P | tee $A/memory.txt
python3 mosaico.py iris crash --project $P
```

- **Expected:** every task has at least 512 bytes of stack never used; note any below 1024.
  The list has numbers, not names. Least free internal memory stays above 16 KiB. There is
  no crash.
- **If a stack is low:** candidates are `app_net` (6144), the HTTP server (6144),
  `web_viewer`, `web_worker`, `web_download`, `uart_rx` and `panel_apply` (4096 each).
- **Result:** not run

### 5.7 Overnight

- **Do:** leave target, own network and one page open overnight.
- **Expected:** the same Boot ID in the morning, and typing works. The oldest output may have
  been dropped, and the page says so.
- **Result:** not run

### 5.8 Reception while settings are saved to flash

- **Purpose:** a flash write must not delay the serial interrupt so long that bytes are lost.

```sh
node $P/tools/soak.mjs --url http://IP --pin PIN --minutes 10 --min-rate 80000 --save-settings
echo "exit $?"
```

- **Expected:** `PASS`, exit 0, and about 300 settings changes. The tool changes the baud rate by 1
  and back every 2 s, which saves the settings each time, and leaves them as they were. If
  it fails with `overruns went from`, saving causes loss. If a line is altered without that, the
  change of rate itself may have disturbed a byte: note it.
- **Result:** not run

### 5.9 Raw download of a full record

- **Purpose:** a raw file must have no hole, however full the record is and whatever arrives
  meanwhile.
- **Do:** let the numbered lines run at 921600 baud for at least 2 minutes, so that the record
  has been overwritten more than once. Without stopping them, press `Download raw` on the page,
  copy the file to the PC if needed, and check it. Do this 5 times, once with the browser far
  from the access point.

```sh
node $P/tools/soak.mjs --file DOWNLOADED_FILE
echo "exit $?"
```

- **Expected:** `PASS`, exit 0, and between 2 and 3.5 million bytes. Up to 768 KiB of the oldest
  part of the record is left out on purpose. On a slow connection the page may instead say
  that the download was interrupted, and saves nothing; a saved file with a hole is a failure.
- **Result:** not run

---

## 6. Safari

- **Purpose:** the page was only tested in Chrome on a PC.
- **Do:** on an iPhone, iPad or Mac, repeat 2.4, 3.1 and 4.4, and both downloads. On a phone
  check scrolling, the on-screen keyboard in line mode, and turning the device. Mark this
  `not available` if there is no Apple device.
- **Expected:** as in Chrome.
- **Result:** not available, 2026-12-25. No Apple device.

---

## Summary

| Section | Result |
| --- | --- |
| 0 Before any wiring | pass, 2026-12-25 |
| 1 Installation | pass, see the notes in 1.3 and 1.4 |
| 2 The bare Mosaico | In progress. Remaining Wi-Fi tests skipped at user request. |
| 3 Loopback | Partial, 2026-12-25. 3.1 and 3.2 passed. 3.3 and 3.4 deferred. |
| 4 A real target | not run |
| 5 Load and robustness | not run |
| 6 Safari | not available, no Apple device |

When sections 0 to 5 have passed, remove the notes in `README.md` and `docs/user-guide.md`
that say the firmware has not been run on hardware.
