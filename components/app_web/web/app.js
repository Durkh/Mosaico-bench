// SPDX-License-Identifier: Apache-2.0
/* Puts the page together: the tool rail and its views, the terminal, the shared
 * slide-over and the connection to the device. */

import { Connection } from "./connection.js";
import { echoText, encodeLine, encodeTyped, keyBytes } from "./input.js";
import { createPanels } from "./panels.js";
import { FLAG_CLEARED, FLAG_GAP, KIND_EVENT } from "./protocol.js";
import { createRailState, railRunning, railSelect } from "./rail.js";
import { Sender } from "./sender.js";
import { addTouchScrolling, TerminalFeed } from "./terminal.js";
import { formatStamp, Timestamper } from "./timestamps.js";
import {
  ADC_AVERAGING, ADC_CHANNELS, ADC_LEVEL_MAX, ADC_PINS, ADC_RATES, I2C_MAX_READ, I2C_RATES,
  I2C_SCAN_FIRST, I2C_SCAN_LAST, PWM_DUTY_MAX_MILLIPCT, PWM_FREQ_MAX, PWM_FREQ_MIN,
  PWM_FREQ_PRESETS, PWM_MODES, PWM_PATTERN_RUNS_MAX, PWM_PATTERN_RUNS_MIN, PWM_PIN,
  PWM_REPEAT_MAX_HZ, PWM_REPEAT_MIN_HZ, SPI_ADDR_MAX, SPI_CLOCKS, SPI_MAX_DATA, SPI_MAX_READ,
  SPI_WARN_HZ, TOOL_IDS, adcCommand, confirmCommand, createCaptureStream, createToolState,
  formatDuty, formatDuration, formatFreq, formatHexResult, formatSpiDump, formatSpiId,
  handleServerMessage, i2cCommand, parseHexData, parseHexDuration, parseScalar, pwmCommand,
  pwmPatternTotal, scanRows, spiClockText, spiCommand, toolCommand,
} from "./tools.js";
import { createPlot } from "./plot.js";
import { FitAddon } from "./vendor/addon-fit.js";
import { Terminal } from "./vendor/xterm.js";

const BAUD_PRESETS = [9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600, 1500000];
const BAUD_MIN = 300;
const BAUD_MAX = 5_000_000;
const MAX_VIEWERS = 4;

const SCROLLBACK_LINES = 20_000;
const LAMP_MS = 120;
const NOTICE_MS = 6000;
const SETTINGS_TIMEOUT_MS = 5000;
const SENDING_POLL_MS = 200;
const SENDING_SHOWN_AFTER_MS = 400;
const STALLED_AFTER_MS = 500;

const NOTE_COLOR = "#A5A198";
const WARN_COLOR = "#F2C94C";
const NOT_CONNECTED = "Not connected: nothing was sent";
const LOST = "Connection lost. Reconnecting; typing is not sent.";
const LINK_TEXT = { login: "PIN needed", connecting: "Connecting", open: "Connected", lost: "Reconnecting" };
/* Reports of the terminal gaining or losing focus, which the target can ask for. They are
 * never sent: a program that ends without turning them off leaves them to its shell, where
 * every click on the page would type into the prompt. */
const FOCUS_REPORTS = ["\x1b[I", "\x1b[O"];

/* The rail and the stub views name and draw the tools; the registry owns the order. */
const TOOL_NAMES = { uart: "UART", i2c: "I2C", spi: "SPI", adc: "ADC", pwm: "PWM" };
const TOOL_ICONS = {
  uart: '<path d="M3 12h3l2-6 4 12 2-6h7"/>',
  i2c: '<path d="M4 8h16M4 16h16"/><circle cx="9" cy="8" r="1.6"/><circle cx="15" cy="16" r="1.6"/>',
  spi: '<path d="M3 15h4V7h4v8h4V7h6"/>',
  adc: '<path d="M3 18h4v-4h5v-4h5V6h4"/>',
  pwm: '<path d="M3 16h3V8h6v8h6V8h3"/>',
};

const $ = (id) => document.getElementById(id);
const narrow = matchMedia("(max-width: 699px)");
const touch = matchMedia("(any-pointer: coarse)");

/* --- Preferences: kept in this browser only --- */

const PREFS_KEY = "mosaico-terminal";
const prefs = { mode: "key", ending: "cr", echo: false, timestamps: false };
try {
  const saved = JSON.parse(localStorage.getItem(PREFS_KEY)) ?? {};
  if (["key", "line"].includes(saved.mode)) prefs.mode = saved.mode;
  if (["cr", "lf", "crlf"].includes(saved.ending)) prefs.ending = saved.ending;
  prefs.echo = saved.echo === true;
  prefs.timestamps = saved.timestamps === true;
} catch {
  /* Storage may be blocked or damaged; the defaults do. */
}

function setPref(name, value) {
  prefs[name] = value;
  try {
    localStorage.setItem(PREFS_KEY, JSON.stringify(prefs));
  } catch {
    /* Then it lasts until the page is closed. */
  }
}

/* --- Messages to the user --- */

let noticeTimer;

function notify(text) {
  $("notice").textContent = text;
  $("notice").hidden = false;
  clearTimeout(noticeTimer);
  noticeTimer = setTimeout(() => { $("notice").hidden = true; }, NOTICE_MS);
}

function formatBytes(count) {
  if (count < 1000) return `${count} B`;
  if (count < 1_000_000) return `${(count / 1000).toFixed(1)} KB`;
  return `${(count / 1_000_000).toFixed(1)} MB`;
}

const formatBaudFrame = ({ baud, data, parity, stop }) => `${baud} ${data}${parity}${stop}`;

function formatLoss(times) {
  if (!times) return "no data lost";
  return `data lost ${times} ${times === 1 ? "time" : "times"}`;
}

/* --- Terminal --- */

const term = new Terminal({
  allowProposedApi: true, /* For registerDecoration(). */
  scrollback: SCROLLBACK_LINES,
  fontFamily: getComputedStyle(document.documentElement).getPropertyValue("--mono"),
  fontSize: narrow.matches ? 12 : 14,
  lineHeight: 1.15,
  logLevel: "off", /* It logs every malformed sequence, and a wrong baud rate makes many. */
  linkHandler: { activate: () => {} }, /* The target must not send anyone to other sites. */
  cursorBlink: !matchMedia("(prefers-reduced-motion: reduce)").matches,
  minimumContrastRatio: 4.5, /* Dark blue on black is common in directory listings. */
  theme: {
    background: "#000000", foreground: "#EFECE4", cursor: "#EFECE4", cursorAccent: "#000000",
    selectionBackground: "#56534B",
    black: "#23221F", red: "#F26D6D", green: "#8CC570", yellow: "#E5C15A",
    blue: "#7AA2F0", magenta: "#CF8EE0", cyan: "#6CC7C1", white: "#D5D1C7",
    brightBlack: "#8B877E", brightRed: "#FF9490", brightGreen: "#AEE08F", brightYellow: "#FFDE82",
    brightBlue: "#A3C0FF", brightMagenta: "#E6B3F2", brightCyan: "#97E5DF", brightWhite: "#FFFFFF",
  },
});
const fit = new FitAddon();
term.loadAddon(fit);
term.open($("terminal"));
new ResizeObserver(() => fit.fit()).observe($("terminal"));
addTouchScrolling(term, $("terminal"));

const feed = new TerminalFeed(term, { onHidden: notify });
let stamper = new Timestamper();
let hasOutput = false;

function note(text, { color = NOTE_COLOR, live = false, timeUs } = {}) {
  const stamp = prefs.timestamps && timeUs !== undefined ? formatStamp(timeUs) : "";
  feed.note(`${stamp}-- ${text} --`, color, live);
  stamper.breakLine();
}

function showEntry(entry, live) {
  if (entry.flags & FLAG_CLEARED) {
    feed.clear();
    stamper = new Timestamper();
  }
  const { timeUs } = entry;
  if (entry.flags & FLAG_GAP) note("earlier output was dropped", { timeUs });
  if (entry.kind === KIND_EVENT) {
    const text = new TextDecoder().decode(entry.data);
    const problem = /lost|error/.test(text);
    note(text, { color: problem ? WARN_COLOR : NOTE_COLOR, live, timeUs });
    return;
  }
  hasOutput = true;
  if (live) flash("lamp-rx");
  feed.output(prefs.timestamps ? stamper.feed(entry.data, timeUs) : entry.data, live);
}

function showScrollPosition() {
  const { viewportY, baseY } = term.buffer.active;
  $("latest").hidden = viewportY >= baseY;
}
term.onRender(showScrollPosition);
term.onScroll(showScrollPosition);

$("latest").addEventListener("click", () => {
  term.scrollToBottom();
  focusInput();
});

const lampTimers = {};

function flash(id) {
  $(id).classList.add("on");
  clearTimeout(lampTimers[id]);
  lampTimers[id] = setTimeout(() => $(id).classList.remove("on"), LAMP_MS);
}

/* --- Connection --- */

let status = null;
let lostReason = LOST;

const connection = new Connection({
  WebSocketImpl: WebSocket,
  fetchImpl: (...args) => fetch(...args),
  setTimeoutImpl: (...args) => setTimeout(...args),
  onEntry: showEntry,
  onMessage: receive,
  onState: showState,
  onCapture: adcCaptureChunk,
  url: `ws://${location.host}/ws`,
});

let lastSentAt = 0;
const sender = new Sender((bytes) => connection.send(bytes), (...args) => setTimeout(...args), {
  onSent: () => {
    lastSentAt = performance.now();
    flash("lamp-tx");
  },
  onFailed: (unsent) => notify(`Sending failed: ${formatBytes(unsent)} not sent`),
  onCancelled: (unsent) => notify(`Cancelled: ${formatBytes(unsent)} not sent`),
});

/* The tool channels' state, shaped by tools.js as the messages arrive. The rail's
 * selection is view-only: it never starts or stops a tool. */
const toolState = createToolState();
let rail = createRailState({ tools: TOOL_IDS });

