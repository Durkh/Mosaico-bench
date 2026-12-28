// SPDX-License-Identifier: Apache-2.0
/* The tool registry and the shaping of the protocol-2 messages, per the contract
 * in components/app_web/README.md. */
import assert from "node:assert/strict";
import test from "node:test";

import {
  I2C_EEPROM_FIRST, I2C_EEPROM_LAST, I2C_MAX_READ, I2C_RATES, I2C_SCAN_FIRST, I2C_SCAN_LAST,
  SPI_ADDR_MAX, SPI_CLOCKS, SPI_MAX_DATA, SPI_MAX_READ, SPI_WARN_HZ, TOOL_IDS,
  confirmCommand, createToolState, formatHexResult, formatSpiDump, formatSpiId, handleServerMessage,
  i2cCommand, isEepromAddress, parseHexData, parseScalar, scanRows, spiClockText, spiCommand, toolCommand,
} from "../../components/app_web/web/tools.js";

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

test("the I2C scan range, rates and EEPROM hint window are the settled ones", () => {
  assert.equal(I2C_SCAN_FIRST, 0x03);
  assert.equal(I2C_SCAN_LAST, 0x77);
  assert.deepEqual(I2C_RATES, [100_000, 400_000]);
  assert.equal(I2C_MAX_READ, 250);
  assert.equal(I2C_EEPROM_FIRST, 0x50);
  assert.equal(I2C_EEPROM_LAST, 0x57);
  assert.equal(isEepromAddress(0x50), true);
  assert.equal(isEepromAddress(0x57), true);
  assert.equal(isEepromAddress(0x4f), false);
  assert.equal(isEepromAddress(0x58), false);
  assert.equal(isEepromAddress(0x68), false, "a non-EEPROM target is not hinted");
});

test("parseScalar reads the device's hex-or-number scalars", () => {
  assert.equal(parseScalar(0x50), 0x50, "numbers pass through");
  assert.equal(parseScalar("0x50"), 0x50);
  assert.equal(parseScalar("50"), 0x50, "a bare string is hex, the way the keypad reads it");
  assert.equal(parseScalar(" 5a "), 0x5a);
  assert.equal(parseScalar(""), null);
  assert.equal(parseScalar("zz"), null);
  assert.equal(parseScalar(null), null);
  assert.equal(parseScalar(1.5), null, "only safe integers");
});

test("parseHexData lowercases whole bytes and rejects odd or bad input", () => {
  assert.equal(parseHexData("A1B2"), "a1b2");
  assert.equal(parseHexData("0xa1b2"), "a1b2");
  assert.equal(parseHexData(""), "", "an empty write is still valid hex");
  assert.equal(parseHexData("A1B"), null, "whole bytes only");
  assert.equal(parseHexData("zz"), null);
  assert.equal(parseHexData(5), null);
});

test("i2cCommand shapes each verb and refuses bad arguments", () => {
  assert.deepEqual(i2cCommand("scan"), { t: "tool", tool: "i2c", cmd: "scan" });
  assert.deepEqual(i2cCommand("set_rate", { hz: 400_000 }),
    { t: "tool", tool: "i2c", cmd: "set_rate", args: { hz: 400_000 } });
  assert.deepEqual(i2cCommand("write", { addr: 0x50, data: "A1B2" }),
    { t: "tool", tool: "i2c", cmd: "write", args: { addr: 0x50, data: "a1b2" } });
  assert.deepEqual(i2cCommand("read", { addr: 0x50, len: 8 }),
    { t: "tool", tool: "i2c", cmd: "read", args: { addr: 0x50, len: 8 } });
  assert.deepEqual(i2cCommand("write_reg", { addr: 0x50, reg: 0x5a, width: 16, data: "BEEF" }),
    { t: "tool", tool: "i2c", cmd: "write_reg", args: { addr: 0x50, reg: 0x5a, width: 16, data: "beef" } });
  assert.deepEqual(i2cCommand("read_reg", { addr: 0x50, reg: 0, width: 8, len: 2 }),
    { t: "tool", tool: "i2c", cmd: "read_reg", args: { addr: 0x50, reg: 0, width: 8, len: 2 } });
  /* Bad or missing arguments give no message rather than a malformed one. */
  assert.equal(i2cCommand("set_rate", { hz: 0 }), null);
  assert.equal(i2cCommand("write", { addr: 0x50 }), null, "write needs data");
  assert.equal(i2cCommand("write", { addr: 0x50, data: "A1B" }), null, "odd hex is refused");
  assert.equal(i2cCommand("read", { addr: 0x50, len: I2C_MAX_READ + 1 }), null, "over the read cap");
  assert.equal(i2cCommand("write_reg", { addr: 0x50, reg: 0x100, data: "AA" }), null, "reg is one byte");
  assert.equal(i2cCommand("read_reg", { addr: 0x50, reg: 0, width: 12, len: 2 }), null, "width is 8 or 16");
  assert.equal(i2cCommand("bogus"), null);
});

test("scanRows turns the server's hits into list rows and drops the broken ones", () => {
  const { rows, nhits, truncated } = scanRows({ nhits: 2, hits: ["0x50", "0x68"], truncated: false });
  assert.equal(nhits, 2);
  assert.equal(truncated, false);
  assert.deepEqual(rows, [
    { address: 0x50, eeprom: true },
    { address: 0x68, eeprom: false },
  ]);
  /* A malformed hit is skipped; the rest survive. */
  const partial = scanRows({ nhits: 3, hits: ["0x50", "nope", "0x1ff"], truncated: true });
  assert.deepEqual(partial.rows, [{ address: 0x50, eeprom: true }]);
  assert.equal(partial.nhits, 3);
  assert.equal(partial.truncated, true);
  /* Missing data gives an empty list rather than throwing. */
  assert.deepEqual(scanRows(null).rows, []);
});

