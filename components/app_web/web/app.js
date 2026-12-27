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
import { TOOL_IDS, confirmCommand, createToolState, handleServerMessage, toolCommand } from "./tools.js";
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
    if (message.ok === false) notify(toolResultText(message));
    renderConfirm();
    renderTools();
  } else if (message.t === "tool_event") {
    renderToolEvent(message);
    panels.showCaptures(toolState.captures);
  }
}

function toolResultText(message) {
  const name = TOOL_NAMES[message.tool] ?? message.tool ?? "tool";
  if (message.error === "refused") return `The Mosaico refused the ${name} command.`;
  if (message.error === "bad_request") return `The Mosaico could not read the ${name} command.`;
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

/* The tool views other than UART ship as stubs: name, run state, start/stop and a
 * placeholder until their own tasks fill them (Tasks 7–10). */
function buildStubViews() {
  const views = $("views");
  for (const id of TOOL_IDS) {
    if (id === "uart") continue; /* The UART view is the terminal, already in the page. */
    const view = document.createElement("section");
    view.className = "tool-view tool-stub";
    view.id = `view-${id}`;
    view.dataset.tool = id;
    view.setAttribute("aria-label", `${TOOL_NAMES[id]} tool`);
    view.innerHTML = `
      <header>
        <h2 class="tool-name">${TOOL_NAMES[id]}</h2>
        <p class="run-state" data-run="${id}" data-running="false">stopped</p>
        <div class="tools">
          <button type="button" class="primary" data-run-button="${id}">Start</button>
        </div>
      </header>
      <div class="stub-body">
        <p>The ${TOOL_NAMES[id]} view arrives with its own task; the start and stop
        controls are here in the meantime.</p>
        <p class="tool-event" data-event="${id}" hidden></p>
      </div>`;
    views.append(view);
    view.querySelector("[data-run-button]").addEventListener("click", () => runTool(id));
  }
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
buildStubViews();
renderViews();
renderTools();
panels.showCaptures(toolState.captures);
showPrefs();
enter();
