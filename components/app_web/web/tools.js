// SPDX-License-Identifier: Apache-2.0
/* The tool registry and the shaping of the protocol-2 messages, per the contract
 * in components/app_web/README.md. Pure state and plain objects, so the tests can
 * import it in plain node; app.js turns it into DOM.
 *
 * The wire knows the tools i2c, spi, adc and pwm; UART keeps the stage-1 messages
 * and is never started or stopped here. handleServerMessage updates one state
 * object in place as the server's messages arrive. */

import { decodeCaptureHeader } from "./protocol.js";

/* The rail order, UART first. */
export const TOOL_IDS = ["uart", "i2c", "spi", "adc", "pwm"];

/* The tools with a channel on the wire. */
export const WIRE_TOOLS = TOOL_IDS.filter((id) => id !== "uart");

/* The state the tool channels fill: the negotiated protocol, the latest grant of
 * each tool from the status, the pending confirmations keyed by their id, the
 * last tool_result per "tool:cmd", the last tool_event text per tool, and whether
 * an ADC capture exists to download. */
export function createToolState() {
  return {
    proto: 1,        /* Absent from a hello means protocol 1. */
    grants: {},      /* tool -> {running, pins, degraded} */
    confirms: {},    /* id -> {id, tool, pins, text} */
    confirmId: null, /* The id the UI shows, the newest confirm. */
    results: {},     /* "tool:cmd" -> the last tool_result message. */
    events: {},      /* tool -> the last tool_event text. */
    captures: false, /* An ADC capture exists; the CSV download appears. */
  };
}

/* One tool command: {"t":"tool","tool":...,"cmd":...} with args when given. Only
 * the wire tools have a channel; the UART throws, as the server would refuse it. */
export function toolCommand(toolId, cmd, args) {
  if (!WIRE_TOOLS.includes(toolId)) {
    throw new Error(`the device has no tool channel for "${toolId}"`);
  }
  if (typeof cmd !== "string" || cmd === "") {
    throw new Error("a tool command needs a cmd");
  }
  const message = { t: "tool", tool: toolId, cmd };
  if (args !== undefined) message.args = args;
  return message;
}

/* The answer to a pending start: {"t":"confirm","id":...,"accept":...}. Only the
 * client that was asked may send it, and only while the start is pending. */
export function confirmCommand(id, accept) {
  if (typeof id !== "string" || id === "") {
    throw new Error("a confirmation needs the id the server sent");
  }
  return { t: "confirm", id, accept: accept === true };
}

/* Updates the state from one server message and returns it. Messages the tool
 * channels do not shape (sent, busy, error, ...) are left to the stage-1 code. */
export function handleServerMessage(state, msg) {
  if (msg === null || typeof msg !== "object") return state;
  switch (msg.t) {
    case "hello":
      /* The negotiation: a hello without proto means the server speaks 1. */
      state.proto = typeof msg.proto === "number" ? msg.proto : 1;
      break;
    case "status":
      if (Array.isArray(msg.tools)) {
        for (const grant of msg.tools) {
          if (grant === null || typeof grant.tool !== "string") continue;
          state.grants[grant.tool] = {
            running: grant.running === true,
            pins: Array.isArray(grant.pins) ? [...grant.pins] : [],
            degraded: grant.degraded === true,
          };
        }
      }
      break;
    case "confirm":
      /* Stored keyed by the id the server sent; the newest takes the UI. */
      if (typeof msg.id !== "string" || msg.id === "") break;
      state.confirms[msg.id] = {
        id: msg.id,
        tool: typeof msg.tool === "string" ? msg.tool : "?",
        pins: Array.isArray(msg.pins) ? [...msg.pins] : [],
        text: typeof msg.text === "string" ? msg.text : "",
      };
      state.confirmId = msg.id;
      break;
    case "tool_result": {
      if (typeof msg.tool !== "string") break;
      state.results[`${msg.tool}:${msg.cmd ?? ""}`] = msg;
      /* The one result a command gets ends its confirmation, however it went. */
      for (const [id, confirm] of Object.entries(state.confirms)) {
        if (confirm.tool !== msg.tool) continue;
        delete state.confirms[id];
        if (state.confirmId === id) {
          state.confirmId = Object.keys(state.confirms).at(-1) ?? null;
        }
      }
      break;
    }
    case "tool_event":
      if (typeof msg.tool !== "string") break;
      state.events[msg.tool] = typeof msg.text === "string" ? msg.text : "";
      /* The README's example notice of a finished capture is what makes the CSV
       * download appear; other notices of the tool leave it alone. */
      if (msg.tool === "adc" && /capture/i.test(state.events[msg.tool])) {
        state.captures = true;
      }
      break;
    default:
      break;
  }
  return state;
}

