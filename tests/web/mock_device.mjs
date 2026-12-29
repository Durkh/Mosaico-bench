// SPDX-License-Identifier: Apache-2.0
/* A Mosaico with a small Linux board attached, for the browser test and for working
 * on the page: `node tests/web/mock_device.mjs [port]`, PIN 000042. It follows the
 * contract in components/app_web/README.md. */

import { randomBytes } from "node:crypto";
import { readFile } from "node:fs/promises";
import http from "node:http";
import { extname, join, normalize } from "node:path";
import { fileURLToPath } from "node:url";
import { gzipSync } from "node:zlib";

import { WebSocketServer } from "ws";

const WEB_ROOT = fileURLToPath(new URL("../../components/app_web/web/", import.meta.url));
/* As in embed_gz.py; other files are not embedded, so they are not served. */
const TYPES = {
  ".css": "text/css; charset=utf-8",
  ".html": "text/html; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
  ".svg": "image/svg+xml",
};
const CONTENT_POLICY = "default-src 'self'; style-src 'self' 'unsafe-inline'; connect-src 'self' ws:";

const PIN = "000042";
const MAX_WRONG_PINS = 5;
const LOCK_MS = 30_000;
const MAX_VIEWERS = 4;
const MAX_LOGIN_BODY = 128;
const MAX_TEXT = 1024;
const MAX_BINARY = 512;
const MAX_PAYLOAD = 1024;
const ENTRY_HEADER = 20;
const POLL_MS = 10;
const STATUS_MS = 1000;

const SYSTEM = 0;
const UART = 1;
const IN = 0;
const EVENT = 1;
const GAP = 1;
const CLEARED = 2;

/* The protocol the device announces, and the arbiter's pin map, as
 * components/app_pins/app_pins.c. UART always runs; the ADC's optional pins are
 * taken by whatever runs first, and an ADC that finds them taken starts degraded
 * instead of asking. */
const PROTO_VERSION = 2;
const TOOL_ORDER = ["uart", "i2c", "spi", "adc", "pwm"];
const TOOL_MAPS = {
  uart: { required: [10, 11], optional: [] },
  i2c: { required: [0, 1], optional: [] },
  spi: { required: [55, 53, 19, 48], optional: [] },
  adc: { required: [46, 47], optional: [48, 53] },
  pwm: { required: [38], optional: [] },
};

/* The scripted SPI flash: a 64 KiB part, blank (0xFF) until programmed, with
 * the demo chip's JEDEC ID and the clock range the service accepts. */
const SPI_MEM_SIZE = 0x10000;
const SPI_MEM_MASK = SPI_MEM_SIZE - 1;
const SPI_MIN_CLOCK = 100_000;
const SPI_MAX_CLOCK = 40_000_000;
const SPI_DEFAULT_CLOCK = 10_000_000;
const SPI_WARN_HZ = 10_000_000;
const SPI_JEDEC_ID = "ef4018";

/* The scripted ADC: four channels on GPIO 46/47/48/53, the live values on a
 * fixed script, and a capture that streams the same waveforms around the
 * trigger. The numbers follow the driver (app_adc.c) and its web contract
 * (app_adc_web.c). */
const ADC_CHANNELS = 4;
const ADC_PINS = [46, 47, 48, 53];
const ADC_RATE_MIN = 1;
const ADC_RATE_MAX = 200;
const ADC_RATE_DEFAULT = 10;
const ADC_AVERAGINGS = [1, 4, 16, 64];
const ADC_CAPTURE_RATE = 10_000; /* The driver's CAPTURE_RATE_DEFAULT_HZ. */
const ADC_CAPTURE_BYTES = 256 * 1024; /* APP_ADC_CAPTURE_MAX_BYTES. */
const ADC_WINDOW_MAX = 0x7FFFFFFF; /* The args parser's pre/post cap. */
const ADC_LIVE_WINDOW = 16; /* The min/max/mean window the live rows show. */

/* The scripted signal tool: the bounds the service validates (app_signal.c)
 * and its web contract (app_signal_web.c). Duty is in milli-percent, 0.1 %
 * steps, so 100000 is 100.0 %. */
const PWM_FREQ_MIN = 1;
const PWM_FREQ_MAX = 100_000;
const PWM_DUTY_MAX = 100_000;
const PWM_FREQ_DEFAULT = 1000;
const PWM_DUTY_DEFAULT = 50_000;
const PWM_PATTERN_RUNS_MIN = 1;
const PWM_PATTERN_RUNS_MAX = 256;
const PWM_PATTERN_TOTAL_MIN = 10;
const PWM_PATTERN_TOTAL_MAX = 10_000_000;
const PWM_REPEAT_MIN = 1;
const PWM_REPEAT_MAX = 10_000;

const PROMPT = "# ";
const BOOT_LOG = [
  [0.000, "U-Boot 2024.01 (May 14 2024 - 09:12:31 +0000)"],
  [0.004, ""],
  [0.005, "CPU:   Allwinner H616 (SUN50I)"],
  [0.009, "Model: OrangePi Zero2"],
  [0.012, "DRAM:  1 GiB"],
  [0.241, "Hit any key to stop autoboot:  0"],
  [0.655, "Starting kernel ..."],
  [0.656, ""],
  [0.912, "[    0.000000] Booting Linux on physical CPU 0x0000000000 [0x410fd034]"],
  [0.913, "[    0.000000] Linux version 6.6.30 (buildroot@build) (aarch64-linux-gcc 13.2.0) #1 SMP"],
  [0.915, "[    0.000000] Machine model: OrangePi Zero2"],
  [1.120, "[    0.204518] smp: Brought up 1 node, 4 CPUs"],
  [2.750, "[    1.838214] mmc0: new HS200 MMC card at address 0001"],
  [2.773, "[    1.861377]  mmcblk0: p1 p2"],
  [3.020, "[    2.107733] EXT4-fs (mmcblk0p2): mounted filesystem with ordered data mode."],
  [3.034, "[    2.121950] VFS: Mounted root (ext4 filesystem) readonly on device 179:2."],
  [3.052, "[    2.140266] Run /sbin/init as init process"],
  [3.410, "Starting syslogd: \x1b[32mOK\x1b[0m"],
  [3.480, "Starting network: \x1b[32mOK\x1b[0m"],
  [3.910, "Starting sensord: \x1b[31mFAIL\x1b[0m"],
  [4.100, ""],
  [4.101, "Welcome to Buildroot"],
];
const COMMANDS = {
  "": "",
  ls: "\x1b[1;34mbin\x1b[0m      \x1b[1;34mdev\x1b[0m      \x1b[1;34metc\x1b[0m      \x1b[1;32minit\x1b[0m     \x1b[1;34mlib\x1b[0m      \x1b[1;34mproc\x1b[0m     \x1b[1;34mroot\x1b[0m\r\n",
};

const same = (a, b) => JSON.stringify(a) === JSON.stringify(b);

/* One scalar argument the way the server reads it: a number, or a string of
 * hex digits with an optional "0x" prefix. null for anything else. */
