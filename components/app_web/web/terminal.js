// SPDX-License-Identifier: Apache-2.0
/* Writes the target's output and the page's own lines to xterm.js, in order.
 *
 * Output goes in as raw bytes, so that characters and escape sequences split across
 * entries work. The page's own lines must not end up inside such a sequence, nor
 * change colours the target has set, nor be drawn into a full-screen program. */

const MAX_WRITE = 64 * 1024; /* Bytes parsed at once; keeps the page responsive. */
const SEQUENCE_WAIT_MS = 200;
const CANCEL_SEQUENCE = Uint8Array.of(0x18); /* As bytes, it also ends an unfinished character. */

const TEXT = 0;       /* Not inside an escape sequence. */
const ESCAPE = 1;     /* After ESC. */
const PARAMETERS = 2; /* After ESC [. */
const TITLE = 3;      /* After ESC ], ended by BEL or ESC \. */
const STRING = 4;     /* After ESC P, X, ^ or _, ended by ESC \. */

const AFTER_ESCAPE = { "[": PARAMETERS, "]": TITLE, P: STRING, X: STRING, "^": STRING, _: STRING };

/* Follows escape sequences just enough to tell whether one is unfinished. */
function sequenceState(state, byte) {
  if (byte === 0x1b) return ESCAPE;
  if (state === TEXT || byte === 0x18 || byte === 0x1a) return TEXT; /* CAN and SUB cancel. */
  if (state === ESCAPE) {
    if (byte < 0x30) return ESCAPE; /* An intermediate byte, as in ESC ( B. */
    return AFTER_ESCAPE[String.fromCharCode(byte)] ?? TEXT;
  }
  if (state === PARAMETERS) return byte >= 0x40 && byte <= 0x7e ? TEXT : PARAMETERS;
  return state === TITLE && byte === 0x07 ? TEXT : state;
}

export class TerminalFeed {
  #term;
  #onHidden;
  #jobs = [];
  #busy = false;
  #current = null;      /* The job being written. */
  #parsing = false;     /* While xterm.js parses output. */
  #sequence = TEXT;     /* State after all output written so far. */
  #waiting = false;     /* For the rest of a sequence. */
  #deferred = [];       /* Own lines to add when a full-screen program ends. */
  #decorations = new Set();

  /* onHidden(text) is called for a live line that cannot be shown yet. */
  constructor(term, { onHidden }) {
    this.#term = term;
    this.#onHidden = onHidden;
  }

  /* Whether data from the terminal is not typed but its answer to a query in the
   * target's output, such as for the cursor position. xterm.js answers while it
   * parses, when no key can be handled. */
  isAnswer(data) {
    return this.#parsing && data.startsWith("\x1b");
  }

  /* Whether output that is not live is still to be parsed. */
  get replaying() {
    return [this.#current, ...this.#jobs].some((job) => job?.type === "output" && !job.live);
  }

  output(bytes, live) {
    this.#add({ type: "output", bytes, live });
  }

  /* A line of the page's own; color is "#RRGGBB". */
  note(text, color, live) {
    this.#add({ type: "note", text, color, live });
  }

  echo(text) {
    if (text) this.#add({ type: "echo", text });
  }

  /* Empties the terminal and returns it to its initial state. That includes the
   * screen of a full-screen program: it is not known whether that still runs, and its
   * screen would hide the scrollback from everything that follows. */
  clear() {
    this.#add({ type: "clear" });
  }

  /* As clear(), but also forgets output not written yet. */
  restart() {
    this.#jobs = [];
    this.clear();
  }

  get #fullScreen() {
    return this.#term.buffer.active.type === "alternate";
  }