/* --- I2C shaping ---------------------------------------------------------- */
/* The wire contract these mirror lives in components/app_i2c/app_i2c_web.c.
 * Everything here is pure state in, plain object out, so node can test it;
 * app.js turns it into DOM and sends the commands back. */

/* The address range the scan probes, ascending, as the brief fixes it. */
export const I2C_SCAN_FIRST = 0x03;
export const I2C_SCAN_LAST = 0x77;

/* The read-length cap the server enforces (WEB_READ_MAX_LEN); the page asks no
 * more than this so the server never truncates a read it accepted. */
export const I2C_MAX_READ = 250;

/* The rates the selector offers, in hertz. */
export const I2C_RATES = [100_000, 400_000];

/* The EEPROM hint window: a device found here is probably an AT24C02-family
 * serial EEPROM, so the result row marks it. */
export const I2C_EEPROM_FIRST = 0x50;
export const I2C_EEPROM_LAST = 0x57;

/* True when an address sits in the EEPROM hint window. */
export function isEepromAddress(address) {
  return address >= I2C_EEPROM_FIRST && address <= I2C_EEPROM_LAST;
}

/* Parse one scalar argument. Numbers pass through when they are safe integers;
 * strings are hex with an optional "0x" prefix, the way the device's keypad
 * reads them ("50" is 0x50, not eighty). Anything else is null. */
export function parseScalar(value) {
  if (typeof value === "number") return Number.isSafeInteger(value) ? value : null;
  if (typeof value !== "string") return null;
  const trimmed = value.trim();
  if (!/^(0[xX])?[0-9a-fA-F]+$/.test(trimmed)) return null;
  const parsed = parseInt(trimmed, 16);
  return Number.isSafeInteger(parsed) ? parsed : null;
}

/* Parse a data argument into the hex string the wire wants: lowercase, no
 * "0x", even number of nibbles. Returns null when the input is not hex. */
export function parseHexData(text) {
  if (typeof text !== "string") return null;
  let body = text.trim();
  if (/^0[xX]/.test(body)) body = body.slice(2);
  if (body === "") return ""; /* An empty write is still valid hex. */
  if (!/^[0-9a-fA-F]+$/.test(body)) return null;
  if (body.length % 2 !== 0) return null; /* Whole bytes only. */
  return body.toLowerCase();
}

/* Shape one I2C command's args and return the message, or null when the
 * arguments are missing or malformed. cmd is one of the server's verbs. */
export function i2cCommand(cmd, args) {
  if (!WIRE_TOOLS.includes("i2c")) throw new Error('the device has no tool channel for "i2c"');
  switch (cmd) {
    case "scan":
      return toolCommand("i2c", "scan");
    case "set_rate": {
      const hz = parseScalar(args?.hz);
      if (hz === null || hz <= 0) return null;
      return toolCommand("i2c", "set_rate", { hz });
    }
    case "write": {
      const addr = parseScalar(args?.addr);
      const data = parseHexData(args?.data);
      if (addr === null || addr < 0 || addr > 0xff || data === null || data.length === 0) return null;
      return toolCommand("i2c", "write", { addr, data });
    }
    case "read": {
      const addr = parseScalar(args?.addr);
      const len = parseScalar(args?.len);
      if (addr === null || addr < 0 || addr > 0xff) return null;
      if (len === null || len < 1 || len > I2C_MAX_READ) return null;
      return toolCommand("i2c", "read", { addr, len });
    }
    case "write_reg": {
      const addr = parseScalar(args?.addr);
      const reg = parseScalar(args?.reg);
      const width = parseScalar(args?.width) ?? 8;
      const data = parseHexData(args?.data);
      if (addr === null || addr < 0 || addr > 0xff) return null;
      if (reg === null || reg < 0 || reg > 0xffff) return null;
      if (width !== 8 && width !== 16) return null;
      if (data === null || data.length === 0) return null;
      return toolCommand("i2c", "write_reg", { addr, reg, width, data });
    }
    case "read_reg": {
      const addr = parseScalar(args?.addr);
      const reg = parseScalar(args?.reg);
      const width = parseScalar(args?.width) ?? 8;
      const len = parseScalar(args?.len);
      if (addr === null || addr < 0 || addr > 0xff) return null;
      if (reg === null || reg < 0 || reg > 0xffff) return null;
      if (width !== 8 && width !== 16) return null;
      if (len === null || len < 1 || len > I2C_MAX_READ) return null;
      return toolCommand("i2c", "read_reg", { addr, reg, width, len });
    }
    default:
      return null;
  }
}

