// SPDX-License-Identifier: Apache-2.0
/* The tool registry and the shaping of the protocol-2 messages, per the contract
 * in components/app_web/README.md. */
import assert from "node:assert/strict";
import test from "node:test";

import { TOOL_IDS, confirmCommand, createToolState, handleServerMessage, toolCommand } from "../../components/app_web/web/tools.js";

test("TOOL_IDS is the rail order, UART first", () => {
  assert.deepEqual(TOOL_IDS, ["uart", "i2c", "spi", "adc", "pwm"]);
});

test("toolCommand shapes the wire message", () => {
  assert.deepEqual(toolCommand("i2c", "start"), { t: "tool", tool: "i2c", cmd: "start" });
  assert.deepEqual(toolCommand("spi", "stop"), { t: "tool", tool: "spi", cmd: "stop" });
  assert.deepEqual(toolCommand("spi", "read", { addr: 0, len: 16 }),
    { t: "tool", tool: "spi", cmd: "read", args: { addr: 0, len: 16 } });
  assert.deepEqual(toolCommand("adc", "capture", [1, 2]),
    { t: "tool", tool: "adc", cmd: "capture", args: [1, 2] });
  /* UART keeps the stage-1 messages; the wire has no tool channel for it. */
  assert.throws(() => toolCommand("uart", "start"), /uart/);
  assert.throws(() => toolCommand("nope", "start"));
  assert.throws(() => toolCommand("i2c", ""));
});

test("confirmCommand shapes the answer to a pending start", () => {
  assert.deepEqual(confirmCommand("a1b2c3d4", true), { t: "confirm", id: "a1b2c3d4", accept: true });
  assert.deepEqual(confirmCommand("a1b2c3d4", false), { t: "confirm", id: "a1b2c3d4", accept: false });
});

test("the hello negotiates the protocol, absent means 1", () => {
  const state = createToolState();
  assert.equal(state.proto, 1, "protocol 1 until the server says otherwise");
  handleServerMessage(state, { t: "hello", boot: "ab", resumed: false, head: 0, proto: 2 });
  assert.equal(state.proto, 2);
  handleServerMessage(state, { t: "hello", boot: "ab", resumed: true, head: 9 });
  assert.equal(state.proto, 1, "a hello without proto falls back");
});

test("status applies the tools' running flags, pins and degradations", () => {
  const state = createToolState();
  handleServerMessage(state, {
    t: "status", baud: 115200,
    tools: [
      { tool: "uart", running: true, pins: [10, 11], degraded: false },
      { tool: "i2c", running: true, pins: [0, 1], degraded: false },
      { tool: "spi", running: false, pins: [], degraded: false },
      { tool: "adc", running: true, pins: [46, 47], degraded: true },
      { tool: "pwm", running: false, pins: [], degraded: false },
    ],
  });
  assert.equal(state.grants.uart.running, true);
  assert.deepEqual(state.grants.uart.pins, [10, 11]);
  assert.equal(state.grants.i2c.running, true);
  assert.deepEqual(state.grants.adc.pins, [46, 47]);
  assert.equal(state.grants.adc.degraded, true, "the degraded flag reaches the UI");
  assert.equal(state.grants.spi.running, false);
  /* A status without a tools array (protocol 1) leaves the grants alone. */
  handleServerMessage(state, { t: "status", baud: 9600 });
  assert.equal(state.grants.i2c.running, true);
  assert.equal(state.grants.adc.degraded, true);
});

test("a confirm is stored keyed by its id and exposed to the UI layer", () => {
  const state = createToolState();
  const text = "GPIO48/53 are used by ADC. Remove anything wired to them, then confirm.";
  handleServerMessage(state, { t: "confirm", id: "a1b2c3d4", tool: "spi", pins: [48, 53], text });
  const pending = state.confirms["a1b2c3d4"];
  assert.ok(pending, "keyed by the id the server sent");
  assert.equal(pending.id, "a1b2c3d4");
  assert.equal(pending.tool, "spi");
  assert.deepEqual(pending.pins, [48, 53]);
  assert.equal(pending.text, text);
  assert.equal(state.confirmId, "a1b2c3d4", "the UI shows the newest one");
  /* A second confirm stays keyed by its own id but takes the UI. */
  handleServerMessage(state, { t: "confirm", id: "99ee1122", tool: "adc", pins: [48], text: "x" });
  assert.equal(state.confirmId, "99ee1122");
  assert.ok(state.confirms["a1b2c3d4"]);
  assert.ok(state.confirms["99ee1122"]);
  /* Without an id there is nothing to key or answer. */
  handleServerMessage(state, { t: "confirm", tool: "adc", pins: [], text: "" });
  assert.equal(state.confirmId, "99ee1122");
});

test("the tool result that ends a start clears its confirmation", () => {
  const state = createToolState();
  handleServerMessage(state, { t: "confirm", id: "a1b2c3d4", tool: "spi", pins: [48, 53], text: "x" });
  handleServerMessage(state, { t: "tool_result", tool: "spi", cmd: "start", ok: true, data: null });
  assert.deepEqual(state.confirms, {});
  assert.equal(state.confirmId, null);
  /* A refusal ends it the same way. */
  handleServerMessage(state, { t: "confirm", id: "11223344", tool: "adc", pins: [48], text: "x" });
  handleServerMessage(state, { t: "tool_result", tool: "adc", cmd: "start", ok: false, error: "refused" });
  assert.deepEqual(state.confirms, {});
  assert.equal(state.confirmId, null);
});

test("tool results and events are stored per tool, and an ADC capture notice shows the CSV", () => {
  const state = createToolState();
  handleServerMessage(state, { t: "tool_result", tool: "i2c", cmd: "scan", ok: true, data: { found: [8] } });
  assert.deepEqual(state.results["i2c:scan"], { t: "tool_result", tool: "i2c", cmd: "scan", ok: true, data: { found: [8] } });
  handleServerMessage(state, { t: "tool_result", tool: "spi", cmd: "start", ok: false, error: "refused" });
  assert.equal(state.results["spi:start"].ok, false);
  assert.equal(state.captures, false, "a refused result is not a capture");

  handleServerMessage(state, { t: "tool_event", tool: "adc", text: "live readout started" });
  assert.equal(state.events.adc, "live readout started");
  assert.equal(state.captures, false, "other ADC notices do not");
  handleServerMessage(state, { t: "tool_event", tool: "adc", text: "capture done" });
  assert.equal(state.captures, true, "a finished capture makes the CSV download appear");
});

test("messages the tool channels do not shape are ignored", () => {
  const state = createToolState();
  for (const msg of [{ t: "sent", n: 3 }, { t: "busy" }, { t: "error", code: "full" }, null, undefined, {}, { t: "hello" }]) {
    handleServerMessage(state, msg);
  }
  assert.equal(state.proto, 1);
  assert.deepEqual(state.grants, {});
  assert.deepEqual(state.confirms, {});
  assert.deepEqual(state.results, {});
});