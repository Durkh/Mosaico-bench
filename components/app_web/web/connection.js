// SPDX-License-Identifier: Apache-2.0
/* Keeps one WebSocket to the device open and resumes where the last one stopped.
 *
 * States: "login" (a PIN is needed), "connecting", "open", "lost" (retrying). Only
 * "open" accepts input; nothing is kept for later.
 *
 * Every open announces protocol 2; the hello the device answers with settles it
 * ("proto"), and a hello without one means the device speaks protocol 1, so the
 * tool channels stay off until it says otherwise. */

import { BIN_CAPTURE, decodeCaptureChunk, decodeEntry } from "./protocol.js";

const RETRY_MS = [500, 1000, 2000, 4000, 5000];
/* The server sends a status every second. Without any message for one to two of
 * these periods the connection is dead, which the browser may not notice. */
const SILENCE_MS = 5000;
const DEFAULT_LOCK_S = 30;

export class Connection {
  #WebSocketImpl;
  #fetch;
  #setTimeout;
  #onEntry;
  #onMessage;
  #onState;
  #onCapture;
  #url;

  #state = "connecting";
  #socket = null;
  #attempt = 0;       /* Tells callbacks of a given up attempt from current ones. */
  #failures = 0;
  #heard = false;     /* Any sign of life since the last silence check. */
  #boot = "";
  #cursor = 0;
  #unreadable = false; /* The last connection ended with a malformed message. */
  #head = 0;          /* Where the record ended when this connection was opened. */
  #proto = 1;         /* What the device's hello said; 1 until it announces more. */

  /* onEntry(entry, live): live is false for output from before this connection was
   * opened. onMessage gets every text message; "hello" has "restarted" added, and
   * the error "bad_data" comes from here, for a message that cannot be read.
   * onCapture(chunk) gets every capture chunk as {seq, payload}; without one a
   * capture chunk cannot be read and the connection counts it as bad data. */
  constructor({ WebSocketImpl, fetchImpl, setTimeoutImpl, onEntry, onMessage, onState, onCapture, url = "/ws" }) {
    this.#WebSocketImpl = WebSocketImpl;
    this.#fetch = fetchImpl;
    this.#setTimeout = setTimeoutImpl;
    this.#onEntry = onEntry;
    this.#onMessage = onMessage;
    this.#onState = onState;
    this.#onCapture = onCapture;
    this.#url = url;
  }

  get state() {
    return this.#state;
  }

  /* The protocol the device announced: 2 with the tool channels, 1 without.
   * Conservative until a hello says otherwise, so tool commands wait for it. */
  get proto() {
    return this.#proto;
  }

  /* Whether output from before this connection was opened may still arrive. */
  get replaying() {
    return this.#state !== "open" || this.#cursor < this.#head;
  }

  start() {
    this.#setState("connecting");
    this.#connect();
  }

  /* Reads the whole record again. */
  replay() {
    this.#cursor = 0;
    if (this.#state === "login") return;
    this.start();
  }

  /* Resolves to {result: "ok" | "wrong" | "locked" | "unreachable", seconds}. */
  async login(pin) {
    try {
      const response = await this.#fetch("/api/login", { method: "POST", body: JSON.stringify({ pin }) });
      if (response.status === 204) {
        this.start();
        return { result: "ok" };
      }
      if (response.status === 403) return { result: "wrong" };
      if (response.status === 429) {
        return { result: "locked", seconds: Number(response.headers.get("Retry-After")) || DEFAULT_LOCK_S };
      }
    } catch {
      /* No answer. */
    }
    return { result: "unreachable" };
  }

  send(bytes) {
    if (this.#state !== "open") return false;
    this.#socket.send(bytes);
    return true;
  }

  command(object) {
    return this.send(JSON.stringify(object));
  }

  #setState(state) {
    if (this.#state === state && state !== "connecting") return;
    this.#state = state;
    this.#onState(state);
  }

  /* Ends the current attempt or connection without waiting for the network. */
  #abandon() {
    this.#attempt++;
    const socket = this.#socket;
    this.#socket = null;
    if (!socket) return;
    socket.onopen = socket.onmessage = socket.onclose = null;
    socket.close();
  }

  #lose() {
    this.#abandon();
    this.#setState("lost");
    const attempt = this.#attempt;
    const delay = RETRY_MS[Math.min(this.#failures++, RETRY_MS.length - 1)];
    this.#setTimeout(() => attempt === this.#attempt && this.#connect(), delay);
  }

  #watchSilence(attempt) {
    this.#heard = false;
    this.#setTimeout(() => {
      if (attempt !== this.#attempt) return;
      if (this.#heard) this.#watchSilence(attempt);
      else this.#lose();
    }, SILENCE_MS);
  }

  async #connect() {
    this.#abandon();
    const attempt = this.#attempt;
    this.#watchSilence(attempt);
    let status = 0;
    try {
      /* A refused WebSocket does not tell why, so ask for the session first. */
      status = (await this.#fetch("/api/session", { cache: "no-store" })).status;
    } catch {
      /* Not reachable. */
    }
    if (attempt !== this.#attempt) return;
    if (status === 401) {
      this.#abandon();
      this.#failures = 0;
      this.#setState("login");
    } else if (status === 204) {
      this.#openSocket();
    } else {
      this.#lose();
    }
  }

  #openSocket() {
    const socket = new this.#WebSocketImpl(this.#url);
    this.#socket = socket;
    socket.binaryType = "arraybuffer";
    /* A new socket knows nothing yet: the tool channels stay off until the
     * device's hello announces protocol 2. */
    this.#proto = 1;
    socket.onopen = () => socket.send(JSON.stringify({ t: "open", proto: 2, boot: this.#boot, cursor: this.#cursor }));
    socket.onmessage = ({ data }) => this.#receive(data);
    socket.onclose = () => this.#lose();
  }

  #receive(data) {
    this.#heard = true;
    const binary = typeof data !== "string";
    let message;
    try {
      if (binary) {
        /* The first byte names the frame: a record entry or a capture chunk. */
        const kind = new DataView(data).getUint8(0);
        if (kind === BIN_CAPTURE) {
          if (typeof this.#onCapture !== "function") throw new TypeError("no capture sink");
          this.#onCapture(decodeCaptureChunk(data));
          return;
        }
        message = decodeEntry(data);
      } else {
        message = JSON.parse(data);
      }
      if (message === null) throw new TypeError("not an object");
    } catch {
      this.#unreadable = true;
      this.#onMessage({ t: "error", code: "bad_data" });
      this.#lose();
      return;
    }
    if (binary) {
      this.#takeEntry(message);
      return;
    }
    if (message.t === "hello") this.#welcome(message);
    this.#onMessage(message);
  }

  #takeEntry(entry) {
    if (this.#unreadable) this.#failures = 0;
    this.#unreadable = false;
    this.#cursor = entry.next;
    this.#onEntry(entry, entry.next > this.#head);
  }

  #welcome(message) {
    message.restarted = this.#boot !== "" && !message.resumed;
    this.#boot = message.boot;
    this.#head = message.head;
    /* The negotiation: a hello without proto means the device speaks 1. */
    this.#proto = typeof message.proto === "number" ? message.proto : 1;
    if (!message.resumed) this.#cursor = 0;
    /* The same malformed entry may come again, so then hello is not a success yet. */
    if (!this.#unreadable) this.#failures = 0;
    this.#setState("open");
  }
}