/* Turn a scan result into the rows the list shows. The server sends
 * {"nhits":N,"hits":["0x50",...],"truncated":bool}; malformed hits are dropped
 * and the rest kept, so one bad entry cannot blank the whole list. */
export function scanRows(data) {
  const hits = Array.isArray(data?.hits) ? data.hits : [];
  const rows = [];
  for (const hit of hits) {
    const value = typeof hit === "string" ? parseScalar(hit) : null;
    if (value === null || value < 0 || value > 0xff) continue;
    rows.push({ address: value, eeprom: isEepromAddress(value) });
  }
  return {
    nhits: typeof data?.nhits === "number" ? data.nhits : rows.length,
    truncated: data?.truncated === true,
    rows,
  };
}

/* Format the server's {"data":"a1b2"} hex string the way the comm panel's OUT
 * line shows it: space-separated uppercase bytes, e.g. "A1 B2". Unpaired or
 * non-hex trailing text stops the run; nothing readable gives "". */
export function formatHexResult(hex) {
  if (typeof hex !== "string") return "";
  const bytes = [];
  for (let i = 0; i + 1 < hex.length; i += 2) {
    const pair = hex.slice(i, i + 2);
    if (!/^[0-9a-fA-F]{2}$/.test(pair)) break;
    bytes.push(pair.toUpperCase());
  }
  return bytes.join(" ");
}

/* --- SPI shaping ---------------------------------------------------------- */
/* The wire contract these mirror lives in components/app_spi/app_spi_web.c.
 * Everything here is pure state in, plain object out, so node can test it;
 * app.js turns it into DOM and sends the commands back. */

/* The caps the server enforces: a read answers at most WEB_READ_MAX_LEN bytes
 * and a program/verify/raw frame carries at most WEB_DATA_MAX_LEN, so the page
 * asks no more than either and the server never truncates what it accepted. */
export const SPI_MAX_READ = 250;
export const SPI_MAX_DATA = 320;

/* The flash address space: 24 bits, the whole part. */
export const SPI_ADDR_MAX = 0xffffff;

/* The clocks the selector offers, in hertz; the device's default is the third. */
export const SPI_CLOCKS = [100_000, 1_000_000, 10_000_000, 40_000_000];

/* Above this the bench wiring warning applies, as the service sets it. */
export const SPI_WARN_HZ = 10_000_000;

/* Shape one SPI command's args and return the message, or null when the
 * arguments are missing or malformed. cmd is one of the server's verbs. */
export function spiCommand(cmd, args) {
  if (!WIRE_TOOLS.includes("spi")) throw new Error('the device has no tool channel for "spi"');
  switch (cmd) {
    case "jedec":
      return toolCommand("spi", "jedec");
    case "state":
      return toolCommand("spi", "state");
    case "set_clock": {
      const hz = parseScalar(args?.hz);
      if (hz === null || hz <= 0) return null;
      return toolCommand("spi", "set_clock", { hz });
    }
    case "read": {
      const addr = parseScalar(args?.addr);
      const len = parseScalar(args?.len);
      if (addr === null || addr < 0 || addr > SPI_ADDR_MAX) return null;
      if (len === null || len < 1 || len > SPI_MAX_READ) return null;
      return toolCommand("spi", "read", { addr, len });
    }
    case "program":
    case "verify":
    case "raw": {
      const addr = parseScalar(args?.addr);
      const data = parseHexData(args?.data);
      if (addr === null || addr < 0 || addr > SPI_ADDR_MAX) return null;
      /* All three move whole bytes, and a raw frame is never empty: the server
       * sends what it is given, verbatim. */
      if (data === null || data.length === 0) return null;
      if (data.length > SPI_MAX_DATA * 2) return null;
      return toolCommand("spi", cmd, { addr, data });
    }
    case "erase_sector": {
      const addr = parseScalar(args?.addr);
      if (addr === null || addr < 0 || addr > SPI_ADDR_MAX) return null;
      return toolCommand("spi", "erase_sector", { addr });
    }
    case "erase_chip":
      /* The page asks first (a dialog) and only then sends the true flag; the
       * server refuses anything else with INVALID_ARG, so the shaping does too. */
      return args?.confirmed === true ? toolCommand("spi", "erase_chip", { confirmed: true }) : null;
    default:
      return null;
  }
}

