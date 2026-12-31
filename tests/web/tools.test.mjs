// SPDX-License-Identifier: Apache-2.0
/* The tool registry and the shaping of the protocol-2 messages, per the contract
 * in components/app_web/README.md. */
import assert from "node:assert/strict";
import test from "node:test";

import {
  ADC_AVERAGING, ADC_CHANNELS, ADC_FULL_SCALE_MV, ADC_FULL_SCALE_RAW, ADC_LEVEL_MAX, ADC_MID_RAW,
  ADC_N_SIDE, ADC_PINS, ADC_RATE_MAX, ADC_RATE_MIN, ADC_RATES,
  I2C_EEPROM_FIRST, I2C_EEPROM_LAST, I2C_MAX_READ, I2C_RATES, I2C_SCAN_FIRST, I2C_SCAN_LAST,
  PWM_COUNTER_MAX_HZ, PWM_DUTY_MAX_MILLIPCT, PWM_FREQ_MAX, PWM_FREQ_MIN, PWM_FREQ_PRESETS,
  PWM_MODES, PWM_PATTERN_RUNS_MAX, PWM_PATTERN_RUNS_MIN, PWM_PATTERN_TOTAL_MAX_US,
  PWM_PATTERN_TOTAL_MIN_US, PWM_PIN, PWM_REPEAT_MAX_HZ, PWM_REPEAT_MIN_HZ,
  SPI_ADDR_MAX, SPI_CLOCKS, SPI_MAX_DATA, SPI_MAX_READ, SPI_WARN_HZ, TOOL_IDS,
  adcCommand, adcRawToMv, confirmCommand, createCaptureStream, createToolState, formatDuty,
  formatDuration, formatFreq, formatHexResult, formatSpiDump, formatSpiId, handleServerMessage,
  i2cCommand, isEepromAddress, parseHexData, parseHexDuration, parseScalar, pwmCommand,
  pwmPatternTotal, scanRows, spiClockText, spiCommand, toolCommand,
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
  assert.deepEqual(i2cCommand("write_reg", { addr: 0x50, reg: 0x100, width: 16, data: "AA" }),
    { t: "tool", tool: "i2c", cmd: "write_reg", args: { addr: 0x50, reg: 0x100, width: 16, data: "aa" } },
    "a 16-bit width carries the full register range");
  assert.equal(i2cCommand("write_reg", { addr: 0x50, reg: 0x10000, data: "AA" }), null, "reg is two bytes");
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

test("the ADC channels, pins, rates and averaging depths are the settled ones", () => {
  assert.equal(ADC_CHANNELS, 4);
  assert.deepEqual(ADC_PINS, [46, 47, 48, 53]);
  assert.equal(ADC_RATE_MIN, 1);
  assert.equal(ADC_RATE_MAX, 200);
  assert.deepEqual(ADC_RATES, [1, 10, 50, 200]);
  assert.deepEqual(ADC_AVERAGING, [1, 4, 16, 64]);
  assert.equal(ADC_LEVEL_MAX, 4095, "the page never offers what a sample cannot reach");
  /* The documented model of the S31 SAR (review B2): the pinned IDF documents a
   * -2 V..+2 V input range, the 0 V mid-scale code 2196 and the full-scale weighted
   * sum 4393 (esp_adc adc_oneshot.h / adc_continuous.h notes; S31 test app
   * ADC_TEST_LOW_VAL 2196 / ADC_TEST_HIGH_VAL 4393; hal/adc_types.h). */
  assert.equal(ADC_FULL_SCALE_MV, 2000);
  assert.equal(ADC_FULL_SCALE_RAW, 4393);
  assert.equal(ADC_MID_RAW, 2196, "0 V reads mid-scale on every channel");
  /* Even SAR channels are N-side and polarity-inverted: ch0 GPIO46 -> ADC1_CH4 and
   * ch2 GPIO48 -> ADC1_CH6 (soc/esp32s31 adc_channel.h); ch1 (ADC1_CH5) and ch3
   * (ADC2_CH3) are odd. The parity rule is the IDF test app's own. */
  assert.deepEqual(ADC_N_SIDE, [true, false, true, false]);
});

test("adcRawToMv follows the documented model like the driver", () => {
  /* P-side (odd SAR channel): 0 V at the mid-scale code, +-2 V at the ends. */
  assert.equal(adcRawToMv(2196), 0, "0 V lands on the mid-scale code");
  assert.equal(adcRawToMv(4393), 2000, "the full scale maps to +2 V");
  assert.equal(adcRawToMv(0), -2000, "raw 0 maps to -2 V");
  assert.equal(adcRawToMv(2048), Math.trunc((2 * 2048 - 4393) * 2000 / 4393),
    "truncated, as the driver truncates");
  assert.equal(adcRawToMv(2048), -135);
  assert.equal(adcRawToMv(90_000), 2000, "clamped high like the driver");
  assert.equal(adcRawToMv(-5), -2000, "clamped low like the driver");
  /* N-side (even SAR channel, e.g. GPIO46/48): the IDF documents the raw data
   * polarity-inverted -- raw 0 is the +2 V end (the test app's high level) and
   * 4393 the -2 V end; 0 V still lands on the mid-scale code. */
  assert.equal(adcRawToMv(2196, true), 0, "0 V lands on the mid-scale code inverted too");
  assert.equal(adcRawToMv(0, true), 2000, "the inverted raw 0 reads +2 V");
  assert.equal(adcRawToMv(4393, true), -2000);
  assert.equal(adcRawToMv(2048, true), 135, "the even-channel inversion flips the sign");
  assert.equal(adcRawToMv(90_000, true), -2000);
  /* The two polarities are exact negations of each other across the range. */
  for (let raw = 0; raw <= 4393; raw += 7) {
    assert.equal(adcRawToMv(raw), -adcRawToMv(raw, true));
  }
  assert.equal(adcRawToMv("x"), 0);
  assert.equal(adcRawToMv(null), 0);
  assert.equal(adcRawToMv(Number.NaN), 0);
});

test("adcCommand shapes each verb and refuses bad arguments", () => {
  assert.deepEqual(adcCommand("state"), { t: "tool", tool: "adc", cmd: "state" });
  assert.deepEqual(adcCommand("capture_state"), { t: "tool", tool: "adc", cmd: "capture_state" });
  assert.deepEqual(adcCommand("capture_stop"), { t: "tool", tool: "adc", cmd: "capture_stop" });
  assert.deepEqual(adcCommand("capture_read"), { t: "tool", tool: "adc", cmd: "capture_read" });
  assert.deepEqual(adcCommand("set_rate", { hz: 50 }),
    { t: "tool", tool: "adc", cmd: "set_rate", args: { hz: 50 } });
  assert.deepEqual(adcCommand("set_rate", { hz: "50" }),
    { t: "tool", tool: "adc", cmd: "set_rate", args: { hz: 50 } }, "the page's inputs are strings");
  assert.deepEqual(adcCommand("set_averaging", { n: 16 }),
    { t: "tool", tool: "adc", cmd: "set_averaging", args: { n: 16 } });
  assert.deepEqual(adcCommand("enable", { ch: 2, on: true }),
    { t: "tool", tool: "adc", cmd: "enable", args: { ch: 2, on: true } });
  assert.deepEqual(adcCommand("hold", { ch: 0, on: false }),
    { t: "tool", tool: "adc", cmd: "hold", args: { ch: 0, on: false } });
  assert.deepEqual(adcCommand("autolog", { ms: 500 }),
    { t: "tool", tool: "adc", cmd: "autolog", args: { ms: 500 } });
  assert.deepEqual(adcCommand("capture_arm", { channel: 1, level: 2048, edge: 0, pre: 512, post: 4096 }),
    { t: "tool", tool: "adc", cmd: "capture_arm", args: { channel: 1, level: 2048, edge: 0, pre: 512, post: 4096 } });
  /* Bad or missing arguments give no message rather than a malformed one. */
  assert.equal(adcCommand("set_rate", { hz: 0 }), null);
  assert.equal(adcCommand("set_rate", { hz: 201 }), null, "over the live-rate cap");
  assert.equal(adcCommand("set_rate", { hz: 1.5 }), null, "whole samples per second");
  assert.equal(adcCommand("set_averaging", { n: 2 }), null, "only the service's depths");
  assert.equal(adcCommand("enable", { ch: 4, on: true }), null, "the channel is logical");
  assert.equal(adcCommand("enable", { ch: 0, on: "yes" }), null, "on is a strict boolean");
  assert.equal(adcCommand("enable", { ch: 0 }), null, "enable needs on");
  assert.equal(adcCommand("capture_arm", { channel: 4, level: 0, edge: 0, pre: 0, post: 0 }), null);
  assert.equal(adcCommand("capture_arm", { channel: 0, level: 4096, edge: 0, pre: 0, post: 0 }), null,
    "over the page's level cap");
  assert.equal(adcCommand("capture_arm", { channel: 0, level: 0, edge: 2, pre: 0, post: 0 }), null);
  assert.equal(adcCommand("capture_arm", { channel: 0, level: 0, edge: 0, post: 0 }), null, "pre is required");
  assert.equal(adcCommand("bogus"), null);
});

test("createCaptureStream reassembles the header and the planes", () => {
  const header = new Uint8Array(8);
  const head = new DataView(header.buffer);
  head.setUint32(0, 10_000, true);
  header[4] = 2; /* channels */
  header[5] = 1; /* falling edge */
  head.setUint16(6, 2048, true);
  /* Two channels over three frames, channel-major u16 LE. */
  const planes = new Uint8Array(12);
  const view = new DataView(planes.buffer);
  view.setUint16(0, 4393, true);
  view.setUint16(2, 0, true);
  view.setUint16(4, 2048, true);
  view.setUint16(6, 1000, true);
  view.setUint16(8, 2000, true);
  view.setUint16(10, 3000, true);

  const stream = createCaptureStream();
  assert.equal(stream.header, null, "no header yet");
  assert.equal(stream.push({ seq: 0, payload: header }), true);
  assert.deepEqual(stream.header, { rate: 10_000, channels: 2, edge: 1, level: 2048 });
  assert.equal(stream.push({ seq: 1, payload: planes.subarray(0, 6) }), true);
  assert.equal(stream.push({ seq: 2, payload: planes.subarray(6) }), true);
  /* The device's capture_map (plane -> logical channel): plane 0 is logical ch0
   * (GPIO46 -> ADC1_CH4, even, N-side) and plane 1 logical ch1 (GPIO47 ->
   * ADC1_CH5, odd, P-side). */
  const capture = stream.finish(3, [0, 1]);
  assert.deepEqual(capture, {
    rate: 10_000, channels: 2, edge: 1, level: 2048, frames: 3,
    planes: [
      [-2000, 2000, 135],   /* N-side: raw 4393 -> -2 V, 0 -> +2 V, 2048 -> +135 mV */
      [-1089, -178, 731],   /* P-side: 1000, 2000, 3000 raw, truncated */
    ],
  });
  /* Without the device's plane map the conversion has no polarity to apply and
   * every plane converts P-side. */
  assert.deepEqual(stream.finish(3).planes[0], [2000, -2000, -135]);

  /* A torn window never plots: the planes must fill the count exactly. */
  const torn = createCaptureStream();
  torn.push({ seq: 0, payload: header });
  torn.push({ seq: 1, payload: planes.subarray(0, 6) });
  assert.equal(torn.finish(3), null, "a short window is refused");
  assert.equal(torn.finish(2), null, "and the count the planes do not match");
  /* Without a header there is nothing to reassemble. */
  const headless = createCaptureStream();
  headless.push({ seq: 1, payload: planes });
  assert.equal(headless.finish(3), null);
  /* Malformed chunks are refused without poisoning the stream. */
  const stream2 = createCaptureStream();
  assert.equal(stream2.push(null), false);
  assert.equal(stream2.push({ seq: -1, payload: planes }), false);
  assert.equal(stream2.push({ seq: 0, payload: new Uint8Array(4) }), false, "a short header is no header");
  /* A fresh seq 0 restarts the window, as a re-arm does on the device. */
  stream2.push({ seq: 0, payload: header });
  stream2.push({ seq: 1, payload: planes });
  assert.deepEqual(stream2.finish(3).planes[0], [2000, -2000, -135]);
});

test("the PWM bounds, modes and presets are the settled ones", () => {
  assert.equal(PWM_PIN, 38, "the tool's single pin");
  assert.equal(PWM_FREQ_MIN, 1);
  assert.equal(PWM_FREQ_MAX, 100_000);
  assert.equal(PWM_DUTY_MAX_MILLIPCT, 100_000, "100.0 % in 0.1 % steps");
  assert.equal(PWM_PATTERN_RUNS_MIN, 1);
  assert.equal(PWM_PATTERN_RUNS_MAX, 256);
  assert.equal(PWM_PATTERN_TOTAL_MIN_US, 10);
  assert.equal(PWM_PATTERN_TOTAL_MAX_US, 10_000_000, "10 s");
  assert.equal(PWM_REPEAT_MIN_HZ, 1);
  assert.equal(PWM_REPEAT_MAX_HZ, 10_000);
  assert.equal(PWM_COUNTER_MAX_HZ, 5_000_000, "the counter's top");
  assert.deepEqual(PWM_FREQ_PRESETS, [1_000, 10_000, 100_000], "the brief's presets");
  assert.deepEqual(PWM_MODES, [
    { id: 0, name: "PWM" },
    { id: 1, name: "FREQ" },
    { id: 2, name: "RMT" },
  ], "the modes in the segmented control's order, the ids the wire's");
});

test("parseHexDuration reads the editor's hex microseconds", () => {
  assert.equal(parseHexDuration("3E8"), 1000);
  assert.equal(parseHexDuration("0x3E8"), 1000);
  assert.equal(parseHexDuration(" 9C4 "), 2500);
  assert.equal(parseHexDuration("ff"), 255);
  assert.equal(parseHexDuration("0"), null, "a run never lasts zero");
  assert.equal(parseHexDuration(""), null);
  assert.equal(parseHexDuration("zz"), null);
  assert.equal(parseHexDuration("10"), 16, "bare digits are hex, as the table shows them");
  assert.equal(parseHexDuration(1000), null, "the field gives text");
  assert.equal(parseHexDuration(null), null);
});

test("formatFreq, formatDuty and formatDuration auto-range like the counter", () => {
  assert.equal(formatFreq(0), "--");
  assert.equal(formatFreq(null), "--");
  assert.equal(formatFreq(1), "1 Hz");
  assert.equal(formatFreq(999), "999 Hz");
  assert.equal(formatFreq(1000), "1 kHz");
  assert.equal(formatFreq(10_500), "10.5 kHz");
  assert.equal(formatFreq(100_000), "100 kHz");
  assert.equal(formatFreq(1_000_000), "1 MHz");
  assert.equal(formatFreq(1_250_000), "1.25 MHz");
  assert.equal(formatFreq(5_000_000), "5 MHz");

  assert.equal(formatDuty(0), "0.0 %");
  assert.equal(formatDuty(50_000), "50.0 %");
  assert.equal(formatDuty(100_000), "100.0 %");
  assert.equal(formatDuty(25_100), "25.1 %");
  assert.equal(formatDuty(-1), "--");
  assert.equal(formatDuty(null), "--");

  assert.equal(formatDuration(0), "--");
  assert.equal(formatDuration(10), "10 µs");
  assert.equal(formatDuration(999), "999 µs");
  assert.equal(formatDuration(1000), "1 ms");
  assert.equal(formatDuration(1500), "1.5 ms");
  assert.equal(formatDuration(999_936), "999.936 ms");
  assert.equal(formatDuration(1_000_000), "1 s");
  assert.equal(formatDuration(10_000_000), "10 s");
});

test("pwmPatternTotal sums the runs and refuses the malformed", () => {
  assert.equal(pwmPatternTotal([{ level: 1, us: 10 }, { level: 0, us: 20 }]), 30);
  assert.equal(pwmPatternTotal([]), 0, "an empty table sums to nothing");
  assert.equal(pwmPatternTotal(null), null);
  assert.equal(pwmPatternTotal([{ level: 1, us: 0 }]), null, "a run never lasts zero");
  assert.equal(pwmPatternTotal([{ level: 1 }]), null);
  /* The sum is capped at the bound, so a huge table cannot overflow. */
  assert.equal(pwmPatternTotal([{ level: 1, us: PWM_PATTERN_TOTAL_MAX_US }, { level: 1, us: 1 }]), null);
});

test("pwmCommand shapes each verb and refuses bad arguments", () => {
  assert.deepEqual(pwmCommand("state"), { t: "tool", tool: "pwm", cmd: "state" });
  assert.deepEqual(pwmCommand("freq_read"), { t: "tool", tool: "pwm", cmd: "freq_read" });
  assert.deepEqual(pwmCommand("set_mode", { mode: 1 }),
    { t: "tool", tool: "pwm", cmd: "set_mode", args: { mode: 1 } });
  assert.deepEqual(pwmCommand("set_pwm", { freq_hz: 10_000, duty_millipct: 25_000 }),
    { t: "tool", tool: "pwm", cmd: "set_pwm", args: { freq_hz: 10_000, duty_millipct: 25_000 } });
  const runs = [{ level: 1, us: 500 }, { level: 0, us: 500 }];
  assert.deepEqual(pwmCommand("pattern_set", { repeat_hz: 100, runs }),
    { t: "tool", tool: "pwm", cmd: "pattern_set", args: { repeat_hz: 100, runs } });
  /* Bad or missing arguments give no message rather than a malformed one. */
  assert.equal(pwmCommand("set_mode", { mode: 3 }), null, "only the three modes");
  assert.equal(pwmCommand("set_mode", { mode: -1 }), null);
  assert.equal(pwmCommand("set_pwm", { freq_hz: 0, duty_millipct: 0 }), null);
  assert.equal(pwmCommand("set_pwm", { freq_hz: 100_001, duty_millipct: 0 }), null);
  assert.equal(pwmCommand("set_pwm", { freq_hz: 1000, duty_millipct: 100_001 }), null);
  assert.equal(pwmCommand("set_pwm", { freq_hz: 1000 }), null, "duty is required");
  assert.equal(pwmCommand("pattern_set", { repeat_hz: 0, runs }), null);
  assert.equal(pwmCommand("pattern_set", { repeat_hz: 10_001, runs }), null);
  assert.equal(pwmCommand("pattern_set", { repeat_hz: 1 }), null, "runs are required");
  assert.equal(pwmCommand("pattern_set", { repeat_hz: 1, runs: [] }), null, "at least one run");
  assert.equal(pwmCommand("pattern_set", { repeat_hz: 1,
    runs: Array.from({ length: 257 }, () => ({ level: 1, us: 10 })) }), null, "at most 256 runs");
  assert.equal(pwmCommand("pattern_set", { repeat_hz: 1, runs: [{ level: 2, us: 10 }] }), null,
    "the level is 0 or 1");
  assert.equal(pwmCommand("pattern_set", { repeat_hz: 1, runs: [{ level: 1, us: 0 }] }), null);
  assert.equal(pwmCommand("pattern_set", { repeat_hz: 1, runs: [{ level: 1, us: 9 }] }), null,
    "the total is at least 10 µs");
  /* A repeat period shorter than the pattern total would overlap itself. */
  assert.equal(pwmCommand("pattern_set", { repeat_hz: 1000, runs: [{ level: 1, us: 2000 }] }), null);
  assert.deepEqual(pwmCommand("pattern_set", { repeat_hz: 1000, runs: [{ level: 1, us: 1000 }] }),
    { t: "tool", tool: "pwm", cmd: "pattern_set", args: { repeat_hz: 1000, runs: [{ level: 1, us: 1000 }] } },
    "exactly covering is fine");
  assert.equal(pwmCommand("bogus"), null);
});
