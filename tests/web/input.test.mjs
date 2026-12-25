// SPDX-License-Identifier: Apache-2.0
import assert from "node:assert/strict";
import test from "node:test";

import { echoText, encodeLine, encodeTyped, keyBytes } from "../../components/app_web/web/input.js";

const text = (bytes) => new TextDecoder().decode(bytes);
const hex = (bytes) => Buffer.from(bytes).toString("hex");

test("a line gets the selected ending", () => {
  assert.equal(text(encodeLine("ls", "cr")), "ls\r");
  assert.equal(text(encodeLine("ls", "lf")), "ls\n");
  assert.equal(text(encodeLine("ls", "crlf")), "ls\r\n");
  assert.equal(text(encodeLine("", "cr")), "\r");
});

test("line breaks inside a pasted line are converted too", () => {
  assert.equal(text(encodeLine("a\nb\r\nc", "cr")), "a\rb\rc\r");
  assert.equal(text(encodeLine("a\nb", "crlf")), "a\r\nb\r\n");
});

test("text is sent as UTF-8", () => {
  assert.equal(hex(encodeLine("é", "lf")), "c3a90a");
});

test("keys", () => {
  const expected = {
    "ctrl-c": "03", esc: "1b", tab: "09", up: "1b5b41", down: "1b5b42", right: "1b5b43", left: "1b5b44",
  };
  for (const [name, bytes] of Object.entries(expected)) {
    assert.equal(hex(keyBytes(name)), bytes, name);
  }
  assert.throws(() => keyBytes("nope"));
});

test("arrows follow the application cursor mode", () => {
  assert.equal(hex(keyBytes("up", true)), "1b4f41");
  assert.equal(hex(keyBytes("esc", true)), "1b");
});

test("typed and pasted line breaks become the selected ending", () => {
  assert.equal(text(encodeTyped("\r", "crlf")), "\r\n");
  assert.equal(text(encodeTyped("one\rtwo\r", "lf")), "one\ntwo\n");
  assert.equal(text(encodeTyped("\x1b[A", "lf")), "\x1b[A");
});

test("a bracketed paste stays as the terminal made it", () => {
  const paste = "\x1b[200~one\rtwo\x1b[201~";
  assert.equal(text(encodeTyped(paste, "lf")), paste);
});

test("local echo shows text and names control keys", () => {
  assert.equal(echoText("ls\r"), "ls\r\n");
  assert.equal(echoText("a\nb\r\nc"), "a\r\nb\r\nc");
  assert.equal(echoText("\x7f"), "\b \b");
  assert.equal(echoText("\x03"), "^C");
  assert.equal(echoText("\x1b[A"), "");
  assert.equal(echoText("\x1b[200~a\rb\x1b[201~"), "a\r\nb");
  assert.equal(echoText("é\t"), "é\t");
});
