// SPDX-License-Identifier: Apache-2.0
import assert from "node:assert/strict";
import test from "node:test";

import { decodeEntry, FLAG_CLEARED, FLAG_GAP, KIND_EVENT, SOURCE_UART } from "../../components/app_web/web/protocol.js";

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
