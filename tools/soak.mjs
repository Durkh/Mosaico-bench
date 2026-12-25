// SPDX-License-Identifier: Apache-2.0
/* Checks that nothing is lost between a target and a viewer. The target prints
 *   seq -w 1 99999999
 * and this receives it as a browser would. It ends with 0 if every line that arrived in
 * the given time followed the one before, and with 1 at the first line that is missing or
 * altered, gap in the record, increase of the overrun counter, silence or lost
 * connection. At the end it also fails if lines had stopped arriving or were too slow.
 * --stall adds a second viewer that never reads. --file checks a raw download of the same
 * lines instead, without a device. */
import { createReadStream, existsSync } from "node:fs";
import http from "node:http";
import { createRequire } from "node:module";
import { fileURLToPath } from "node:url";
import { parseArgs } from "node:util";

import { FLAG_CLEARED, FLAG_GAP, KIND_EVENT, decodeEntry } from "../components/app_web/web/protocol.js";

const USAGE = `Usage: node tools/soak.mjs --url http://IP --pin PIN [options]
  --minutes N   how long to check, counted from the first line (default 10)
  --stall       also keep a second viewer connected that never reads
  --silence N   fail after N seconds without a new line (default 10)
  --min-rate N  fail if fewer than N bytes per second arrived on average
  --save-settings  change the baud rate by 1 and back every 2 s, which writes to flash
   or: node tools/soak.mjs --file PATH   check a raw download for holes`;
const LINE = /^\d{8}$/;
const MAX_LINE = 200;         /* Longer than any line; ends the wait for a line feed. */
const END_SILENCE_MS = 2000;  /* The last line may be this old at the end, or --silence. */
const START_LIMIT_S = 60;     /* For the first line to arrive. */
const REQUEST_LIMIT_MS = 10_000;
/* The device drops a stalled viewer after 5 to 6 s, which a client that does not read
 * cannot see. A new one takes its place, so that one is stalled most of the time. */
const STALL_RENEW_MS = 10_000;
const PROGRESS_MS = 60_000;
const SAVE_MS = 2000;
const CLOSE_LIMIT_MS = 2000;

class Failure extends Error {}

function readOptions() {
  const { values } = parseArgs({
    options: {
      url: { type: "string" },
      pin: { type: "string" },
      minutes: { type: "string", default: "10" },
      silence: { type: "string", default: "10" },
      "min-rate": { type: "string", default: "0" },
      stall: { type: "boolean", default: false },
      "save-settings": { type: "boolean", default: false },
      file: { type: "string" },
    },
  });
  if (values.file) return { file: values.file };
  const minutes = Number(values.minutes);
  const silence = Number(values.silence);
  const minRate = Number(values["min-rate"]);
  if (!values.url || !values.pin || !(minutes > 0) || !(silence > 0) || !(minRate >= 0)) throw new TypeError("missing or invalid option");
  const { host, protocol } = new URL(values.url);
  if (protocol !== "http:") throw new TypeError("the URL must start with http://");
  return {
    host, pin: values.pin, durationMs: minutes * 60_000, silenceMs: silence * 1000, minRate,
    stall: values.stall, saveSettings: values["save-settings"],
  };
}

function loadWebSocket() {
  const tests = new URL("../tests/web/", import.meta.url);
  if (!existsSync(new URL("node_modules/ws/", tests))) {
    throw new TypeError("run python3 tools/fetch_web_deps.py first");
  }
  return createRequire(fileURLToPath(new URL("soak.mjs", tests)))("ws").WebSocket;
}

/* Resolves to the session cookie. */
function login({ host, pin }) {
  return new Promise((resolve, reject) => {
    const body = JSON.stringify({ pin });
    const request = http.request(`http://${host}/api/login`, {
      method: "POST",
      timeout: REQUEST_LIMIT_MS,
      headers: { Origin: `http://${host}`, "Content-Length": Buffer.byteLength(body) },
    }, (response) => {
      response.resume();
      const cookie = response.headers["set-cookie"]?.[0].split(";")[0];
      if (response.statusCode === 204 && cookie) resolve(cookie);
      else if (response.statusCode === 403) reject(new Failure("login refused: wrong PIN or address"));
      else reject(new Failure(`login failed with status ${response.statusCode}`));
    });
    request.on("timeout", () => request.destroy(new Error("no answer")));
    request.on("error", (error) => reject(new Failure(`login failed: ${error.message}`)));
    request.end(body);
  });
}

function connect(WebSocket, { host }, cookie) {
  const socket = new WebSocket(`ws://${host}/ws`, {
    origin: `http://${host}`,
    headers: { Cookie: cookie },
    perMessageDeflate: false,
    handshakeTimeout: REQUEST_LIMIT_MS,
  });
  socket.on("open", () => socket.send(JSON.stringify({ t: "open", boot: "", cursor: 0 })));
  return socket;
}