function receive(message) {
  /* From the connection itself, not a reply. The sender has to keep its amount for
   * the report of the interruption, which follows at once. */
  if (message.code !== "bad_data") sender.onReply(message);
  /* The tool channels shape their own state from every message; the stage-1
   * messages pass through unchanged. */
  handleServerMessage(toolState, message);
  if (message.t === "hello") {
    if (message.restarted) note("Mosaico restarted");
  } else if (message.t === "status") {
    showStatus(message);
  } else if (message.t === "error") {
    showError(message);
  } else if (message.t === "confirm") {
    renderConfirm();
  } else if (message.t === "tool_result") {
    if (message.tool === "i2c") handleI2cResult(message);
    if (message.tool === "spi") handleSpiResult(message);
    if (message.tool === "adc") handleAdcResult(message);
    if (message.tool === "pwm") handlePwmResult(message);
    if (message.ok === false) notify(toolResultText(message));
    renderConfirm();
    renderTools();
  } else if (message.t === "tool_event") {
    renderToolEvent(message);
    panels.showCaptures(toolState.captures);
    if (message.tool === "adc") handleAdcEvent(message);
  }
}

function toolResultText(message) {
  const name = TOOL_NAMES[message.tool] ?? message.tool ?? "tool";
  if (message.error === "refused") return `The Mosaico refused the ${name} command.`;
  if (message.error === "bad_request") return `The Mosaico could not read the ${name} command.`;
  /* A tool failure carries its esp_err code in hex, as the panel shows it. */
  if (typeof message.code === "string" && message.code !== "") {
    return `The ${name} command failed (0x${message.code}).`;
  }
  return `The ${name} command failed.`;
}

function showError({ code, op }) {
  if (code === "full") {
    lostReason = `${MAX_VIEWERS} viewers are already connected. Trying again.`;
    $("lost").textContent = lostReason; /* Already shown if this was a retry. */
  } else if (code === "bad_data") {
    notify("The Mosaico sent data this page cannot read. Reconnecting.");
  } else if (code === "bad_settings" || op === "set") {
    endSettingsChange();
    notify("The serial settings could not be changed");
  } else if (op === "break") {
    notify("The break could not be sent");
  }
}

function showState(state) {
  $("link").textContent = LINK_TEXT[state];
  $("link").dataset.state = state;
  /* The slide-over shares the connection state with the view it came from. */
  $("panel-link").textContent = LINK_TEXT[state];
  $("panel-link").dataset.state = state;
  $("lost").hidden = state !== "lost";
  $("lost").textContent = lostReason;
  if (state !== "open") {
    const unsent = sender.reset();
    if (unsent) notify(`Connection interrupted: up to ${formatBytes(unsent)} not sent`);
    endSettingsChange();
  }
  if (state === "login") {
    showLogin();
  } else if ($("login").open) {
    $("login").close();
  }
  if (state === "open") {
    lostReason = LOST;
    /* Only the UART view has a place to type into. */
    if (!touch.matches && $("panel").hidden && rail.selected === "uart") focusInput();
  }
  showEmpty();
}

function showStatus(message) {
  status = message;
  const { rx, tx, overruns, line_errors: lineErrors, dropped, viewers } = message;
  $("format").textContent = formatBaudFrame(message);
  document.title = `${formatBaudFrame(message)} – Mosaico`;
  $("counts").textContent = `${formatBytes(rx)} received, ${formatLoss(overruns)}`;
  $("counts").toggleAttribute("data-lost", overruns > 0);
  $("count-rx").textContent = formatBytes(rx);
  $("count-tx").textContent = formatBytes(tx);
  $("count-lost").textContent = formatLoss(overruns);
  $("count-errors").textContent = lineErrors;
  $("count-dropped").textContent = formatBytes(dropped);
  $("count-viewers").textContent = `${viewers} of ${MAX_VIEWERS}`;
  /* The wiring tables and the run markers show what the device granted. */
  panels.showWiring(message.tools);
  renderTools();
  showSettings();
  showEmpty();
}

function showEmpty() {
  $("empty").hidden = connection.state !== "open" || hasOutput || status?.rx !== 0;
}

/* --- Typing --- */

/* Returns whether the bytes were taken. */
function sendInput(bytes, echo = "") {
  if (connection.state !== "open") {
    notify(NOT_CONNECTED);
    return false;
  }
  if (!sender.pending) lastSentAt = performance.now();
  sender.push(bytes);
  if (prefs.echo) feed.echo(echo);
  term.scrollToBottom();
  return true;
}

/* The terminal's answer to a query of the target. Old output is replayed when the
 * page opens, and an answer to that would be typed into whatever runs now. With
 * several viewers, one answer is enough. */
function sendAnswer(text) {
  if (connection.replaying || feed.replaying) return;
  if (status?.viewers > 1 && !document.hasFocus()) return;
  sender.push(new TextEncoder().encode(text));
}

term.onData((data) => {
  if (FOCUS_REPORTS.includes(data)) return;
  if (feed.isAnswer(data)) sendAnswer(data);
  else if (prefs.mode === "line") return; /* Typed into the line field instead. */
  else sendInput(encodeTyped(data, prefs.ending), echoText(data));
});
term.onBinary((data) => {
  if (prefs.mode === "key") sendInput(Uint8Array.from(data, (char) => char.charCodeAt(0)));
});

for (const button of document.querySelectorAll("[data-key]")) {
  /* Keeps the focus, and with it the on-screen keyboard, where it is. */
  button.addEventListener("pointerdown", (event) => event.preventDefault());
  button.addEventListener("click", () => {
    const { key } = button.dataset;
    sendInput(keyBytes(key, term.modes.applicationCursorKeysMode), key === "ctrl-c" ? "^C" : "");
  });
}

const lineText = $("line-text");

function growLine() {
  lineText.style.height = "auto";
  lineText.style.height = `${lineText.scrollHeight + 2}px`; /* Plus the border. */
}

function sendLine() {
  const text = lineText.value;
  /* What was not sent stays in the field. */
  if (!sendInput(encodeLine(text, prefs.ending), echoText(`${text}\r`))) return;
  lineText.value = "";
  growLine();
}

lineText.addEventListener("input", growLine);
lineText.addEventListener("keydown", (event) => {
  if (event.key === "Enter" && !event.shiftKey && !event.isComposing) {
    event.preventDefault();
    sendLine();
  } else if (event.key === "c" && event.ctrlKey && !event.shiftKey && !event.altKey &&
             lineText.selectionStart === lineText.selectionEnd) {
    event.preventDefault();
    if (term.hasSelection()) copySelection();
    else sendInput(keyBytes("ctrl-c"), "^C");
  }
});
$("line").addEventListener("submit", (event) => {
  event.preventDefault();
  sendLine();
  lineText.focus();
});
/* In line mode the terminal takes no keys. */
term.textarea.addEventListener("focus", () => prefs.mode === "line" && lineText.focus());

function copySelection() {
  /* navigator.clipboard is not available on plain HTTP. */
  const focused = document.activeElement;
  const area = document.createElement("textarea");
  area.className = "unseen";
  area.value = term.getSelection();
  document.body.append(area);
  area.select();
  const copied = document.execCommand("copy");
  area.remove();
  focused?.focus();
  notify(copied ? "Copied" : "Could not copy");
}

term.attachCustomKeyEventHandler((event) => {
  if (event.type !== "keydown") return true;
  if (event.key === "F6" && event.shiftKey) {
    event.preventDefault();
    $("settings").focus();
    return false;
  }
  if (event.ctrlKey && event.shiftKey && event.code === "KeyC" && term.hasSelection()) {
    event.preventDefault();
    copySelection();
    return false;
  }
  return true;
});

function focusInput() {
  if (prefs.mode === "line") lineText.focus();
  else term.focus();
}

let sendingSince = 0;

setInterval(() => {
  const now = performance.now();
  const { pending } = sender;
  if (!pending) {
    $("sending").hidden = true;
    sendingSince = now;
  } else if (now - sendingSince >= SENDING_SHOWN_AFTER_MS) {
    const stalled = now - lastSentAt > STALLED_AFTER_MS;
    $("sending-text").textContent =
      `${stalled ? "Waiting for the serial port" : "Sending"}: ${formatBytes(pending)} left`;
    $("sending").hidden = false;
  }
}, SENDING_POLL_MS);

$("cancel").addEventListener("click", () => {
  sender.cancel();
  focusInput();
});

/* --- Header and settings --- */

function showPrefs() {
  for (const button of document.querySelectorAll("[data-pref]")) {
    button.setAttribute("aria-pressed", prefs[button.dataset.pref] === button.dataset.value);
  }
  $("echo").checked = prefs.echo;
  $("timestamps").checked = prefs.timestamps;
  $("line").hidden = prefs.mode !== "line";
}

for (const button of document.querySelectorAll("[data-pref]")) {
  button.addEventListener("click", () => {
    setPref(button.dataset.pref, button.dataset.value);
    showPrefs();
    if (button.dataset.pref === "mode") focusInput();
  });
}
$("echo").addEventListener("change", (event) => setPref("echo", event.target.checked));
$("timestamps").addEventListener("change", (event) => {
  if (connection.state !== "open") {
    event.target.checked = prefs.timestamps;
    notify("Not connected: arrival times cannot be switched now");
    return;
  }
  setPref("timestamps", event.target.checked);
  feed.restart();
  stamper = new Timestamper();
  connection.replay();
});

/* The shared slide-over: settings, record and wiring in one panel (panels.js owns
 * its open/closed state, the close button and Escape). */
const panels = createPanels({ panel: $("panel"), settingsButton: $("settings"), closeButton: $("close") });
$("settings").addEventListener("click", () => panels.toggle());
$("show-wiring").addEventListener("click", () => {
  panels.open();
  $("wiring").scrollIntoView();
});

/* --- The tool rail and the tool views --- */