  #add(job) {
    this.#jobs.push(job);
    this.#next();
  }

  #next() {
    if (this.#busy || !this.#jobs.length) return;
    const { type } = this.#jobs[0];
    if ((type === "note" || type === "echo") && this.#sequence !== TEXT && !this.#pullRestOfSequence()) return;
    this.#busy = true;
    const job = this.#jobs.shift();
    this.#current = job;
    switch (job.type) {
      case "output": return this.#writeOutput(job);
      case "note": return this.#writeNote(job);
      case "echo": return this.#term.write(job.text, () => this.#done());
      default: return this.#resetTerminal();
    }
  }

  #done() {
    this.#current = null;
    /* In a new task, so that the browser handles input and draws in between. */
    setTimeout(() => {
      this.#busy = false;
      if (this.#deferred.length && !this.#fullScreen) this.#jobs.unshift(...this.#deferred.splice(0));
      this.#next();
    });
  }

  /* Moves the end of an unfinished sequence in front of the next own line. False if
   * it has not arrived; if it does not come soon, the sequence was cut off. */
  #pullRestOfSequence() {
    const index = this.#jobs.findIndex(({ type }) => type === "output");
    if (index < 0) {
      this.#cancelSequenceLater();
      return false;
    }
    const [job] = this.#jobs.splice(index, 1);
    let state = this.#sequence;
    let length = 0;
    while (length < job.bytes.length && state !== TEXT) state = sequenceState(state, job.bytes[length++]);
    if (length < job.bytes.length) this.#jobs.splice(index, 0, { ...job, bytes: job.bytes.subarray(length) });
    this.#jobs.unshift({ ...job, bytes: job.bytes.subarray(0, length) });
    return true;
  }

  #cancelSequenceLater() {
    if (this.#waiting) return;
    this.#waiting = true;
    setTimeout(() => {
      this.#waiting = false;
      if (!this.#busy && this.#sequence !== TEXT) {
        this.#sequence = TEXT;
        this.#term.write(CANCEL_SEQUENCE);
      }
      this.#next();
    }, SEQUENCE_WAIT_MS);
  }

  #writeOutput({ bytes, live }) {
    const data = this.#joinOutput(bytes, live);
    for (const byte of data) this.#sequence = sequenceState(this.#sequence, byte);
    /* The inner write is parsed in the same task as the empty one, so #parsing is
     * set for exactly as long as this output is parsed. */
    this.#term.write("", () => {
      this.#parsing = true;
      this.#term.write(data, () => {
        this.#parsing = false;
        this.#done();
      });
    });
  }

  /* Many small writes would each wait for a task of their own. */
  #joinOutput(bytes, live) {
    const parts = [bytes];
    let size = bytes.length;
    /* A hidden page gets few tasks, and nobody waits for it to respond. */
    const limit = document.hidden ? Infinity : MAX_WRITE;
    while (size < limit && this.#jobs[0]?.type === "output" && this.#jobs[0].live === live) {
      parts.push(this.#jobs[0].bytes);
      size += this.#jobs.shift().bytes.length;
    }
    const data = new Uint8Array(size);
    let filled = 0;
    for (const part of parts) {
      data.set(part, filled);
      filled += part.length;
    }
    return data;
  }

  #writeNote(job) {
    if (this.#fullScreen) {
      this.#deferred.push({ ...job, live: false });
      if (job.live) this.#onHidden(job.text);
      this.#done();
      return;
    }
    const start = this.#term.buffer.active.cursorX > 0 ? "\r\n" : "";
    this.#term.write(`${start}${job.text}\r\n`, () => {
      this.#paint(job);
      this.#done();
    });
  }

  /* Colours the lines just written without touching the target's own attributes. */
  #paint({ text, color }) {
    const { cols } = this.#term;
    for (let row = Math.ceil(text.length / cols); row > 0; row--) {
      const marker = this.#term.registerMarker(-row);
      const decoration = marker && this.#term.registerDecoration({ marker, width: cols, foregroundColor: color });
      if (!decoration) continue;
      this.#decorations.add(decoration);
      decoration.onDispose(() => this.#decorations.delete(decoration));
    }
  }

  #resetTerminal() {
    this.#sequence = TEXT;
    this.#deferred = [];
    for (const decoration of [...this.#decorations]) decoration.dispose();
    /* reset() alone leaves an unfinished sequence, which would swallow what follows. */
    this.#term.write(CANCEL_SEQUENCE, () => {
      this.#term.reset();
      this.#done();
    });
  }
}

const FLING_FRICTION_PER_MS = 0.997;
const FLING_MIN_SPEED = 0.05; /* Pixels per millisecond. */

/* This version of xterm.js has no touch scrolling. element needs
 * "touch-action: pinch-zoom", so that the browser leaves one finger to us. */
export function addTouchScrolling(term, element) {
  let finger = null;
  let last = { y: 0, time: 0 };
  let speed = 0;
  let rest = 0; /* Pixels that do not make up a line yet. */

  const scroll = (pixels) => {
    const lineHeight = element.clientHeight / term.rows;
    rest += pixels;
    const lines = Math.trunc(rest / lineHeight);
    rest -= lines * lineHeight;
    if (lines) term.scrollLines(lines);
  };
  const fling = (previous) => requestAnimationFrame((now) => {
    if (finger !== null || Math.abs(speed) < FLING_MIN_SPEED) return;
    const elapsed = Math.max(0, now - previous);
    scroll(speed * elapsed);
    speed *= FLING_FRICTION_PER_MS ** elapsed;
    fling(now);
  });

  element.addEventListener("pointerdown", (event) => {
    if (event.pointerType !== "touch" || !event.isPrimary) return;
    finger = event.pointerId;
    last = { y: event.clientY, time: event.timeStamp };
    speed = 0;
    rest = 0;
  });
  element.addEventListener("pointermove", (event) => {
    if (event.pointerId !== finger) return;
    const pixels = last.y - event.clientY;
    speed = pixels / Math.max(1, event.timeStamp - last.time);
    last = { y: event.clientY, time: event.timeStamp };
    scroll(pixels);
  });
  const release = (event) => {
    if (event.pointerId !== finger) return;
    finger = null;
    if (event.type === "pointerup" && !matchMedia("(prefers-reduced-motion: reduce)").matches) {
      fling(performance.now());
    }
  };
  element.addEventListener("pointerup", release);
  element.addEventListener("pointercancel", release);
}
