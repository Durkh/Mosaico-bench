// SPDX-License-Identifier: Apache-2.0
/* Keeps one WebSocket to the device open and resumes where the last one stopped.
 *
 * States: "login" (a PIN is needed), "connecting", "open", "lost" (retrying). Only
 * "open" accepts input; nothing is kept for later. */

import { decodeEntry } from "./protocol.js";

const RETRY_MS = [500, 1000, 2000, 4000, 5000];
/* The server sends a status every second. Without any message for one to two of
 * these periods the connection is dead, which the browser may not notice. */
const SILENCE_MS = 5000;
/* A server batch holds a due status and as many entries as fit in 4 KiB, which is
 * more than this in any case. Less than this between two status messages therefore
 * proves that the server ran out of entries: what follows is new. */
const FULL_BATCH_MIN = 1024;
const DEFAULT_LOCK_S = 30;

export class Connection {
  #WebSocketImpl;
  #fetch;
  #setTimeout;
  #onEntry;
  #onMessage;
  #onState;
  #url;

  #state = "connecting";
  #socket = null;
  #attempt = 0;       /* Tells callbacks of a given up attempt from current ones. */
  #failures = 0;
  #heard = false;     /* Any sign of life since the last silence check. */
  #boot = "";
  #cursor = 0;
  #live = false;
  #sinceStatus = null; /* Entry bytes since the last status; null before the first. */

  /* onEntry(entry, live): live is false for output from before this connection had
   * caught up. onMessage gets every text message; "hello" has "restarted" added. */
  constructor({ WebSocketImpl, fetchImpl, setTimeoutImpl, onEntry, onMessage, onState, url = "/ws" }) {
    this.#WebSocketImpl = WebSocketImpl;
    this.#fetch = fetchImpl;
    this.#setTimeout = setTimeoutImpl;
    this.#onEntry = onEntry;
    this.#onMessage = onMessage;
    this.#onState = onState;
    this.#url = url;
  }

  get state() {
    return this.#state;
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
    this.#live = false;
    this.#sinceStatus = null;
    const socket = new this.#WebSocketImpl(this.#url);
    this.#socket = socket;
    socket.binaryType = "arraybuffer";
    socket.onopen = () => socket.send(JSON.stringify({ t: "open", boot: this.#boot, cursor: this.#cursor }));
    socket.onmessage = ({ data }) => this.#receive(data);
    socket.onclose = () => this.#lose();
  }

  #receive(data) {
    this.#heard = true;
    if (typeof data !== "string") {
      const entry = decodeEntry(data);
      this.#cursor = entry.next;
      if (this.#sinceStatus !== null) this.#sinceStatus += data.byteLength;
      this.#onEntry(entry, this.#live);
      return;
    }
    const message = JSON.parse(data);
    if (message.t === "hello") {
      this.#welcome(message);
    } else if (message.t === "status") {
      if (this.#sinceStatus !== null && this.#sinceStatus < FULL_BATCH_MIN) this.#live = true;
      this.#sinceStatus = 0;
    }
    this.#onMessage(message);
  }

  #welcome(message) {
    message.restarted = this.#boot !== "" && !message.resumed;
    this.#boot = message.boot;
    if (!message.resumed) this.#cursor = 0;
    this.#failures = 0;
    this.#setState("open");
  }
}