function buildRail() {
  const list = $("rail-list");
  for (const id of TOOL_IDS) {
    const item = document.createElement("li");
    const button = document.createElement("button");
    button.type = "button";
    button.className = "rail-item";
    button.dataset.tool = id;
    button.title = TOOL_NAMES[id];
    button.innerHTML =
      `<svg class="rail-icon" viewBox="0 0 24 24" aria-hidden="true" focusable="false">${TOOL_ICONS[id]}</svg>` +
      `<span class="rail-label">${TOOL_NAMES[id]}</span>`;
    button.addEventListener("click", () => selectTool(id));
    item.append(button);
    list.append(item);
  }
}

/* --- The I2C view: the scan, the comm panel and the rate selector --- */

/* The view's own state the wire does not report back: the rate in force, the
 * address the comm panel works on, and the bytes of the write in flight. */
const i2cState = { rate: I2C_RATES[0], address: 0, pendingWrite: 0, scanning: false };

const hexAddress = (address) => `0x${address.toString(16).toUpperCase().padStart(2, "0")}`;

function buildI2cView() {
  const view = document.createElement("section");
  view.className = "tool-view tool-i2c";
  view.id = "view-i2c";
  view.dataset.tool = "i2c";
  view.setAttribute("aria-label", "I2C tool");
  view.innerHTML = `
    <header>
      <h2 class="tool-name">I2C</h2>
      <p class="run-state" data-run="i2c" data-running="false">stopped</p>
      <div class="tools">
        <div class="segments" role="group" aria-label="Bus rate">
          ${I2C_RATES.map((hz) => `<button type="button" data-i2c-rate="${hz}"
            aria-pressed="${String(hz === i2cState.rate)}">${hz / 1000} kHz</button>`).join("")}
        </div>
        <button type="button" class="primary" data-run-button="i2c">Start</button>
      </div>
    </header>
    <div class="i2c-body">
      <p class="i2c-help">Scan probes ${hexAddress(I2C_SCAN_FIRST)}-${hexAddress(I2C_SCAN_LAST)} for
      acknowledgements. A slot EEPROM may answer at 0x50-0x57; a board without pull-ups on
      SDA/SCL may need external ones.</p>
      <div class="i2c-scan">
        <button type="button" data-i2c-scan>Scan</button>
        <p class="i2c-note" data-i2c-note hidden></p>
        <ul class="i2c-results" data-i2c-results aria-label="Scan results"></ul>
      </div>
      <section class="i2c-comm" data-i2c-comm hidden aria-label="Communication">
        <h3 class="i2c-comm-title" data-i2c-title></h3>
        <div class="i2c-fields">
          <label>Address<input data-i2c-addr type="text" inputmode="text" autocomplete="off" spellcheck="false"></label>
          <label>Register<input data-i2c-reg type="text" value="00" inputmode="text" autocomplete="off" spellcheck="false"></label>
          <label>Width<select data-i2c-width>
            <option value="8">8-bit</option>
            <option value="16">16-bit</option>
          </select></label>
          <label>Data (hex)<input data-i2c-data type="text" placeholder="A1B2" inputmode="text" autocomplete="off" spellcheck="false"></label>
          <label>Length<input data-i2c-len type="number" value="8" min="1" max="${I2C_MAX_READ}"></label>
        </div>
        <p class="i2c-out" data-i2c-out aria-live="polite"></p>
        <div class="tools">
          <button type="button" data-i2c-write>Write</button>
          <button type="button" data-i2c-read>Read</button>
          <button type="button" data-i2c-write_reg>Write reg</button>
          <button type="button" data-i2c-read_reg>Read reg</button>
          <button type="button" data-i2c-close>Close</button>
        </div>
      </section>
      <p class="tool-event" data-event="i2c" hidden></p>
    </div>`;
  $("views").append(view);

  view.querySelector("[data-run-button]").addEventListener("click", () => runTool("i2c"));
  view.querySelector("[data-i2c-scan]").addEventListener("click", () => {
    const note = view.querySelector("[data-i2c-note]");
    const scanButton = view.querySelector("[data-i2c-scan]");
    if (!sendI2c(i2cCommand("scan"))) return;
    i2cState.scanning = true;
    note.textContent = `Scanning 0x${hexAddress(I2C_SCAN_FIRST)}-0x${hexAddress(I2C_SCAN_LAST)}...`;
    note.hidden = false;
    scanButton.disabled = true;
  });
  for (const button of view.querySelectorAll("[data-i2c-rate]")) {
    button.addEventListener("click", () => {
      sendI2c(i2cCommand("set_rate", { hz: Number(button.dataset.i2cRate) }));
    });
  }
  const transfers = { write: "write", read: "read", write_reg: "write_reg", read_reg: "read_reg" };
  for (const [attribute, kind] of Object.entries(transfers)) {
    view.querySelector(`[data-i2c-${attribute}]`).addEventListener("click", () => i2cTransfer(kind));
  }
  view.querySelector("[data-i2c-close]").addEventListener("click", () => {
    view.querySelector("[data-i2c-comm]").hidden = true;
    i2cState.address = 0;
  });
}

/* Sends one I2C command; false when the page could not send it, so the caller
 * can leave its pending state (the disabled scan button) alone. */
function sendI2c(message) {
  if (connection.proto < 2) {
    notify("The Mosaico speaks protocol 1, which has no tool channels");
    return false;
  }
  if (!connection.command(message)) {
    notify(NOT_CONNECTED);
    return false;
  }
  return true;
}

/* The one answer a command gets: the scan fills the list, the rate marks the
 * selector, and a read or write shows its outcome in the comm panel's OUT line.
 * Failures arrive here too but receive() has already notified with the code. */
function handleI2cResult(message) {
  const { cmd } = message;
  if (cmd === "scan") {
    endI2cScan();
    if (message.ok === false) {
      /* The notice carries the code; drop the stale "Scanning..." note. */
      document.querySelector("#view-i2c [data-i2c-note]").hidden = true;
      return;
    }
    renderI2cScan(message.data);
    return;
  }
  if (message.ok === false) return;
  if (cmd === "set_rate") {
    const hz = typeof message.data?.hz === "number" ? message.data.hz : null;
    if (hz !== null) {
      i2cState.rate = hz;
      renderI2cRates();
    }
  } else if (cmd === "read" || cmd === "read_reg") {
    showI2cOut(formatHexResult(message.data?.data));
  } else if (cmd === "write" || cmd === "write_reg") {
    showI2cOut(`wrote ${i2cState.pendingWrite}`);
    i2cState.pendingWrite = 0;
  }
}

/* The scan is over however it went: the button works again and the flag clears. */
function endI2cScan() {
  i2cState.scanning = false;
  document.querySelector("#view-i2c [data-i2c-scan]").disabled = false;
}

function renderI2cScan(data) {
  const { rows, nhits, truncated } = scanRows(data);
  const list = document.querySelector("#view-i2c [data-i2c-results]");
  list.replaceChildren();
  for (const row of rows) {
    const item = document.createElement("li");
    const button = document.createElement("button");
    button.type = "button";
    button.textContent = row.eeprom ? `${hexAddress(row.address)} EEPROM?` : hexAddress(row.address);
    button.addEventListener("click", () => pickI2cAddress(row.address));
    item.append(button);
    list.append(item);
  }
  const note = document.querySelector("#view-i2c [data-i2c-note]");
  note.textContent = truncated ? `${nhits} devices, showing ${rows.length}`
    : nhits === 0 ? "No devices found"
    : `${nhits} device${nhits === 1 ? "" : "s"} found`;
  note.hidden = false;
}

function renderI2cRates() {
  for (const button of document.querySelectorAll("#view-i2c [data-i2c-rate]")) {
    button.setAttribute("aria-pressed", String(Number(button.dataset.i2cRate) === i2cState.rate));
  }
}

/* Tapping a scan result opens the comm panel on that address. */
function pickI2cAddress(address) {
  i2cState.address = address;
  const view = $("view-i2c");
  view.querySelector("[data-i2c-addr]").value = hexAddress(address);
  view.querySelector("[data-i2c-title]").textContent = `Address ${hexAddress(address)}`;
  view.querySelector("[data-i2c-out]").textContent = "";
  view.querySelector("[data-i2c-comm]").hidden = false;
}

/* One comm action: read the fields, shape the command, send it. The fields are
 * hex the way the device's keypad reads them; the length is a byte count. */
function i2cTransfer(kind) {
  const view = $("view-i2c");
  const addr = parseScalar(view.querySelector("[data-i2c-addr]").value);
  if (addr === null || addr < I2C_SCAN_FIRST || addr > I2C_SCAN_LAST) {
    notify(`Address: hex ${hexAddress(I2C_SCAN_FIRST)}-${hexAddress(I2C_SCAN_LAST)}, the scan range`);
    return;
  }
  i2cState.address = addr;
  const args = { addr };
  if (kind === "write_reg" || kind === "read_reg") {
    const reg = parseScalar(view.querySelector("[data-i2c-reg]").value);
    if (reg === null || reg < 0 || reg > 0xff) {
      notify("Register: one hex byte (00-FF)");
      return;
    }
    args.reg = reg;
    args.width = Number(view.querySelector("[data-i2c-width]").value);
  }
  if (kind === "read" || kind === "read_reg") {
    const len = parseInt(view.querySelector("[data-i2c-len]").value, 10);
    if (!Number.isInteger(len) || len < 1 || len > I2C_MAX_READ) {
      notify(`Length: 1-${I2C_MAX_READ} bytes`);
      return;
    }
    args.len = len;
  } else {
    const data = parseHexData(view.querySelector("[data-i2c-data]").value);
    if (data === null || data.length === 0) {
      notify("Data: whole hex bytes, e.g. A1B2");
      return;
    }
    args.data = data;
    i2cState.pendingWrite = data.length / 2;
  }
  const message = i2cCommand(kind, args);
  if (message === null) {
    notify("The Mosaico could not read the I2C command.");
    return;
  }
  sendI2c(message);
}

function showI2cOut(text) {
  document.querySelector("#view-i2c [data-i2c-out]").textContent = text;
}

/* --- The SPI view: the JEDEC readout, the op form and the hex dump --- */