/* Checks the numbered lines. Whatever comes before the first complete one, such as a
 * prompt or the rest of a line, is skipped. */
class LineChecker {
  lines = 0;
  first = "";         /* The first and the last number. */
  #expected = null;
  #aligned = false;   /* A line feed was seen, so lines are complete. */
  #rest = "";

  take(data) {
    const parts = (this.#rest + Buffer.from(data).toString("latin1")).split("\n");
    this.#rest = parts.pop();
    for (const part of parts) {
      if (this.#aligned) this.#check(part.replace(/\r+$/, ""));
      this.#aligned = true;
    }
    if (this.#rest.length > MAX_LINE) {
      if (this.#expected !== null) throw new Failure(`altered line after ${this.last}: no line feed`);
      this.#rest = this.#rest.slice(-MAX_LINE);
    }
  }

  get last() {
    return String(this.#expected - 1).padStart(8, "0");
  }

  #check(line) {
    const number = LINE.test(line) ? Number(line) : null;
    if (this.#expected === null) {
      if (number === null) return;
    } else if (number === null) {
      throw new Failure(`altered line after ${this.last}: ${JSON.stringify(line.slice(0, 40))}`);
    } else if (number !== this.#expected) {
      throw new Failure(`${number > this.#expected ? "missing" : "repeated"} lines: ${line} after ${this.last}`);
    }
    this.first ||= line;
    this.#expected = number + 1;
    this.lines++;
  }
}

class Soak {
  #options;
  #checker = new LineChecker();
  #head = Infinity;       /* Up to here the record is older than this run. */
  #overruns = null;
  #status = {};
  #settings = null;       /* As found. */
  settingsChanges = 0;
  #bytes = 0;
  #startedAt = 0;         /* When the first line arrived. */
  #lastLineAt = performance.now();
  #finish;
  #fail;
  finished = new Promise((resolve, reject) => {
    this.#finish = resolve;
    this.#fail = reject;
  });
  fail = (error) => this.#fail(error);

  constructor(options) {
    this.#options = options;
  }

  watch(socket) {
    socket.on("message", (data, binary) => {
      try {
        if (binary) this.#takeEntry(decodeEntry(Uint8Array.from(data).buffer));
        else this.#takeMessage(JSON.parse(data));
      } catch (error) {
        this.#fail(error);
      }
    });
    socket.on("error", (error) => this.#fail(new Failure(`connection failed: ${error.message}`)));
    socket.on("close", () => this.#fail(new Failure("the connection was closed")));
  }

  #takeMessage(message) {
    if (message.t === "hello") {
      this.#head = message.head;
    } else if (message.t === "error") {
      throw new Failure(`refused by the device: ${message.code}`);
    } else if (message.t === "status") {
      this.#status = message;
      this.#settings ??= message;
      this.#overruns ??= message.overruns;
      if (message.overruns > this.#overruns) {
        throw new Failure(`overruns went from ${this.#overruns} to ${message.overruns}`);
      }
      /* Ends at a status, so that the counter covers the whole time. */
      if (this.#startedAt && performance.now() - this.#startedAt >= this.#options.durationMs) {
        this.#checkEnd();
        this.#finish();
      }
    }
  }

  #checkEnd() {
    const { silenceMs, minRate } = this.#options;
    const silentMs = performance.now() - this.#lastLineAt;
    if (silentMs > Math.min(silenceMs, END_SILENCE_MS)) {
      throw new Failure(`no new line for the last ${(silentMs / 1000).toFixed(1)} s`);
    }
    if (this.#options.saveSettings && !this.settingsChanges) throw new Failure("the settings never changed");
    const rate = this.#rate();
    if (rate < minRate) throw new Failure(`only ${Math.floor(rate)} bytes/s, less than ${minRate}`);
  }

  /* Bytes per second since the first line. */
  #rate() {
    return this.#startedAt ? this.#bytes * 1000 / (performance.now() - this.#startedAt) : 0;
  }

  #takeEntry({ kind, flags, next, data }) {
    if (next <= this.#head) return;
    if (flags & FLAG_CLEARED) throw new Failure("the record was cleared during the test");
    if (flags & FLAG_GAP) throw new Failure("GAP: this viewer fell behind and output was dropped");
    if (kind === KIND_EVENT) {
      const text = String(Buffer.from(data));
      if (this.#options.saveSettings && text.startsWith("settings: ")) this.settingsChanges++;
      else console.log(`event: ${text}`);
      return;
    }
    const before = this.#checker.lines;
    this.#checker.take(data);
    if (this.#checker.lines === before) return;
    this.#lastLineAt = performance.now();
    if (this.#startedAt) this.#bytes += data.length;
    else this.#startedAt = this.#lastLineAt;
  }

  /* The device saves its settings whenever they change. One step of the baud rate is far
   * too small to disturb reception. */
  changeSettings(socket) {
    if (!this.#startedAt) return;
    this.#setBaud(socket, this.#settings.baud + (this.#status.baud === this.#settings.baud ? 1 : 0));
  }

  /* Leaves the device as it was found, if it can still be reached. */
  async restoreSettings(socket) {
    if (!this.#settings || socket.readyState !== socket.OPEN) return;
    this.#setBaud(socket, this.#settings.baud);
    await new Promise((resolve) => {
      setTimeout(resolve, CLOSE_LIMIT_MS);
      socket.once("close", resolve);
      socket.close();
    });
  }

  #setBaud(socket, baud) {
    const { data, parity, stop } = this.#settings;
    socket.send(JSON.stringify({ t: "set", baud, data, parity, stop }));
  }

  checkSilence() {
    const limitMs = this.#startedAt ? this.#options.silenceMs : START_LIMIT_S * 1000;
    if (performance.now() - this.#lastLineAt < limitMs) return;
    this.#fail(new Failure(this.#startedAt
      ? `no new line for ${limitMs / 1000} s`
      : `no numbered line in ${START_LIMIT_S} s: is "seq -w 1 99999999" running on the target?`));
  }

  summary() {
    const seconds = this.#startedAt ? (performance.now() - this.#startedAt) / 1000 : 0;
    const { baud, overruns, line_errors: lineErrors } = this.#status;
    return `${this.#checker.lines} lines in ${seconds.toFixed(0)} s, ${(this.#rate() / 1000).toFixed(1)} KB/s at ${baud} baud, ` +
      `${overruns} overruns and ${lineErrors} line errors since the device started`;
  }
}

/* Keeps a viewer connected that reads nothing after the first message. */
class StalledViewer {
  count = 0;
  #open;
  #onFailure;
  #socket;
  #timer;

  constructor(open, onFailure) {
    this.#open = open;
    this.#onFailure = onFailure;
    this.#renew();
  }

  #renew = () => {
    this.#socket?.terminate();
    const socket = this.#open();
    this.#socket = socket;
    this.#timer = setTimeout(() => this.#onFailure(new Failure("the stalled viewer got no answer")), REQUEST_LIMIT_MS);
    socket.once("message", (data, binary) => {
      clearTimeout(this.#timer);
      const message = binary ? {} : JSON.parse(data);
      if (message.t !== "hello") {
        this.#onFailure(new Failure(`the stalled viewer was refused: ${message.code}`));
        return;
      }
      this.count++;
      socket.pause();
      this.#timer = setTimeout(this.#renew, STALL_RENEW_MS);
    });
    /* Once it is paused its end is expected; before that it is a failure. */
    const refused = (reason) => {
      if (socket === this.#socket && !socket.isPaused) {
        this.#onFailure(new Failure(`the stalled viewer could not connect: ${reason}`));
      }
    };
    socket.on("error", (error) => refused(error.message));
    socket.on("close", () => refused("closed"));
  };

  close() {
    clearTimeout(this.#timer);
    const socket = this.#socket;
    this.#socket = null;
    socket.terminate();
  }
}

async function run(options, WebSocket) {
  const cookie = await login(options);
  const open = () => connect(WebSocket, options, cookie);
  const soak = new Soak(options);
  const socket = open();
  soak.watch(socket);
  const stalled = options.stall ? new StalledViewer(open, soak.fail) : null;
  const timers = [
    setInterval(() => soak.checkSilence(), 200),
    setInterval(() => console.log(soak.summary()), PROGRESS_MS),
  ];
  if (options.saveSettings) timers.push(setInterval(() => soak.changeSettings(socket), SAVE_MS));
  try {
    await soak.finished;
  } finally {
    timers.forEach(clearInterval);
    if (options.saveSettings) await soak.restoreSettings(socket);
    socket.terminate();
    stalled?.close();
    console.log(soak.summary());
    if (stalled) console.log(`${stalled.count} stalled viewers`);
    if (options.saveSettings) console.log(`${soak.settingsChanges} settings changes`);
  }
}

/* The file may begin and end within a line. */
async function checkFile(path) {
  const checker = new LineChecker();
  let bytes = 0;
  for await (const data of createReadStream(path)) {
    checker.take(data);
    bytes += data.length;
  }
  if (!checker.lines) throw new Failure("no numbered line in the file");
  console.log(`${checker.lines} lines without a hole, ${checker.first} to ${checker.last}, ${bytes} bytes`);
}

let options;
let WebSocket;
try {
  options = readOptions();
  if (!options.file) WebSocket = loadWebSocket();
} catch (error) {
  console.error(`${error.message}\n${USAGE}`);
  process.exit(2);
}
try {
  if (options.file) await checkFile(options.file);
  else await run(options, WebSocket);
  console.log("PASS");
} catch (error) {
  if (!(error instanceof Failure)) console.error(error);
  console.log(`FAIL: ${error.message}`);
  process.exitCode = 1;
}
