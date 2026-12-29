// SPDX-License-Identifier: Apache-2.0
/* Runs the page in headless Chrome against the mock device. Set CHROME to use
 * another browser binary than the one Playwright has installed. */
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { mkdir, mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import http from "node:http";
import { homedir, tmpdir } from "node:os";
import { join } from "node:path";
import { after, afterEach, before, test } from "node:test";
import { fileURLToPath } from "node:url";

import { WebSocket } from "ws";

import { MockDevice } from "./mock_device.mjs";

const CHROME = process.env.CHROME ?? join(homedir(),
  ".cache/ms-playwright/chromium_headless_shell-1228/chrome-headless-shell-linux64/chrome-headless-shell");
const SCREENSHOTS = fileURLToPath(new URL("../../build/web/", import.meta.url));
const WAIT_MS = 10_000;
const DESKTOP = { width: 1280, height: 800, deviceScaleFactor: 1, mobile: false };
const PHONE = { width: 390, height: 844, deviceScaleFactor: 2, mobile: true };

let browser;
let profile;
let devtools;
let device;
let page;

/* Waits for a condition instead of guessing a delay. */
async function until(what, condition) {
  const deadline = Date.now() + WAIT_MS;
  while (Date.now() < deadline) {
    const value = await condition();
    if (value) return value;
    await new Promise((resolve) => setTimeout(resolve, 20));
  }
  throw new Error(`timed out waiting for: ${what}`);
}

const pause = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

/* The little of the DevTools protocol that is needed here. */
class DevTools {
  #socket;
  #next = 1;
  #pending = new Map();
  #listeners = new Map();

  static async connect(url) {
    const client = new DevTools();
    client.#socket = new WebSocket(url, { perMessageDeflate: false, maxPayload: 0 });
    client.#socket.on("message", (data) => client.#receive(JSON.parse(data)));
    await new Promise((resolve, reject) => client.#socket.once("open", resolve).once("error", reject));
    return client;
  }

  send(method, params = {}, sessionId) {
    const id = this.#next++;
    this.#socket.send(JSON.stringify({ id, method, params, sessionId }));
    return new Promise((resolve, reject) => this.#pending.set(id, { resolve, reject, method }));
  }

  listen(sessionId, listener) {
    this.#listeners.set(sessionId, listener);
  }

  close() {
    this.#socket.close();
  }

  #receive({ id, result, error, method, params, sessionId }) {
    if (id === undefined) return this.#listeners.get(sessionId)?.(method, params);
    const call = this.#pending.get(id);
    this.#pending.delete(id);
    return error ? call.reject(new Error(`${call.method}: ${error.message}`)) : call.resolve(result);
  }
}

class Page {
  problems = [];
  requests = [];

  static async open(size, url) {
    const opened = new Page();
    const { browserContextId } = await devtools.send("Target.createBrowserContext");
    opened.contextId = browserContextId;
    const { targetId } = await devtools.send("Target.createTarget", { url: "about:blank", browserContextId });
    const { sessionId } = await devtools.send("Target.attachToTarget", { targetId, flatten: true });
    opened.sessionId = sessionId;
    devtools.listen(sessionId, (method, params) => opened.#observe(method, params));
    for (const domain of ["Page", "Runtime", "Log", "Network"]) await opened.send(`${domain}.enable`);
    await opened.send("Emulation.setDeviceMetricsOverride", size);
    if (size.mobile) await opened.send("Emulation.setTouchEmulationEnabled", { enabled: true, maxTouchPoints: 5 });
    await opened.send("Emulation.setFocusEmulationEnabled", { enabled: true });
    if (url) await opened.send("Page.navigate", { url });
    return opened;
  }

  send(method, params) {
    return devtools.send(method, params, this.sessionId);
  }

  close() {
    return devtools.send("Target.disposeBrowserContext", { browserContextId: this.contextId });
  }

  #observe(method, params) {
    if (method === "Network.requestWillBeSent") this.requests.push(params.request.url);
    if (method === "Network.webSocketCreated") this.requests.push(params.url);
    if (method === "Runtime.exceptionThrown") this.problems.push(params.exceptionDetails.exception?.description);
    if (method === "Runtime.consoleAPICalled" && ["error", "warning"].includes(params.type)) {
      this.problems.push(params.args.map(({ value, description }) => value ?? description).join(" "));
    }
    if (method === "Log.entryAdded" && ["error", "warning"].includes(params.entry.level)) {
      const { text, url } = params.entry;
      /* Chrome reports the refusals that a login consists of, and the lost
       * connections made here on purpose. */
      const expected = /\/api\/download/.test(url ?? "") && /503|ERR_INCOMPLETE_CHUNKED_ENCODING/.test(text) || /\/api\/(session|login)$/.test(url ?? "") || /ERR_CONNECTION|WebSocket connection to/.test(text);
      if (!expected) this.problems.push(`${text} ${url ?? ""}`);
    }
  }

  async run(expression) {
    const { result, exceptionDetails } = await this.send("Runtime.evaluate", {
      expression, awaitPromise: true, returnByValue: true, userGesture: true,
    });
    if (exceptionDetails) throw new Error(exceptionDetails.exception?.description ?? exceptionDetails.text);
    return result.value;
  }

  /* The lines on screen. The DOM renderer keeps each row in an element. */
  screen() {
    return this.run(`[...document.querySelectorAll(".xterm-rows > div")].map((row) =>
      row.textContent.replaceAll("\\u00a0", " ").trimEnd()).join("\\n")`);
  }

  text(selector) {
    return this.run(`document.querySelector(${JSON.stringify(selector)}).innerText`);
  }

  visible(selector) {
    return this.run(`document.querySelector(${JSON.stringify(selector)}).checkVisibility()`);
  }

  async shows(text) {
    await until(`"${text}" in the terminal`, async () => (await this.screen()).includes(text));
  }

  async notice(pattern) {
    await until(`notice ${pattern}`, async () => await this.visible("#notice") && pattern.test(await this.text("#notice")));
  }

  /* A real click or tap in the middle of the element, so that anything on top of it
   * makes the test fail. */
  async click(selector) {
    const point = await until(`${selector} not to be covered or hidden`, () => this.run(`(() => {
      const element = document.querySelector(${JSON.stringify(selector)});
      element.scrollIntoView({ block: "nearest" });
      const { x, y, width, height } = element.getBoundingClientRect();
      const centre = { x: x + width / 2, y: y + height / 2 };
      const hit = document.elementFromPoint(centre.x, centre.y);
      return element === hit || element.contains(hit) ? centre : null;
    })()`));
    for (const type of ["mousePressed", "mouseReleased"]) {
      await this.send("Input.dispatchMouseEvent", { type, ...point, button: "left", clickCount: 1 });
    }
  }

  async type(text) {
    for (const char of text) {
      await this.send("Input.dispatchKeyEvent", { type: "keyDown", key: char, text: char });
      await this.send("Input.dispatchKeyEvent", { type: "keyUp", key: char });
    }
  }

  async press(key, { code = key, keyCode, modifiers = 0, text } = {}) {
    const event = { key, code, windowsVirtualKeyCode: keyCode, modifiers };
    await this.send("Input.dispatchKeyEvent", { type: text ? "keyDown" : "rawKeyDown", ...event, text });
    await this.send("Input.dispatchKeyEvent", { type: "keyUp", ...event });
  }

  enter() {
    return this.press("Enter", { keyCode: 13, text: "\r" });
  }

  ctrlC() {
    return this.press("c", { code: "KeyC", keyCode: 67, modifiers: 2 });
  }

  paste(text) {
    return this.run(`(() => {
      const clipboardData = new DataTransfer();
      clipboardData.setData("text/plain", ${JSON.stringify(text)});
      document.activeElement.dispatchEvent(new ClipboardEvent("paste", { clipboardData, bubbles: true, cancelable: true }));
    })()`);
  }

  async screenshot(name) {
    const { data } = await this.send("Page.captureScreenshot", { format: "png" });
    await writeFile(join(SCREENSHOTS, name), Buffer.from(data, "base64"));
  }
}

/* A page that is logged in and connected, on a device of its own. */
async function openPage({ size = DESKTOP, prepare } = {}) {
  device = await new MockDevice().listen();
  await prepare?.(device);
  page = await Page.open(size, `${device.origin}/#pin=000042`);
  await until("the connection", async () => await page.run("document.readyState") === "complete" &&
    await page.text("#link") === "Connected");
}

const received = () => device.receivedBytes.toString("latin1");

before(async () => {
  await mkdir(SCREENSHOTS, { recursive: true });
  profile = await mkdtemp(join(tmpdir(), "mosaico-web-test-"));
  browser = spawn(CHROME, ["--remote-debugging-port=0", `--user-data-dir=${profile}`, "--no-first-run", "about:blank"],
    { stdio: ["ignore", "ignore", "pipe"] });
  const url = await new Promise((resolve, reject) => {
    let output = "";
    browser.stderr.on("data", (data) => {
      output += data;
      const match = /DevTools listening on (\S+)/.exec(output);
      if (match) resolve(match[1]);
    });
    browser.once("error", reject);
    browser.once("exit", () => reject(new Error(`Chrome ended early:\n${output}`)));
  });
  devtools = await DevTools.connect(url);
});

after(async () => {
  devtools?.close();
  if (browser && browser.exitCode === null) {
    const ended = new Promise((resolve) => browser.once("exit", resolve));
    browser.kill();
    await ended;
  }
  if (profile) await rm(profile, { recursive: true, force: true, maxRetries: 5 });
});

afterEach(async () => {
  await page.close();
  await device.close();
});

/* Every test ends here, so each one also checks the network and the console. */
function finish() {
  assert.deepEqual(page.problems, []);
  const hosts = new Set(page.requests.filter((url) => !/^(data|blob):/.test(url)).map((url) => new URL(url).host));
  assert.deepEqual([...hosts], [device.host], "requests leave the device");
}

for (const size of [DESKTOP, PHONE]) {
  test(`PIN dialog fits without horizontal scrolling at ${size.width}px`, async () => {
    device = await new MockDevice().listen();
    page = await Page.open(size, device.origin);
    await until("the login", () => page.run(`document.querySelector("#login")?.open`));
    assert.ok(await page.run(`document.querySelector("#login").scrollWidth <= document.querySelector("#login").clientWidth`));
  });
}

test("a wrong PIN is refused, the right one opens the terminal", async () => {
  device = await new MockDevice().listen();
  page = await Page.open(DESKTOP, device.origin);
  await until("the login", async () => await page.run("document.readyState") === "complete" && page.visible("#login"));
  await page.type("111111");
  await page.enter();
  await until("the error", async () => /Wrong PIN/.test(await page.text("#login-error")));
  assert.equal(await page.run("getSelection().toString()"), "111111", "ready to be typed over");
  await page.type("000042");
  await page.enter();
  await page.shows("Welcome to Buildroot");
  assert.equal(await page.visible("#login"), false);
  finish();
});

test("too many wrong PINs start a countdown", async () => {
  device = await new MockDevice().listen();
  page = await Page.open(DESKTOP, device.origin);
  await until("the login", async () => await page.run("document.readyState") === "complete" && page.visible("#login"));
  for (let i = 0; i < 6; i++) {
    await until("the form", () => page.run(`!document.querySelector("#login-submit").disabled`));
    await page.run(`document.querySelector("#pin").value = "11111${i}"`);
    await page.enter();
  }
  await until("the countdown", async () => /Try again in \d+ s/.test(await page.text("#login-error")));
  finish();
});

test("the PIN in the address logs in and is removed from it", async () => {
  await openPage();
  await page.shows("Welcome to Buildroot");
  assert.equal(await page.run("location.href"), `${device.origin}/`);
  assert.equal(await page.run("history.length"), 2, "only about:blank and the page");
  assert.equal(await page.run("Object.values(localStorage).join().includes('000042')"), false);
  finish();
});

test("the policy of the device allows the page and nothing else", async () => {
  await openPage();
  const response = await page.run(`fetch("/").then((r) => r.headers.get("Content-Security-Policy"))`);
  assert.equal(response, "default-src 'self'; style-src 'self' 'unsafe-inline'; connect-src 'self' ws:");
  await until("the target's colours", () => page.run(`[...document.querySelectorAll(".xterm-rows span[class*=xterm-fg]")]
    .some((span) => getComputedStyle(span).color !== getComputedStyle(document.querySelector(".xterm-rows")).color)`));
  finish();
});

test("typing is echoed, Enter runs the command, Ctrl-C sends 03", async () => {
  await openPage();
  await page.shows("Welcome to Buildroot\n#");
  await page.type("ls");
  await page.shows("# ls");
  await page.enter();
  await page.shows("init");
  await until("ls and CR", () => received() === "ls\r");
  await page.ctrlC();
  await until("03", () => received() === "ls\r\x03");
  await page.shows("^C");
  finish();
});

test("arrow keys and pastes follow the modes of the target", async () => {
  await openPage({ prepare: (mock) => { mock.shell = false; } });
  await page.click("#settings");
  await page.click('[data-pref="ending"][data-value="crlf"]');
  await page.click(".xterm-screen");
  await page.paste("one\ntwo\r\nthree");
  await until("converted line breaks", () => received() === "one\r\ntwo\r\nthree");
  device.received.length = 0;
  device.print("\x1b[?2004h\x1b[?1h");
  await pause(200);
  await page.paste("one\ntwo");
  await page.press("ArrowUp", { keyCode: 38 });
  await until("the bracketed paste", () => received() === "\x1b[200~one\rtwo\x1b[201~\x1bOA");
  finish();
});

test("changed settings show in the header once the device has them", async () => {
  await openPage();
  assert.equal(await page.text("#format"), "115200 8N1");
  await page.click("#settings");
  await page.click('[data-set="baud"][data-value="9600"]');
  await until("the new rate", async () => await page.text("#format") === "9600 8N1");
  await page.click('[data-set="parity"][data-value="E"]');
  await until("the new parity", async () => await page.text("#format") === "9600 8E1");
  await page.shows("-- settings: 9600 8E1 --");

  await page.click("#custom-baud");
  await page.type("299");
  await page.enter();
  assert.match(await page.text("#custom-error"), /300 to 5000000/);
  await page.run(`document.querySelector("#custom-baud").value = "250000"`);
  await page.enter();
  await until("the other rate", async () => await page.text("#format") === "250000 8E1");
  assert.equal(await page.visible("#custom-error"), false);

  device.failCommands = true;
  await page.click('[data-set="baud"][data-value="115200"]');
  await page.notice(/could not be changed/);
  assert.equal(await page.text("#format"), "250000 8E1");
  await page.screenshot("settings-1280x800.png");
  finish();
});

test("break is sent, and a failure is told", async () => {
  await openPage();
  await page.click("#break");
  await until("the break", () => device.breaks === 1);
  device.failCommands = true;
  await page.click("#break");
  await page.notice(/break could not be sent/);
  finish();
});

test("reload restores the history", async () => {
  await openPage();
  await page.shows("Welcome to Buildroot");
  await page.type("ls");
  await page.shows("# ls");
  await page.send("Page.reload");
  await pause(200);
  await page.shows("# ls");
  assert.match(await page.run(`document.querySelector("#link").innerText`), /Connected/);
  finish();
});

/* Cursor position, identity, state and background colour. */
const QUERY = "\x1b[6n\x1b[c\x1b[5n\x1b]11;?\x07";
const CURSOR_ANSWER = /^\x1b\[\d+;\d+R$/;

test("replayed queries are not answered, live ones are at once", async () => {
  await openPage({
    prepare: (mock) => {
      mock.shell = false;
      mock.entriesPerTurn = 20;
      for (let i = 0; i < 300; i++) mock.print(`line ${i} ${"x".repeat(60)}${QUERY}\r\n`);
      mock.print(`${QUERY}end of history`);
    },
  });
  await page.type("abc"); /* Keys pressed during the replay do count. */
  await page.shows("end of history");
  assert.equal(received(), "abc");
  device.received.length = 0;
  const asked = performance.now();
  device.print("\x1b[6n");
  await until("the cursor position", () => CURSOR_ANSWER.test(received()));
  assert.ok(performance.now() - asked < 500, "answered promptly");

  /* What was missed while disconnected is history too. */
  device.received.length = 0;
  device.dropConnections();
  device.print(`${QUERY}missed`);
  await page.shows("missed");
  await pause(300);
  assert.equal(received(), "");
  device.print("\x1b[6n");
  await until("the cursor position", () => CURSOR_ANSWER.test(received()));
  finish();
});

test("a query at the end of the history is not answered when live output follows at once", async () => {
  /* The live output arrives together with the history, before any of it is parsed. */
  await openPage({
    prepare: (mock) => {
      mock.shell = false;
      mock.print(`${"x".repeat(200_000)}${QUERY}`);
      mock.onOpen = () => mock.print("live output");
    },
  });
  await page.shows("live output");
  await pause(300);
  assert.equal(received(), "");
  finish();
});

test("an empty record is live from the start", async () => {
  await openPage({
    prepare: (mock) => {
      mock.restart();
      mock.shell = false;
      mock.onOpen = () => mock.print("\x1b[6n");
    },
  });
  await until("the cursor position", () => CURSOR_ANSWER.test(received()));
  finish();
});

test("clearing during a replay ends it", async () => {
  await openPage({
    prepare: (mock) => {
      mock.shell = false;
      mock.entriesPerTurn = 1;
      for (let i = 0; i < 2000; i++) mock.print(`line ${i}${QUERY}\r\n`);
    },
  });
  await page.shows("line 5");
  device.clear();
  await page.shows("-- record cleared --");
  assert.doesNotMatch(await page.screen(), /line/);
  assert.equal(received(), "");
  device.print("\x1b[6n");
  await until("the cursor position", () => CURSOR_ANSWER.test(received()));
  finish();
});

test("events are lines of their own and leave the target's output alone", async () => {
  await openPage({ prepare: (mock) => { mock.shell = false; } });
  await page.shows("Welcome to Buildroot");
  const euro = Buffer.from("\u20ac");
  device.print("\r\n\x1b[31mred");
  device.print("\x1b[3");                                 /* Cut inside an escape sequence ... */
  device.loseData();
  device.print(Buffer.concat([Buffer.from("2mgreen "), euro.subarray(0, 2)])); /* ... and a character. */
  device.event("break received");
  device.print(euro.subarray(2));
  await page.shows("\u20ac");
  assert.match((await page.screen()).trimEnd(),
    /\nred\n-- data lost: receiver overrun --\ngreen\n-- break received --\n\u20ac$/);
  const hasColor = (text, color) => until(`${text} in ${color}`, () => page.run(`[...document.querySelectorAll(".xterm-rows > div")]
    .some((row) => row.textContent.startsWith(${JSON.stringify(text)}) && getComputedStyle(row.firstChild).color === "${color}")`));
  await hasColor("red", "rgb(242, 109, 109)");
  await hasColor("-- data lost", "rgb(242, 201, 76)");
  await hasColor("green", "rgb(140, 197, 112)");
  await hasColor("-- break", "rgb(165, 161, 152)");
  await hasColor("\u20ac", "rgb(140, 197, 112)");

  device.print("\x1b[3");
  device.event("settings: 9600 8N1");
  await page.shows("-- settings: 9600 8N1 --"); /* Although the sequence never ends. */
  await until("the counter", async () => /data lost 1 time$/.test(await page.text("#counts")));
  finish();
});

test("an event does not disturb a full-screen program", async () => {
  await openPage({ prepare: (mock) => { mock.shell = false; } });
  await page.shows("Welcome to Buildroot");
  device.print("\x1b[?1049h\x1b[H\x1b[2JEDITOR");
  await page.shows("EDITOR");
  device.loseData();
  await page.notice(/data lost: receiver overrun/);
  assert.equal((await page.screen()).trim(), "EDITOR");
  device.print("\x1b[?1049l");
  await page.shows("-- data lost: receiver overrun --");
  finish();
});

test("gaps, clearing and restarts are shown", async () => {
  await openPage({ prepare: (mock) => mock.dropOldest(5) });
  await page.shows("Welcome to Buildroot");
  assert.match(await page.screen(), /^-- earlier output was dropped --/);
  assert.match(await page.text("#counts"), /no data lost/, "old output that was overwritten is not a loss");

  await page.click("#clear");
  await page.click('#confirm-clear [value="cancel"]');
  await pause(200);
  await page.shows("Welcome to Buildroot");
  await page.click("#clear");
  await page.click('#confirm-clear [value="clear"]');
  await page.shows("-- record cleared --");
  assert.equal((await page.screen()).trim(), "-- record cleared --");

  device.print("before the restart\r\n");
  await page.shows("before the restart");
  device.restart();
  await until("the login", () => page.visible("#login"));
  await page.type("000042");
  await page.enter();
  await page.shows("-- Mosaico restarted --");
  device.print("after the restart\r\n");
  await page.shows("after the restart");
  assert.match(await page.screen(), /before the restart\n-- Mosaico restarted --\nafter the restart/);
  finish();
});

test("clearing also ends the alternate screen, with what it hid", async () => {
  await openPage({ prepare: (mock) => { mock.shell = false; } });
  device.print("\r\nSECRET-OLD\r\n");
  await page.shows("SECRET-OLD");
  device.print("\x1b[?1049h\x1b[H\x1b[2JEDITOR");
  await until("the editor", async () => (await page.screen()).trim() === "EDITOR");
  await page.click("#clear");
  await page.click('#confirm-clear [value="clear"]');
  await page.shows("-- record cleared --");
  /* The board was power-cycled, so nothing ends the alternate screen. */
  for (let i = 0; i < 100; i++) device.print(`boot ${i}\r\n`);
  await page.shows("boot 99");
  /* One event moves a few lines, however large its delta is. */
  await until("the first line", async () => {
    await page.send("Input.dispatchMouseEvent", { type: "mouseWheel", x: 400, y: 400, deltaX: 0, deltaY: -120 });
    return (await page.screen()).includes("boot 0\n");
  });
  await page.click("#latest");
  device.print("\x1b[?1049l");
  await pause(300);
  assert.doesNotMatch(await page.screen(), /SECRET-OLD/);
  finish();
});

test("an unfinished sequence does not swallow what follows a clear or a replay", async () => {
  await openPage({ prepare: (mock) => { mock.shell = false; } });
  await page.shows("Welcome to Buildroot");
  await page.click("#settings");
  device.print("\x1b]0;half");
  await pause(200);
  await page.click("#timestamps");
  await page.shows("[    0.412345] U-Boot");
  await page.click("#timestamps");
  await until("no times", async () => {
    const screen = await page.screen();
    return screen.includes("U-Boot") && !screen.includes("0.412345");
  });
  device.clear();
  device.print("after the clear");
  await page.shows("after the clear");
  finish();
});

test("links in the output lead nowhere", async () => {
  await openPage({ prepare: (mock) => { mock.shell = false; } });
  await page.run(`window.offers = []; for (const name of ["open", "confirm", "alert"]) window[name] = () => { offers.push(name); }`);
  device.print("\x1b[H\x1b[2J\x1b]8;;https://example.com/\x07CLICK-ME\x1b]8;;\x07");
  await page.shows("CLICK-ME");
  const box = await page.run(`(({ x, y }) => ({ x: x + 20, y: y + 8 }))(document.querySelector(".xterm-rows > div").getBoundingClientRect())`);
  await page.send("Input.dispatchMouseEvent", { type: "mouseMoved", ...box });
  await pause(300);
  for (const type of ["mousePressed", "mouseReleased"]) {
    await page.send("Input.dispatchMouseEvent", { type, ...box, button: "left", clickCount: 1 });
  }
  await pause(300);
  assert.deepEqual(await page.run("offers"), []);
  assert.equal(await page.run("location.href"), `${device.origin}/`);
  finish();
});

test("line mode answers live queries, but not old ones", async () => {
  await openPage({ prepare: (mock) => { mock.shell = false; } });
  await page.click('[data-value="line"]');
  device.print(QUERY);
  await until("the last answer", () => received().includes("]11;rgb:"));
  device.received.length = 0;
  await page.send("Page.reload");
  await pause(200);
  await until("the page", async () => await page.run("document.readyState") === "complete" && await page.visible("#line-text"));
  await page.shows("Welcome to Buildroot");
  await pause(300);
  assert.equal(received(), "");
  device.print("\x1b[?1000h"); /* Mouse reports are input, not answers. */
  await pause(200);
  await page.click(".xterm-screen");
  await page.type("not sent yet");
  await pause(200);
  assert.equal(received(), "");
  assert.equal(await page.run(`document.querySelector("#line-text").value`), "not sent yet");
  finish();
});

/* A program that ends without turning them off would leave its shell with "^[[I". */
test("the terminal's focus is never reported to the target", async () => {
  await openPage({ prepare: (mock) => { mock.shell = false; } });
  await page.shows("Welcome to Buildroot");
  device.print("\x1b[?1004hreports on");
  await page.shows("reports on");
  for (const mode of ["key", "line"]) {
    await page.click(`[data-value="${mode}"]`);
    for (let i = 0; i < 2; i++) {
      await page.run(`document.querySelector(".xterm-helper-textarea").focus()`);
      await page.run(`document.querySelector(".xterm-helper-textarea").blur()`);
    }
    await pause(200);
    assert.equal(received(), "", mode);
  }
  finish();
});

test("a malformed entry ends the connection, visibly", async () => {
  await openPage({ prepare: (mock) => { mock.shell = false; } });
  await page.shows("Welcome to Buildroot");
  device.sendFrame(Buffer.from("0201", "hex"));
  await page.notice(/^The Mosaico sent data this page cannot read\. Reconnecting\.$/);
  await until("the connection", async () => await page.text("#link") === "Connected");
  device.print("and on");
  await page.shows("and on");
  finish();
});

test("a malformed message during a paste leaves the amount not sent visible", async () => {
  await openPage({ prepare: (mock) => { mock.shell = false; } });
  device.replies = ["none"];
  await page.paste("0123456789".repeat(300));
  await until("the wait", () => device.replies.length === 0);
  device.sendFrame("{");
  await page.notice(/^Connection interrupted: up to 3\.0 KB not sent$/);
  finish();
});

test("typing while disconnected is refused and never sent later", async () => {
  await openPage();
  await page.shows("Welcome to Buildroot\n#");
  await page.run(`window.realFetch = fetch; window.fetch = () => Promise.reject(new TypeError("offline"))`);
  device.dropConnections();
  await until("the state", async () => await page.text("#link") === "Reconnecting");
  await page.type("x");
  await page.notice(/^Not connected: nothing was sent$/);
  assert.equal(await page.visible("#lost"), true);
  await page.run("window.fetch = window.realFetch");
  await until("the connection", async () => await page.text("#link") === "Connected");
  await pause(300);
  assert.equal(received(), "");
  assert.equal(await page.visible("#lost"), false);
  finish();
});

test("a paste waits for a busy port and can be cancelled", async () => {
  await openPage({ prepare: (mock) => { mock.shell = false; } });
  const text = "0123456789".repeat(300);
  device.replies = ["sent", "busy", "busy", "sent"];
  await page.paste(text);
  await until("all of it", () => received() === text);

  device.received.length = 0;
  device.busy = true;
  await page.paste(text);
  await until("the wait", async () => await page.visible("#sending") &&
    /Waiting for the serial port: 3.0 KB left/.test(await page.text("#sending")));
  await page.click("#cancel");
  await page.notice(/^Cancelled: 3.0 KB not sent$/);
  device.busy = false;
  await page.type("y");
  await until("only the new key", () => received() === "y");

  device.replies = ["sent", "uart"];
  await page.paste(text);
  await page.notice(/^Sending failed: 2.5 KB not sent$/);
  finish();
});

test("line mode sends whole lines, with local echo if wanted", async () => {
  await openPage({ prepare: (mock) => { mock.shell = false; } });
  await page.click('[data-value="line"]');
  await page.click("#settings");
  await page.click("#echo");
  await page.click("#line-text");
  await page.type("reboot");
  assert.equal(received(), "");
  await page.enter();
  await until("the line", () => received() === "reboot\r");
  await page.shows("# reboot");
  assert.equal(await page.run(`document.querySelector("#line-text").value`), "");
  await page.ctrlC();
  await until("03", () => received() === "reboot\r\x03");

  await page.send("Page.reload");
  await pause(200);
  await until("the kept mode", () => page.visible("#line-text"));
  finish();
});

test("arrival times are added by reading the record again, without answering old queries", async () => {
  await openPage({ prepare: (mock) => { mock.shell = false; } });
  await page.shows("Welcome to Buildroot");
  device.print("\x1b[6n");
  await until("the live answer", () => CURSOR_ANSWER.test(received()));
  device.received.length = 0;
  await page.click("#settings");
  await page.click("#timestamps");
  await page.shows("[    0.412345] U-Boot");
  await page.shows("[    4.513345] Welcome to Buildroot");
  await page.click("#timestamps");
  await until("no times", async () => {
    const screen = await page.screen();
    return screen.includes("Welcome to Buildroot") && !screen.includes("4.513345");
  });
  await pause(300);
  assert.equal(received(), "");
  finish();
});

test("scrolling up pauses following until asked to go on", async () => {
  await openPage({ prepare: (mock) => { for (let i = 0; i < 200; i++) mock.print(`line ${i}\r\n`); } });
  await page.shows("line 199");
  assert.equal(await page.visible("#latest"), false);
  await page.send("Input.dispatchMouseEvent", { type: "mouseWheel", x: 400, y: 400, deltaX: 0, deltaY: -1000 });
  await until("the button", () => page.visible("#latest"));
  const before = await page.screen();
  device.print("new output\r\n");
  await pause(300);
  assert.equal(await page.screen(), before);
  await page.click("#latest");
  await page.shows("new output");
  await until("no button", async () => !await page.visible("#latest"));
  finish();
});

test("downloads save the recording, one at a time", async () => {
  const directory = await mkdtemp(join(tmpdir(), "mosaico-download-"));
  try {
    /* Every byte value, to notice any conversion on the way. */
    await openPage({ prepare: (mock) => mock.print(Uint8Array.from({ length: 256 * 1024 }, (_, i) => i ^ (i >> 8))) });
    await devtools.send("Browser.setDownloadBehavior",
      { behavior: "allow", browserContextId: page.contextId, downloadPath: directory });
    let release;
    device.downloadGate = new Promise((resolve) => { release = resolve; });
    await page.click("#settings");
    await page.click('[data-download="raw"]');
    await until("the first download", () => page.run(`document.querySelector('[data-download="raw"]').disabled`));
    await page.click('[data-download="text"]');
    await page.notice(/^Another download is running/);
    release();
    const file = (name) => readFile(join(directory, name)).catch(() => null);
    const raw = await until("the raw file", async () => {
      const data = await file("mosaico-uart.bin");
      return data?.length === device.recordedBytes.length && data;
    });
    assert.ok(raw.equals(device.recordedBytes));
    await page.click('[data-download="text"]');
    await until("the text file", async () => (await file("mosaico-uart.txt"))?.includes("Welcome to Buildroot"));
    finish();
  } finally {
    await rm(directory, { recursive: true, force: true });
  }
});

/* The device ends the connection when it cannot send all of what it began. */
test("a wrong address is answered with a hint", async () => {
  await openPage();
  const { status, text } = await new Promise((resolve, reject) => {
    http.get(device.origin, { headers: { Host: "mosaico.example" } }, async (response) => {
      let text = "";
      for await (const part of response) text += part;
      resolve({ status: response.statusCode, text });
    }).on("error", reject);
  });
  assert.equal(status, 403);
  assert.match(text, /^Open the address shown on the Mosaico/);
  assert.ok(!text.includes("example"));
  finish();
});

test("a download that was cut off is reported and not saved", async () => {
  await openPage();
  await page.shows("Welcome to Buildroot");
  device.cutDownload = true;
  await page.run(`window.saved = 0; HTMLAnchorElement.prototype.click = () => { window.saved++; }`);
  await page.click("#settings");
  await page.click('[data-download="raw"]');
  await page.notice(/^The download was interrupted/);
  assert.equal(await page.run("window.saved"), 0);
  device.cutDownload = false;
  await page.click('[data-download="raw"]');
  await until("the next one", () => page.run("window.saved === 1"));
  finish();
});

test("the keyboard can leave the terminal and reach the settings", async () => {
  await openPage();
  await page.press("F6", { keyCode: 117, modifiers: 8 });
  assert.equal(await page.run("document.activeElement.id"), "settings");
  await page.enter();
  assert.equal(await page.visible("#panel"), true);
  await page.press("Escape", { keyCode: 27 });
  assert.equal(await page.visible("#panel"), false);
  assert.equal(await page.run("document.activeElement.id"), "settings");
  finish();
});

test("desktop screenshot", async () => {
  await openPage();
  await page.shows("Welcome to Buildroot");
  await page.type("ls");
  await page.enter();
  await page.shows("init");
  await pause(300);
  await page.screenshot("desktop-1280x800.png");
  finish();
});

/* Nothing sticks out sideways, with the settings open or closed. */
async function noOverflow() {
  const wide = await page.run(`[...document.querySelectorAll("body, header, header *, aside, aside *, footer *")]
    .filter((element) => element.checkVisibility() && !element.closest(".unseen") &&
      element.getBoundingClientRect().right > innerWidth + 0.5)
    .map((element) => element.outerHTML.slice(0, 60))`);
  assert.deepEqual(wide, []);
  assert.equal(await page.run("document.querySelector('#panel').scrollWidth > document.querySelector('#panel').clientWidth"), false);
}

test("the layout fits from small phones to desktops", async () => {
  await openPage();
  for (const width of [320, 390, 699, 700, 939, 1280]) {
    await page.send("Emulation.setDeviceMetricsOverride", { ...DESKTOP, width });
    for (const open of [true, false]) {
      await page.run(`document.querySelector("#panel").hidden = ${!open}`);
      await noOverflow();
    }
  }
  finish();
});

test("phone: keys, sizes and the on-screen keyboard", async () => {
  await openPage({ size: PHONE });
  await page.shows("Welcome to Buildroot");
  await noOverflow();
  const small = await page.run(`[...document.querySelectorAll("button")].filter((button) => button.checkVisibility())
    .map((button) => [button.textContent, button.getBoundingClientRect()])
    .filter(([, { width, height }]) => width < 44 || height < 44).map(([text]) => text)`);
  assert.deepEqual(small, []);
  for (const [key, bytes] of [["ctrl-c", "\x03"], ["esc", "\x1b"], ["tab", "\t"], ["up", "\x1b[A"], ["left", "\x1b[D"]]) {
    device.received.length = 0;
    await page.click(`[data-key="${key}"]`);
    await until(key, () => received() === bytes);
  }
  await page.click('[data-value="line"]');
  await page.type("ls");
  await pause(300);
  await page.screenshot("phone-390x844.png");

  /* An on-screen keyboard leaves about this much. */
  await page.send("Emulation.setDeviceMetricsOverride", { ...PHONE, height: 480 });
  await page.enter();
  await page.shows("init");
  await pause(300);
  const layout = await page.run(`(() => {
    const rows = [...document.querySelectorAll(".xterm-rows > div")].map((row) => row.getBoundingClientRect().bottom);
    const line = document.querySelector("#line-text").getBoundingClientRect();
    return { lastRow: Math.max(...rows), top: line.top, bottom: line.bottom, height: innerHeight };
  })()`);
  assert.ok(layout.lastRow <= layout.top && layout.bottom <= layout.height, JSON.stringify(layout));
  assert.match((await page.screen()).trimEnd(), /#$/, "the prompt is on the last row in use");
  await page.screenshot("phone-keyboard-390x480.png");

  await page.send("Emulation.setDeviceMetricsOverride", PHONE);
  await page.click("#settings");
  await pause(200);
  await page.screenshot("phone-settings-390x844.png");
  await page.click("#close");
  finish();
});

test("phone: notices stay visible with the settings and the keyboard open", async () => {
  await openPage({ size: PHONE });
  await until("the settings", async () => await page.text("#format") === "115200 8N1");
  await page.click("#settings");
  await page.send("Emulation.setDeviceMetricsOverride", { ...PHONE, height: 480 });
  device.failCommands = true;
  await page.click('[data-set="baud"][data-value="9600"]');
  await page.notice(/could not be changed/);
  const covered = await page.run(`(() => {
    const { left, right, top, bottom } = document.querySelector("#notice").getBoundingClientRect();
    return [[left + 12, top + 3], [right - 12, bottom - 3], [(left + right) / 2, (top + bottom) / 2]]
      .filter(([x, y]) => document.elementFromPoint(x, y)?.id !== "notice").length;
  })()`);
  assert.equal(covered, 0);
  await page.screenshot("phone-notice-390x480.png");
  await page.click("#close");
  finish();
});

test("phone: a finger scrolls the output", async () => {
  await openPage({ size: PHONE, prepare: (mock) => { for (let i = 0; i < 200; i++) mock.print(`line ${i}\r\n`); } });
  await page.shows("line 199");
  const touch = (type, y) => page.send("Input.dispatchTouchEvent", { type, touchPoints: y ? [{ x: 200, y }] : [] });
  await touch("touchStart", 300);
  for (let y = 320; y <= 600; y += 20) await touch("touchMove", y);
  await touch("touchEnd");
  await until("the button", () => page.visible("#latest"));
  finish();
});

test("a fifth viewer is told why it has to wait, and gets in when there is room", async () => {
  device = await new MockDevice().listen();
  const login = await fetch(`${device.origin}/api/login`,
    { method: "POST", headers: { Origin: device.origin }, body: '{"pin":"000042"}' });
  const headers = { Cookie: login.headers.get("Set-Cookie").split(";")[0], Origin: device.origin };
  const others = Array.from({ length: 4 }, () => {
    const socket = new WebSocket(`ws://${device.host}/ws`, { headers });
    return socket.on("open", () => socket.send('{"t":"open","boot":"","cursor":0}'));
  });
  await until("four viewers", () => device.viewers === 4);
  page = await Page.open(DESKTOP, `${device.origin}/#pin=000042`);
  await until("the reason", async () => await page.run("document.readyState") === "complete" &&
    /^4 viewers are already connected/.test(await page.text("#lost")));
  others[0].close();
  await page.shows("Welcome to Buildroot");
  finish();
});

test("an empty record offers the wiring help", async () => {
  await openPage({ prepare: (mock) => { mock.restart(); } });
  await until("the hint", () => page.visible("#empty"));
  await page.click("#show-wiring");
  assert.match(await page.text("#wiring"), /Target TX → right header pin 6 \(GPIO11\)/);
  await page.run(`document.querySelector("#wiring").scrollIntoView()`);
  await page.screenshot("wiring-1280x800.png");
  assert.match(await page.text("#wiring .caution"), /Connect pin 8 last, with the target on/);
  device.print("first output");
  await until("no hint", async () => !await page.visible("#empty"));
  finish();
});

/* --- The suite shell: the rail, the stub views, the confirmations --- */

const selected = () => page.run(`document.querySelector('.rail-item[aria-current="true"]')?.dataset.tool ?? null`);
const marker = (id) => page.run(`document.querySelector('#rail-list [data-tool="${id}"]').getAttribute("data-running")`);
const grantOf = (tool) => device.tools.find((entry) => entry.tool === tool);

test("the rail switches views and never starts a tool", async () => {
  await openPage();
  await page.shows("Welcome to Buildroot");
  assert.equal(await selected(), "uart");
  /* Every tool has a real view of its own now (the tool views are tested below);
   * no stubs remain. */
  assert.equal(await page.run(`document.querySelectorAll(".tool-stub").length`), 0);
  await page.click('#rail-list [data-tool="pwm"]');
  assert.equal(await page.visible("#view-pwm"), true, "the pwm view shows");
  assert.equal(await page.visible("#view-uart"), false, "the terminal hides");
  assert.equal(await selected(), "pwm");
  assert.equal(await page.text("#view-pwm .tool-name"), "PWM");
  assert.equal(await page.text('[data-run="pwm"]'), "stopped");
  assert.equal(await page.text('[data-run-button="pwm"]'), "Start");
  assert.deepEqual(device.toolMessages, [], "switching views sends no tool command");
  await page.click('#rail-list [data-tool="uart"]');
  assert.equal(await page.visible("#view-uart"), true);
  assert.equal(await selected(), "uart");
  await page.shows("Welcome to Buildroot");
  assert.deepEqual(device.toolMessages, []);
  finish();
});

test("the I2C view scans, lists the hits and round-trips a register", async () => {
  await openPage();
  await until("the status", async () => await page.text("#format") === "115200 8N1");
  await page.click('#rail-list [data-tool="i2c"]');
  assert.equal(await page.visible("#view-i2c"), true);
  assert.equal(await page.text("#view-i2c .tool-name"), "I2C");
  assert.equal(await page.text('[data-run="i2c"]'), "stopped");
  assert.equal(await page.text('[data-run-button="i2c"]'), "Start");

  /* With the bus down the device refuses the op with the driver's INVALID_STATE. */
  await page.click("[data-i2c-scan]");
  await page.notice(/I2C command failed \(0x103\)/);

  /* Start, then scan: the two scripted targets appear, the EEPROM with its hint. */
  await page.click('[data-run-button="i2c"]');
  await until("the I2C marker", async () => await marker("i2c") === "true");
  await until("the running button", async () => await page.text('[data-run-button="i2c"]') === "Stop");
  await page.click("[data-i2c-scan]");
  await until("the scan note", async () => await page.text("[data-i2c-note]") === "2 devices found");
  const results = await page.run(
    `[...document.querySelectorAll("#view-i2c .i2c-results button")].map((b) => b.textContent)`);
  assert.deepEqual(results, ["0x50 EEPROM?", "0x68"]);

  /* The rate selector marks the rate in force. */
  await page.click('[data-i2c-rate="400000"]');
  await until("the 400 kHz mark", async () =>
    await page.run(`document.querySelector('[data-i2c-rate="400000"]').getAttribute("aria-pressed")`) === "true");

  /* Tapping 0x50 opens the comm panel on it. */
  await page.click("#view-i2c .i2c-results li:first-child button");
  assert.equal(await page.visible("#view-i2c [data-i2c-comm]"), true);
  assert.equal(await page.text("[data-i2c-title]"), "Address 0x50");
  assert.equal(await page.run(`document.querySelector("[data-i2c-addr]").value`), "0x50");

  /* A plain write and read round-trip through the scripted register file. */
  await page.click("[data-i2c-data]");
  await page.type("A1B2");
  await page.click("[data-i2c-write]");
  await until("the wrote line", async () => await page.text("[data-i2c-out]") === "wrote 2");
  await page.run(`document.querySelector("[data-i2c-len]").value = "2"`);
  await page.click("[data-i2c-read]");
  await until("the read-back", async () => await page.text("[data-i2c-out]") === "A1 B2");

  /* And the same over a register, which the device stores keyed by address+reg. */
  await page.run(`document.querySelector("[data-i2c-reg]").value = "5A"`);
  await page.click("[data-i2c-write_reg]");
  await until("the register wrote line", async () => await page.text("[data-i2c-out]") === "wrote 2");
  await page.click("[data-i2c-read_reg]");
  await until("the register read-back", async () => await page.text("[data-i2c-out]") === "A1 B2");
  const writeReg = device.toolMessages.find((m) => m.cmd === "write_reg");
  assert.deepEqual(writeReg, {
    t: "tool", tool: "i2c", cmd: "write_reg", args: { addr: 0x50, reg: 0x5a, width: 8, data: "a1b2" },
  });

  /* Close puts the comm panel away. */
  await page.click("[data-i2c-close]");
  assert.equal(await page.visible("#view-i2c [data-i2c-comm]"), false);
  finish();
});

test("the SPI view reads the ID, round-trips the flash and confirms the chip erase", async () => {
  await openPage();
  await until("the status", async () => await page.text("#format") === "115200 8N1");
  await page.click('#rail-list [data-tool="spi"]');
  assert.equal(await page.visible("#view-spi"), true);
  assert.equal(await page.text("#view-spi .tool-name"), "SPI");
  assert.equal(await page.text('[data-run="spi"]'), "stopped");
  assert.equal(await page.text('[data-run-button="spi"]'), "Start");

  /* With the bus down the device refuses the op with the driver's INVALID_STATE. */
  await page.click("[data-spi-jedec]");
  await page.notice(/SPI command failed \(0x103\)/);

  /* Start, then the ID readout fills; the state ask marks the default clock. */
  await page.click('[data-run-button="spi"]');
  await until("the SPI marker", async () => await marker("spi") === "true");
  await until("the running button", async () => await page.text('[data-run-button="spi"]') === "Stop");
  await until("the default clock mark", async () =>
    await page.run(`document.querySelector('[data-spi-clock="10000000"]').getAttribute("aria-pressed")`) === "true");
  await page.click("[data-spi-jedec]");
  await until("the ID readout", async () => await page.text("[data-spi-id]") === "EF 40 18");
  assert.equal(await page.text("[data-spi-out]"), "ID EF 40 18");

  /* Program, verify and read round-trip through the scripted chip, NOR-style. */
  await page.run(`document.querySelector("[data-spi-addr]").value = "001000"`);
  await page.run(`document.querySelector("[data-spi-data]").value = "DEADBEEF"`);
  await page.click("[data-spi-program]");
  await until("the wrote line", async () => await page.text("[data-spi-out]") === "wrote 4 bytes at 0x001000");
  await page.click("[data-spi-verify]");
  await until("the match", async () => await page.text("[data-spi-out]") === "match");
  await page.run(`document.querySelector("[data-spi-data]").value = "DEADBEEC"`);
  await page.click("[data-spi-verify]");
  await until("the mismatch", async () => await page.text("[data-spi-out]") === "mismatch at offset 0x0003");
  await page.run(`document.querySelector("[data-spi-len]").value = "4"`);
  await page.click("[data-spi-read]");
  await until("the read-back", async () => await page.text("[data-spi-out]") === "001000: DE AD BE EF");

  /* The sector erase clears the programmed bytes back to blank. */
  await page.click("[data-spi-erase_sector]");
  await until("the sector line", async () => await page.text("[data-spi-out]") === "sector 0x001000 erased");
  await page.click("[data-spi-read]");
  await until("the blanked sector", async () => await page.text("[data-spi-out]") === "001000: FF FF FF FF");

  /* The chip erase asks first: cancel sends nothing, accept erases the chip. */
  await page.run(`document.querySelector("[data-spi-addr]").value = "002000"`);
  await page.run(`document.querySelector("[data-spi-data]").value = "CAFE"`);
  await page.click("[data-spi-program]");
  await until("the second write", async () => await page.text("[data-spi-out]") === "wrote 2 bytes at 0x002000");
  await page.click("[data-spi-erase_chip]");
  await until("the erase dialog", () => page.run(`document.querySelector("#confirm-spi-erase").open`));
  await page.click('#confirm-spi-erase button[value="cancel"]');
  await until("the dialog closes", async () => await page.run(`document.querySelector("#confirm-spi-erase").open`) === false);
  assert.equal(device.toolMessages.some((m) => m.cmd === "erase_chip"), false, "cancel sends nothing");
  await page.click("[data-spi-erase_chip]");
  await until("the erase dialog again", () => page.run(`document.querySelector("#confirm-spi-erase").open`));
  await page.click('#confirm-spi-erase button[value="erase"]');
  await until("the erased line", async () => await page.text("[data-spi-out]") === "chip erased");
  assert.deepEqual(device.toolMessages.find((m) => m.cmd === "erase_chip"), {
    t: "tool", tool: "spi", cmd: "erase_chip", args: { confirmed: true },
  });
  await page.run(`document.querySelector("[data-spi-addr]").value = "002000"`);
  await page.click("[data-spi-read]");
  await until("the blanked chip", async () => await page.text("[data-spi-out]") === "002000: FF FF FF FF");

  /* The clock selector marks the clock in force and names the warning. */
  await page.click('[data-spi-clock="40000000"]');
  await until("the 40 MHz mark", async () =>
    await page.run(`document.querySelector('[data-spi-clock="40000000"]').getAttribute("aria-pressed")`) === "true");
  assert.equal(await page.text("[data-spi-out]"),
    "clock 40 MHz — above 10 MHz the wiring warning applies");
  await page.click('[data-spi-clock="100000"]');
  await until("the 100 kHz mark", async () =>
    await page.run(`document.querySelector('[data-spi-clock="100000"]').getAttribute("aria-pressed")`) === "true");
  assert.equal(await page.text("[data-spi-out]"), "clock 100 kHz");
  finish();
});

test("the ADC view shows the live channels, captures a triggered window and plots it", async () => {
  const directory = await mkdtemp(join(tmpdir(), "mosaico-adc-"));
  try {
    await openPage();
    await until("the status", async () => await page.text("#format") === "115200 8N1");
    await page.click('#rail-list [data-tool="adc"]');
    assert.equal(await page.visible("#view-adc"), true);
    assert.equal(await page.text("#view-adc .tool-name"), "ADC");
    assert.equal(await page.text('[data-run="adc"]'), "stopped");
    assert.equal(await page.text('[data-run-button="adc"]'), "Start");
    /* The wiring help warns about the source, the ceiling and the Wi-Fi pin. */
    const help = await page.text("#view-adc .adc-help");
    assert.match(help, /3\.3 V/);
    assert.match(help, /floating pin reads noise/);
    assert.match(help, /GPIO53/);
    assert.match(help, /ADC2/);
    assert.match(help, /Wi-Fi/);

    /* Start: the live table fills in as the polling arrives; CH0 and CH1 record
     * by default, CH2 and CH3 stay off, and the note names the conversion. The
     * documented model is bipolar, so a reading may carry a minus sign. */
    await page.click('[data-run-button="adc"]');
    await until("the ADC marker", async () => await marker("adc") === "true");
    await until("the first live reading", async () => await page.text('[data-adc-mv="0"]') !== "--");
    assert.match(await page.text('[data-adc-mv="0"]'), /^-?\d+ mV$/);
    assert.match(await page.text('[data-adc-mv="1"]'), /^-?\d+ mV$/);
    assert.equal(await page.text('[data-adc-mv="2"]'), "off");
    assert.equal(await page.text('[data-adc-mv="3"]'), "off");
    assert.equal(await page.run(
      `document.querySelector('[data-adc-rate="10"]').getAttribute("aria-pressed")`), "true");
    assert.equal(await page.run(`document.querySelector("[data-adc-note]").hidden`), false);
    /* The note names the documented model the millivolts follow (review B2). */
    assert.match(await page.text("[data-adc-note]"), /Uncalibrated/);
    assert.match(await page.text("[data-adc-note]"), /2196/);

    /* The rate selector marks the rate in force. */
    await page.click('[data-adc-rate="50"]');
    await until("the 50 S/s mark", async () => await page.run(
      `document.querySelector('[data-adc-rate="50"]').getAttribute("aria-pressed")`) === "true");
    assert.equal(await page.run(
      `document.querySelector('[data-adc-rate="10"]').getAttribute("aria-pressed")`), "false");

    /* The averaging pick travels to the device and back. */
    await page.run(`(() => {
      const select = document.querySelector("[data-adc-avg]");
      select.value = "4";
      select.dispatchEvent(new Event("change"));
    })()`);
    assert.ok(device.toolMessages.some((m) => m.tool === "adc" && m.cmd === "set_averaging" && m.args.n === 4),
      "the averaging reached the device");

    /* Recording CH2 adds it to the rows and to the trigger picks. */
    await page.run(`(() => {
      const box = document.querySelector('[data-adc-ch="2"]');
      box.checked = true;
      box.dispatchEvent(new Event("change"));
    })()`);
    await until("the third live row", async () => await page.text('[data-adc-mv="2"]') !== "off");
    assert.match(await page.text('[data-adc-mv="2"]'), /^-?\d+ mV$/);
    assert.deepEqual(await page.run(
      `[...document.querySelector("[data-adc-trig-ch]").options].map((o) => o.value)`),
      ["0", "1", "2"]);

    /* The capture card: CH0, rising at 2048, 64 frames before and 128 after. The
     * mock completes the scripted window at once, so the armed state is only a
     * step on the way to the done status. */
    await page.run(`document.querySelector("[data-adc-trig-ch]").value = "0"`);
    await page.run(`document.querySelector("[data-adc-trig-level]").value = "2048"`);
    await page.run(`document.querySelector("[data-adc-trig-pre]").value = "64"`);
    await page.run(`document.querySelector("[data-adc-trig-post]").value = "128"`);
    await page.click("[data-adc-arm]");
    await until("the done status", async () =>
      await page.text("[data-adc-status]") === "Capture done: 161 samples");
    assert.equal(await page.run(`document.querySelector("[data-adc-arm]").disabled`), false);
    assert.equal(await page.visible("[data-adc-stop]"), false);
    assert.equal(await page.text("[data-adc-summary]"),
      "10000 Hz · 3 ch · trigger rising 2048 · 161 samples");
    assert.equal(await page.run(`document.querySelector("[data-adc-plot-a]").value`), "0");
    assert.equal(await page.run(`document.querySelector("[data-adc-plot-b]").value`), "1");

    /* The capture notice arms the CSV download, which carries the window: the
     * 0-based index first, the sine peak at frame 8, 161 sample rows. */
    await page.click("#settings");
    await until("the CSV button", async () => await page.visible("#download-csv"));
    await devtools.send("Browser.setDownloadBehavior",
      { behavior: "allow", browserContextId: page.contextId, downloadPath: directory });
    await page.click("#download-csv");
    const csv = await until("the CSV file", async () => {
      const data = await readFile(join(directory, "mosaico-record.csv")).catch(() => null);
      return data?.includes("# rate 10000") ? data : null;
    });
    const lines = csv.toString().trim().split("\n");
    assert.deepEqual(lines.slice(0, 3),
      ["# rate 10000", "# trigger level 2048 rising", "0,2048,3000,300"]);
    assert.equal(lines.length, 163); /* The two comments and the 161 samples. */
    assert.equal(lines[10], "8,3548,3000,436"); /* The sine peak of frame 8. */
    assert.equal(lines.at(-1).split(",")[0], "160");
    finish();
  } finally {
    await rm(directory, { recursive: true, force: true });
  }
});

test("the PWM view drives the output, the counter and the pattern editor", async () => {
  await openPage();
  await until("the status", async () => await page.text("#format") === "115200 8N1");
  await page.click('#rail-list [data-tool="pwm"]');
  assert.equal(await page.visible("#view-pwm"), true);
  /* The mode control starts on PWM; only the PWM panel shows, and there is no
   * output state while the tool is stopped. */
  assert.equal(await page.run(`document.querySelector('#view-pwm [data-pwm-mode="0"]').getAttribute("aria-pressed")`), "true");
  assert.equal(await page.run(`document.querySelector('#view-pwm [data-pwm-panel="1"]').hidden`), true);
  assert.equal(await page.run(`document.querySelector('#view-pwm [data-pwm-panel="2"]').hidden`), true);
  assert.equal(await page.visible("#view-pwm [data-pwm-output-box]"), false);

  /* Start: the grant arrives and the output strip shows the driver's defaults. */
  await page.click('[data-run-button="pwm"]');
  await until("the PWM marker", async () => await marker("pwm") === "true");
  await until("the running button", async () => await page.text('[data-run-button="pwm"]') === "Stop");
  await until("the output strip", async () => await page.visible("#view-pwm [data-pwm-output-box]"));
  await until("the default output", async () =>
    (await page.text("#view-pwm [data-pwm-output]")) === "Output: 1 kHz · 50.0 %");
  /* The fields take the device's settings at the start, and the preset marks. */
  assert.equal(await page.run(`document.querySelector("#view-pwm [data-pwm-freq]").value`), "1000");
  assert.equal(await page.run(`document.querySelector("#view-pwm [data-pwm-duty]").value`), "50.0");
  assert.equal(await page.run(`document.querySelector('#view-pwm [data-pwm-preset="1000"]').getAttribute("aria-pressed")`), "true");

  /* The 10 kHz preset fills the field; 25 % goes in by hand; Apply sends the
   * pair in the wire's units (percent with one decimal -> milli-percent). */
  await page.click('#view-pwm [data-pwm-preset="10000"]');
  assert.equal(await page.run(`document.querySelector("#view-pwm [data-pwm-freq]").value`), "10000");
  await page.run(`(() => {
    const field = document.querySelector("#view-pwm [data-pwm-duty]");
    field.value = "25.0";
    field.dispatchEvent(new Event("change", { bubbles: true }));
  })()`);
  await page.click("#view-pwm [data-pwm-apply]");
  await until("the applied output", async () =>
    (await page.text("#view-pwm [data-pwm-output]")) === "Output: 10 kHz · 25.0 %");
  const sentPwm = device.toolMessages.filter((m) => m.cmd === "set_pwm").at(-1);
  assert.deepEqual(sentPwm.args, { freq_hz: 10_000, duty_millipct: 25_000 });

  /* FREQ: the mode switch brings up the counter; the fixture reads the last
   * pair back, stable, and the dot lights. */
  await page.click('#view-pwm [data-pwm-mode="1"]');
  const sentMode = device.toolMessages.filter((m) => m.cmd === "set_mode").at(-1);
  assert.deepEqual(sentMode.args, { mode: 1 });
  await until("the FREQ panel", async () => await page.visible('#view-pwm [data-pwm-panel="1"]'));
  await until("the counting line", async () =>
    (await page.text("#view-pwm [data-pwm-output]")) === "Counting on GPIO38.");
  await until("the reading", async () => (await page.text("#view-pwm [data-pwm-hz]")) === "10 kHz");
  assert.equal(await page.run(`document.querySelector("#view-pwm [data-pwm-stable]").dataset.stable`), "true");
  assert.equal(await page.run(`document.querySelector('#view-pwm [data-pwm-panel="0"]').hidden`), true);
  /* The polling state does not overwrite the fields the user may be editing. */
  assert.equal(await page.run(`document.querySelector("#view-pwm [data-pwm-freq]").value`), "10000");

  /* RMT: the runs editor starts with one 1 ms run; add a row, give it a hex
   * duration, set the repeat and load the pattern. */
  await page.click('#view-pwm [data-pwm-mode="2"]');
  await until("the pattern panel", async () => await page.visible('#view-pwm [data-pwm-panel="2"]'));
  assert.equal(await page.text("#view-pwm [data-pwm-summary]"), "1 runs · total 1 ms");
  await page.click("#view-pwm [data-pwm-run-add]");
  assert.equal(await page.run(`document.querySelectorAll("#view-pwm [data-pwm-runs] tr").length`), 2);
  assert.equal(await page.text("#view-pwm [data-pwm-summary]"), "2 runs · total 2 ms");
  await page.run(`(() => {
    const field = document.querySelectorAll("#view-pwm [data-pwm-run-us]")[1];
    field.value = "7D0";
    field.dispatchEvent(new Event("change", { bubbles: true }));
  })()`);
  assert.equal(await page.run(`document.querySelectorAll("#view-pwm [data-pwm-run-us]")[1].value`), "7D0");
  assert.equal(await page.text("#view-pwm [data-pwm-summary]"), "2 runs · total 3 ms");
  await page.run(`(() => {
    const field = document.querySelector("#view-pwm [data-pwm-repeat]");
    field.value = "100";
    field.dispatchEvent(new Event("change", { bubbles: true }));
  })()`);
  await page.click("#view-pwm [data-pwm-pattern-load]");
  await until("the loaded pattern", async () =>
    (await page.text("#view-pwm [data-pwm-output]")) ===
    "Pattern repeating: 2 runs · total 3 ms · 100 Hz");
  const sentPattern = device.toolMessages.filter((m) => m.cmd === "pattern_set").at(-1);
  assert.deepEqual(sentPattern.args, {
    repeat_hz: 100,
    runs: [{ level: 1, us: 1000 }, { level: 1, us: 2000 }],
  });

  /* Stop: the output state clears, as the snapshot contract says. */
  await page.click('[data-run-button="pwm"]');
  await until("the stopped marker", async () => await marker("pwm") === "false");
  await until("the stopped button", async () => await page.text('[data-run-button="pwm"]') === "Start");
  await until("the output hidden", async () =>
    (await page.run(`document.querySelector("#view-pwm [data-pwm-output-box]").hidden`)) === true);
  assert.equal(await page.text('[data-run="pwm"]'), "stopped");
  finish();
});

test("run markers and the wiring tables follow the grants", async () => {
  await openPage();
  await until("the status", async () => await page.text("#format") === "115200 8N1");
  /* UART runs from the start, and its marker shows whatever view is selected. */
  assert.equal(await marker("uart"), "true");
  assert.equal(await marker("spi"), "false");

  /* SPI starts without asking: nothing holds its pins yet. */
  await page.click('#rail-list [data-tool="spi"]');
  await page.click('[data-run-button="spi"]');
  await until("the SPI marker", async () => await marker("spi") === "true");
  assert.equal(await page.text('[data-run="spi"]'), "running");
  assert.equal(await page.text('[data-run-button="spi"]'), "Stop");

  /* The ADC now starts degraded: SPI holds its optional pins 48 and 53. */
  await page.click('#rail-list [data-tool="adc"]');
  await page.click('[data-run-button="adc"]');
  await until("the degraded ADC", () => {
    const adc = grantOf("adc");
    return adc.running && adc.degraded && adc.pins.join() === "46,47";
  });
  await until("the ADC marker", async () => await marker("adc") === "true");

  /* The wiring tables show the grants, the degradations and the pins. */
  await page.click("#settings");
  const rows = await page.run(`[...document.querySelectorAll("#pin-table-body tr")].map((row) =>
    [...row.children].map((cell) => cell.innerText.replace(/\\s+/g, " ").trim()))`);
  assert.deepEqual(rows, [
    ["UART", "10, 11", "running"],
    ["I2C", "—", "stopped"],
    ["SPI", "19, 48, 53, 55", "running"],
    ["ADC", "46, 47", "running degraded"],
    ["PWM", "—", "stopped"],
  ]);
  finish();
});

test("a pin conflict asks the viewer that asked, and accepts or cancels", async () => {
  await openPage();
  await until("the status", async () => await page.text("#format") === "115200 8N1");
  /* The ADC takes the optional pins 48 and 53 while nothing else holds them. */
  await page.click('#rail-list [data-tool="adc"]');
  await page.click('[data-run-button="adc"]');
  await until("the ADC grant", () => grantOf("adc").running);
  assert.equal(await page.run(`document.querySelector("#confirm-tool").open`), false, "no conflict, no dialog");

  /* SPI needs 48 and 53, which the ADC holds: it must confirm. */
  await page.click('#rail-list [data-tool="spi"]');
  await page.click('[data-run-button="spi"]');
  await until("the dialog", () => page.run(`document.querySelector("#confirm-tool").open`));
  assert.match(await page.text("#confirm-tool-text"),
    /GPIO48\/53 are used by ADC\. Remove anything wired to them, then confirm\./);
  assert.equal(await page.text("#confirm-tool-pins"), "48, 53");

  /* Cancel refuses the start, and nothing runs. */
  await page.click('#confirm-tool button[value="cancel"]');
  await page.notice(/refused the SPI command/);
  await until("SPI not running", () => !grantOf("spi").running);
  assert.equal(await page.run(`document.querySelector("#confirm-tool").open`), false);
  assert.equal(await page.text('[data-run="spi"]'), "stopped");

  /* Asking again brings the dialog back; this time accept. */
  await page.click('[data-run-button="spi"]');
  await until("the dialog", () => page.run(`document.querySelector("#confirm-tool").open`));
  await page.click('#confirm-tool button[value="accept"]');
  await until("the SPI grant", () => grantOf("spi").running);
  /* The ADC turned degraded when SPI took its optional pins back. */
  await until("the degraded ADC", () => {
    const adc = grantOf("adc");
    return adc.running && adc.degraded && adc.pins.join() === "46,47";
  });
  await until("the ADC marker", async () => await marker("adc") === "true");
  finish();
});

test("the shared slide-over opens from any view, and the CSV follows a capture", async () => {
  const directory = await mkdtemp(join(tmpdir(), "mosaico-csv-"));
  try {
    await openPage();
    await until("the status", async () => await page.text("#format") === "115200 8N1");
    assert.equal(await page.run(`document.querySelector("#download-csv").hidden`), true, "no capture yet");
    /* Open it from the ADC view: the rail keeps working with the panel open. */
    await page.click('#rail-list [data-tool="adc"]');
    await page.click("#settings");
    assert.equal(await page.visible("#panel"), true);
    assert.equal(await page.run(`document.querySelector("#settings").getAttribute("aria-expanded")`), "true");
    for (const id of ["i2c", "spi", "uart"]) {
      await page.click(`#rail-list [data-tool="${id}"]`);
      assert.equal(await page.visible("#panel"), true, `still open on ${id}`);
      assert.equal(await page.visible("#serial"), true);
      assert.equal(await page.visible("#record"), true);
      assert.equal(await page.visible("#wiring"), true);
      assert.equal(await page.text("#panel-link"), "Connected");
    }
    /* A capture notice makes the CSV download appear, and it downloads. */
    device.toolEvent("adc", "capture ready");
    await until("the CSV button", async () => await page.visible("#download-csv"));
    await devtools.send("Browser.setDownloadBehavior",
      { behavior: "allow", browserContextId: page.contextId, downloadPath: directory });
    await page.click("#download-csv");
    const csv = await until("the CSV file", async () => {
      const data = await readFile(join(directory, "mosaico-record.csv")).catch(() => null);
      return data?.includes("# rate 1000") ? data : null;
    });
    assert.ok(csv.toString().includes("0,1024,2048"));
    /* The Close button and Escape both shut it. */
    await page.click("#close");
    assert.equal(await page.visible("#panel"), false);
    assert.equal(await page.run(`document.querySelector("#settings").getAttribute("aria-expanded")`), "false");
    await page.click("#settings");
    await page.press("Escape", { keyCode: 27 });
    assert.equal(await page.visible("#panel"), false);
    finish();
  } finally {
    await rm(directory, { recursive: true, force: true });
  }
});

test("reduced motion disables the shell's transitions", async () => {
  await openPage();
  await page.send("Emulation.setEmulatedMedia",
    { features: [{ name: "prefers-reduced-motion", value: "reduce" }] });
  await pause(100);
  const motion = await page.run(`[getComputedStyle(document.querySelector(".rail-item")).transitionDuration,
    getComputedStyle(document.querySelector("#panel")).animationDuration]`);
  assert.deepEqual(motion, ["0s", "0s"], "nothing moves under reduced motion");
  finish();
});