/* The view's own state the wire does not report back: the address and length
 * the op in flight asked for, so its result line can name them. */
const spiState = { addr: 0, len: 0 };

/* What the progress note says while an op is in flight, until its answer lands. */
const SPI_PROGRESS = {
  jedec: "Reading the ID...",
  read: "Reading...",
  program: "Programming...",
  verify: "Verifying...",
  erase_sector: "Erasing the sector...",
  erase_chip: "Erasing the whole chip — this can take a while...",
  raw: "Sending...",
};

const hexFlash = (addr) => `0x${addr.toString(16).toUpperCase().padStart(6, "0")}`;

function buildSpiView() {
  const view = document.createElement("section");
  view.className = "tool-view tool-spi";
  view.id = "view-spi";
  view.dataset.tool = "spi";
  view.setAttribute("aria-label", "SPI tool");
  view.innerHTML = `
    <header>
      <h2 class="tool-name">SPI</h2>
      <p class="run-state" data-run="spi" data-running="false">stopped</p>
      <div class="tools">
        <div class="segments" role="group" aria-label="Clock">
          ${SPI_CLOCKS.map((hz) => `<button type="button" data-spi-clock="${hz}"
            aria-pressed="${String(hz === SPI_CLOCKS[2])}">${spiClockText(hz)}</button>`).join("")}
        </div>
        <button type="button" class="primary" data-run-button="spi">Start</button>
      </div>
    </header>
    <div class="spi-body">
      <p class="spi-help">Reads, programs and erases the bench SPI flash, 3.3 V only
      (SCLK 55, MOSI 53, MISO 19, CS 48). Programming is explicit: it never erases
      first, and writing over set bits needs an erase. Above
      ${spiClockText(SPI_WARN_HZ)} the bench wiring warning applies.</p>
      <div class="spi-id">
        <button type="button" data-spi-jedec>JEDEC ID</button>
        <code class="spi-id-value" data-spi-id>—</code>
      </div>
      <section class="spi-op" aria-label="Operation">
        <div class="spi-fields">
          <label>Address (hex)<input data-spi-addr type="text" value="000000" inputmode="text" autocomplete="off" spellcheck="false"></label>
          <label>Data (hex)<input data-spi-data type="text" placeholder="DEADBEEF" inputmode="text" autocomplete="off" spellcheck="false"></label>
          <label>Length<input data-spi-len type="number" value="16" min="1" max="${SPI_MAX_READ}"></label>
        </div>
        <p class="spi-out" data-spi-out aria-live="polite"></p>
        <div class="tools">
          <button type="button" data-spi-read>Read</button>
          <button type="button" data-spi-program>Program</button>
          <button type="button" data-spi-verify>Verify</button>
          <button type="button" data-spi-erase_sector>Erase sector</button>
          <button type="button" data-spi-erase_chip>Erase chip</button>
          <button type="button" data-spi-raw>Raw</button>
        </div>
        <p class="spi-note" data-spi-note hidden></p>
      </section>
      <p class="tool-event" data-event="spi" hidden></p>
    </div>`;
  $("views").append(view);

  view.querySelector("[data-run-button]").addEventListener("click", () => runTool("spi"));
  view.querySelector("[data-spi-jedec]").addEventListener("click", () => spiOp("jedec"));
  for (const button of view.querySelectorAll("[data-spi-clock]")) {
    button.addEventListener("click", () => {
      sendSpi(spiCommand("set_clock", { hz: Number(button.dataset.spiClock) }));
    });
  }
  for (const kind of ["read", "program", "verify", "erase_sector", "raw"]) {
    view.querySelector(`[data-spi-${kind}]`).addEventListener("click", () => spiOp(kind));
  }
  /* The chip erase is destructive and holds the bus for its whole duration, so
   * the page asks first; only the dialog's accept sends the confirmed command. */
  view.querySelector("[data-spi-erase_chip]").addEventListener("click", () => {
    $("confirm-spi-erase").showModal();
  });
}

/* Sends one SPI command; false when the page could not send it. */
function sendSpi(message) {
  if (connection.proto < 2) {
    notify("The Mosaico speaks protocol 1, which has no tool channels");
    return false;
  }
  if (!connection.command(message)) {
    notify(NOT_CONNECTED);
    return false;
  }
  return true;
}

/* One op: read the fields, shape the command, send it, and show the progress
 * note until the one answer lands. The fields are hex the way the device's
 * keypad reads them; the length is a read's byte count. */
function spiOp(kind) {
  const view = $("view-spi");
  const args = {};
  if (kind !== "jedec") {
    const addr = parseScalar(view.querySelector("[data-spi-addr]").value);
    if (addr === null || addr < 0 || addr > SPI_ADDR_MAX) {
      notify(`Address: hex up to ${SPI_ADDR_MAX.toString(16).toUpperCase()}, the 24-bit flash space`);
      return;
    }
    args.addr = addr;
    spiState.addr = addr;
  }
  if (kind === "read") {
    const len = parseInt(view.querySelector("[data-spi-len]").value, 10);
    if (!Number.isInteger(len) || len < 1 || len > SPI_MAX_READ) {
      notify(`Length: 1-${SPI_MAX_READ} bytes`);
      return;
    }
    args.len = len;
    spiState.len = len;
  } else if (kind === "program" || kind === "verify" || kind === "raw") {
    const data = parseHexData(view.querySelector("[data-spi-data]").value);
    if (data === null || data.length === 0) {
      notify("Data: whole hex bytes, e.g. DEADBEEF");
      return;
    }
    if (data.length > SPI_MAX_DATA * 2) {
      notify(`Data: at most ${SPI_MAX_DATA} bytes`);
      return;
    }
    args.data = data;
    spiState.len = data.length / 2;
  } else if (kind === "erase_chip") {
    args.confirmed = true;
  }
  const message = spiCommand(kind, args);
  if (message === null) {
    notify("The Mosaico could not read the SPI command.");
    return;
  }
  if (!sendSpi(message)) return;
  const note = view.querySelector("[data-spi-note]");
  note.textContent = SPI_PROGRESS[kind];
  note.hidden = false;
  showSpiOut("");
}

/* The one answer a command gets: the ID fills its readout, a read fills the
 * hex dump, and every other op names its outcome in the OUT line. Failures
 * arrive here too, but receive() has already notified with the code. */
function handleSpiResult(message) {
  const { cmd } = message;
  const view = $("view-spi");
  view.querySelector("[data-spi-note]").hidden = true;
  if (cmd === "start") {
    /* The bus is up: ask what the service holds, the clock and the last ID. */
    if (message.ok === true) sendSpi(spiCommand("state"));
    return;
  }
  if (message.ok === false) return;
  if (cmd === "jedec") {
    const id = formatSpiId(message.data?.id);
    view.querySelector("[data-spi-id]").textContent = id === "" ? "—" : id;
    showSpiOut(`ID ${id}`);
  } else if (cmd === "state") {
    renderSpiState(message.data);
  } else if (cmd === "set_clock") {
    const hz = typeof message.data?.hz === "number" ? message.data.hz : null;
    if (hz !== null) {
      renderSpiClock(hz);
      showSpiOut(message.data.warning === true
        ? `clock ${spiClockText(hz)} — above ${spiClockText(SPI_WARN_HZ)} the wiring warning applies`
        : `clock ${spiClockText(hz)}`);
    }
  } else if (cmd === "read") {
    showSpiOut(formatSpiDump(message.data?.data, spiState.addr));
  } else if (cmd === "program") {
    showSpiOut(`wrote ${spiState.len} bytes at ${hexFlash(spiState.addr)}`);
  } else if (cmd === "verify") {
    const { match, first_bad } = message.data ?? {};
    showSpiOut(match === true ? "match"
      : `mismatch at offset 0x${(first_bad ?? 0).toString(16).toUpperCase().padStart(4, "0")}`);
  } else if (cmd === "erase_sector") {
    showSpiOut(`sector ${hexFlash(spiState.addr & ~0xfff)} erased`);
  } else if (cmd === "erase_chip") {
    showSpiOut("chip erased");
  } else if (cmd === "raw") {
    showSpiOut(`sent ${spiState.len} bytes`);
  }
}

function showSpiOut(text) {
  $("view-spi").querySelector("[data-spi-out]").textContent = text;
}

/* The clock marks follow the clock in force, as the device's strip does. */
function renderSpiClock(hz) {
  for (const button of document.querySelectorAll("#view-spi [data-spi-clock]")) {
    button.setAttribute("aria-pressed", String(Number(button.dataset.spiClock) === hz));
  }
}

/* The state answer: the clock in force and the last ID when there is one. */
function renderSpiState(data) {
  const hz = typeof data?.clock_hz === "number" ? data.clock_hz : null;
  if (hz !== null) renderSpiClock(hz);
  const id = formatSpiId(data?.id);
  if (id !== "") $("view-spi").querySelector("[data-spi-id]").textContent = id;
}

$("confirm-spi-erase").addEventListener("close", () => {
  if ($("confirm-spi-erase").returnValue !== "erase") return;
  spiOp("erase_chip");
});

/* --- The ADC view: the live voltmeter, the trigger form and the capture plot --- */

/* The view's own state the wire does not report back: the live polling timer,
 * the last live reading, the capture reassembly in flight, its plane map, and
 * the last finished capture with the trigger position the plot marks. */
const adcState = {
  pollTimer: null,
  live: null,      /* The last state answer's data. */
  stream: null,    /* The createCaptureStream() of the capture being streamed. */
  map: null,       /* The streamed capture's plane -> logical channel map. */
  last: null,      /* {capture, triggerIndex} of the plotted capture. */
  plotA: 0,        /* The two plot picks' logical channels. */
  plotB: 1,
  plot: null,      /* The plot.js instance of the capture canvas. */
};

/* The live table refreshes once a second while the tool runs. */
const ADC_POLL_MS = 1000;

