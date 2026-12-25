// SPDX-License-Identifier: Apache-2.0
import assert from "node:assert/strict";
import test from "node:test";

import { Timestamper } from "../../components/app_web/web/timestamps.js";

const STAMP = "[    0.412345] ";
const TIME_US = 412345;

function run(...chunks) {
  const stamper = new Timestamper();
  return chunks.map((chunk) => new TextDecoder().decode(stamper.feed(new TextEncoder().encode(chunk), TIME_US))).join("");
}

test("one stamp per line start, across chunks", () => {
  assert.equal(run("ab", "c\nd"), `${STAMP}abc\n${STAMP}d`);
});

test("a CRLF split across chunks adds no stamp", () => {
  assert.equal(run("a\r", "\nb"), `${STAMP}a\r\n${STAMP}b`);
  assert.equal(run("a\r\r", "\n"), `${STAMP}a\r\r\n`);
});

test("a stamp waits for the first byte of its line", () => {
  assert.equal(run("a\n"), `${STAMP}a\n`);
});

test("text that overwrites its line gets a stamp again", () => {
  assert.equal(run("10%\r", "20%\r\n"), `${STAMP}10%\r${STAMP}20%\r\n`);
});

test("each stamp has the time of its own chunk", () => {
  const stamper = new Timestamper();
  const feed = (text, time) => new TextDecoder().decode(stamper.feed(new TextEncoder().encode(text), time));
  assert.equal(feed("a\n", 5), "[    0.000005] a\n");
  assert.equal(feed("b", 123456_000001), "[123456.000001] b");
});

test("bytes that are not text pass unchanged", () => {
  const stamper = new Timestamper();
  const out = stamper.feed(Uint8Array.of(0xff, 0x00, 0xc3), 0);
  assert.deepEqual([...out.slice(-3)], [0xff, 0x00, 0xc3]);
});

test("a line can be ended from outside", () => {
  const stamper = new Timestamper();
  stamper.feed(new TextEncoder().encode("login: "), 0);
  stamper.breakLine();
  assert.match(new TextDecoder().decode(stamper.feed(new TextEncoder().encode("x"), 0)), /^\[.*\] x$/);
});
