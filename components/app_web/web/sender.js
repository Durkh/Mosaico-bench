// SPDX-License-Identifier: Apache-2.0
/* Sends typed input in chunks, one at a time: the next leaves when the server has
 * answered the previous one, so that a long paste cannot overrun the UART. */

const MAX_CHUNK = 512;
const RETRY_MS = 50;

export class Sender {
  #send;
  #setTimeout;
  #onSent;
  #onFailed;
  #queue = [];          /* Uint8Arrays not yet taken for a chunk. */
  #queued = 0;          /* Bytes in #queue. */
  #chunk = null;        /* Sent, or waiting for its retry. */
  #waiting = false;     /* The device was busy; #chunk is sent again later. */
  #cancelled = false;   /* #chunk's reply is still due, but it is not retried. */

  /* sendFn(bytes) returns false if there is no connection. onSent(count) and
   * onFailed(unsent bytes) are optional. */
  constructor(sendFn, setTimeoutFn, { onSent = () => {}, onFailed = () => {} } = {}) {
    this.#send = sendFn;
    this.#setTimeout = setTimeoutFn;
    this.#onSent = onSent;
    this.#onFailed = onFailed;
  }

  /* Bytes not yet accepted by the device. */
  get pending() {
    return this.#queued + (this.#chunk && !this.#cancelled ? this.#chunk.length : 0);
  }

  get waiting() {
    return this.#waiting;
  }

  push(bytes) {
    if (!bytes.length) return;
    this.#queue.push(bytes);
    this.#queued += bytes.length;
    if (!this.#chunk) this.#sendNext();
  }

  onReply(message) {
    if (!this.#chunk || this.#waiting) return;
    if (message.t === "sent") {
      const count = this.#chunk.length;
      this.#chunk = null;
      this.#cancelled = false;
      this.#onSent(count);
      this.#sendNext();
    } else if (message.t === "busy") {
      this.#retryLater();
    } else if (message.t === "error" && !("op" in message) && message.code !== "bad_settings") {
      /* Other errors answer a settings change or a break. */
      this.#fail();
    }
  }

  /* Drops what the user no longer wants to send; returns how many bytes. A chunk
   * already on its way cannot be taken back, and its reply must not be mistaken for
   * that of a later one. */
  cancel() {
    const inFlight = this.#chunk && !this.#waiting;
    const dropped = inFlight ? this.#queued : this.pending;
    this.#queue = [];
    this.#queued = 0;
    if (inFlight) this.#cancelled = true;
    else this.reset();
    return dropped;
  }

  /* For a lost connection, on which no reply will come. Returns the bytes dropped. */
  reset() {
    const dropped = this.pending;
    this.#queue = [];
    this.#queued = 0;
    this.#chunk = null;
    this.#waiting = false;
    this.#cancelled = false;
    return dropped;
  }

  #fail() {
    this.#onFailed(this.reset());
  }

  #retryLater() {
    if (this.#cancelled) {
      this.#chunk = null;
      this.#cancelled = false;
      this.#sendNext();
      return;
    }
    const chunk = this.#chunk;
    this.#waiting = true;
    this.#setTimeout(() => {
      if (this.#chunk !== chunk || !this.#waiting) return;
      this.#waiting = false;
      if (!this.#send(chunk)) this.#fail();
    }, RETRY_MS);
  }

  #sendNext() {
    if (!this.#queued) return;
    this.#chunk = this.#takeChunk();
    if (!this.#send(this.#chunk)) this.#fail();
  }

  #takeChunk() {
    const chunk = new Uint8Array(Math.min(this.#queued, MAX_CHUNK));
    let filled = 0;
    while (filled < chunk.length) {
      const first = this.#queue[0];
      const part = first.subarray(0, chunk.length - filled);
      chunk.set(part, filled);
      filled += part.length;
      if (part.length === first.length) this.#queue.shift();
      else this.#queue[0] = first.subarray(part.length);
    }
    this.#queued -= chunk.length;
    return chunk;
  }
}
