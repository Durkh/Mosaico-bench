# Mosaico-bench hardware acceptance — working checklist

A standalone checklist for running the hardware acceptance on a physical V1.2 board,
on your own schedule. It lists every check that is still open, grouped by section, so
you can work through them without a live walkthrough.

- **Full detail lives in [`hardware-acceptance.md`](hardware-acceptance.md)** — that file
  is the reference (purpose, setup, expected, and the recorded results). This checklist
  condenses each open check into something you can action; when an item needs the exact
  wording, wiring note or command, follow its section link.
- **Record as you go.** Tick `- [x]` when a check passes and write what you observed (and
  any deviation) on the `Result:` line. The authoritative record is still
  `hardware-acceptance.md`; copy the notable results across when convenient.
- **Everything is 3.3 V only — never 5 V.** Boards under test need their own supply and a
  common GND with the Mosaico (H1 or H2 hole 20).

## Starting state (agent-verified, 2026-12-30)

The Wi-Fi blocker is fixed and the clean firmware is on the board:

- Clean build deployed via `iris app-update`; device healthy: `crash_count 0`, no crash
  loop, `state idle`, ~56 KiB internal / ~24.6 MiB PSRAM free.
- Wi-Fi joins on every observed boot: `Init static rx buffer num: 4` → `connected with
  CLARO_206EB6` → `sta ip: 192.168.0.214` → `joined the saved network`. Web UI answers
  `HTTP 200`. The Wi-Fi ring fix is `RX 4 / BA_WIN 8 / TX 2 / MGMT 8` (see the comment
  block in `sdkconfig.defaults`).
- The scene-indicator fix is on the board too (deployed via `iris system-update` and
  verified in a device screenshot): the UART run marker is hidden, so UART shows only
  `dot_0` lit, and the System scene dots match the other scenes. Note: scene JSON ships
  in the `ui_apps` partition — `iris app-update` alone will not deliver UI changes.

So the Wi-Fi-dependent checks below are **unblocked** — they were skipped earlier only at
your request, not because they failed. You still need to perform them yourself.

## What you need on the bench

Gather per section; you can do some checks with less:

- **Always:** the V1.2 board, USB cable, a phone or laptop for the web page.
- **Stage-2 UI:** nothing extra (AI button is on the board).
- **Wi-Fi remainder (§2):** the saved access point reachable; optionally a guest network
  with client isolation (§2.12) and a WPA-only access point (§2.9).
- **Loopback (§3):** one wire to jumper GPIO10 (pin 8) ↔ GPIO11 (pin 6).
- **Real target (§4):** a self-powered board with a 3.3 V console (GND + TX; RX only when
  a check needs it, through ~1 kΩ, target already on).
- **Load (§5):** a target (or USB-serial adapter) that sends without pause at 921600, and
  `python3 $P/tools/fetch_web_deps.py` run once. `$P` = `projects/Mosaico-bench`.
- **Tools (§7):** an I2C module (AT24Cxx EEPROM or sensor, with its own pull-ups, or
  4.7 kΩ resistors SDA/SCL→3.3 V); a SPI NOR flash board (W25Qxx, reference ID `EF 40 18`)
  — **use a spare, chip erase destroys it**; two resistors for a divider + a stable
  reference ≤ 2.0 V for the ADC; a scope or frequency counter for the signal tool; a logic
  analyzer if you have one.

---

## Already passed (reference — no need to redo)

These passed on 2026-12-25. Stage 2 must not have broken them; **§7.8 is the regression
check** that re-verifies the stage-1 behaviour on hardware.

- [x] §0 Before any wiring (board revision, ground, supply pins, GPIO10/11)
- [x] §1 Installation
- [x] §2.1 Screen and touch · §2.2 Unconnected receiver · §2.10 PIN
- [x] §3.1 Sending and receiving · §3.2 Break
- [x] §4.1 Whole boot log · §4.2 Opening the page types nothing · §4.3 Stopping the bootloader
- N/A §6 Safari — not available, no Apple device

