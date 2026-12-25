// SPDX-License-Identifier: Apache-2.0
/* Binary frames of the server, one record entry each. See the app_web README. */

const VERSION = 1;
export const HEADER_SIZE = 20;

export const SOURCE_UART = 1;
export const KIND_EVENT = 1;
export const FLAG_GAP = 1 << 0;
export const FLAG_CLEARED = 1 << 1;

/* Cursors and times stay below 2^53, so they fit a Number. */
export function decodeEntry(frame) {
  const view = new DataView(frame);
  if (view.byteLength < HEADER_SIZE) throw new RangeError("entry too short");
  if (view.getUint8(0) !== VERSION) throw new RangeError("unknown entry version");
  return {
    source: view.getUint8(1),
    kind: view.getUint8(2),
    flags: view.getUint8(3),
    next: Number(view.getBigUint64(4, true)),
    timeUs: Number(view.getBigInt64(12, true)),
    data: new Uint8Array(frame, HEADER_SIZE),
  };
}