function scalar(value) {
  if (typeof value === "number" && Number.isSafeInteger(value)) return value;
  if (typeof value === "string" && /^(0[xX])?[0-9a-fA-F]+$/.test(value.trim())) {
    return parseInt(value.trim(), 16);
  }
  return null;
}

/* A {"data":"a1b2"} argument as the bytes it holds, or null when it is not
 * whole bytes of hex. An empty string is valid hex and gives no bytes. */
function hexBytes(value) {
  if (typeof value !== "string") return null;
  let body = value.trim();
  if (/^0[xX]/.test(body)) body = body.slice(2);
  if (body === "") return [];
  if (!/^[0-9a-fA-F]+$/.test(body) || body.length % 2 !== 0) return null;
  return [...body.matchAll(/../g)].map(([pair]) => parseInt(pair, 16));
}

/* The scripted signal tool starts over: PWM mode at the driver's defaults, no
 * pattern. The modes: 0 PWM, 1 FREQ, 2 RMT, as app_signal.h. */
function newPwmState() {
  return {
    mode: 0,
    freq: PWM_FREQ_DEFAULT,
    duty: PWM_DUTY_DEFAULT,
    pattern: null,          /* {runs: [{level, us}], repeat} once one is loaded. */
  };
}

/* The scripted ADC starts over: the default rate and averaging, the first two
 * channels recording, and no capture in flight. */
function newAdcState() {
  return {
    rate: ADC_RATE_DEFAULT,
    averaging: 1,
    autolog: 0,
    ch: [
      { on: true, hold: false },
      { on: true, hold: false },
      { on: false, hold: false },
      { on: false, hold: false },
    ],
    tick: 0,
    win: [[], [], [], []],     /* The min/max/mean window of live millivolts. */
    live: [null, null, null, null], /* The last computed stats, for hold. */
    holdMv: [null, null, null, null],
    capture: null,             /* The window in flight, or null when idle. */
  };
}

/* Even SAR channels are N-side and the IDF documents their raw data as
 * polarity-inverted; for this tool's pins logical ch0 (GPIO46 -> ADC1_CH4) and
 * ch2 (GPIO48 -> ADC1_CH6) are even (soc/esp32s31 adc_channel.h). */
const ADC_N_SIDE = [true, false, true, false];

/* One raw sample as signed whole millivolts under the documented model the driver
 * uses (app_adc.c app_adc_raw_to_mv): -2 V..+2 V, 0 V at the mid-scale code 2196,
 * full-scale weighted sum 4393; truncated and clamped to +-2000 like the driver. */
function adcMv(raw, nSide) {
  const span = nSide ? 4393 - 2 * raw : 2 * raw - 4393;
  let mv = Math.trunc((span * 2000) / 4393);
  if (mv > 2000) mv = 2000;
  else if (mv < -2000) mv = -2000;
  return mv === 0 ? 0 : mv;
}

export class MockDevice {
  received = [];          /* Every chunk accepted for the UART. */
  replies = [];           /* Scripted outcomes for the next chunks: "busy", "uart" or "none". */
  busy = false;           /* Answer every chunk with "busy". */
  shell = true;           /* Echo and answer like a shell. */
  failCommands = false;   /* Refuse settings changes and breaks. */
  breaks = 0;
  toolMessages = [];      /* Every tool and confirm message the device received. */
  downloadGate = null;    /* A promise that a download waits for before it ends. */
  cutDownload = false;    /* End a download without completing it. */
  onOpen = null;          /* Called after a viewer was opened, before it gets anything. */
  entriesPerTurn = Infinity; /* Lower it to make a replay last. */

  #server;
  #sockets = new WebSocketServer({ noServer: true, perMessageDeflate: false, maxPayload: MAX_TEXT });
  #viewers = new Set();
  #line = "";
  #downloading = false;
  #pins = new Map();      /* tool -> {running, pins, degraded}; the arbiter's grants. */
  #pendings = new Map();  /* tool -> {viewer, id} of a start that waits for a confirm. */
  #i2c = { rate: 100_000 };  /* The scripted bus: the rate in force. */
  #i2cFile = new Map();   /* "addr:reg" -> the bytes the comm panel wrote there. */
  #spi = { clock: SPI_DEFAULT_CLOCK, mem: Buffer.alloc(SPI_MEM_SIZE, 0xff), have_jedec: false };
  #adc = newAdcState();
  #pwm = newPwmState();