---

## Stage-2 UI on the device (quick — do first)

The stage-2 chrome fixes: soft keys now live in the top strip area (in place, not
hide/show over the bottom), the slide-indicator dots use the `#2A2825` family, and
the UART run marker is hidden so exactly one dot lights per scene. Verify
on the board; short-press the **AI button** to flip the chrome between its two states.

- [ ] **Soft keys at the top.** Short-press the AI button once, then again.
      Pass: the chrome flips between *status strip visible / soft keys hidden* and the
      reverse; in the soft-keys state they sit in the **top** strip area (where the status
      strip was), not at the bottom; the scene never changes on a short press.
      Result:
- [ ] **Slide-indicator dots.** Look at the scene-indicator dots in the **top** status
      strip (just left of centre, beside the run marker) and swipe through the scenes
      UART → I2C → SPI → ADC → PWM → System.
      Pass: dots are the dark `#2A2825`-family colour (not the old light/placeholder),
      exactly one dot lights — the current scene's — the run marker beside the dots
      stays hidden in every scene (including UART), and swiping moves one scene per
      swipe.
      Result:
- [ ] **Bench UI intact.** Open all views and confirm nothing is cut by the round corners
      and single-row updates leave no torn lines (re-confirms §2.1 after the stage-2 UI
      changes).
      Result:

---

## §2 remainder — Wi-Fi (now unblocked)

Were skipped at your request on 2026-12-25. The agent has since confirmed the saved
network joins reliably, so these should pass; perform each yourself. `$P` =
`projects/Mosaico-bench`.

- [ ] **§2.3 First start of Wi-Fi — without a saved network.** Start with no saved network
      and open `Connect`.
      Pass: the own network appears within 20 s (not `No network`); no `radio stop failed`
      in the log. (With a saved network it joining was already observed.)
      Result:
- [ ] **§2.4 Own network and both QR codes.** With no saved network (or its AP out of
      reach): scan the first QR with a phone, join, press `2. Open page`, scan the second.
      Repeat by typing password, address and PIN on a laptop.
      Pass: both ways reach the terminal; the QR path needs no typed PIN; network is WPA2
      named `Mosaico-XXXX`.
      Result:
- [ ] **§2.5 Saved network — re-save.** Save a network in Vibe Mode (on its screen, or
      `iris test enter-recovery` → `iris test recovery-wifi --ssid "NAME"` →
      `iris run-app`), then return to the application.
      Pass: `Connect` shows `Saved network` and one code that opens the page. (Joining with
      the existing saved network was already observed; this re-confirms the save path.)
      Result:
- [ ] **§2.6 Wrong password.** Save a wrong password (or change the AP's), restart.
      Pass: after ~15 s the own network starts. Restore the password afterwards.
      Result:
- [ ] **§2.7 Lost access point.** While joined, switch the AP off/on within 30 s, then off
      for over a minute.
      Pass: first time it rejoins and an open page continues by itself; second time it
      starts its own network after ~30 s and stays.
      Result:
- [ ] **§2.8 Retry Wi-Fi.** From the own network press `Retry Wi-Fi`, once with the saved
      network in reach and once without.
      Pass: it joins, or is back on its own network after ~15 s.
      Result:
- [ ] **§2.9 Older access point.** If one can be set to WPA-only, join it; otherwise mark
      `not available`.
      Pass: it is joined.
      Result:
- [ ] **§2.11 Own-network password after a Vibe Mode round trip.** (The rest of §2.11
      passed; only the own-network-password check was skipped.) Confirm the own network's
      password is unchanged across a Vibe Mode round trip.
      Result:
- [ ] **§2.12 A joined network that is of no use.** Save a guest network with client
      isolation (or leave the phone outside the saved network). Try to open the page, then
      double-tap `Use own network`; join it, open the page, wait 5 min with the saved
      network in reach; press `Retry Wi-Fi`; press `Use own network` once more and restart.
      Pass: with isolation the page does not open at first; after the double tap the own
      network comes up and stays (`Chosen instead of saved Wi-Fi` under the title) and the
      page opens; `Retry Wi-Fi` and the restart rejoin the saved network.
      Result:

---

## §3 remainder — Loopback

Jumper **GPIO10 (pin 8) ↔ GPIO11 (pin 6)** with the board off; remove the wire with the
board off.

- [ ] **§3.3 Settings.** From the screen and the page set 9600 8N1, 115200 7E1, 921600
      8N2, 1500000 8N1 and one custom rate, typing a line at each. Press several rates
      quickly. Then change baud on the screen and, within 3 s, parity on the page and stop
      bits on the screen; repeat beginning on the page. Restart.
      Pass: the line appears each time; screen and page always agree; the last press wins;
      changes from one side do not undo the other's; the last settings survive the restart.
      Result:
- [ ] **§3.4 Typing delay.** Type quickly in key mode at 115200, on the own network and on
      the saved one.
      Pass: characters appear without disturbing delay; the browser network tools typically
      show echo back within 100 ms.
      Result:

---

## §4 remainder — A real target

Self-powered board, 3.3 V console. GND→pin 20, target TX→pin 6 (GPIO11). Connect target
RX (pin 8/GPIO10) **last, with the target on, through ~1 kΩ**, and take it off before the
target is switched off.

- [ ] **§4.4 (finish) Phone and simultaneous viewers.** (Laptop tab-completion, Ctrl-C and
      vi already passed; the `less` scroll jump was resolved with `stty rows 52 cols 218`.)
      Use line mode and the buttons on a phone; have a laptop and a phone open at once.
      Pass: both work and show the same.
      Result:
- [ ] **§4.5 Target switched off and on.** **First remove the GPIO10↔target-RX wire.**
      Switch the target off for a minute, then on, with the Mosaico running.
      Pass: at most one `break received`/error report for the second it is off, and the next
      boot log is complete.
      Result:

---

## §5 Load and robustness

Target must send without pause at 921600 8N1 (`stty 921600; seq -w 1 99999999`, or a 3.3 V
USB-serial adapter — check it is not the Mosaico's own port). Run
`python3 $P/tools/fetch_web_deps.py` once. `IP` and `PIN` are on the `Connect` view.
`--min-rate 80000` demands 87% of the 921600 line rate.

- [ ] **§5.1 Ten minutes at 921600.**
      `node $P/tools/soak.mjs --url http://IP --pin PIN --minutes 10 --min-rate 80000`
      Pass: `PASS`, exit 0, ~90 KB/s; the screen keeps updating and reacts to touch.
      Result:
- [ ] **§5.2 (required) The same with a stalled viewer.** Follow §5.2 exactly (snapshot
      logs before/after, follow logs in the background, run the soak with `--stall`, then
      diff the `viewer gone or too slow` counts).
      Pass: `PASS`, exit 0; the second count minus the first is ~60 (the stalled viewers the
      tool prints); no new error lines.
      Result:
- [ ] **§5.3 (required) Reloads and connections under load.** Run §5.1 again; meanwhile
      reload a second page ≥50 times (some before it finishes loading); open/close pages up
      to the 4-viewer limit; run a download; switch a phone's Wi-Fi off with the page open.
      Pass: still `PASS`; every reload brings back the history; a page over the limit is told
      so; new pages can still be opened.
      Result:
- [ ] **§5.4 Wrong baud rate.** Target at 115200 with the Mosaico at 9600, and the reverse.
      Pass: `N line errors: check baud rate and wiring` at most once a second; the page keeps
      working (`data lost` may rise — documented).
      Result:
- [ ] **§5.5 Overflow.** Needs a deliberate-stall build: in `receive_task()` of
      `$P/components/app_uart/app_uart.c`, add `vTaskDelay(pdMS_TO_TICKS(1000));` as the
      first line of the loop, install it, then send `seq -w 1 100000; echo LAST` at 921600.
      **Start only from a clean git state** (the check diffs the repo, excluding this file).
      Pass: `data lost: receiver overrun` appears, the loss count rises, `LAST` is the last
      thing received, nothing restarts.
      Result:
- [ ] **§5.5a (required) Remove the stall.** Delete the added line; confirm
      `git diff --exit-code` is `CLEAN` and `grep -c TEMPORARY` is `0`; install the clean
      build; run §5.1 with `--minutes 1`.
      Pass: clean build installs, new Boot ID, healthy; the 1-minute soak `PASS`es (a stalled
      build cannot reach this).
      Result:
- [ ] **§5.6 Stacks and memory.** Right after §5.3, no restart in between:
      `python3 mosaico.py iris memory --project $P` and `iris crash`.
      Pass: every task has ≥512 bytes of stack never used (note any <1024); least free
      internal stays above 16 KiB; no crash.
      Result:
- [ ] **§5.7 Overnight.** Leave target, own network and one page open overnight.
      Pass: the same Boot ID in the morning and typing works; the oldest output may have been
      dropped and the page says so.
      Result:
- [ ] **§5.8 Reception while settings are saved to flash.**
      `node $P/tools/soak.mjs --url http://IP --pin PIN --minutes 10 --min-rate 80000 --save-settings`
      Pass: `PASS`, exit 0, ~300 settings changes; if it fails with `overruns went from`,
      saving causes loss (note it); a line altered without that may be the rate change
      disturbing a byte (note it).
      Result:
- [ ] **§5.9 Raw download of a full record.** Let numbered lines run ≥2 minutes at 921600
      (record overwritten more than once); without stopping, press `Download raw`, then
      `node $P/tools/soak.mjs --file DOWNLOADED_FILE`. Do this 5 times, once with the
      browser far from the AP.
      Pass: `PASS`, exit 0, 2–3.5 million bytes (up to 768 KiB of the oldest part is left out
      on purpose). A saved file with a hole is a failure; an "interrupted" notice that saves
      nothing is acceptable on a slow connection.
      Result:

---

## §7 Measurement tools (stage 2) — the main event

All PENDING; exercised only on a PC so far. **Do these in the safe order below** (from the
reference's own guidance): pins, then the non-destructive I2C and signal checks, then ADC,
then **SPI last** (its chip erase destroys the flash board — use a spare). The doc numbers
are kept so you can cross-reference. Pin positions are in the user guide's wiring table and
on the screen's `Wiring` view (System scene): **H1 is the right slot, H2 the left**; GND is
hole 20.

- [ ] **§7.1 The tool pin positions.** Firmware running, no tool started, nothing wired.
      With a meter and a 10 kΩ resistor, confirm each tool hole against the `Wiring` view:
      H1 holes 2, 4, 11, 14, 16 = GPIO 46, 47, 38, 1, 0; H2 holes 1, 2, 3, 4 = GPIO 55, 53,
      19, 48 (H2 holes 14/16 carry the same I2C pins as H1 14/16). Confirm the two I2C pins
      by starting the I2C tool and scanning with nothing connected (SDA/SCL rest at 3.3 V;
      the scan's clock pulls them down in bursts).
      Pass: every hole carries the signal the `Wiring` view names, at the position shown. A
      mismatch: **stop and note it** — the Wiring view and pin table must be corrected before
      anything is wired to them.
      Result:
- [ ] **§7.2 I2C scan and communication.** Bus on GPIO0/1 (H1 holes 16/14, also H2 16/14).
      Module VCC→3.3 V, GND→hole 20, SDA→hole 16, SCL→hole 14 (internal pull-ups on; a
      module without its own may still need the external 4.7 kΩ). Start the I2C tool, run a
      scan, then a write and a read-back on a found address (EEPROM at 0x50: write a byte,
      read it back). Check `Download text` while it runs, then stop it.
      Pass: the scan lists the module's address; the read-back returns what was written; the
      record shows every transfer with its result; the text download renders each transfer as
      one stamped line; status (page and scene) shows the tool running on pins {0, 1}.
      Result:
- [ ] **§7.5 Signal tool: PWM, frequency counter, RMT pattern.** All on GPIO38 (H1 hole 11);
      modes are exclusive. PWM at 1 kHz/50% (measure frequency and duty), then 100 kHz (duty
      step there is 0.2%, the documented LEDC reality) and 10 Hz. Switch to the frequency
      counter and feed a known signal in 1 Hz..5 MHz (keep leads short above 1 MHz, never
      exceed 3.3 V). Switch to pattern mode, load a known pattern (two runs of 500 µs high
      then low, repeat 100 Hz), measure period and runs.
      Pass: measured frequency within the divider's accuracy (sub-0.1% here) and duty matches
      at the step in force; the counter reports the known frequency and marks it stable when
      the last two readings agreed within 2%; a floating input reads "no signal", not a hang;
      the pattern's runs and repeat period measure as set. The record shows
      `pwm N Hz duty X.Y%` at start and `pwm 0 Hz duty 0.0%` at stop.
      Result:
- [ ] **§7.4 ADC against known voltages, and a capture.** Divider from a stable reference
      ≤2.0 V to H1 hole 2 (GPIO46, ch0) and hole 4 (GPIO47, ch1); keep the source impedance
      low; **never exceed 3.3 V** on any ADC pin; connect unused channels to a known level.
      Read live millivolts at two or three known divider voltages and compare with a meter;
      set rate and averaging and watch the readout follow. Then arm a capture on channel 0
      with a rising trigger the waveform crosses (PWM jumpered to hole 2: 1 kHz at 50% is a
      fine source), let it finish, watch the plot, and download the CSV.
      Pass: live readings follow the divider voltages — **note each deviation from the meter**
      (that is the evidence for the ADC-constants open item); the plot shows the expected
      waveform at the armed rate; `mosaico-record.csv` holds the comment lines (rate,
      trigger), then one row per sample with the **0-based row index first** (row n is
      n·1e6/rate_hz µs in; a capture recorded as several slices is stitched — one comment
      pair, continuous indices); raw counts match the plotted waveform (the plot negates the
      even-channel planes the SAR inverts; the CSV keeps them as recorded).
      Result:
- [ ] **§7.3 SPI flash round-trip — do this LAST.** Flash board on H2: hole 1 CLK (GPIO55),
      hole 2 MOSI (GPIO53), hole 3 MISO (GPIO19), hole 4 CS (GPIO48); VCC→3.3 V, GND→hole 20.
      Keep wires short (bench wiring is rated to 10 MHz). **Chip erase destroys the board's
      contents — use a spare board.** Start the SPI tool; read the JEDEC ID; read 256 bytes at
      0x0000; erase the sector at 0x1000, program a page there (program never erases first),
      read it back and verify; set the clock to 40 MHz and watch for the warning; run the chip
      erase and answer its confirmation (refuse it once first and check nothing happened); while
      it erases the scene shows **Erasing...** and the screen stays live — switch to another
      scene and back, or watch the web page, until the result lands; read a sector after the
      chip erase.
      Pass: JEDEC ID matches the part (W25Qxx reads `EF 40 18`); program/verify round-trip
      passes; 40 MHz shows the wiring warning in both page and scene; chip erase only proceeds
      on the confirmation, and after it a read returns all `FF`; the chip erase does not hold
      the screen — **Erasing...** shows while it runs and the result (or the failure alert)
      lands on a status tick; every op appears in the
      record and text export; a refused chip erase (`false`) records nothing.
      Result:
- [ ] **§7.6 Concurrency: degradations and the recording under load.** Start the ADC tool
      (takes {46, 47} plus the free {48, 53}). Then start the SPI tool from the page: a
      confirmation appears **on the requesting viewer only** (GPIO48/53 are used by the ADC);
      other viewers see nothing. Confirm it; watch the ADC turn **degraded** in both the page
      rail and the device scene, and check it still reads channels 0 and 1. Stop the SPI tool
      and watch the ADC take the pool back ({48, 53} in its grant, degraded mark cleared).
      Then, with the target printing (or §3 loopback running) and **every tool started at
      once** — I2C, SPI, ADC (degraded is fine), PWM — watch the terminal for a minute.
      Pass: the confirmation reaches only the viewer that asked; the degraded mark appears and
      clears in both UIs at the moments above; the UART recording is uninterrupted (no
      `data lost`); a `Download text` meanwhile carries both UART and tool records; nothing
      restarts. Check the free stack afterwards as in §5.6.
      Result:
- [ ] **§7.7 AI button and Vibe Mode roles.** Short-press the AI button: the chrome flips
      between the two states; press again to flip back. Swipe to another scene, then
      long-press: the screen returns to the UART scene and the chrome state is **unchanged**.
      Power off, hold the AI button, power on: Vibe Mode starts. Return with
      `python3 mosaico.py iris run-app --project $P`. Save the logs as in §2.11.
      Pass: the short press toggles the two states and never changes the scene; the long press
      lands on UART and leaves the chrome as it was; Vibe Mode entry works at power-on with
      the same Device ID and a new Boot ID each time, and the application returns healthy
      (zero crashes). (Overlaps the Stage-2 UI checks above — the chrome-flip half.)
      Result:
- [ ] **§7.8 Stage-1 regression on hardware.** With the target at 921600 baud, capture a
      whole boot log as in §4.1; run a short soak
      `node $P/tools/soak.mjs --url http://IP --pin PIN --minutes 2 --min-rate 80000`; reload
      the page several times during output, as in §4.2.
      Pass: the boot log starts with the target's very first line and no `data lost`; the soak
      ends `PASS`; the reloads bring back the history and nothing is typed into the target.
      Result:

---

## Open items (not pass/fail — feed these from §7.4)

- [ ] **ADC conversion constants.** The millivolts come from the documented model
      (±2000 mV, 0 V mid-scale code 2196, full-scale weighted sum 4393), not measured silicon
      — the pinned IDF has no `adc_cali` scheme for the ESP32-S31, so the tool is
      uncalibrated (`calibrated = false` on both UIs). The §7.4 deviations are the evidence;
      if the silicon disagrees with the model, the model is replaced.
      Observed deviations:
- [ ] **The 80 kS/s capture cap.** `APP_ADC_CAPTURE_RATE_MAX_HZ` is a software-side cap
      against the DMA's ~83.3 kS/s theoretical maximum; the actual sample rate at and below
      the cap is unverified (the capture header's `rate` is what was asked, not measured).
      The §7.4 capture is the first measurement of it.
      Measured rate:

---

## Results summary

Fill this in as you go; the authoritative record remains `hardware-acceptance.md`.

| Section | Item(s) | Result | Date | Notes |
| --- | --- | --- | --- | --- |
| Stage-2 UI | soft keys / dots / UI intact | | | |
| §2 remainder | 2.3–2.9, 2.11, 2.12 (Wi-Fi) | | | |
| §3 remainder | 3.3, 3.4 | | | |
| §4 remainder | 4.4 (phone/simultaneous), 4.5 | | | |
| §5 | 5.1–5.9 (5.2, 5.3, 5.5a required) | | | |
| §7 tools | 7.1, 7.2, 7.5, 7.4, 7.3, 7.6, 7.7, 7.8 | | | |
| Open items | ADC constants, 80 kS/s cap | | | |

When §0–§5 have passed, remove the notes in `README.md` and `docs/user-guide.md` that say
the firmware has not been run on hardware; §7's passing likewise clears the notes that the
measurement tools have not been run on hardware.