/* The JEDEC ID the server's {"id":"ef4018"} carries, as "EF 40 18". Anything
 * that is not the six hex digits gives "". */
export function formatSpiId(hex) {
  if (typeof hex !== "string" || !/^[0-9a-fA-F]{6}$/.test(hex)) return "";
  return `${hex.slice(0, 2)} ${hex.slice(2, 4)} ${hex.slice(4, 6)}`.toUpperCase();
}

/* The read bytes as a hex dump with addresses: sixteen bytes to a line, the
 * six-digit flash address of each line's first byte, e.g. "001000: DE AD BE EF".
 * Unpaired or non-hex trailing text stops the run, as formatHexResult does. */
export function formatSpiDump(hex, addr = 0) {
  if (typeof hex !== "string") return "";
  const bytes = [];
  for (let i = 0; i + 1 < hex.length; i += 2) {
    const pair = hex.slice(i, i + 2);
    if (!/^[0-9a-fA-F]{2}$/.test(pair)) break;
    bytes.push(parseInt(pair, 16));
  }
  const lines = [];
  for (let i = 0; i < bytes.length; i += 16) {
    const at = (addr + i) & 0xffffff;
    const row = bytes.slice(i, i + 16)
      .map((byte) => byte.toString(16).toUpperCase().padStart(2, "0"))
      .join(" ");
    lines.push(`${at.toString(16).toUpperCase().padStart(6, "0")}: ${row}`);
  }
  return lines.join("\n");
}

/* A clock as the views spell it: "100 kHz", "1 MHz", "40 MHz". */
export function spiClockText(hz) {
  if (typeof hz !== "number" || !Number.isFinite(hz) || hz <= 0) return "";
  return hz >= 1_000_000 ? `${hz / 1_000_000} MHz` : `${hz / 1000} kHz`;
}

/* --- ADC shaping ---------------------------------------------------------- */
/* The wire contract these mirror lives in components/app_adc/app_adc_web.c.
 * Everything here is pure state in, plain object out, so node can test it;
 * app.js turns it into DOM and sends the commands back. */

/* The four logical channels and the pins behind them; 48 and 53 are the
 * optional ones, and GPIO53 is ADC2, which Wi-Fi traffic disturbs. */
export const ADC_CHANNELS = 4;
export const ADC_PINS = [46, 47, 48, 53];

/* The live-rate range the service validates (APP_ADC_RATE_MIN/MAX_HZ) and the
 * rates the selector offers; the device's default is the second. */
export const ADC_RATE_MIN = 1;
export const ADC_RATE_MAX = 200;
export const ADC_RATES = [1, 10, 50, 200];

/* The on-conversion averaging depths the service accepts. */
export const ADC_AVERAGING = [1, 4, 16, 64];

/* The 12-bit raw full scale. The service would take a trigger level up to
 * 65535, but a sample never exceeds 4095, so the page offers no more. */
export const ADC_LEVEL_MAX = 4095;

/* The calibration reality of this target: it ships no calibration scheme, and the
 * pinned IDF documents the ESP32-S31 SAR as a -2 V..+2 V input with the 0 V
 * mid-scale code 2196 and the full-scale weighted sum 4393 (esp_adc
 * adc_oneshot.h / adc_continuous.h notes; S31 test app ADC_TEST_LOW_VAL 2196 /
 * ADC_TEST_HIGH_VAL 4393; hal/adc_types.h). Even SAR channels are N-side and the
 * IDF documents their raw data as polarity-inverted; for this tool's pins logical
 * ch0 (GPIO46 -> ADC1_CH4) and ch2 (GPIO48 -> ADC1_CH6) are even. This is the
 * documented model, not measured silicon: Task 11 characterizes the real transfer
 * function on hardware and replaces it if the silicon disagrees; until then the
 * snapshot stays calibrated=false. The same integer math the driver uses
 * (app_adc.c app_adc_raw_to_mv). */
