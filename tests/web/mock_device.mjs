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

export class MockDevice {
  received = [];          /* Every chunk accepted for the UART. */
  replies = [];           /* Scripted outcomes for the next chunks: "busy", "uart" or "none". */
  busy = false;           /* Answer every chunk with "busy". */
  shell = true;           /* Echo and answer like a shell. */
  failCommands = false;   /* Refuse settings changes and breaks. */
  breaks = 0;
  downloadGate = null;    /* A promise that a download waits for before it ends. */
  cutDownload = false;    /* End a download without completing it. */
  onOpen = null;          /* Called after a viewer was opened, before it gets anything. */
  entriesPerTurn = Infinity; /* Lower it to make a replay last. */

  #server;
  #sockets = new WebSocketServer({ noServer: true, perMessageDeflate: false, maxPayload: MAX_TEXT });
  #viewers = new Set();
  #line = "";
  #downloading = false;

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
    if (format !== "raw" && format !== "text") return respond(400);
    if (this.#downloading) return respond(503);
    this.#downloading = true;
    response.once("close", () => { this.#downloading = false; });
    const parts = this.#entries.filter(({ kind }) => format === "text" || kind === IN).map(({ data }) => data);
    await this.downloadGate;
    response.writeHead(200, {
      "Content-Type": format === "text" ? "text/plain; charset=utf-8" : "application/octet-stream",
      "Content-Disposition": `attachment; filename="mosaico-uart.${format === "text" ? "txt" : "bin"}"`,
      "Cache-Control": "no-cache",
      "X-Content-Type-Options": "nosniff",
    });
    const data = Buffer.concat(parts);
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
      const viewer = { socket: ws, cursor: null, replies: [], status: null, statusAt: 0 };
      ws.on("message", (data, binary) => this.#receive(viewer, data, binary));
      ws.on("error", () => {});
      ws.on("close", () => {
        this.#viewers.delete(viewer);
        clearTimeout(viewer.timer);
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
      if (this.#viewers.size >= MAX_VIEWERS) return refuse("full");
      const resumed = message.boot === this.#boot && message.cursor <= this.#head;
      viewer.cursor = resumed ? message.cursor : 0;
      viewer.replies.push({ t: "hello", boot: this.#boot, resumed, head: this.#head });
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
    } else {
      viewer.replies.push({ t: "error", code: "bad_request" });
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
    for (const reply of viewer.replies.splice(0)) send(JSON.stringify(reply));
    const shown = { ...this.settings, viewers: this.#viewers.size };
    if (performance.now() - viewer.statusAt >= STATUS_MS || !same(shown, viewer.status)) {
      viewer.status = shown;
      viewer.statusAt = performance.now();
      send(JSON.stringify({ t: "status", ...this.settings, ...this.stats, viewers: this.#viewers.size }));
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
