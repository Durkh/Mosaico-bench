// SPDX-License-Identifier: Apache-2.0
/* Puts the arrival time in front of each line, as in the text download. */

const LF = 0x0a;
const CR = 0x0d;
const US_PER_S = 1_000_000;

export function formatStamp(timeUs) {
  const seconds = String(Math.floor(timeUs / US_PER_S)).padStart(5);
  return `[${seconds}.${String(timeUs % US_PER_S).padStart(6, "0")}] `;
}

export class Timestamper {
  #lineStart = true;  /* The next byte begins a line. */
  #returned = false;  /* After CR: text would overwrite the stamp, LF ends the line. */

  feed(bytes, timeUs) {
    const stamp = new TextEncoder().encode(formatStamp(timeUs));
    const parts = [];
    let start = 0;
    let size = bytes.length;
    bytes.forEach((byte, i) => {
      if (this.#lineStart || (this.#returned && byte !== CR && byte !== LF)) {
        parts.push(bytes.subarray(start, i), stamp);
        size += stamp.length;
        start = i;
      }
      this.#lineStart = byte === LF;
      this.#returned = byte === CR;
    });
    parts.push(bytes.subarray(start));
    const out = new Uint8Array(size);
    let filled = 0;
    for (const part of parts) {
      out.set(part, filled);
      filled += part.length;
    }
    return out;
  }

  /* Something else was written on a line of its own. */
  breakLine() {
    this.#lineStart = true;
  }
}