function buildAdcView() {
  const view = document.createElement("section");
  view.className = "tool-view tool-adc";
  view.id = "view-adc";
  view.dataset.tool = "adc";
  view.setAttribute("aria-label", "ADC tool");
  view.innerHTML = `
    <header>
      <h2 class="tool-name">ADC</h2>
      <p class="run-state" data-run="adc" data-running="false">stopped</p>
      <div class="tools">
        <div class="segments" role="group" aria-label="Sample rate">
          ${ADC_RATES.map((hz) => `<button type="button" data-adc-rate="${hz}"
            aria-pressed="${String(hz === 10)}">${hz} S/s</button>`).join("")}
        </div>
        <label class="adc-avg">Averaging
          <select data-adc-avg>
            ${ADC_AVERAGING.map((n) => `<option value="${n}">x${n}</option>`).join("")}
          </select>
        </label>
        <button type="button" class="primary" data-run-button="adc">Start</button>
      </div>
    </header>
    <div class="adc-body">
      <p class="adc-help">Keep the source impedance low: the sample-and-hold charges
      through it. Never drive a pin above 3.3 V. A floating pin reads noise, so connect
      it or expect a wandering reading. GPIO53 (CH3) is ADC2, which Wi-Fi traffic
      disturbs; it is optional and the tool runs degraded without it.</p>
      <table class="adc-live" aria-label="Live channels">
        <thead>
          <tr><th>Channel</th><th>mV</th><th>min / max / mean</th><th>Capture</th></tr>
        </thead>
        <tbody>
          ${Array.from({ length: ADC_CHANNELS }, (_, ch) => `
          <tr>
            <th scope="row">CH${ch} &middot; GPIO${ADC_PINS[ch]}</th>
            <td data-adc-mv="${ch}">--</td>
            <td data-adc-stats="${ch}">--</td>
            <td><label><input type="checkbox" data-adc-ch="${ch}"
              aria-label="Record CH${ch}"> record</label></td>
          </tr>`).join("")}
        </tbody>
      </table>
      <p class="adc-note" data-adc-note hidden>Uncalibrated: mV are indicative; the
      documented model puts 0 V at raw 2196. Raw counts are exact.</p>
      <section class="adc-capture" aria-label="Capture">
        <h3>Capture</h3>
        <div class="adc-fields">
          <label>Trigger channel<select data-adc-trig-ch></select></label>
          <label>Level<input data-adc-trig-level type="number" value="2048" min="0"
            max="${ADC_LEVEL_MAX}"></label>
          <label>Edge<select data-adc-trig-edge>
            <option value="0">rising</option>
            <option value="1">falling</option>
          </select></label>
          <label>Pre<input data-adc-trig-pre type="number" value="512" min="0"></label>
          <label>Post<input data-adc-trig-post type="number" value="4096" min="0"></label>
        </div>
        <div class="tools">
          <button type="button" class="primary" data-adc-arm>Capture</button>
          <button type="button" data-adc-stop hidden>Stop</button>
        </div>
        <p class="adc-status" data-adc-status aria-live="polite">Idle.</p>
        <div class="adc-fields">
          <label>Plot A<select data-adc-plot-a></select></label>
          <label>Plot B<select data-adc-plot-b></select></label>
        </div>
        <canvas class="adc-plot" data-adc-plot width="960" height="320" role="img"
          aria-label="Capture plot"></canvas>
        <p class="adc-summary" data-adc-summary hidden></p>
      </section>
      <p class="tool-event" data-event="adc" hidden></p>
    </div>`;
  $("views").append(view);
  adcState.plot = createPlot(view.querySelector("[data-adc-plot]"));

  view.querySelector("[data-run-button]").addEventListener("click", () => runTool("adc"));
  for (const button of view.querySelectorAll("[data-adc-rate]")) {
    button.addEventListener("click", () => {
      sendAdc(adcCommand("set_rate", { hz: Number(button.dataset.adcRate) }));
    });
  }
  view.querySelector("[data-adc-avg]").addEventListener("change", (event) => {
    sendAdc(adcCommand("set_averaging", { n: Number(event.target.value) }));
  });
  for (const box of view.querySelectorAll("[data-adc-ch]")) {
    box.addEventListener("change", () => {
      sendAdc(adcCommand("enable", { ch: Number(box.dataset.adcCh), on: box.checked }));
    });
  }
  view.querySelector("[data-adc-arm]").addEventListener("click", adcArm);
  view.querySelector("[data-adc-stop]").addEventListener("click", () => {
    sendAdc(adcCommand("capture_stop"));
  });
  for (const [attribute, which] of [["plot-a", "plotA"], ["plot-b", "plotB"]]) {
    view.querySelector(`[data-adc-${attribute}]`).addEventListener("change", (event) => {
      adcState[which] = Number(event.target.value);
      adcPlotRender();
    });
  }
}

/* Sends one ADC command; false when the page could not send it. */
function sendAdc(message) {
  if (connection.proto < 2) {
    notify("The Mosaico speaks protocol 1, which has no tool channels");
    return false;
  }
  if (!connection.command(message)) {
    notify(NOT_CONNECTED);
    return false;
  }
  return true;
}

/* The live polling follows the device's grant, so a start from anywhere and a
 * stop from anywhere both settle it; the tick itself skips a lost connection. */
function adcSyncPolling(running) {
  if (running && adcState.pollTimer === null) {
    adcState.pollTimer = setInterval(() => {
      if (toolState.grants.adc?.running !== true) {
        adcSyncPolling(false);
        return;
      }
      if (connection.state === "open") sendAdc(adcCommand("state"));
    }, ADC_POLL_MS);
    sendAdc(adcCommand("state")); /* The first reading at once. */
  } else if (!running && adcState.pollTimer !== null) {
    clearInterval(adcState.pollTimer);
    adcState.pollTimer = null;
  }
}

/* The active channels as the device orders them: enabled and granted, ascending.
 * The trigger channel goes on the wire as the plane index of this map. */
function adcActiveMap() {
  const live = adcState.live;
  if (live && Array.isArray(live.ch)) {
    const map = [];
    for (let ch = 0; ch < ADC_CHANNELS; ch++) {
      const row = live.ch[ch];
      if (row?.on === true && row?.active === true) map.push(ch);
    }
    return map;
  }
  /* No reading yet: the checkboxes and the grant say the same thing. */
  const pins = toolState.grants.adc?.pins ?? [];
  const map = [];
  for (let ch = 0; ch < ADC_CHANNELS; ch++) {
    const box = document.querySelector(`#view-adc [data-adc-ch="${ch}"]`);
    if (box?.checked === true && pins.includes(ADC_PINS[ch])) map.push(ch);
  }
  return map;
}

function adcArm() {
  const view = $("view-adc");
  const map = adcActiveMap();
  const wanted = Number(view.querySelector("[data-adc-trig-ch]").value);
  const channel = map.indexOf(wanted);
  if (channel < 0) {
    notify(`Trigger channel CH${wanted} is not recording`);
    return;
  }
  const level = view.querySelector("[data-adc-trig-level]").value.trim();
  const pre = view.querySelector("[data-adc-trig-pre]").value.trim();
  const post = view.querySelector("[data-adc-trig-post]").value.trim();
  if (!/^\d+$/.test(level) || Number(level) > ADC_LEVEL_MAX) {
    notify(`Level: 0-${ADC_LEVEL_MAX} raw`);
    return;
  }
  if (!/^\d+$/.test(pre) || !/^\d+$/.test(post)) {
    notify("Pre and post: whole frame counts");
    return;
  }
  const args = {
    channel,
    level: Number(level),
    edge: Number(view.querySelector("[data-adc-trig-edge]").value),
    pre: Number(pre),
    post: Number(post),
  };
  const message = adcCommand("capture_arm", args);
  if (message === null) {
    notify("The Mosaico could not read the ADC command.");
    return;
  }
  adcState.stream = createCaptureStream();
  adcState.map = null;
  adcState.last = null;
  adcSummary(null);
  if (!sendAdc(message)) {
    adcState.stream = null;
    return;
  }
  adcStatus("Arming the capture...");
}

/* One capture chunk as connection.js decoded it: into the reassembly in flight. */
function adcCaptureChunk(chunk) {
  adcState.stream?.push(chunk);
}

/* The done notice ends the stream; the bookkeeping answer carries the trigger
 * position the plot marks. */
function handleAdcEvent(message) {
  if (/capture done/i.test(message.text ?? "")) {
    sendAdc(adcCommand("capture_state"));
  }
}

/* The one answer a command gets. Failures arrive here too, but receive() has
 * already notified with the code. */
function handleAdcResult(message) {
  const { cmd } = message;
  if (message.ok === false) {
    if (cmd === "capture_arm") {
      adcState.stream = null;
      adcStatus("Idle.");
    }
    return;
  }
  const data = message.data;
  switch (cmd) {
    case "state":
      adcState.live = data;
      adcRenderLive(data);
      break;
    case "set_rate":
      adcMarkRate(data?.rate_hz);
      break;
    case "set_averaging":
      adcMarkAveraging(data?.averaging);
      break;
    case "enable":
      sendAdc(adcCommand("state")); /* The rows and the trigger picks follow. */
      break;
    case "capture_arm":
      adcState.map = Array.isArray(data?.map) ? [...data.map] : [];
      adcCaptureButtons("armed");
      adcFillPlotPicks();
      adcStatus("Capture armed: waiting for the trigger");
      /* The device streams the window to this viewer when it completes. */
      sendAdc(adcCommand("capture_read"));
      break;
    case "capture_read":
      if (data?.state === 0) adcStatus("Nothing to stream: arm a capture first.");
      break;
    case "capture_stop": {
      adcCaptureButtons("idle");
      const captured = typeof data?.captured === "number" ? data.captured : 0;
      adcStatus(`Capture stopped: ${captured} samples${data?.partial ? " (partial)" : ""}`);
      break;
    }
    case "capture_state":
      adcCaptureState(data);
      break;
    default:
      break;
  }
}

