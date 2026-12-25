// SPDX-License-Identifier: Apache-2.0
/* Puts the page together: terminal, controls and the connection to the device. */

import { Connection } from "./connection.js";
import { echoText, encodeLine, encodeTyped, keyBytes } from "./input.js";
import { FLAG_CLEARED, FLAG_GAP, KIND_EVENT } from "./protocol.js";
import { Sender } from "./sender.js";
import { addTouchScrolling, TerminalFeed } from "./terminal.js";
import { formatStamp, Timestamper } from "./timestamps.js";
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

function receive(message) {
  /* From the connection itself, not a reply. The sender has to keep its amount for
   * the report of the interruption, which follows at once. */
  if (message.code !== "bad_data") sender.onReply(message);
  if (message.t === "hello") {
    if (message.restarted) note("Mosaico restarted");
  } else if (message.t === "status") {
    showStatus(message);
  } else if (message.t === "error") {
    showError(message);
  }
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
    if (!touch.matches && $("panel").hidden) focusInput();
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

function togglePanel(open) {
  $("panel").hidden = !open;
  $("settings").setAttribute("aria-expanded", open);
  if (open) $("panel").focus();
  else $("settings").focus();
}
$("settings").addEventListener("click", () => togglePanel($("panel").hidden));
$("close").addEventListener("click", () => togglePanel(false));
$("panel").addEventListener("keydown", (event) => event.key === "Escape" && togglePanel(false));
$("show-wiring").addEventListener("click", () => {
  togglePanel(true);
  $("wiring").scrollIntoView();
});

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
    link.download = format === "text" ? "mosaico-uart.txt" : "mosaico-uart.bin";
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
showPrefs();
enter();