test("formatHexResult shows the read bytes space-separated and uppercase", () => {
  assert.equal(formatHexResult("a1b2"), "A1 B2");
  assert.equal(formatHexResult("deadbeef"), "DE AD BE EF");
  assert.equal(formatHexResult(""), "");
  assert.equal(formatHexResult("abc"), "AB", "an unpaired trailing nibble stops the run");
  assert.equal(formatHexResult(null), "");
});

test("the SPI caps, clocks and warning threshold are the settled ones", () => {
  assert.equal(SPI_MAX_READ, 250);
  assert.equal(SPI_MAX_DATA, 320);
  assert.equal(SPI_ADDR_MAX, 0xffffff, "the flash address space is 24 bits");
  assert.deepEqual(SPI_CLOCKS, [100_000, 1_000_000, 10_000_000, 40_000_000]);
  assert.equal(SPI_WARN_HZ, 10_000_000, "above this the bench wiring warning applies");
});

test("spiCommand shapes each verb and refuses bad arguments", () => {
  assert.deepEqual(spiCommand("jedec"), { t: "tool", tool: "spi", cmd: "jedec" });
  assert.deepEqual(spiCommand("state"), { t: "tool", tool: "spi", cmd: "state" });
  assert.deepEqual(spiCommand("set_clock", { hz: 40_000_000 }),
    { t: "tool", tool: "spi", cmd: "set_clock", args: { hz: 40_000_000 } });
  assert.deepEqual(spiCommand("read", { addr: 0x1000, len: 16 }),
    { t: "tool", tool: "spi", cmd: "read", args: { addr: 0x1000, len: 16 } });
  assert.deepEqual(spiCommand("program", { addr: 0, data: "DEADBEEF" }),
    { t: "tool", tool: "spi", cmd: "program", args: { addr: 0, data: "deadbeef" } });
  assert.deepEqual(spiCommand("verify", { addr: "0", data: "aa" }),
    { t: "tool", tool: "spi", cmd: "verify", args: { addr: 0, data: "aa" } });
  assert.deepEqual(spiCommand("raw", { addr: 0xff, data: "01" }),
    { t: "tool", tool: "spi", cmd: "raw", args: { addr: 0xff, data: "01" } });
  assert.deepEqual(spiCommand("erase_sector", { addr: 0x2000 }),
    { t: "tool", tool: "spi", cmd: "erase_sector", args: { addr: 0x2000 } });
  assert.deepEqual(spiCommand("erase_chip", { confirmed: true }),
    { t: "tool", tool: "spi", cmd: "erase_chip", args: { confirmed: true } });
  /* Bad or missing arguments give no message rather than a malformed one. */
  assert.equal(spiCommand("set_clock", { hz: 0 }), null);
  assert.equal(spiCommand("read", { addr: SPI_ADDR_MAX + 1, len: 1 }), null, "the address is 24 bits");
  assert.equal(spiCommand("read", { addr: 0, len: 0 }), null);
  assert.equal(spiCommand("read", { addr: 0, len: SPI_MAX_READ + 1 }), null, "over the read cap");
  assert.equal(spiCommand("program", { addr: 0 }), null, "program needs data");
  assert.equal(spiCommand("program", { addr: 0, data: "" }), null, "a program never moves no bytes");
  assert.deepEqual(spiCommand("program", { addr: 0, data: "ab".repeat(SPI_MAX_DATA) }),
    { t: "tool", tool: "spi", cmd: "program", args: { addr: 0, data: "ab".repeat(SPI_MAX_DATA) } },
    "exactly the data cap is fine");
  assert.equal(spiCommand("program", { addr: 0, data: "ab".repeat(SPI_MAX_DATA + 1) }), null,
    "over the data cap");
  assert.equal(spiCommand("erase_chip", { confirmed: false }), null, "the chip erase needs the confirmed flag");
  assert.equal(spiCommand("erase_chip"), null);
  assert.equal(spiCommand("bogus"), null);
});

test("formatSpiId shows the JEDEC ID space-separated and uppercase", () => {
  assert.equal(formatSpiId("ef4018"), "EF 40 18");
  assert.equal(formatSpiId("EF4018"), "EF 40 18");
  assert.equal(formatSpiId("ef401"), "", "six hex digits or nothing");
  assert.equal(formatSpiId("ef40182"), "");
  assert.equal(formatSpiId("zzzzzz"), "");
  assert.equal(formatSpiId(null), "");
});

test("formatSpiDump shows the read bytes with addresses, sixteen to a line", () => {
  assert.equal(formatSpiDump("deadbeef", 0x1000), "001000: DE AD BE EF");
  assert.equal(formatSpiDump("ff"), "000000: FF", "the address starts at zero");
  /* The addresses count up with the bytes, six digits, through the 24-bit space. */
  assert.equal(formatSpiDump("00".repeat(16) + "11", 0xfff8),
    "00FFF8: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\n010008: 11");
  /* A non-hex nibble stops the run, as formatHexResult does. */
  assert.equal(formatSpiDump("deadbeeZf"), "000000: DE AD BE");
  assert.equal(formatSpiDump(null), "");
});

test("spiClockText spells the clocks the views offer", () => {
  assert.equal(spiClockText(100_000), "100 kHz");
  assert.equal(spiClockText(1_000_000), "1 MHz");
  assert.equal(spiClockText(10_000_000), "10 MHz");
  assert.equal(spiClockText(40_000_000), "40 MHz");
  assert.equal(spiClockText(0), "");
  assert.equal(spiClockText(null), "");
});