export const ADC_FULL_SCALE_MV = 2000;
export const ADC_FULL_SCALE_RAW = 4393;
export const ADC_MID_RAW = 2196; /* The raw code 0 V lands on, both polarities. */
/* Per logical channel: true when its SAR channel is even (N-side, inverted raw). */
export const ADC_N_SIDE = [true, false, true, false];

/* One raw sample as signed whole millivolts under the documented model, clamped to
 * +-2000 like the driver clamps; nSide applies the even-channel inversion. */
export function adcRawToMv(raw, nSide = false) {
  if (typeof raw !== "number" || !Number.isFinite(raw)) return 0;
  const span = nSide ? ADC_FULL_SCALE_RAW - 2 * raw : 2 * raw - ADC_FULL_SCALE_RAW;
  let mv = Math.trunc(span * ADC_FULL_SCALE_MV / ADC_FULL_SCALE_RAW);
  if (mv > ADC_FULL_SCALE_MV) mv = ADC_FULL_SCALE_MV;
  else if (mv < -ADC_FULL_SCALE_MV) mv = -ADC_FULL_SCALE_MV;
  return mv === 0 ? 0 : mv; /* Integer math has no -0; match the driver's 0. */
}

/* One ADC argument as a whole decimal number: the page's inputs are decimal,
 * unlike the keypad's hex scalars parseScalar reads. */
function parseDecimal(value) {
  if (typeof value === "number") return Number.isSafeInteger(value) ? value : null;
  if (typeof value !== "string") return null;
  const trimmed = value.trim();
  if (!/^\d+$/.test(trimmed)) return null;
  const parsed = parseInt(trimmed, 10);
  return Number.isSafeInteger(parsed) ? parsed : null;
}

/* Shape one ADC command's args and return the message, or null when the
 * arguments are missing or malformed. cmd is one of the server's verbs. */
export function adcCommand(cmd, args) {
  if (!WIRE_TOOLS.includes("adc")) throw new Error('the device has no tool channel for "adc"');
  switch (cmd) {
    case "state":
    case "capture_state":
    case "capture_stop":
    case "capture_read":
      return toolCommand("adc", cmd);
    case "set_rate": {
      const hz = parseDecimal(args?.hz);
      if (hz === null || hz < ADC_RATE_MIN || hz > ADC_RATE_MAX) return null;
      return toolCommand("adc", "set_rate", { hz });
    }
    case "set_averaging": {
      const n = parseDecimal(args?.n);
      if (!ADC_AVERAGING.includes(n)) return null;
      return toolCommand("adc", "set_averaging", { n });
    }
    case "enable":
    case "hold": {
      const ch = parseDecimal(args?.ch);
      if (ch === null || ch >= ADC_CHANNELS) return null;
      if (args?.on !== true && args?.on !== false) return null;
      return toolCommand("adc", cmd, { ch, on: args.on });
    }
    case "autolog": {
      const ms = parseDecimal(args?.ms);
      if (ms === null) return null;
      return toolCommand("adc", "autolog", { ms });
    }
    case "capture_arm": {
      const channel = parseDecimal(args?.channel);
      const level = parseDecimal(args?.level);
      const edge = parseDecimal(args?.edge);
      const pre = parseDecimal(args?.pre);
      const post = parseDecimal(args?.post);
      if (channel === null || channel >= ADC_CHANNELS) return null;
      if (level === null || level < 0 || level > ADC_LEVEL_MAX) return null;
      if (edge !== 0 && edge !== 1) return null;
      if (pre === null || post === null) return null;
      return toolCommand("adc", "capture_arm", { channel, level, edge, pre, post });
    }
    default:
      return null;
  }
}

/* Reassembles one streamed capture: the seq-0 chunk carries the 8-byte header,
 * the rest carry the channel-major u16 planes in arrival order. finish() turns
 * the planes into millivolts once the done notice names the frame count; it
 * returns null when the header never arrived or the planes do not fill the
 * window exactly, so a torn stream never plots a wrong picture. */
