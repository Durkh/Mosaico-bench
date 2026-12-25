// SPDX-License-Identifier: Apache-2.0
/* tools/soak.mjs has to notice every kind of loss, so each is made to happen here. */
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { mkdtemp, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

import { MockDevice } from "./mock_device.mjs";

const SOAK = fileURLToPath(new URL("../../tools/soak.mjs", import.meta.url));
const TICK_MS = 10;
const LINES_PER_TICK = 90;    /* 90 KB/s, as at 921600 baud. */

const numbered = (number) => `${String(number).padStart(8, "0")}\r\n`;

/* Runs the tool while the board counts. disturb(device, count) is called before each
 * tick and may return the text to print instead. */
async function soak({ disturb = () => undefined, args = [], minutes = 0.03, pin = "000042", from = 1 } = {}) {
  const device = await new MockDevice().listen();
  let next = from;
  let ticks = 0;
  const timer = setInterval(() => {
    if (device.viewers === 0) return;
    let text = "";
    for (let i = 0; i < LINES_PER_TICK; i++) text += numbered(next++);
    /* Cut anywhere, as the receiver does. */
    const output = disturb(device, ++ticks, text) ?? text;
    device.print(output.slice(0, 333));
    device.print(output.slice(333));
  }, TICK_MS);
  const child = spawn(process.execPath, [SOAK, "--url", device.origin, "--pin", pin, "--minutes", String(minutes), ...args]);
  let output = "";
  child.stdout.on("data", (data) => { output += data; });
  child.stderr.on("data", (data) => { output += data; });
  const code = await new Promise((resolve) => child.on("close", resolve));
  clearInterval(timer);
  await device.close();
  return { code, output };
}

const at = (tick, change) => (device, count, text) => (count === tick ? change(text, device) : undefined);

async function fails(options, reason) {
  const { code, output } = await soak({ minutes: 0.2, ...options });
  assert.match(output, reason);
  assert.equal(code, 1, output);
}

test("an unbroken count passes", async () => {
  const { code, output } = await soak();
  assert.equal(code, 0, output);
  assert.match(output, /^PASS$/m);
  assert.ok(Number(/^(\d+) lines/m.exec(output)[1]) > 5000, output);
});

test("a stalled second viewer changes nothing", async () => {
  const { code, output } = await soak({ args: ["--stall"] });
  assert.equal(code, 0, output);
  assert.match(output, /^1 stalled viewers$/m);
});

test("a stalled viewer that is not admitted fails", () => fails({
  disturb: (device, count) => {
    if (count === 1) device.onOpen = () => device.dropConnections();
  },
  args: ["--stall"],
}, /^FAIL: (the stalled viewer could not connect|the connection was closed)/m));

test("a loss is noticed with a stalled viewer too", () => fails({
  disturb: at(20, (text) => text.replace(/\d{8}\r\n/, "")), args: ["--stall"],
}, /^FAIL: missing lines/m));

test("events and counts from before the test do not matter", async () => {
  const disturb = at(20, (text, device) => { device.event("settings: 921600 8N1"); });
  const { code, output } = await soak({ disturb, from: 5_000_000 });
  assert.equal(code, 0, output);
  assert.match(output, /^event: settings: 921600 8N1$/m);
});

test("a missing line fails", () => fails({ disturb: at(20, (text) => text.replace(/\d{8}\r\n/, "")) }, /^FAIL: missing lines/m));

test("an altered line fails", () => fails({ disturb: at(20, (text) => text.replace("0", "?")) }, /^FAIL: altered line/m));

test("a lost byte fails", () => fails({ disturb: at(20, (text) => text.slice(1)) }, /^FAIL: altered line/m));

test("a lost line feed fails", () => fails({ disturb: at(20, (text) => text.replace("\r\n", "")) }, /^FAIL: altered line/m));

test("a repeated line fails", () => fails({ disturb: at(20, (text) => text.slice(0, 10) + text) }, /^FAIL: repeated lines/m));

test("a gap in the record fails", () => fails({
  /* Dropped before the viewer reads them. */
  disturb: at(20, (text, device) => {
    device.print(text);
    device.print("later");
    device.dropOldest(Infinity);
    return "";
  }),
}, /^FAIL: GAP/m));

test("an increase of the overrun counter fails", () => fails({
  disturb: at(20, (text, device) => { device.loseData(); }),
}, /^FAIL: overruns went from 0 to 1/m));

test("a clear during the test fails", () => fails({
  disturb: at(20, (text, device) => { device.clear(); }),
}, /^FAIL: the record was cleared/m));

test("a target that stops fails", () => fails({
  disturb: (device, count) => (count > 20 ? "" : undefined), args: ["--silence", "1"],
}, /^FAIL: no new line for 1 s/m));

/* Shorter than --silence, so only the check at the end can see it. */
test("a target that stops shortly before the end fails", () => fails({
  minutes: 0.07, disturb: (device, count) => (count > 50 ? "" : undefined),
}, /^FAIL: no new line for the last \d\.\d s/m));

test("a rate below --min-rate fails", () => fails({
  minutes: 0.03, args: ["--min-rate", "200000"],
}, /^FAIL: only \d+ bytes\/s, less than 200000/m));

test("a rate above --min-rate passes", async () => {
  const { code, output } = await soak({ args: ["--min-rate", "20000"] });
  assert.equal(code, 0, output);
});

test("a lost connection fails", () => fails({
  disturb: at(20, (text, device) => { device.dropConnections(); }),
}, /^FAIL: the connection was closed/m));

test("a wrong PIN fails", () => fails({ pin: "111111" }, /^FAIL: login refused/m));

test("settings are saved again and again, and left as they were", async () => {
  let device;
  const seen = new Set();
  const { code, output } = await soak({
    minutes: 0.08, args: ["--save-settings"],
    disturb: (mock) => { device = mock; seen.add(mock.settings.baud); },
  });
  assert.equal(code, 0, output);
  assert.deepEqual([...seen].sort(), [115200, 115201]);
  assert.equal(device.settings.baud, 115200);
  assert.match(output, /^\d settings changes$/m);
  assert.ok(!output.includes("event:"), output);
});

test("settings that cannot be changed fail", () => fails({
  disturb: (device) => { device.failCommands = true; }, args: ["--save-settings"],
}, /^FAIL: refused by the device: uart/m));

/* Runs the tool on a downloaded file. */
async function checkFile(content) {
  const directory = await mkdtemp(join(tmpdir(), "soak-"));
  try {
    const path = join(directory, "download.bin");
    await writeFile(path, content);
    const child = spawn(process.execPath, [SOAK, "--file", path]);
    let output = "";
    child.stdout.on("data", (data) => { output += data; });
    child.stderr.on("data", (data) => { output += data; });
    return { code: await new Promise((resolve) => child.on("close", resolve)), output };
  } finally {
    await rm(directory, { recursive: true });
  }
}

const count = (from, lines) => Array.from({ length: lines }, (_, i) => numbered(from + i)).join("");

test("a download without a hole passes, cut anywhere", async () => {
  const { code, output } = await checkFile(count(500, 30_000).slice(3, -4));
  assert.equal(code, 0, output);
  assert.match(output, /^29998 lines without a hole, 00000501 to 00030498, 299993 bytes$/m);
  assert.match(output, /^PASS$/m);
});

test("a download with a hole fails", async () => {
  const text = count(1, 30_000);
  const hole = await checkFile(text.slice(0, 100_000) + text.slice(133_000));
  assert.equal(hole.code, 1, hole.output);
  assert.match(hole.output, /^FAIL: missing lines: 00013301 after 00010000/m);
  const bytes = await checkFile(text.slice(0, 100_003) + text.slice(133_001));
  assert.match(bytes.output, /^FAIL: altered line/m);
});

test("a download without numbered lines fails", async () => {
  for (const content of ["", "login: \r\n"]) {
    const { code, output } = await checkFile(content);
    assert.equal(code, 1, output);
    assert.match(output, /^FAIL: no numbered line/m);
  }
});

test("invalid options are a usage error", async () => {
  for (const args of [["--minutes", "0"], ["--min-rate", "fast"], ["--min-rate", "-1"]]) {
    const { code, output } = await soak({ args });
    assert.equal(code, 2, output);
    assert.match(output, /Usage/);
  }
});
