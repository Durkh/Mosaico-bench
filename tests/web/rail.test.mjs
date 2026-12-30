// SPDX-License-Identifier: Apache-2.0
/* The rail is pure state: which view is selected, and which tools run. Selection
 * is the viewer's own and never touches the run state. */
import assert from "node:assert/strict";
import test from "node:test";

import { createRailState, railRunning, railSelect } from "../../components/app_web/web/rail.js";

const TOOLS = ["uart", "i2c", "spi", "adc", "pwm"];

test("starts on the first tool with nothing running", () => {
  const state = createRailState({ tools: TOOLS });
  assert.equal(state.selected, "uart");
  assert.deepEqual(state.running, {});
  assert.equal(railRunning(state, "uart"), false);
});

test("select changes selected only, and never touches running", () => {
  const state = createRailState({ tools: TOOLS, running: { uart: true, i2c: true } });
  const next = railSelect(state, "adc");
  assert.notEqual(next, state, "a new state");
  assert.equal(next.selected, "adc");
  assert.deepEqual(next.running, { uart: true, i2c: true });
  assert.deepEqual(state.running, { uart: true, i2c: true }, "the old state is untouched");
  assert.equal(railRunning(next, "i2c"), true, "running survives the selection");
  assert.equal(railRunning(next, "uart"), true);
  assert.equal(railRunning(next, "adc"), false);
});

test("running is reported per tool as a bool", () => {
  const state = createRailState({ tools: TOOLS, running: { pwm: true, odd: "yes" } });
  assert.equal(railRunning(state, "pwm"), true);
  assert.equal(railRunning(state, "uart"), false, "absent means not running");
  assert.equal(railRunning(state, "nope"), false);
  assert.equal(railRunning(state, "odd"), false, "only a real true runs");
});
