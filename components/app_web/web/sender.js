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
  #onCancelled;
  #queue = [];          /* Uint8Arrays not yet taken for a chunk. */
  #queued = 0;          /* Bytes in #queue. */
  #chunk = null;        /* Sent, or waiting for its retry. */
  #waiting = false;     /* The device was busy; #chunk is sent again later. */
  #cancelled = false;   /* #chunk's reply is still due, but it is not retried. */
  #cancelledBytes = 0;  /* Dropped from the queue, to be reported with that reply. */

  /* sendFn(bytes) returns false if there is no connection. onSent(count),
   * onFailed(unsent bytes) and onCancelled(unsent bytes) are optional. */
  constructor(sendFn, setTimeoutFn, { onSent = () => {}, onFailed = () => {}, onCancelled = () => {} } = {}) {
    this.#send = sendFn;
    this.#setTimeout = setTimeoutFn;
    this.#onSent = onSent;
    this.#onFailed = onFailed;
    this.#onCancelled = onCancelled;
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
      this.#onSent(count);
      if (this.#cancelled) {
        this.#finishCancel(0);
      } else {
        this.#chunk = null;
        this.#sendNext();
      }
    } else if (message.t === "busy") {
      this.#retryLater();
    } else if (message.t === "error" && !("op" in message) && message.code !== "bad_settings") {
      /* Other errors answer a settings change or a break. */
      this.#fail();
    }
  }

  /* Drops what the user no longer wants to send. A chunk already on its way cannot
   * be taken back, and its reply must not be mistaken for that of a later one, so
   * onCancelled may be called only after that reply. */
  cancel() {
    if (this.#chunk && !this.#waiting) {
      this.#cancelledBytes += this.#queued;
      this.#queue = [];
      this.#queued = 0;
      this.#cancelled = true;
    } else {
      this.#onCancelled(this.reset());
    }
  }

  /* For a lost connection, on which no reply will come. Returns how many bytes were
   * dropped; a chunk on its way may have arrived nevertheless. */
  reset() {
    const dropped = this.#queued + this.#cancelledBytes + (this.#chunk?.length ?? 0);
    this.#queue = [];
    this.#queued = 0;
    this.#chunk = null;
    this.#waiting = false;
    this.#cancelled = false;
    this.#cancelledBytes = 0;
    return dropped;
  }

  /* The reply to a chunk whose sending was cancelled. */
  #finishCancel(unsent) {
    const total = this.#cancelledBytes + unsent;
    this.#chunk = null;
    this.#cancelled = false;
    this.#cancelledBytes = 0;
    this.#onCancelled(total);
    this.#sendNext();
  }

  #fail() {
    this.#onFailed(this.reset());
  }

  #retryLater() {
    if (this.#cancelled) {
      this.#finishCancel(this.#chunk.length);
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