/* The capture bookkeeping at DONE: the summary text and the plot. */
function adcCaptureState(data) {
  const state = data?.state;
  if (state === 1) {
    adcStatus("Capture armed: waiting for the trigger");
    return;
  }
  if (state === 2) {
    adcStatus(`Capturing: ${typeof data?.fed === "number" ? data.fed : 0} samples fed`);
    return;
  }
  if (state !== 3) return;
  const captured = typeof data?.captured === "number" ? data.captured : 0;
  const dropped = typeof data?.dropped === "number" ? data.dropped : 0;
  const partial = data?.partial === true;
  const text = `Capture done: ${captured} samples` +
    (dropped > 0 ? `, ${dropped} dropped` : "") + (partial ? " (partial)" : "");
  adcStatus(text);
  adcCaptureButtons("idle");
  if (Array.isArray(data?.map) && data.map.length > 0) adcState.map = [...data.map];
  /* The plane map carries each plane's logical channel, so the plot converts
   * with the right SAR polarity (even channels are N-side, inverted). */
  const capture = adcState.stream?.finish(captured, adcState.map) ?? null;
  if (capture && capture.rate > 0) {
    adcState.last = { capture, triggerIndex: Number(data?.trigger_index) || 0 };
    adcPlotRender();
  }
  adcSummary(capture);
}

function adcStatus(text) {
  document.querySelector("#view-adc [data-adc-status]").textContent = text;
}

/* The arm button waits while a window is armed; the stop button appears with it. */
function adcCaptureButtons(mode) {
  const arm = document.querySelector("#view-adc [data-adc-arm]");
  const stop = document.querySelector("#view-adc [data-adc-stop]");
  arm.disabled = mode === "armed";
  stop.hidden = mode !== "armed";
}

function adcMarkRate(hz) {
  for (const button of document.querySelectorAll("#view-adc [data-adc-rate]")) {
    button.setAttribute("aria-pressed", String(Number(button.dataset.adcRate) === hz));
  }
}

function adcMarkAveraging(n) {
  const select = document.querySelector("#view-adc [data-adc-avg]");
  if (ADC_AVERAGING.includes(n)) select.value = String(n);
}

/* The live table: the rate and averaging marks, the calibration note, and one
 * row per channel — off, no pin, or the millivolts with the window statistics. */
function adcRenderLive(data) {
  const view = $("view-adc");
  adcMarkRate(data?.rate_hz);
  adcMarkAveraging(data?.averaging);
  view.querySelector("[data-adc-note]").hidden = data?.calibrated === true;
  const rows = Array.isArray(data?.ch) ? data.ch : [];
  const map = [];
  for (let ch = 0; ch < ADC_CHANNELS; ch++) {
    const row = rows[ch];
    const box = view.querySelector(`[data-adc-ch="${ch}"]`);
    if (box && row) box.checked = row.on === true;
    const mv = view.querySelector(`[data-adc-mv="${ch}"]`);
    const stats = view.querySelector(`[data-adc-stats="${ch}"]`);
    if (!row) continue;
    if (row.on !== true) {
      mv.textContent = "off";
      stats.textContent = "--";
    } else if (row.active !== true) {
      mv.textContent = "no pin";
      stats.textContent = "--";
    } else {
      map.push(ch);
      mv.textContent = `${row.mv} mV`;
      stats.textContent = `${row.min} / ${row.max} / ${row.mean}`;
    }
  }
  adcFillTrigPicks(map);
}

/* The trigger channel pick offers the recording channels; the current choice
 * stays when it still records. */
function adcFillTrigPicks(map) {
  const select = document.querySelector("#view-adc [data-adc-trig-ch]");
  const wanted = Number(select.value);
  select.replaceChildren(...map.map((ch) => {
    const option = document.createElement("option");
    option.value = String(ch);
    option.textContent = `CH${ch}`;
    return option;
  }));
  if (map.length === 0) return;
  select.value = String(map.includes(wanted) ? wanted : map[0]);
}

/* The plot picks offer the streamed capture's channels; the defaults are its
 * first two. */
function adcFillPlotPicks() {
  const view = $("view-adc");
  const map = adcState.map ?? [];
  for (const [attribute, which] of [["plot-a", "plotA"], ["plot-b", "plotB"]]) {
    const select = view.querySelector(`[data-adc-${attribute}]`);
    select.replaceChildren(...map.map((ch) => {
      const option = document.createElement("option");
      option.value = String(ch);
      option.textContent = `CH${ch}`;
      return option;
    }));
  }
  if (map.length === 0) return;
  adcState.plotA = map[0];
  adcState.plotB = map[1] ?? map[0];
  view.querySelector("[data-adc-plot-a]").value = String(adcState.plotA);
  view.querySelector("[data-adc-plot-b]").value = String(adcState.plotB);
}

/* The two plotted channels, as the plane indices the capture carries them. */
function adcPlotChannels(capture) {
  const map = adcState.map ?? [];
  const wanted = [];
  for (const ch of [adcState.plotA, adcState.plotB]) {
    const plane = map.indexOf(ch);
    if (plane >= 0 && !wanted.some((entry) => entry.plane === plane)) {
      wanted.push({ ch, plane });
    }
  }
  return wanted.map(({ ch, plane }) => ({ samples: capture.planes[plane], label: `CH${ch}` }));
}

function adcPlotRender() {
  const last = adcState.last;
  if (last === null || adcState.plot === null) return;
  try {
    adcState.plot.setData(adcPlotChannels(last.capture), last.capture.rate, last.triggerIndex);
  } catch {
    /* A rate the plot cannot use; the numbers still stand. */
  }
}

/* The line under the plot: what the streamed window was. */
function adcSummary(capture) {
  const holder = document.querySelector("#view-adc [data-adc-summary]");
  if (capture === null) {
    holder.hidden = true;
    return;
  }
  holder.textContent = `${capture.rate} Hz · ${capture.channels} ch · trigger ` +
    `${capture.edge === 1 ? "falling" : "rising"} ${capture.level} · ${capture.frames} samples`;
  holder.hidden = false;
}

/* --- The PWM view: the mode control, the output strip, the frequency and
 * duty fields with their presets, and the pattern's runs editor --- */

/* The view's own state the wire does not report back: the runs table in edit,
 * the poll timer, and whether the fields have taken the device's settings at
 * this run (they are the user's afterwards, until the next start). The device
 * owns the truth; the table is the editor's. */
const pwmState = {
  runs: [{ level: 1, us: 1000 }], /* The editor's rows: one run at 1 ms to start. */
  pollTimer: null,
  armed: false,
};

/* The live refresh follows the device's grant, once a second, as the ADC's. */
const PWM_POLL_MS = 1000;

function buildPwmView() {
  const view = document.createElement("section");
  view.className = "tool-view tool-pwm";
  view.id = "view-pwm";
  view.dataset.tool = "pwm";
  view.setAttribute("aria-label", "PWM tool");
  view.innerHTML = `
    <header>
      <h2 class="tool-name">PWM</h2>
      <p class="run-state" data-run="pwm" data-running="false">stopped</p>
      <div class="tools">
        <div class="segments" role="group" aria-label="Mode">
          ${PWM_MODES.map((mode) => `<button type="button" data-pwm-mode="${mode.id}"
            aria-pressed="${String(mode.id === 0)}">${mode.name}</button>`).join("")}
        </div>
        <button type="button" class="primary" data-run-button="pwm">Start</button>
      </div>
    </header>
    <div class="pwm-body">
      <p class="pwm-help">One pin, GPIO${PWM_PIN}: the PWM output, the RMT pattern and the
      frequency counter all drive and read it. Never drive the pin above 3.3 V; the
      tool only ever outputs 0 V or 3.3 V itself.</p>
      <section class="pwm-output" aria-label="Output state" data-pwm-output-box hidden>
        <p class="pwm-readout">
          <span class="pwm-dot" data-pwm-stable data-stable="false" aria-hidden="true"></span>
          <span class="pwm-readout-hz" data-pwm-hz>--</span>
        </p>
        <p class="pwm-output-state" data-pwm-output>Output stopped.</p>
      </section>
      <section class="pwm-panel" data-pwm-panel="0" aria-label="PWM output">
        <div class="pwm-fields">
          <label>Frequency<input data-pwm-freq type="text" inputmode="numeric"
            aria-label="Frequency in hertz" value="1000"> Hz</label>
          <label>Duty<input data-pwm-duty type="text" inputmode="decimal"
            aria-label="Duty in percent" value="50.0"> %</label>
          <div class="pwm-presets" role="group" aria-label="Frequency presets">
            ${PWM_FREQ_PRESETS.map((hz) => `<button type="button" data-pwm-preset="${hz}"
              aria-pressed="false">${formatFreq(hz)}</button>`).join("")}
          </div>
        </div>
        <div class="tools">
          <button type="button" class="primary" data-pwm-apply>Apply</button>
        </div>
      </section>
      <section class="pwm-panel" data-pwm-panel="1" aria-label="Frequency counter" hidden>
        <p class="pwm-help">The counter measures GPIO${PWM_PIN} from 1 Hz to 5 MHz. The
        dot is steady when the last two measurements agreed.</p>
        <div class="tools">
          <button type="button" data-pwm-measure>Measure now</button>
        </div>
      </section>
      <section class="pwm-panel" data-pwm-panel="2" aria-label="RMT pattern" hidden>
        <table class="pwm-runs" aria-label="Pattern runs">
          <thead><tr><th>Run</th><th>Level</th><th>Duration (hex µs)</th><th></th></tr></thead>
          <tbody data-pwm-runs></tbody>
        </table>
        <div class="tools">
          <button type="button" data-pwm-run-add>Add run</button>
        </div>
        <div class="pwm-fields">
          <label>Repeat<input data-pwm-repeat type="text" inputmode="numeric"
            aria-label="Repeat rate in hertz" value="1"> Hz</label>
        </div>
        <p class="pwm-summary" data-pwm-summary></p>
        <div class="tools">
          <button type="button" class="primary" data-pwm-pattern-load>Load pattern</button>
        </div>
      </section>
      <p class="tool-event" data-event="pwm" hidden></p>
    </div>`;
  $("views").append(view);

  view.querySelector("[data-run-button]").addEventListener("click", () => runTool("pwm"));
  for (const button of view.querySelectorAll("[data-pwm-mode]")) {
    button.addEventListener("click", () => {
      sendPwm(pwmCommand("set_mode", { mode: Number(button.dataset.pwmMode) }));
    });
  }
  for (const button of view.querySelectorAll("[data-pwm-preset]")) {
    button.addEventListener("click", () => {
      view.querySelector("[data-pwm-freq]").value = String(button.dataset.pwmPreset);
      pwmMarkPresets(Number(button.dataset.pwmPreset));
    });
  }
  view.querySelector("[data-pwm-apply]").addEventListener("click", pwmApply);
  view.querySelector("[data-pwm-measure]").addEventListener("click", () => {
    sendPwm(pwmCommand("freq_read"));
  });
  view.querySelector("[data-pwm-run-add]").addEventListener("click", pwmRunAdd);
  view.querySelector("[data-pwm-pattern-load]").addEventListener("click", pwmPatternLoad);
  pwmRunsRender();
}