export function createCaptureStream() {
  let header = null;
  let bytes = 0; /* Plane bytes gathered after the header. */
  let parts = [];
  return {
    /* The header of the capture being streamed, or null before seq 0. */
    get header() {
      return header;
    },
    /* One chunk as connection.js decoded it; false when it cannot join. A new
     * seq 0 restarts the window, as a re-arm does on the device. */
    push(chunk) {
      if (chunk === null || typeof chunk !== "object") return false;
      if (!Number.isSafeInteger(chunk.seq) || chunk.seq < 0) return false;
      if (chunk.seq === 0) {
        header = decodeCaptureHeader(chunk.payload);
        bytes = 0;
        parts = [];
        return header !== null;
      }
      if (header === null) return false;
      parts.push(chunk.payload);
      bytes += chunk.payload.length;
      return true;
    },
    /* The capture as {rate, channels, edge, level, frames, planes}, planes[i]
     * the millivolts of the i-th plane over the captured window. */
    /* channelMap is the device's capture_map (plane -> logical channel), so each
     * plane converts with its own SAR polarity; without it every plane converts
     * P-side, because guessing a polarity would be worse than none. */
    finish(captured, channelMap) {
      if (header === null || !Number.isSafeInteger(captured) || captured < 0) return null;
      if (header.channels === 0 || bytes !== captured * header.channels * 2) return null;
      const all = new Uint8Array(bytes);
      let at = 0;
      for (const part of parts) {
        all.set(part, at);
        at += part.length;
      }
      const planes = [];
      for (let ch = 0; ch < header.channels; ch++) {
        const logical = Array.isArray(channelMap) ? channelMap[ch] : undefined;
        const nSide = Number.isSafeInteger(logical) && logical >= 0 && logical < ADC_N_SIDE.length
          ? ADC_N_SIDE[logical] : false;
        const samples = [];
        for (let i = 0; i < captured; i++) {
          const offset = (ch * captured + i) * 2;
          samples.push(adcRawToMv(all[offset] | (all[offset + 1] << 8), nSide));
        }
        planes.push(samples);
      }
      return {
        rate: header.rate,
        channels: header.channels,
        edge: header.edge,
        level: header.level,
        frames: captured,
        planes,
      };
    },
  };
}

/* --- PWM / frequency counter / RMT pattern shaping ------------------------- */
/* The wire contract these mirror lives in components/app_signal/app_signal_web.c.
 * Everything here is pure state in, plain object out, so node can test it;
 * app.js turns it into DOM and sends the commands back. */

/* The tool's single pin: the PWM output, the RMT pattern and the counter input. */
export const PWM_PIN = 38;

/* The bounds the service validates (app_signal.h). Duty is in milli-percent,
 * 0.1 % steps: 100000 is 100.0 %. */
export const PWM_FREQ_MIN = 1;
export const PWM_FREQ_MAX = 100_000;
export const PWM_DUTY_MAX_MILLIPCT = 100_000;
export const PWM_PATTERN_RUNS_MIN = 1;
export const PWM_PATTERN_RUNS_MAX = 256;
export const PWM_PATTERN_TOTAL_MIN_US = 10;
export const PWM_PATTERN_TOTAL_MAX_US = 10_000_000; /* 10 s. */
export const PWM_REPEAT_MIN_HZ = 1;
export const PWM_REPEAT_MAX_HZ = 10_000;
export const PWM_COUNTER_MAX_HZ = 5_000_000;

/* The frequency presets the brief fixes. */
export const PWM_FREQ_PRESETS = [1_000, 10_000, 100_000];

/* The three modes, in the segmented control's order; the ids are the wire's. */
export const PWM_MODES = [
  { id: 0, name: "PWM" },
  { id: 1, name: "FREQ" },
  { id: 2, name: "RMT" },
];

/* The pattern editor shows durations in hex, so its inputs read hex too: an
 * optional 0x prefix, then whole hex digits. null for anything else. */
export function parseHexDuration(text) {
  if (typeof text !== "string") return null;
  let body = text.trim();
  if (/^0[xX]/.test(body)) body = body.slice(2);
  if (body === "" || !/^[0-9a-fA-F]+$/.test(body)) return null;
  const parsed = parseInt(body, 16);
  return Number.isSafeInteger(parsed) && parsed > 0 ? parsed : null;
}