  constructor() {
    this.#server = http.createServer((request, response) => {
      this.#handle(request, response).catch((error) => {
        console.error(error);
        response.destroy();
      });
    });
    this.#server.on("upgrade", (request, socket, head) => this.#upgrade(request, socket, head));
    this.#powerOn();
  }

  async listen(port = 0) {
    await new Promise((resolve) => this.#server.listen(port, "127.0.0.1", resolve));
    this.host = `127.0.0.1:${this.#server.address().port}`;
    this.origin = `http://${this.host}`;
    return this;
  }

  async close() {
    this.dropConnections();
    this.#server.closeAllConnections();
    await new Promise((resolve) => this.#server.close(resolve));
  }

  /* --- What the tests can make happen --- */

  get receivedBytes() {
    return Buffer.concat(this.received);
  }

  get recordedBytes() {
    return Buffer.concat(this.#entries.filter(({ kind }) => kind === IN).map(({ data }) => data));
  }

  get viewers() {
    return this.#viewers.size;
  }

  /* The grants the status would carry right now, in the rail order. */
  get tools() {
    return TOOL_ORDER.map((tool) => {
      const state = this.#pins.get(tool);
      return { tool, running: state.running, pins: [...state.pins], degraded: state.degraded };
    });
  }

  /* A notice from a tool, as the device sends it to every viewer. */
  toolEvent(tool, text) {
    const message = JSON.stringify({ t: "tool_event", tool, text });
    for (const viewer of this.#viewers) viewer.socket.send(message);
  }

  print(data, timeUs = this.now()) {
    const bytes = Buffer.from(data);
    this.stats.rx += bytes.length;
    this.#append(UART, IN, bytes, timeUs);
  }

  event(text) {
    this.#append(SYSTEM, EVENT, Buffer.from(text), this.now());
  }

  loseData() {
    this.stats.overruns++;
    this.event("data lost: receiver overrun");
  }

  /* As if the oldest entries had been overwritten. */
  dropOldest(count) {
    for (const entry of this.#entries.splice(0, count)) this.stats.dropped += entry.data.length;
  }

  clear() {
    this.#entries = [];
    this.#head++;
    this.#clearedAt = this.#head;
    this.event("record cleared");
  }

  /* Something every viewer gets as it is, whether it is valid or not. */
  sendFrame(data) {
    for (const viewer of this.#viewers) viewer.socket.send(data);
  }

  dropConnections() {
    for (const viewer of this.#viewers) viewer.socket.terminate();
  }

  /* The device restarts: new PIN sessions, a new record, but the board runs on. */
  restart() {
    this.dropConnections();
    this.#powerOn({ bootLog: false });
  }

  now() {
    return Math.round((performance.now() - this.#startedAt) * 1000);
  }

  /* --- Record --- */

  #entries;
  #head;
  #clearedAt;
  #startedAt;
  #boot;
  #sessions;
  #wrongPins;
  #lockedUntil;

  #powerOn({ bootLog = true } = {}) {
    this.#entries = [];
    this.#head = 0;
    this.#clearedAt = 0;
    this.#boot = randomBytes(8).toString("hex");
    this.#sessions = new Set();
    this.#wrongPins = 0;
    this.#lockedUntil = 0;
    this.settings = { baud: 115200, data: 8, parity: "N", stop: 1 };
    /* The arbiter starts over too: only the UART runs, with its own pins. */
    this.#pins = new Map(TOOL_ORDER.map((tool) => [tool, {
      running: tool === "uart",
      pins: tool === "uart" ? [...TOOL_MAPS.uart.required] : [],
      degraded: false,
    }]));
    this.#pendings = new Map();
    /* The scripted bus starts over too: the default rate and an empty register file. */
    this.#i2c = { rate: 100_000 };
    this.#i2cFile = new Map();
    /* The scripted flash starts over too: the default clock and a blank chip. */
    this.#spi = { clock: SPI_DEFAULT_CLOCK, mem: Buffer.alloc(SPI_MEM_SIZE, 0xff), have_jedec: false };
    /* The scripted ADC starts over too: the default settings and no capture. */
    this.#adc = newAdcState();
    /* The scripted signal tool starts over too: PWM mode, the defaults, no pattern. */
    this.#pwm = newPwmState();
    this.stats = { rx: 0, tx: 0, overruns: 0, line_errors: 0, dropped: 0 };
    this.#startedAt = performance.now();
    if (!bootLog) return;
    this.#startedAt -= 5000;
    for (const [seconds, line] of BOOT_LOG) this.print(`${line}\r\n`, Math.round(seconds * 1e6) + 412345);
    this.print(PROMPT, 4_600_000);
  }

  #append(source, kind, bytes, timeUs) {
    for (let start = 0; start < bytes.length; start += MAX_PAYLOAD) {
      const data = bytes.subarray(start, start + MAX_PAYLOAD);
      const at = this.#head;
      this.#head += ENTRY_HEADER + data.length;
      this.#entries.push({ source, kind, data, timeUs, at, next: this.#head });
    }
  }

  /* The entry a cursor refers to, with its flags; undefined if there is none. */
  #read(cursor) {
    let flags = 0;
    let from = cursor;
    if (cursor !== 0 && cursor < this.#clearedAt) {
      flags |= CLEARED;
      from = 0;
    }
    const entry = this.#entries.find(({ at }) => at >= from);
    if (!entry) return undefined;
    if (from === 0 ? entry.at > this.#clearedAt : entry.at > from) flags |= GAP;
    return { ...entry, flags };
  }

  /* --- HTTP --- */

  /* The refusal status, or 0. */
  #refuse(request, { session = false, origin = false }) {
    if (request.headers.host !== this.host) return 403;
    if (origin && request.headers.origin !== this.origin) return 403;
    const token = /(?:^|; )sid=([^;]+)/.exec(request.headers.cookie ?? "")?.[1];
    return session && !this.#sessions.has(token) ? 401 : 0;
  }

  async #handle(request, response) {
    if (request.headers.host !== this.host) {
      response.writeHead(403, { "Content-Type": "text/plain" });
      return response.end("Open the address shown on the Mosaico: press Settings, then Connect.\n");
    }
    const url = new URL(request.url, this.origin);
    const respond = (status, headers = {}) => response.writeHead(status, { "Cache-Control": "no-cache", ...headers }).end();
    if (url.pathname === "/api/login" && request.method === "POST") {
      const refusal = this.#refuse(request, { origin: true });
      if (refusal) return respond(refusal);
      return this.#login(request, respond);
    }
    if (request.method !== "GET") return respond(405);
    if (url.pathname === "/api/session") return respond(this.#refuse(request, { session: true }) || 204);
    if (url.pathname === "/api/download") {
      const refusal = this.#refuse(request, { session: true });
      return refusal ? respond(refusal) : this.#download(url.searchParams.get("format"), response, respond);
    }
    const refusal = this.#refuse(request, {});
    return refusal ? respond(refusal) : this.#serveFile(url.pathname, response, respond);
  }

  async #login(request, respond) {
    let body = "";
    for await (const part of request) body += part;
    if (body.length > MAX_LOGIN_BODY) return respond(413);
    let pin;
    try {
      ({ pin } = JSON.parse(body));
    } catch {
      return respond(400);
    }
    if (Date.now() < this.#lockedUntil) return respond(429, { "Retry-After": "30" });
    if (pin !== PIN) {
      if (++this.#wrongPins >= MAX_WRONG_PINS) {
        this.#lockedUntil = Date.now() + LOCK_MS;
        this.#wrongPins = 0;
      }
      return respond(403);
    }
    this.#wrongPins = 0;
    const token = randomBytes(16).toString("hex");
    this.#sessions.add(token);
    return respond(204, { "Set-Cookie": `sid=${token}; HttpOnly; SameSite=Strict; Path=/` });
  }

  async #serveFile(path, response, respond) {
    const file = normalize(path === "/" ? "/index.html" : path);
    const type = TYPES[extname(file)];
    const data = type && await readFile(join(WEB_ROOT, file)).catch(() => null);
    if (!data) return respond(404);
    return response.writeHead(200, {
      "Content-Type": type,
      "Content-Encoding": "gzip",
      "Cache-Control": "no-cache",
      "X-Content-Type-Options": "nosniff",
      "Content-Security-Policy": CONTENT_POLICY,
    }).end(gzipSync(data));
  }

  async #download(format, response, respond) {
    if (format !== "raw" && format !== "text" && format !== "csv") return respond(400);
    if (this.#downloading) return respond(503);
    this.#downloading = true;
    response.once("close", () => { this.#downloading = false; });
    /* The recording is snapshotted before a gated download waits. */
    const parts = format === "csv" ? null
      : this.#entries.filter(({ kind }) => format === "text" || kind === IN).map(({ data }) => data);
    await this.downloadGate;
    let data;
    let type;
    let name;
    if (format === "csv") {
      /* The device renders the capture record (app_record_render_csv): the last
       * finished window when there is one, and the stand-in otherwise; the shell
       * only needs the path. */
      const cap = this.#adc.capture;
      const finished = cap !== null && cap.state === 3 && cap.payload !== null;
      data = Buffer.from(finished ? this.#adcCsv(cap)
        : "# rate 1000\n# trigger level 2048 rising\n0,1024,2048\n1,1080,2110\n");
      type = "text/csv; charset=utf-8";
      name = "mosaico-record.csv";
    } else {
      data = Buffer.concat(parts);
      type = format === "text" ? "text/plain; charset=utf-8" : "application/octet-stream";
      name = `mosaico-uart.${format === "text" ? "txt" : "bin"}`;
    }
    response.writeHead(200, {
      "Content-Type": type,
      "Content-Disposition": `attachment; filename="${name}"`,
      "Cache-Control": "no-cache",
      "X-Content-Type-Options": "nosniff",
    });
    if (!this.cutDownload) return response.end(data);
    return response.write(data.subarray(0, data.length / 2), () => response.destroy());
  }

  /* --- WebSocket --- */

  #upgrade(request, socket, head) {
    const refusal = request.url === "/ws" ? this.#refuse(request, { session: true, origin: true }) : 404;
    if (refusal) {
      socket.end(`HTTP/1.1 ${refusal} ${http.STATUS_CODES[refusal]}\r\nConnection: close\r\n\r\n`);
      return;
    }
    this.#sockets.handleUpgrade(request, socket, head, (ws) => {
      const viewer = { socket: ws, cursor: null, proto: 1, replies: [], status: null, statusAt: 0 };
      ws.on("message", (data, binary) => this.#receive(viewer, data, binary));
      ws.on("error", () => {});
      ws.on("close", () => {
        this.#viewers.delete(viewer);
        clearTimeout(viewer.timer);
        /* Confirmations this viewer asked for die with it. */
        for (const [tool, entry] of this.#pendings) {
          if (entry.viewer === viewer) this.#pendings.delete(tool);
        }
      });
    });
  }

  #receive(viewer, data, binary) {
    const refuse = (code) => {
      viewer.socket.send(JSON.stringify({ t: "error", code }));
      viewer.socket.close();
    };
    if (viewer.cursor === null) {
      const message = binary ? {} : JSON.parse(data);
      if (message.t !== "open") return refuse("bad_request");
      /* As in parse_open: absent means 1, and anything but 1 or 2 is refused. */
      const proto = message.proto === undefined ? 1 : message.proto;
      if (proto !== 1 && proto !== 2) return refuse("bad_request");
      if (this.#viewers.size >= MAX_VIEWERS) return refuse("full");
      viewer.proto = proto;
      const resumed = message.boot === this.#boot && message.cursor <= this.#head;
      viewer.cursor = resumed ? message.cursor : 0;
      /* The hello always announces the device's own protocol version. */
      viewer.replies.push({ t: "hello", boot: this.#boot, proto: PROTO_VERSION, resumed, head: this.#head });
      this.#viewers.add(viewer);
      this.onOpen?.();
      return this.#stream(viewer);
    }
    if (binary) {
      if (data.length < 1 || data.length > MAX_BINARY) return refuse("bad_request");
      const reply = this.#transmit(Buffer.from(data));
      if (reply) viewer.replies.push(reply);
    } else {
      this.#command(viewer, JSON.parse(data));
    }
    return undefined;
  }

  #transmit(bytes) {
    const outcome = this.replies.shift() ?? (this.busy ? "busy" : "sent");
    if (outcome === "none") return null; /* The connection ends before the reply. */
    if (outcome === "busy") return { t: "busy" };
    if (outcome === "uart") return { t: "error", code: "uart" };
    this.received.push(bytes);
    this.stats.tx += bytes.length;
    if (this.shell) this.#runShell(bytes.toString());
    return { t: "sent", n: bytes.length };
  }

  #command(viewer, message) {
    const op = message.t;
    if ((op === "set" || op === "break") && this.failCommands) {
      viewer.replies.push({ t: "error", code: "uart", op });
    } else if (op === "set") {
      const { baud, data, parity, stop } = message;
      this.settings = { baud, data, parity, stop };
      this.event(`settings: ${baud} ${data}${parity}${stop}`);
    } else if (op === "break") {
      this.breaks++;
    } else if (op === "clear") {
      this.clear();
    } else if (op === "tool" || op === "confirm") {
      this.#toolMessage(viewer, message);
    } else {
      viewer.replies.push({ t: "error", code: "bad_request" });
    }
  }

  /* --- Tool channels (protocol 2) --- */

  /* The mock answers a tool command at once, so the device's "one command in
   * flight per viewer" window never overlaps here; the real server queues it. */
  #toolMessage(viewer, message) {
    this.toolMessages.push(message);
    if (viewer.proto < PROTO_VERSION) {
      /* Tool channels need protocol 2: the stage-1 error reply. */
      viewer.replies.push({ t: "error", code: "bad_request" });
      return;
    }
    if (message.t === "confirm") return this.#confirmStart(viewer, message);
    return this.#toolCommand(viewer, message);
  }

  #toolCommand(viewer, message) {
    const { tool, cmd } = message;
    const state = this.#pins.get(tool);
    if (state === undefined) {
      viewer.replies.push({ t: "tool_result", tool, cmd, ok: false, error: "bad_request" });
      return;
    }
    /* The I2C channel carries the scripted device's ops beyond start/stop. */
    if (tool === "i2c" && cmd !== "start" && cmd !== "stop") {
      this.#i2cOp(viewer, message);
      return;
    }
    /* The SPI channel carries the scripted flash's ops beyond start/stop. */
    if (tool === "spi" && cmd !== "start" && cmd !== "stop") {
      this.#spiOp(viewer, message);
      return;
    }
    /* The ADC channel carries the scripted voltmeter's ops beyond start/stop. */
    if (tool === "adc" && cmd !== "start" && cmd !== "stop") {
      this.#adcOp(viewer, message);
      return;
    }
    /* The PWM channel carries the signal tool's ops beyond start/stop; the
     * settings ops work while the tool is stopped, as the service allows. */
    if (tool === "pwm" && cmd !== "start" && cmd !== "stop") {
      this.#pwmOp(viewer, message);
      return;
    }
    if (cmd !== "start" && cmd !== "stop") {
      viewer.replies.push({ t: "tool_result", tool, cmd, ok: false, error: "bad_request" });
      return;
    }
    if (cmd === "stop") {
      /* The UART always runs, and stopping what is stopped is refused. */
      if (tool === "uart" || !state.running) {
        viewer.replies.push({ t: "tool_result", tool, cmd, ok: false, error: "refused" });
        return;
      }
      this.#stopTool(tool);
      viewer.replies.push({ t: "tool_result", tool, cmd, ok: true, data: null });
      return;
    }
    /* A start while one runs or waits for a confirm is refused. */
    if (state.running || this.#pendings.has(tool)) {
      viewer.replies.push({ t: "tool_result", tool, cmd, ok: false, error: "refused" });
      return;
    }
    const conflict = this.#scanConflicts(tool);
    if (conflict !== null) {
      /* Only the viewer that asked sees it, and only it may answer. */
      const id = randomBytes(4).toString("hex");
      this.#pendings.set(tool, { viewer, id });
      viewer.replies.push({ t: "confirm", id, tool, pins: conflict.pins, text: conflict.text });
      return;
    }
    state.running = true;
    this.#grant(tool);
    viewer.replies.push({ t: "tool_result", tool, cmd, ok: true, data: null });
  }

  /* The scripted I2C device: the scan always finds the two demo targets, and
   * the register file echoes back what the comm panel wrote, so a round-trip
   * read returns the same bytes. With the bus down the driver answers
   * ESP_ERR_INVALID_STATE, whose hex code the page shows. */
  #i2cOp(viewer, message) {
    const { cmd, args = {} } = message;
    const result = (ok, data) => viewer.replies.push({ t: "tool_result", tool: "i2c", cmd, ok, data });
    const fail = (error, code) => viewer.replies.push({ t: "tool_result", tool: "i2c", cmd, ok: false, error, code });
    const bad = () => fail("bad_request");
    if (!this.#pins.get("i2c").running) {
      fail("tool", "103"); /* ESP_ERR_INVALID_STATE: the bus is down. */
      return;
    }
    switch (cmd) {
      case "scan":
        result(true, { nhits: 2, hits: ["0x50", "0x68"], truncated: false });
        return;
      case "set_rate": {
        const hz = scalar(args.hz);
        if (hz === null || hz <= 0) return bad();
        this.#i2c.rate = hz;
        result(true, { hz });
        return;
      }
      case "write": {
        const addr = scalar(args.addr);
        const data = hexBytes(args.data);
        if (addr === null || data === null) return bad();
        this.#i2cFile.set(`${addr}:0`, data);
        result(true, null);
        return;
      }
      case "read": {
        const addr = scalar(args.addr);
        const len = scalar(args.len);
        if (addr === null || len === null || len < 1 || len > 250) return bad();
        result(true, { data: this.#i2cRead(addr, 0, len) });
        return;
      }
      case "write_reg": {
        const addr = scalar(args.addr);
        const reg = scalar(args.reg);
        const width = scalar(args.width) ?? 8;
        const data = hexBytes(args.data);
        if (addr === null || reg === null || (width !== 8 && width !== 16) || data === null) return bad();
        this.#i2cFile.set(`${addr}:${reg}`, data);
        result(true, null);
        return;
      }
      case "read_reg": {
        const addr = scalar(args.addr);
        const reg = scalar(args.reg);
        const width = scalar(args.width) ?? 8;
        const len = scalar(args.len);
        if (addr === null || reg === null || (width !== 8 && width !== 16) || len === null || len < 1 || len > 250) return bad();
        result(true, { data: this.#i2cRead(addr, reg, len) });
        return;
      }
      default:
        return bad();
    }
  }

  /* The bytes stored for one address and register, as the server's {"data":...}
   * hex string: what was written, padded with zeros up to len when the file is
   * shorter, exactly as the host simulator's echo buffer does. */
  #i2cRead(addr, reg, len) {
    const stored = this.#i2cFile.get(`${addr}:${reg}`) ?? [];
    let data = "";
    for (let i = 0; i < len; i++) data += (stored[i] ?? 0).toString(16).padStart(2, "0");
    return data;
  }

  /* The scripted SPI flash: the JEDEC read always answers with the demo part's
   * ID, and the memory keeps what the panel programmed NOR-style (a program
   * only clears bits), so a round-trip read returns the same bytes. With the
   * bus down the driver answers ESP_ERR_INVALID_STATE, whose hex code the page
   * shows. */
  #spiOp(viewer, message) {
    const { cmd, args = {} } = message;
    const result = (ok, data) => viewer.replies.push({ t: "tool_result", tool: "spi", cmd, ok, data });
    const fail = (error, code) => viewer.replies.push({ t: "tool_result", tool: "spi", cmd, ok: false, error, code });
    const bad = () => fail("bad_request");
    if (!this.#pins.get("spi").running) {
      fail("tool", "103"); /* ESP_ERR_INVALID_STATE: the bus is down. */
      return;
    }
    const flash = this.#spi;
    switch (cmd) {
      case "jedec":
        flash.have_jedec = true;
        result(true, { id: SPI_JEDEC_ID });
        return;
      case "state":
        result(true, this.#spiState());
        return;
      case "set_clock": {
        const hz = scalar(args.hz);
        if (hz === null || hz < SPI_MIN_CLOCK || hz > SPI_MAX_CLOCK) return bad();
        flash.clock = hz;
        result(true, { hz, warning: hz > SPI_WARN_HZ });
        return;
      }
      case "read": {
        const addr = scalar(args.addr);
        const len = scalar(args.len);
        if (addr === null || addr < 0 || addr > 0xffffff || len === null || len < 1 || len > 250) return bad();
        result(true, { data: this.#spiRead(addr, len) });
        return;
      }
      case "program": {
        const addr = scalar(args.addr);
        const data = hexBytes(args.data);
        if (addr === null || addr < 0 || addr > 0xffffff || data === null || data.length === 0 || data.length > 320) return bad();
        let at = addr & SPI_MEM_MASK;
        for (const byte of data) flash.mem[at++ & SPI_MEM_MASK] &= byte; /* NOR: clear bits only. */
        result(true, null);
        return;
      }
      case "verify": {
        const addr = scalar(args.addr);
        const data = hexBytes(args.data);
        if (addr === null || addr < 0 || addr > 0xffffff || data === null || data.length === 0 || data.length > 320) return bad();
        /* A mismatch is the answer, not an error: the offset of the first byte
         * that differs, exactly as the service reports it. */
        let firstBad = 0;
        let at = addr & SPI_MEM_MASK;
        while (firstBad < data.length && flash.mem[at++ & SPI_MEM_MASK] === data[firstBad]) firstBad++;
        result(true, { match: firstBad === data.length, first_bad: firstBad });
        return;
      }
      case "erase_sector": {
        const addr = scalar(args.addr);
        if (addr === null || addr < 0 || addr > 0xffffff) return bad();
        const sector = (addr & SPI_MEM_MASK) & ~0xfff;
        flash.mem.fill(0xff, sector, sector + 0x1000);
        result(true, null);
        return;
      }
      case "erase_chip":
        /* The page asks first; the service refuses anything but the true flag. */
        if (args.confirmed !== true) return bad();
        flash.mem.fill(0xff);
        result(true, null);
        return;
      case "raw": {
        /* Raw sends one frame verbatim and answers null; the scripted memory
         * keeps what it held, as a wire-only transfer leaves the chip alone. */
        const addr = scalar(args.addr);
        const data = hexBytes(args.data);
        if (addr === null || addr < 0 || addr > 0xffffff || data === null || data.length === 0 || data.length > 320) return bad();
        result(true, null);
        return;
      }
      default:
        return bad();
    }
  }

  /* The bytes the flash holds for one address, as the server's {"data":...}
   * hex string: the chip wraps at its size, exactly as the host simulator's
   * memory does. */
  #spiRead(addr, len) {
    let data = "";
    let at = addr & SPI_MEM_MASK;
    for (let i = 0; i < len; i++) data += this.#spi.mem[at++ & SPI_MEM_MASK].toString(16).padStart(2, "0");
    return data;
  }

  /* What the state command answers: the clock in force, the warning state, and
   * the last JEDEC ID once one was read. */
  #spiState() {
    const state = { running: true, clock_hz: this.#spi.clock, warning: this.#spi.clock > SPI_WARN_HZ };
    if (this.#spi.have_jedec) state.id = SPI_JEDEC_ID;
    return state;
  }

  /* The scripted voltmeter: the live values follow a fixed script (a sine on
   * CH0, a square on CH1, a ramp on CH2, a triangle on CH3), advancing one step
   * per state answer, and a capture streams the same waveforms around the
   * trigger. With the tool down the driver answers ESP_ERR_INVALID_STATE, whose
   * hex code the page shows. */
  #adcOp(viewer, message) {
    const { cmd, args = {} } = message;
    const result = (ok, data) => viewer.replies.push({ t: "tool_result", tool: "adc", cmd, ok, data });
    const fail = (error, code) => viewer.replies.push({ t: "tool_result", tool: "adc", cmd, ok: false, error, code });
    const bad = () => fail("bad_request");
    const adc = this.#adc;
    switch (cmd) {
      case "state":
        result(true, this.#adcLive());
        return;
      case "capture_state": {
        /* The scripted window completes the moment anything asks for it. */
        if (adc.capture?.state === 1) adc.capture = this.#adcGenerate(adc.capture);
        result(true, this.#adcCaptureState());
        return;
      }
      case "capture_read": {
        const cap = adc.capture;
        if (cap === null || cap.state === 0) {
          result(true, { state: 0 }); /* Never armed: the stream ends at once. */
          return;
        }
        const atCall = cap.state;
        if (cap.state === 1) adc.capture = this.#adcGenerate(cap);
        result(true, { state: atCall });
        this.#adcStream(viewer, adc.capture);
        return;
      }
      case "capture_stop": {
        const cap = adc.capture;
        if (cap === null || (cap.state !== 1 && cap.state !== 2)) {
          fail("tool", "103"); /* ESP_ERR_INVALID_STATE: nothing is armed. */
          return;
        }
        /* An early finish before the trigger: the window ends empty, as the
         * driver's finish() leaves an untriggered capture. */
        adc.capture = {
          state: 3, rate: ADC_CAPTURE_RATE, channels: cap.map.length, map: cap.map,
          trig: cap.trig, winStart: 0, trigger: 0, fed: 0, captured: 0, dropped: 0,
          partial: false, payload: null,
        };
        result(true, { state: 3, captured: 0, partial: false });
        return;
      }
      case "set_rate": {
        const hz = scalar(args.hz);
        if (hz === null || hz < ADC_RATE_MIN || hz > ADC_RATE_MAX) return bad();
        adc.rate = hz;
        result(true, { rate_hz: hz });
        return;
      }
      case "set_averaging": {
        const n = scalar(args.n);
        if (!ADC_AVERAGINGS.includes(n)) return bad();
        adc.averaging = n;
        result(true, { averaging: n });
        return;
      }
      case "enable":
      case "hold": {
        const ch = scalar(args.ch);
        if (ch === null || ch < 0 || ch >= ADC_CHANNELS) return bad();
        if (args.on !== true && args.on !== false) return bad();
        adc.ch[ch][cmd === "enable" ? "on" : "hold"] = args.on;
        if (cmd === "hold") {
          /* Hold freezes the rows at the last live stats, as the service does. */
          adc.holdMv[ch] = args.on
            ? { ...(adc.live[ch] ?? { mv: 0, min: 0, max: 0, mean: 0 }) }
            : null;
        }
        result(true, null);
        return;
      }
      case "autolog": {
        const ms = scalar(args.ms);
        if (ms === null || ms < 0 || ms > ADC_WINDOW_MAX) return bad();
        adc.autolog = ms;
        result(true, null);
        return;
      }
      case "capture_arm": {
        if (!this.#pins.get("adc").running) {
          fail("tool", "103"); /* ESP_ERR_INVALID_STATE: the tool is down. */
          return;
        }
        const channel = scalar(args.channel);
        const level = scalar(args.level);
        const edge = scalar(args.edge);
        const pre = scalar(args.pre);
        const post = scalar(args.post);
        if (channel === null || channel < 0 || channel > 255 ||
            level === null || level < 0 || level > 65535 ||
            (edge !== 0 && edge !== 1) ||
            pre === null || pre < 0 || pre > ADC_WINDOW_MAX ||
            post === null || post < 0 || post > ADC_WINDOW_MAX) {
          return bad();
        }
        const map = this.#adcMap();
        if (map.length === 0) {
          fail("tool", "103"); /* No active channel to capture. */
          return;
        }
        if (channel >= map.length) {
          fail("tool", "102"); /* ESP_ERR_INVALID_ARG: the plane does not exist. */
          return;
        }
        adc.capture = { state: 1, trig: { channel, level, edge, pre, post }, map };
        result(true, { state: 1, rate_hz: ADC_CAPTURE_RATE, channels: map.length, map });
        return;
      }
      default:
        return bad();
    }
  }

  /* The recording channels as the device orders them: enabled and granted,
   * ascending; the capture's planes follow this map. */
  #adcMap() {
    const pins = this.#pins.get("adc").pins;
    const map = [];
    for (let ch = 0; ch < ADC_CHANNELS; ch++) {
      if (this.#adc.ch[ch].on && pins.includes(ADC_PINS[ch])) map.push(ch);
    }
    return map;
  }

  /* The scripted waveform of one channel, in raw 12-bit counts: a sine on CH0,
   * a square on CH1, a ramp on CH2 and a triangle on CH3. */
  #adcRaw(ch, frame) {
    switch (ch) {
      case 0: return 2048 + Math.round(1500 * Math.sin((2 * Math.PI * frame) / 32));
      case 1: return Math.floor(frame / 4) % 2 === 0 ? 3000 : 500;
      case 2: return 300 + ((frame * 17) % 2600);
      default: return 1650 + Math.round(450 * Math.sin((2 * Math.PI * frame) / 48));
    }
  }

  /* The live answer: one scripted step per call, the stats over the last few
   * steps, and the hold freeze when a channel holds. */
  #adcLive() {
    const adc = this.#adc;
    const grant = this.#pins.get("adc");
    const rows = [];
    for (let ch = 0; ch < ADC_CHANNELS; ch++) {
      const active = grant.pins.includes(ADC_PINS[ch]);
      let stats;
      if (adc.ch[ch].hold && adc.holdMv[ch] !== null) {
        stats = adc.holdMv[ch];
      } else if (active) {
        const mv = adcMv(this.#adcRaw(ch, adc.tick), ADC_N_SIDE[ch]);
        const win = adc.win[ch];
        win.push(mv);
        if (win.length > ADC_LIVE_WINDOW) win.shift();
        stats = {
          mv,
          min: Math.min(...win),
          max: Math.max(...win),
          mean: Math.round(win.reduce((sum, value) => sum + value, 0) / win.length),
        };
        adc.live[ch] = stats;
      } else {
        stats = { mv: 0, min: 0, max: 0, mean: 0 };
      }
      rows.push({ ...stats, on: adc.ch[ch].on, hold: adc.ch[ch].hold, active });
    }
    adc.tick++;
    return {
      running: grant.running,
      rate_hz: adc.rate,
      averaging: adc.averaging,
      calibrated: false, /* This target has no calibration scheme; see app_adc.c. */
      autolog_ms: adc.autolog,
      ch: rows,
    };
  }

  /* The capture bookkeeping answer, in the device's field order. */
  #adcCaptureState() {
    const cap = this.#adc.capture;
    if (cap === null) {
      return {
        state: 0, rate_hz: ADC_CAPTURE_RATE, channels: 0, map: [],
        fed: 0, captured: 0, dropped: 0, partial: false, trigger_index: 0,
      };
    }
    return {
      state: cap.state,
      rate_hz: cap.rate ?? ADC_CAPTURE_RATE,
      channels: cap.channels ?? cap.map.length,
      map: cap.map,
      fed: cap.fed ?? 0,
      captured: cap.captured ?? 0,
      dropped: cap.dropped ?? 0,
      partial: cap.partial ?? false,
      trigger_index: cap.trigger ?? 0,
    };
  }

  /* The scripted window: the waveforms run far enough that any in-range trigger
   * is found (they are periodic, so the search never runs long), and the window
   * is the pre/post frames around it, capped like the driver's 256 KiB buffer —
   * past the cap the frames count as dropped and the window turns partial. */
  #adcGenerate(cap) {
    const { channel, level, edge, pre, post } = cap.trig;
    const search = Math.min(pre + post + 64, ADC_WINDOW_MAX);
    let trigger = -1;
    let prev = null;
    for (let frame = 0; frame <= search; frame++) {
      const raw = this.#adcRaw(channel, frame);
      if (prev !== null) {
        const crossed = edge === 0
          ? prev < level && raw >= level
          : prev > level && raw <= level;
        if (crossed) { trigger = frame; break; }
      }
      prev = raw;
    }
    if (trigger < 0) {
      /* No crossing anywhere in the script: the window stays armed, as on the
       * device, which waits for a trigger that cannot come. */
      return cap;
    }
    const winStart = Math.max(0, trigger - pre);
    const capFrames = Math.floor(ADC_CAPTURE_BYTES / (cap.map.length * 2));
    const want = post + (trigger - winStart) + 1;
    const frames = Math.min(want, capFrames);
    const dropped = want - frames;
    return {
      state: 3, rate: ADC_CAPTURE_RATE, channels: cap.map.length, map: cap.map,
      trig: cap.trig, winStart, trigger: trigger - winStart, fed: trigger + 1,
      captured: frames, dropped, partial: dropped > 0,
      payload: this.#adcPayload(cap.map, cap.trig, winStart, frames),
    };
  }

  /* The wire bytes of one window: the 8-byte header, then the channel-major
   * u16 LE planes, exactly as app_adc_capture_take lays them out. */
  #adcPayload(map, trig, winStart, frames) {
    const header = Buffer.alloc(8);
    header.writeUInt32LE(ADC_CAPTURE_RATE, 0);
    header.writeUInt8(map.length, 4);
    header.writeUInt8(trig.edge, 5);
    header.writeUInt16LE(trig.level, 6);
    const planes = Buffer.alloc(frames * map.length * 2);
    map.forEach((ch, plane) => {
      for (let i = 0; i < frames; i++) {
        planes.writeUInt16LE(this.#adcRaw(ch, winStart + i), (plane * frames + i) * 2);
      }
    });
    return Buffer.concat([header, planes]);
  }

  /* Streams one finished window to the viewer in the device's chunk order: the
   * 8-byte header as its own first chunk (seq 0), then the planes in 512-byte
   * pieces, then the done notice. A window with no payload (stopped early) sends
   * only the notice. */
  #adcStream(viewer, cap) {
    if (cap.payload === null) {
      viewer.replies.push({
        t: "tool_event", tool: "adc",
        text: `capture done ${cap.captured} samples`,
      });
      return;
    }
    const chunks = [cap.payload.subarray(0, 8)];
    for (let at = 8; at < cap.payload.length; at += 512) {
      chunks.push(cap.payload.subarray(at, at + 512));
    }
    let seq = 0;
    for (const chunk of chunks) {
      const frame = Buffer.alloc(3 + chunk.length);
      frame.writeUInt8(3, 0);
      frame.writeUInt16LE(seq++, 1);
      chunk.copy(frame, 3);
      viewer.replies.push(frame);
    }
    viewer.replies.push({
      t: "tool_event", tool: "adc",
      text: `capture done ${cap.captured} samples${cap.partial ? " (partial)" : ""}`,
    });
  }

  /* One finished window as the record CSV: the comment lines and one row per
   * sample with the 0-based index first, the Task 2 renderer's layout. */
  #adcCsv(cap) {
    const lines = [
      `# rate ${cap.rate}`,
      `# trigger level ${cap.trig.level} ${cap.trig.edge === 1 ? "falling" : "rising"}`,
    ];
    for (let i = 0; i < cap.captured; i++) {
      const row = [i];
      for (const ch of cap.map) row.push(this.#adcRaw(ch, cap.winStart + i));
      lines.push(row.join(","));
    }
    return lines.join("\n") + "\n";
  }

  /* The scripted signal tool: the settings ops work while the tool is stopped,
   * as the service allows, and every one answers with the whole state. The
   * bounds follow app_signal.c; a pattern whose repeat period is shorter than
   * its total would overlap itself, as the service refuses. */
  #pwmOp(viewer, message) {
    const { cmd, args = {} } = message;
    const result = (ok, data) => viewer.replies.push({ t: "tool_result", tool: "pwm", cmd, ok, data });
    const pwm = this.#pwm;
    switch (cmd) {
      case "state":
        result(true, this.#pwmState());
        return;
      case "freq_read":
        result(true, this.#pwmFreq());
        return;
      case "set_mode": {
        const mode = scalar(args.mode);
        if (mode === null || mode < 0 || mode > 2) return this.#pwmBad(viewer, cmd);
        pwm.mode = mode;
        result(true, this.#pwmState());
        return;
      }
      case "set_pwm": {
        const freq = scalar(args.freq_hz);
        const duty = scalar(args.duty_millipct);
        if (freq === null || freq < PWM_FREQ_MIN || freq > PWM_FREQ_MAX ||
            duty === null || duty < 0 || duty > PWM_DUTY_MAX) {
          return this.#pwmBad(viewer, cmd);
        }
        pwm.freq = freq;
        pwm.duty = duty;
        result(true, this.#pwmState());
        return;
      }
      case "pattern_set": {
        const repeat = scalar(args.repeat_hz);
        const runs = args.runs;
        if (repeat === null || repeat < PWM_REPEAT_MIN || repeat > PWM_REPEAT_MAX ||
            !Array.isArray(runs) || runs.length < PWM_PATTERN_RUNS_MIN ||
            runs.length > PWM_PATTERN_RUNS_MAX) {
          return this.#pwmBad(viewer, cmd);
        }
        const parsed = [];
        let total = 0;
        for (const run of runs) {
          const level = scalar(run?.level);
          const us = scalar(run?.us);
          if ((level !== 0 && level !== 1) || us === null || us < 1) {
            return this.#pwmBad(viewer, cmd);
          }
          parsed.push({ level, us });
          total += us;
        }
        if (total < PWM_PATTERN_TOTAL_MIN || total > PWM_PATTERN_TOTAL_MAX ||
            total * repeat > 1_000_000) {
          return this.#pwmBad(viewer, cmd);
        }
        pwm.pattern = { runs: parsed, repeat };
        result(true, this.#pwmState());
        return;
      }
      default:
        return this.#pwmBad(viewer, cmd);
    }
  }

  #pwmBad(viewer, cmd) {
    viewer.replies.push({ t: "tool_result", tool: "pwm", cmd, ok: false, error: "bad_request" });
  }

  /* The whole state the commands answer with, in app_signal_web.c's shape. */
  #pwmState() {
    const pwm = this.#pwm;
    const total = pwm.pattern?.runs.reduce((sum, run) => sum + run.us, 0) ?? 0;
    return {
      running: this.#pins.get("pwm").running,
      mode: pwm.mode,
      freq_hz: pwm.freq,
      duty_millipct: pwm.duty,
      pattern_runs: pwm.pattern?.runs.length ?? 0,
      pattern_total_us: total,
      pattern_repeat_hz: pwm.pattern?.repeat ?? 0,
      freq: this.#pwmFreq(),
    };
  }

  /* The frequency-counter fixture: while the tool runs in FREQ mode the counter
   * reads the last PWM pair back, stable, as if the output were looped to
   * GPIO38 — the sim fixture (platform_pc.c signal_fill) does the same; the
   * two-measurement stability rule itself is pinned by the host C test. Any
   * other mode reads nothing. */
  #pwmFreq() {
    const pwm = this.#pwm;
    if (!this.#pins.get("pwm").running || pwm.mode !== 1) {
      return { hz: 0, duty_millipct: 0, stable: false };
    }
    return { hz: pwm.freq, duty_millipct: pwm.duty, stable: true };
  }

  #confirmStart(viewer, message) {
    let found = null;
    for (const [tool, entry] of this.#pendings) {
      if (entry.id === message.id) found = { tool, entry };
    }
    /* Wrong session, stale or unknown: the stage-1 error, and the pending start
     * stays with its own viewer. */
    if (found === null || found.entry.viewer !== viewer) {
      viewer.replies.push({ t: "error", code: "bad_request" });
      return;
    }
    this.#pendings.delete(found.tool);
    const { tool } = found;
    if (message.accept !== true) {
      viewer.replies.push({ t: "tool_result", tool, cmd: "start", ok: false, error: "refused" });
      return;
    }
    /* Take the conflicting pins from their holders, grant the requester so the
     * holders see the pins as taken, then refresh the holders (as app_pins.c
     * does: an ADC loses its optional pins and turns degraded). */
    const map = TOOL_MAPS[tool];
    for (const other of TOOL_ORDER) {
      const holder = this.#pins.get(other);
      if (other === tool || !holder.running) continue;
      for (const pin of [...map.required, ...map.optional]) {
        const at = holder.pins.indexOf(pin);
        if (at >= 0) holder.pins.splice(at, 1);
      }
    }
    const state = this.#pins.get(tool);
    state.running = true;
    this.#grant(tool);
    for (const other of TOOL_ORDER) {
      if (other !== tool && this.#pins.get(other).running) this.#grant(other);
    }
    viewer.replies.push({ t: "tool_result", tool, cmd: "start", ok: true, data: null });
  }

  /* The pins of tool's set held by other running tools, or null when free.
   * ADC's optional pins held by SPI are not a conflict: ADC starts degraded. */
  #scanConflicts(tool) {
    const map = TOOL_MAPS[tool];
    const holders = [];
    const pins = [];
    for (const other of TOOL_ORDER) {
      const holder = this.#pins.get(other);
      if (other === tool || !holder.running) continue;
      const held = [];
      for (const pin of [...map.required, ...map.optional]) {
        if (!holder.pins.includes(pin)) continue;
        if (tool === "adc" && other === "spi" && map.optional.includes(pin)) continue;
        held.push(pin);
      }
      if (held.length > 0) {
        holders.push(other.toUpperCase());
        pins.push(...held.sort((a, b) => a - b));
      }
    }
    if (holders.length === 0) return null;
    return {
      pins,
      text: `GPIO${pins.join("/")} are used by ${holders.join(", ")}. ` +
            "Remove anything wired to them, then confirm.",
    };
  }

  /* Rebuilds a running tool's grant from its map: required pins always, an
   * optional pin only while free, ascending. */
  #grant(tool) {
    const map = TOOL_MAPS[tool];
    const state = this.#pins.get(tool);
    const pins = [...map.required];
    let degraded = false;
    for (const pin of map.optional) {
      const free = TOOL_ORDER.every((other) => other === tool ||
        !this.#pins.get(other).running || !this.#pins.get(other).pins.includes(pin));
      if (free) pins.push(pin);
      else degraded = true;
    }
    state.pins = pins.sort((a, b) => a - b);
    state.degraded = degraded;
  }

  /* Stopping a tool re-acquires: the tools left running pick up any optional
   * pin that just became free. */
  #stopTool(tool) {
    const state = this.#pins.get(tool);
    state.running = false;
    state.pins = [];
    state.degraded = false;
    for (const other of TOOL_ORDER) {
      if (other !== tool && this.#pins.get(other).running) this.#grant(other);
    }
  }

  #runShell(text) {
    for (const char of text.replace(/\x1b(\[.|O.)?/g, "")) {
      if (char === "\r") {
        const command = this.#line.trim();
        this.#line = "";
        const output = COMMANDS[command] ?? `sh: ${command.split(" ")[0]}: not found\r\n`;
        this.print(`\r\n${output}${PROMPT}`);
      } else if (char === "\x03") {
        this.#line = "";
        this.print(`^C\r\n${PROMPT}`);
      } else if (char >= " " && char !== "\x7f") {
        this.#line += char;
        this.print(char);
      }
    }
  }

  #stream(viewer) {
    const send = (data) => viewer.socket.send(data);
    /* Replies are JSON objects, except a capture chunk, which is a wire frame. */
    for (const reply of viewer.replies.splice(0)) {
      send(Buffer.isBuffer(reply) ? reply : JSON.stringify(reply));
    }
    const tools = this.tools;
    const shown = { ...this.settings, viewers: this.#viewers.size, tools };
    if (performance.now() - viewer.statusAt >= STATUS_MS || !same(shown, viewer.status)) {
      viewer.status = shown;
      viewer.statusAt = performance.now();
      send(JSON.stringify({ t: "status", ...this.settings, ...this.stats, viewers: this.#viewers.size, tools }));
    }
    for (let i = 0; i < this.entriesPerTurn; i++) {
      const entry = this.#read(viewer.cursor);
      if (!entry) break;
      send(encodeEntry(entry));
      viewer.cursor = entry.next;
    }
    viewer.timer = setTimeout(() => this.#stream(viewer), POLL_MS);
  }
}

function encodeEntry({ source, kind, flags, next, timeUs, data }) {
  const header = Buffer.alloc(ENTRY_HEADER);
  header.set([1, source, kind, flags]);
  header.writeBigUInt64LE(BigInt(next), 4);
  header.writeBigInt64LE(BigInt(timeUs), 12);
  return Buffer.concat([header, data]);
}

if (process.argv[1] === fileURLToPath(import.meta.url)) {
  const device = await new MockDevice().listen(Number(process.argv[2] ?? 8080));
  console.log(`${device.origin}/#pin=${PIN}`);
}
