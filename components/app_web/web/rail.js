// SPDX-License-Identifier: Apache-2.0
/* The tool rail's state: which view the page shows, and which tools run. Pure
 * state with no DOM, so the tests can import it in plain node; app.js renders it.
 *
 * Selecting a tool is the viewer's own choice and never touches the run state:
 * the run map comes from the device's status and changes only with it. */

/* A new rail state. selected defaults to the first tool; running starts empty
 * and is filled from the status messages. */
export function createRailState({ tools, selected, running } = {}) {
  const list = [...(tools ?? [])];
  return {
    tools: list,
    selected: selected ?? list[0] ?? null,
    running: { ...(running ?? {}) },
  };
}

/* A new state showing toolId. The running map is copied, never changed. */
export function railSelect(state, toolId) {
  return { ...state, selected: toolId, running: { ...state.running } };
}

/* Whether a tool runs, as a bool. */
export function railRunning(state, toolId) {
  return state.running[toolId] === true;
}
