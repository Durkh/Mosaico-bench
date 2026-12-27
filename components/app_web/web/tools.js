// SPDX-License-Identifier: Apache-2.0
/* The tool registry and the shaping of the protocol-2 messages, per the contract
 * in components/app_web/README.md. Pure state and plain objects, so the tests can
 * import it in plain node; app.js turns it into DOM.
 *
 * The wire knows the tools i2c, spi, adc and pwm; UART keeps the stage-1 messages
 * and is never started or stopped here. handleServerMessage updates one state
 * object in place as the server's messages arrive. */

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