/* Trailing-zero-free decimal, for the auto-range texts: 10, 10.5, 1.25. */
const trimNumber = (value) => String(parseFloat(value.toFixed(3)));

/* The frequency readout, auto-ranged like the counter's display: Hz below a
 * kilo, kHz below a mega, MHz above; 0 or nothing shows as "--". */
export function formatFreq(hz) {
  if (typeof hz !== "number" || !Number.isSafeInteger(hz) || hz <= 0) return "--";
  if (hz < 1_000) return `${hz} Hz`;
  if (hz < 1_000_000) return `${trimNumber(hz / 1_000)} kHz`;
  return `${trimNumber(hz / 1_000_000)} MHz`;
}

/* The duty as the fields show it: percent with one decimal (the wire's 0.1 %
 * steps), so 50000 milli-% reads "50.0 %" and 100000 "100.0 %". */
export function formatDuty(millipct) {
  if (typeof millipct !== "number" || !Number.isSafeInteger(millipct) || millipct < 0) return "--";
  return `${(millipct / 1000).toFixed(1)} %`;
}

/* A pattern duration as the summary shows it: whole microseconds below a
 * milli, then milliseconds, then seconds, trailing zeros trimmed. */
export function formatDuration(us) {
  if (typeof us !== "number" || !Number.isSafeInteger(us) || us <= 0) return "--";
  if (us < 1_000) return `${us} µs`;
  if (us < 1_000_000) return `${trimNumber(us / 1_000)} ms`;
  return `${trimNumber(us / 1_000_000)} s`;
}

/* The sum of the runs' durations, or null when any run is malformed — the
 * editor validates with this before it sends. */
export function pwmPatternTotal(runs) {
  if (!Array.isArray(runs)) return null;
  let total = 0;
  for (const run of runs) {
    if (run === null || typeof run !== "object" || !Number.isSafeInteger(run.us) || run.us <= 0) {
      return null;
    }
    total += run.us;
    if (total > PWM_PATTERN_TOTAL_MAX_US) return null;
  }
  return total;
}

/* Shape one PWM command's args and return the message, or null when the
 * arguments are missing or malformed. cmd is one of the server's verbs. */
export function pwmCommand(cmd, args) {
  if (!WIRE_TOOLS.includes("pwm")) throw new Error('the device has no tool channel for "pwm"');
  switch (cmd) {
    case "state":
    case "freq_read":
      return toolCommand("pwm", cmd);
    case "set_mode": {
      const mode = parseDecimal(args?.mode);
      if (mode === null || mode < PWM_MODES[0].id || mode > PWM_MODES.at(-1).id) return null;
      return toolCommand("pwm", "set_mode", { mode });
    }
    case "set_pwm": {
      const freq = parseDecimal(args?.freq_hz);
      const duty = parseDecimal(args?.duty_millipct);
      if (freq === null || freq < PWM_FREQ_MIN || freq > PWM_FREQ_MAX) return null;
      if (duty === null || duty < 0 || duty > PWM_DUTY_MAX_MILLIPCT) return null;
      return toolCommand("pwm", "set_pwm", { freq_hz: freq, duty_millipct: duty });
    }
    case "pattern_set": {
      const repeat = parseDecimal(args?.repeat_hz);
      const runs = args?.runs;
      if (repeat === null || repeat < PWM_REPEAT_MIN_HZ || repeat > PWM_REPEAT_MAX_HZ) return null;
      if (!Array.isArray(runs) || runs.length < PWM_PATTERN_RUNS_MIN || runs.length > PWM_PATTERN_RUNS_MAX) {
        return null;
      }
      for (const run of runs) {
        if (run === null || typeof run !== "object") return null;
        if ((run.level !== 0 && run.level !== 1) ||
            !Number.isSafeInteger(run.us) || run.us < 1 || run.us > 0x7FFFFFFF) {
          return null;
        }
      }
      const total = pwmPatternTotal(runs);
      if (total === null || total < PWM_PATTERN_TOTAL_MIN_US || total > PWM_PATTERN_TOTAL_MAX_US) {
        return null;
      }
      /* The repeat period must cover the pattern total, as the service checks. */
      if (total * repeat > 1_000_000) return null;
      return toolCommand("pwm", "pattern_set", { repeat_hz: repeat, runs });
    }
    default:
      return null;
  }
}
