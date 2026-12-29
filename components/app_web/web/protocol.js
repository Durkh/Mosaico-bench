// SPDX-License-Identifier: Apache-2.0
/* Binary frames of the server: record entries and ADC capture chunks.
 * See the app_web README. */

const VERSION = 1;
export const HEADER_SIZE = 20;

export const SOURCE_UART = 1;
export const KIND_EVENT = 1;
export const FLAG_GAP = 1 << 0;
export const FLAG_CLEARED = 1 << 1;

/* The binary frame kinds: a record entry (VERSION above) or a capture chunk. */
export const BIN_CAPTURE = 3;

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

/* One capture chunk frame: u8 type 3, u16le seq, then the opaque payload. The
 * seq-0 chunk carries the 8-byte capture header; the rest carry the planes. */
export function decodeCaptureChunk(frame) {
  const view = new DataView(frame);
  if (view.byteLength < 3) throw new RangeError("capture chunk too short");
  if (view.getUint8(0) !== BIN_CAPTURE) throw new RangeError("not a capture chunk");
  return { seq: view.getUint16(1, true), payload: new Uint8Array(frame, 3) };
}

/* The 8-byte capture header (app_adc_capture_header_t on the wire): the rate in
 * hertz, the plane count, the trigger edge and level. Null when the bytes are
 * too short; the two reserved bytes are not part of the layout. */
export function decodeCaptureHeader(bytes) {
  if (bytes == null || bytes.length < 8) return null;
  const view = new DataView(bytes.buffer, bytes.byteOffset, 8);
  return {
    rate: view.getUint32(0, true),
    channels: view.getUint8(4),
    edge: view.getUint8(5),
    level: view.getUint16(6, true),
  };
}