/* Sends one PWM command; false when the page could not send it. */
function sendPwm(message) {
  if (message === null) return false;
  if (connection.proto < 2) {
    notify("The Mosaico speaks protocol 1, which has no tool channels");
    return false;
  }
  if (!connection.command(message)) {
    notify(NOT_CONNECTED);
    return false;
  }
  return true;
}

/* The live polling follows the device's grant, so a start from anywhere and a
 * stop from anywhere both settle it; the tick skips a lost connection. */
function pwmSyncPolling(running) {
  if (!running) {
    pwmState.armed = false; /* The fields take the device again at the next start. */
    /* Stopping clears the output state at once, as the snapshot contract says;
     * no further state answer will arrive to do it, so the view does. */
    pwmRenderOutput({ running: false });
    pwmRenderReadout(null);
  }
  if (running && pwmState.pollTimer === null) {
    pwmState.pollTimer = setInterval(() => {
      if (toolState.grants.pwm?.running !== true) {
        pwmSyncPolling(false);
        return;
      }
      if (connection.state === "open") sendPwm(pwmCommand("state"));
    }, PWM_POLL_MS);
    sendPwm(pwmCommand("state")); /* The first reading at once. */
  } else if (!running && pwmState.pollTimer !== null) {
    clearInterval(pwmState.pollTimer);
    pwmState.pollTimer = null;
  }
}

/* The one answer a command gets. Failures arrive here too, but receive() has
 * already notified with the code. Every command but freq_read answers with
 * the whole state, so the view re-renders from one parse. */
function handlePwmResult(message) {
  if (message.ok === false) return;
  const { cmd, data } = message;
  if (cmd === "freq_read") {
    pwmRenderReadout(data);
    return;
  }
  if (data === null || typeof data !== "object") return;
  pwmRenderState(data);
}

/* The whole state: the mode control and its panel, the fields until the user
 * types in them, the output strip and the readout. */
function pwmRenderState(data) {
  const view = $("view-pwm");
  const mode = PWM_MODES.some((entry) => entry.id === data.mode) ? data.mode : 0;
  for (const button of view.querySelectorAll("[data-pwm-mode]")) {
    button.setAttribute("aria-pressed", String(Number(button.dataset.pwmMode) === mode));
  }
  for (const panel of view.querySelectorAll("[data-pwm-panel]")) {
    panel.hidden = Number(panel.dataset.pwmPanel) !== mode;
  }
  const freqField = view.querySelector("[data-pwm-freq]");
  const dutyField = view.querySelector("[data-pwm-duty]");
  if (!pwmState.armed && data.running === true) {
    /* The fields take the device's settings when the tool comes up; the live
     * polling must not overwrite an edit in progress. */
    freqField.value = String(data.freq_hz);
    dutyField.value = (data.duty_millipct / 1000).toFixed(1);
    pwmMarkPresets(data.freq_hz);
    pwmState.armed = true;
  }
  pwmRenderOutput(data);
  pwmRenderReadout(data.freq);
}

/* The output strip: what the running mode puts on the pin, or "stopped". */
function pwmRenderOutput(data) {
  const box = document.querySelector("#view-pwm [data-pwm-output-box]");
  const line = document.querySelector("#view-pwm [data-pwm-output]");
  box.hidden = data.running !== true;
  if (data.running !== true) {
    line.textContent = "Output stopped.";
    return;
  }
  if (data.mode === 0) {
    line.textContent = `Output: ${formatFreq(data.freq_hz)} · ${formatDuty(data.duty_millipct)}`;
  } else if (data.mode === 1) {
    line.textContent = `Counting on GPIO${PWM_PIN}.`;
  } else {
    line.textContent = data.pattern_runs > 0
      ? `Pattern repeating: ${data.pattern_runs} runs · total ${formatDuration(data.pattern_total_us)} · ${data.pattern_repeat_hz} Hz`
      : "No pattern loaded.";
  }
}

/* The counter readout and its stability dot: "--" until there is a measurement. */
function pwmRenderReadout(freq) {
  const hz = typeof freq?.hz === "number" ? freq.hz : 0;
  document.querySelector("#view-pwm [data-pwm-hz]").textContent = formatFreq(hz);
  document.querySelector("#view-pwm [data-pwm-stable]").dataset.stable =
    String(freq?.stable === true);
}

function pwmMarkPresets(hz) {
  for (const button of document.querySelectorAll("#view-pwm [data-pwm-preset]")) {
    button.setAttribute("aria-pressed", String(Number(button.dataset.pwmPreset) === hz));
  }
}

/* The Apply button: the fields as whole hertz and percent with one decimal,
 * the duty converted to the wire's milli-percent. */
function pwmApply() {
  const view = $("view-pwm");
  const freqText = view.querySelector("[data-pwm-freq]").value.trim();
  const dutyText = view.querySelector("[data-pwm-duty]").value.trim();
  if (!/^\d+$/.test(freqText)) {
    notify("Frequency: whole hertz");
    return;
  }
  if (!/^\d+(\.\d)?$/.test(dutyText)) {
    notify("Duty: percent with one decimal");
    return;
  }
  const message = pwmCommand("set_pwm", {
    freq_hz: Number(freqText),
    duty_millipct: Math.round(Number(dutyText) * 1000),
  });
  if (message === null) {
    notify(`Frequency: ${PWM_FREQ_MIN}-${PWM_FREQ_MAX} Hz, duty: 0-100.0 %`);
    return;
  }
  sendPwm(message);
}

/* The runs editor: one row per run, the duration in hex as the table shows it. */
function pwmRunsRender() {
  const body = document.querySelector("#view-pwm [data-pwm-runs]");
  body.innerHTML = "";
  pwmState.runs.forEach((run, index) => {
    const row = document.createElement("tr");
    row.innerHTML = `
      <th scope="row">${index + 1}</th>
      <td><select data-pwm-run-level aria-label="Run ${index + 1} level">
        <option value="1"${run.level === 1 ? " selected" : ""}>High</option>
        <option value="0"${run.level === 0 ? " selected" : ""}>Low</option>
      </select></td>
      <td><input data-pwm-run-us type="text" inputmode="text" spellcheck="false"
        aria-label="Run ${index + 1} duration in hex microseconds"
        value="${run.us.toString(16).toUpperCase()}"></td>
      <td><button type="button" data-pwm-run-remove aria-label="Remove run ${index + 1}"${
        pwmState.runs.length === 1 ? " disabled" : ""}>✕</button></td>`;
    row.querySelector("[data-pwm-run-level]").addEventListener("change", (event) => {
      run.level = Number(event.target.value);
      pwmSummary();
    });
    const usField = row.querySelector("[data-pwm-run-us]");
    usField.addEventListener("change", () => {
      const us = parseHexDuration(usField.value);
      if (us === null || us > 0x7FFFFFFF) {
        notify("Duration: hex microseconds, 1 or more");
      } else {
        run.us = us;
      }
      usField.value = run.us.toString(16).toUpperCase();
      pwmSummary();
    });
    row.querySelector("[data-pwm-run-remove]").addEventListener("click", () => {
      pwmState.runs.splice(index, 1);
      pwmRunsRender();
    });
    body.append(row);
  });
  document.querySelector("#view-pwm [data-pwm-run-add]").disabled =
    pwmState.runs.length >= PWM_PATTERN_RUNS_MAX;
  pwmSummary();
}

function pwmRunAdd() {
  if (pwmState.runs.length >= PWM_PATTERN_RUNS_MAX) return;
  pwmState.runs.push({ level: 1, us: 1000 });
  pwmRunsRender();
}

/* The line under the editor: what the runs in the table add up to. */
function pwmSummary() {
  const holder = document.querySelector("#view-pwm [data-pwm-summary]");
  const total = pwmPatternTotal(pwmState.runs);
  holder.textContent = total === null
    ? "The runs do not add up to a legal pattern."
    : `${pwmState.runs.length} runs · total ${formatDuration(total)}`;
}

/* The Load button: the table as it stands, the repeat rate from its field; the
 * service validates the totals and the repeat period and answers with the state. */
function pwmPatternLoad() {
  const repeatText = $("view-pwm").querySelector("[data-pwm-repeat]").value.trim();
  if (!/^\d+$/.test(repeatText)) {
    notify("Repeat: whole hertz");
    return;
  }
  const message = pwmCommand("pattern_set", {
    repeat_hz: Number(repeatText),
    runs: pwmState.runs.map((run) => ({ level: run.level, us: run.us })),
  });
  if (message === null) {
    notify(`Pattern: ${PWM_PATTERN_RUNS_MIN}-${PWM_PATTERN_RUNS_MAX} runs, total 10 µs-10 s, ` +
      `repeat ${PWM_REPEAT_MIN_HZ}-${PWM_REPEAT_MAX_HZ} Hz`);
    return;
  }
  sendPwm(message);
}

