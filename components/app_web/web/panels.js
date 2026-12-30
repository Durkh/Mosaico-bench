// SPDX-License-Identifier: Apache-2.0
/* The shared slide-over: settings, record and wiring in one panel that opens
 * from any view, with the connection state, the record counters and the
 * downloads shared between them. The wiring section's per-tool pin tables are
 * rendered here from the latest status.tools snapshot, so the grants and the
 * degradations the device reports are what the page shows.
 *
 * No framework and no state of its own beyond open/closed: app.js feeds it the
 * status and the capture flag. */

/* The rail order; the tables follow it even when a status leaves a tool out. */
const TOOL_ORDER = ["uart", "i2c", "spi", "adc", "pwm"];
const TOOL_NAMES = { uart: "UART", i2c: "I2C", spi: "SPI", adc: "ADC", pwm: "PWM" };

export function createPanels({ panel, settingsButton, closeButton, onToggle } = {}) {
  const table = panel.querySelector("#pin-table-body");
  const note = panel.querySelector("#pins-note");
  const csv = panel.querySelector("#download-csv");

  function open() {
    if (!panel.hidden) return;
    panel.hidden = false;
    settingsButton?.setAttribute("aria-expanded", "true");
    panel.focus();
    onToggle?.(true);
  }

  function close() {
    if (panel.hidden) return;
    panel.hidden = true;
    settingsButton?.setAttribute("aria-expanded", "false");
    settingsButton?.focus();
    onToggle?.(false);
  }

  closeButton?.addEventListener("click", close);
  panel.addEventListener("keydown", (event) => {
    if (event.key === "Escape") close();
  });

  /* One row per tool, in the rail order. A tool the status does not name shows
   * as stopped with no pins; a status without a tools array (protocol 1) says
   * so instead of guessing. */
  function showWiring(tools) {
    if (!Array.isArray(tools)) {
      table.replaceChildren();
      note.hidden = false;
      return;
    }
    note.hidden = true;
    const grants = new Map();
    for (const grant of tools) {
      if (grant !== null && typeof grant.tool === "string") grants.set(grant.tool, grant);
    }
    table.replaceChildren(...TOOL_ORDER.map((id) => row(id, grants.get(id))));
  }

  function row(id, grant) {
    const tr = document.createElement("tr");
    const name = document.createElement("th");
    name.scope = "row";
    name.textContent = TOOL_NAMES[id] ?? id;
    const pins = document.createElement("td");
    const held = Array.isArray(grant?.pins) ? grant.pins : [];
    pins.textContent = held.length > 0 ? held.join(", ") : "—";
    const state = document.createElement("td");
    state.textContent = grant?.running === true ? "running" : "stopped";
    if (grant?.degraded === true) {
      const badge = document.createElement("span");
      badge.className = "badge";
      badge.textContent = "degraded";
      state.append(" ", badge);
    }
    tr.append(name, pins, state);
    return tr;
  }

  /* The CSV download appears only once an ADC capture exists. */
  function showCaptures(has) {
    if (csv) csv.hidden = !has;
  }

  return {
    open,
    close,
    toggle: () => (panel.hidden ? open() : close()),
    showWiring,
    showCaptures,
    get isOpen() {
      return !panel.hidden;
    },
  };
}
