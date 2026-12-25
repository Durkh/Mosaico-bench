// SPDX-License-Identifier: Apache-2.0
/* Turns what the user types into the bytes for the target. */

const ENDINGS = { cr: "\r", lf: "\n", crlf: "\r\n" };
const LINE_BREAK = /\r\n|\r|\n/g;

const KEYS = { "ctrl-c": "\x03", esc: "\x1b", tab: "\t" };
const ARROWS = { up: "A", down: "B", right: "C", left: "D" };

const PASTE_START = "\x1b[200~";
const PASTE_MARKS = /\x1b\[20[01]~/g;
const DELETE = "\x7f";
const CONTROL_OFFSET = 0x40; /* Ctrl-C is 0x03 and shown as ^C, 'C' being 0x43. */

const encode = (text) => new TextEncoder().encode(text);

export function encodeLine(text, ending) {
  return encode(text.replace(LINE_BREAK, ENDINGS[ending]) + ENDINGS[ending]);
}

/* For text from the terminal, which has CR for Enter and for pasted line breaks. A
 * bracketed paste is left alone: the target asked to handle it itself. */
export function encodeTyped(text, ending) {
  return encode(text.startsWith(PASTE_START) ? text : text.replaceAll("\r", ENDINGS[ending]));
}

/* applicationCursor: the target switched the arrow keys to their other codes. */
export function keyBytes(name, applicationCursor = false) {
  if (name in ARROWS) return encode((applicationCursor ? "\x1bO" : "\x1b[") + ARROWS[name]);
  if (name in KEYS) return encode(KEYS[name]);
  throw new RangeError(`unknown key ${name}`);
}

/* What local echo shows for typed text. */
export function echoText(typed) {
  const text = typed.replace(PASTE_MARKS, "");
  if (text.startsWith("\x1b")) return ""; /* Arrows and other keys without a character. */
  return text.replace(LINE_BREAK, "\n").replace(/[\x00-\x1f\x7f]/g, (char) => {
    if (char === "\n") return "\r\n";
    if (char === "\t") return char;
    if (char === DELETE || char === "\b") return "\b \b";
    return "^" + String.fromCharCode(char.charCodeAt(0) + CONTROL_OFFSET);
  });
}
