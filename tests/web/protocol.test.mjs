// SPDX-License-Identifier: Apache-2.0
import assert from "node:assert/strict";
import test from "node:test";

import {
  BIN_CAPTURE, decodeCaptureChunk, decodeCaptureHeader, decodeEntry,
  FLAG_CLEARED, FLAG_GAP, KIND_EVENT, SOURCE_UART,
} from "../../components/app_web/web/protocol.js";

const frame = (...hex) => Uint8Array.from(Buffer.from(hex.join(""), "hex")).buffer;

test("decodes the example of the wire format", () => {
  const entry = decodeEntry(frame("01010001", "0807060504030201", "0500000000000000", "6869"));
  assert.equal(entry.source, SOURCE_UART);
  assert.equal(entry.kind, 0);
  assert.equal(entry.flags, FLAG_GAP);
  assert.equal(entry.timeUs, 5);
  assert.equal(new TextDecoder().decode(entry.data), "hi");
});

test("decodes cursors and times beyond 32 bits", () => {
  const entry = decodeEntry(frame("01000102", "0000000001000000", "0000000002000000", "21"));
  assert.equal(entry.next, 2 ** 32);
  assert.equal(entry.timeUs, 2 ** 33);
  assert.equal(entry.kind, KIND_EVENT);
  assert.equal(entry.flags, FLAG_CLEARED);
});

test("rejects other versions and short frames", () => {
  assert.throws(() => decodeEntry(frame("02010000", "00".repeat(16), "21")), /version/);
  assert.throws(() => decodeEntry(frame("0101")), /short/);
});

test("decodes a capture chunk as seq plus payload", () => {
  assert.equal(BIN_CAPTURE, 3);
  /* Type 3, then the u16 LE sequence (7 = 0700), then the payload. */
  const chunk = decodeCaptureChunk(frame("03", "0700", "01020304"));
  assert.equal(chunk.seq, 7);
  assert.deepEqual([...chunk.payload], [1, 2, 3, 4]);
  /* The frame type is checked, and a bare seq is too short to be one. */
  assert.throws(() => decodeCaptureChunk(frame("01", "0700", "01")), /not a capture chunk/);
  assert.throws(() => decodeCaptureChunk(frame("03")), /too short/);
});

test("decodes the eight-byte capture header", () => {
  /* Rate 10000 (u32 LE), 2 channels, falling edge, level 2048 (u16 LE). */
  const header = decodeCaptureHeader(new Uint8Array(frame("10270000", "02", "01", "0008")));
  assert.deepEqual(header, { rate: 10000, channels: 2, edge: 1, level: 2048 });
  /* A short or missing header is null, so a torn stream never plots. */
  assert.equal(decodeCaptureHeader(new Uint8Array(frame("1027"))), null);
  assert.equal(decodeCaptureHeader(null), null);
});