function selectTool(id) {
  if (rail.selected === id) return;
  /* A new state: the selection is the viewer's own choice and never touches the
   * run state, so switching views sends no tool command. */
  rail = railSelect(rail, id);
  renderRail();
  renderViews();
  if (id === "uart" && connection.state === "open" && $("panel").hidden && !touch.matches) focusInput();
}

function renderRail() {
  for (const button of $("rail-list").querySelectorAll("[data-tool]")) {
    button.setAttribute("aria-current", String(button.dataset.tool === rail.selected));
  }
}

function renderViews() {
  for (const view of $("views").querySelectorAll(".tool-view")) {
    view.classList.toggle("active", view.dataset.tool === rail.selected);
  }
}

/* The run markers and the stub controls follow the device's grants. */
function renderTools() {
  for (const id of TOOL_IDS) {
    const running = toolState.grants[id]?.running === true;
    const railButton = $("rail-list").querySelector(`[data-tool="${id}"]`);
    if (railButton) railButton.setAttribute("data-running", String(running));
    const runState = document.querySelector(`[data-run="${id}"]`);
    if (!runState) continue; /* UART runs on its own and has no stub view. */
    runState.dataset.running = String(running);
    runState.textContent = running ? "running" : "stopped";
    const button = document.querySelector(`[data-run-button="${id}"]`);
    button.textContent = running ? "Stop" : "Start";
    button.setAttribute("aria-pressed", String(running));
    if (id === "adc") adcSyncPolling(running); /* The live table polls only while running. */
    if (id === "pwm") pwmSyncPolling(running); /* The output strip and the readout poll only while running. */
  }
}

function runTool(id) {
  /* The tool channels only exist once the device's hello announced protocol 2. */
  if (connection.proto < 2) {
    notify("The Mosaico speaks protocol 1, which has no tool channels");
    return;
  }
  const running = toolState.grants[id]?.running === true;
  try {
    if (!connection.command(toolCommand(id, running ? "stop" : "start"))) notify(NOT_CONNECTED);
  } catch {
    /* TOOL_IDS only holds tools with a channel. */
  }
}

/* A pin-reassignment confirmation, sent only to the viewer that asked for the
 * start. Accept or Cancel answers it; any other end leaves it to the device. */
function renderConfirm() {
  const confirm = toolState.confirmId ? toolState.confirms[toolState.confirmId] : null;
  if (!confirm) {
    if ($("confirm-tool").open) $("confirm-tool").close("cancel");
    return;
  }
  $("confirm-tool-text").textContent = confirm.text ||
    `Starting ${TOOL_NAMES[confirm.tool] ?? confirm.tool} needs your confirmation.`;
  $("confirm-tool-pins").textContent = confirm.pins.join(", ") || "—";
  $("confirm-tool-pins-line").hidden = confirm.pins.length === 0;
  if (!$("confirm-tool").open) $("confirm-tool").showModal();
}

$("confirm-tool").addEventListener("close", () => {
  const id = toolState.confirmId;
  /* The device may already have settled it; then there is nothing to answer. */
  if (!id || !toolState.confirms[id]) return;
  const accept = $("confirm-tool").returnValue === "accept";
  if (!connection.command(confirmCommand(id, accept))) notify(NOT_CONNECTED);
});

function renderToolEvent(message) {
  const holder = document.querySelector(`[data-event="${message.tool}"]`);
  if (!holder) return;
  holder.textContent = message.text;
  holder.hidden = false;
}

$("break").addEventListener("click", () => {
  if (!connection.command({ t: "break" })) notify(NOT_CONNECTED);
  else flash("lamp-tx");
  if (!touch.matches) focusInput();
});

$("clear").addEventListener("click", () => {
  $("confirm-clear").returnValue = "";
  $("confirm-clear").showModal();
});
$("confirm-clear").addEventListener("close", () => {
  if ($("confirm-clear").returnValue !== "clear") return;
  if (!connection.command({ t: "clear" })) notify("Not connected: nothing was cleared");
});

/* --- Serial settings: the buttons show what the device reports, not what was asked --- */

let wantedSettings = null;
let settingsTimer;

for (const baud of BAUD_PRESETS) {
  const button = document.createElement("button");
  button.type = "button";
  button.dataset.set = "baud";
  button.dataset.value = baud;
  button.textContent = baud;
  $("bauds").append(button);
}

function changeSettings(change) {
  if (wantedSettings) return;
  if (!status || connection.state !== "open") {
    notify("Not connected: the settings were not changed");
    return;
  }
  const { baud, data, parity, stop } = { ...status, ...change };
  const wanted = { baud, data, parity, stop };
  if (formatBaudFrame(wanted) === formatBaudFrame(status)) return;
  connection.command({ t: "set", ...wanted });
  wantedSettings = wanted;
  $("serial").setAttribute("aria-busy", "true");
  settingsTimer = setTimeout(() => {
    endSettingsChange();
    notify("The Mosaico did not confirm the new settings");
  }, SETTINGS_TIMEOUT_MS);
}

function endSettingsChange() {
  wantedSettings = null;
  clearTimeout(settingsTimer);
  $("serial").removeAttribute("aria-busy");
}

function showSettings() {
  if (wantedSettings && formatBaudFrame(wantedSettings) === formatBaudFrame(status)) endSettingsChange();
  for (const button of document.querySelectorAll("[data-set]")) {
    button.setAttribute("aria-pressed", String(status[button.dataset.set]) === button.dataset.value);
  }
  if (document.activeElement !== $("custom-baud")) {
    $("custom-baud").value = BAUD_PRESETS.includes(status.baud) ? "" : status.baud;
  }
}

$("serial").addEventListener("click", ({ target }) => {
  const { set, value } = target.dataset;
  if (set) changeSettings({ [set]: set === "parity" ? value : Number(value) });
});
$("custom").addEventListener("submit", (event) => {
  event.preventDefault();
  const text = $("custom-baud").value.trim();
  const baud = Number(text);
  const valid = /^\d+$/.test(text) && baud >= BAUD_MIN && baud <= BAUD_MAX;
  $("custom-error").hidden = valid;
  $("custom-error").textContent = valid ? "" : `Enter a rate from ${BAUD_MIN} to ${BAUD_MAX}.`;
  if (valid) changeSettings({ baud });
});

/* --- Downloads: fetched first, so that a refusal can be explained --- */

async function download(format) {
  let response;
  let data;
  try {
    response = await fetch(`/api/download?format=${format}`);
    data = await response.blob();
  } catch {
    notify("The download was interrupted. Try again.");
    return;
  }
  if (response.status === 503) {
    notify("Another download is running. Try again when it is done.");
  } else if (!response.ok) {
    notify("The Mosaico refused the download. Reload the page and enter the PIN.");
  } else {
    const link = document.createElement("a");
    link.href = URL.createObjectURL(data);
    link.download = format === "text" ? "mosaico-uart.txt"
      : format === "csv" ? "mosaico-record.csv" : "mosaico-uart.bin";
    link.click();
    setTimeout(() => URL.revokeObjectURL(link.href), 60_000);
  }
}

for (const button of document.querySelectorAll("[data-download]")) {
  button.addEventListener("click", async () => {
    button.disabled = true;
    await download(button.dataset.download);
    button.disabled = false;
  });
}

/* --- Login --- */

const LOGIN_ERRORS = {
  wrong: "Wrong PIN. Check the Mosaico's screen.",
  unreachable: "The Mosaico does not answer. Check that you are on its network.",
};
let lockTimer;

function showLogin() {
  if ($("login").open) return;
  $("pin").value = "";
  $("login").showModal();
  $("pin").focus();
}

function showLoginResult({ result, seconds }) {
  clearInterval(lockTimer);
  $("login-submit").disabled = result === "locked";
  if (result !== "locked") {
    $("login-error").textContent = LOGIN_ERRORS[result] ?? "";
    return;
  }
  const until = performance.now() + seconds * 1000;
  const count = () => {
    const left = Math.ceil((until - performance.now()) / 1000);
    if (left > 0) $("login-error").textContent = `Too many wrong PINs. Try again in ${left} s.`;
    else showLoginResult({});
  };
  count();
  lockTimer = setInterval(count, 1000);
}

$("login-form").addEventListener("submit", async (event) => {
  event.preventDefault();
  const pin = $("pin").value.trim();
  if (!/^\d{6}$/.test(pin)) {
    $("login-error").textContent = "The PIN has 6 digits.";
    return;
  }
  $("login-submit").disabled = true;
  const outcome = await connection.login(pin);
  showLoginResult(outcome);
  if (outcome.result !== "ok") $("pin").select();
});
$("login").addEventListener("cancel", (event) => event.preventDefault());
/* Browsers close a dialog on a second Escape regardless. */
$("login").addEventListener("close", () => connection.state === "login" && showLogin());

/* The code on the device's screen carries the PIN; it must not stay in the address. */
function takePinFromAddress() {
  if (!location.hash.startsWith("#pin=")) return "";
  const pin = location.hash.slice("#pin=".length);
  history.replaceState(null, "", location.pathname + location.search);
  return /^\d{6}$/.test(pin) ? pin : "";
}

async function enter() {
  const pin = takePinFromAddress();
  if (pin) {
    const outcome = await connection.login(pin);
    showLoginResult(outcome);
    if (outcome.result === "ok") return;
  }
  connection.start(); /* An earlier session may still be good. */
}

/* An on-screen keyboard covers the page without resizing it in some browsers. */
function followKeyboard() {
  const { height, offsetTop, scale } = window.visualViewport;
  if (scale > 1.01) return; /* Zoomed in by the user. */
  document.body.style.setProperty("--app-height", `${height}px`);
  document.body.style.setProperty("--app-top", `${offsetTop}px`);
}
if (window.visualViewport) {
  window.visualViewport.addEventListener("resize", followKeyboard);
  window.visualViewport.addEventListener("scroll", followKeyboard);
}

window.addEventListener("hashchange", () => location.hash.startsWith("#pin=") && enter());
buildRail();
renderRail();
buildI2cView();
buildSpiView();
buildAdcView();
buildPwmView();
renderViews();
renderTools();
panels.showCaptures(toolState.captures);
showPrefs();
enter();
