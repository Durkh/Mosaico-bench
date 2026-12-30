// SPDX-License-Identifier: Apache-2.0
/* A small hand-rolled canvas plot of captured samples: time on x, the samples'
 * own range on y, a trigger line and two cursors. No dependencies; stage 3's
 * logic analyzer drives it the same way the ADC capture will.
 *
 * The canvas and its context are touched only inside the functions, so plain
 * node can import this and test the math against a stub context. The caller
 * owns the canvas size (device pixels) and calls render() after a resize; every
 * change here draws at once as well.
 *
 *   setData(channels, rateHz, triggerIndex)  channels: [{samples, color?, label?}]
 *   zoom(f)                                  scales the visible span by f, around
 *                                            the window's centre, clamped
 *   pan(dx)                                  shifts the window by dx seconds
 *   setCursors(a, b)                         sample indices; reports their dt
 *   render() / destroy()
 *
 * opts.onView(view) reports {step, samples, start, end, span} after setData,
 * zoom and pan; opts.onCursors(pair) reports {a, b, dt} after setCursors, with
 * dt signed, in seconds. opts.colors overrides the default channel palette. */

const PAD = { left: 46, right: 10, top: 12, bottom: 20 };
/* The smallest window is this many samples, so a fast rate cannot zoom into one
 * pixel of noise. */
const MIN_SPAN_SAMPLES = 8;
const GRID_LINES = 4;
const COLORS = ["#56C8E8", "#FF7A3D", "#F2C94C", "#8CC570"];
const TRIGGER_COLOR = "#F2C94C";
const CURSOR_COLOR = "#A5A198";
const GRID_COLOR = "#3A3833";
const TEXT_COLOR = "#A5A198";

const clamp = (value, low, high) => Math.min(Math.max(value, low), high);

function formatTime(seconds) {
  const abs = Math.abs(seconds);
  if (abs < 1e-3) return `${(seconds * 1e6).toFixed(0)} µs`;
  if (abs < 1) return `${(seconds * 1e3).toFixed(2)} ms`;
  return `${seconds.toFixed(3)} s`;
}

function formatValue(value) {
  if (!Number.isFinite(value)) return "";
  return Number.isInteger(value) ? String(value) : value.toFixed(2);
}

export function createPlot(canvas, opts = {}) {
  const onView = typeof opts.onView === "function" ? opts.onView : null;
  const onCursors = typeof opts.onCursors === "function" ? opts.onCursors : null;
  const colors = Array.isArray(opts.colors) && opts.colors.length > 0 ? opts.colors : COLORS;

  let channels = [];
  let rateHz = 0;
  let step = 0;          /* Seconds per sample. */
  let samples = 0;       /* The longest channel; the window's length. */
  let total = 0;         /* Seconds the whole capture spans. */
  let start = 0;         /* Visible window, in seconds from the first sample. */
  let span = 0;
  let yMin = 0;
  let yMax = 1;
  let trigger = null;    /* Sample index, or null. */
  let cursors = null;    /* {a, b} sample indices, or null. */
  let destroyed = false;

  function report() {
    onView?.({ step, samples, start, end: start + span, span });
  }

  function context() {
    return destroyed || typeof canvas.getContext !== "function" ? null : canvas.getContext("2d");
  }

  /* The y range covers every finite sample of every channel, with a little air. */
  function fitRange() {
    let low = Infinity;
    let high = -Infinity;
    for (const channel of channels) {
      const data = channel.samples;
      for (let i = 0; i < (data?.length ?? 0); i++) {
        const value = data[i];
        if (!Number.isFinite(value)) continue;
        if (value < low) low = value;
        if (value > high) high = value;
      }
    }
    if (!Number.isFinite(low)) {
      yMin = 0;
      yMax = 1;
      return;
    }
    if (high - low < 1e-12) {
      yMin = low - 1;
      yMax = high + 1;
      return;
    }
    const air = (high - low) * 0.05;
    yMin = low - air;
    yMax = high + air;
  }

  function setData(next, rate, triggerIndex) {
    if (destroyed) return;
    if (!Number.isFinite(rate) || rate <= 0) {
      throw new RangeError(`the plot needs a positive rate, got ${rate}`);
    }
    channels = (Array.isArray(next) ? next : []).map((channel, index) => ({
      samples: channel?.samples ?? [],
      color: typeof channel?.color === "string" ? channel.color : colors[index % colors.length],
      label: typeof channel?.label === "string" ? channel.label : "",
    }));
    rateHz = rate;
    step = 1 / rate;
    samples = channels.reduce((most, channel) => Math.max(most, channel.samples.length ?? 0), 0);
    total = samples > 0 ? Math.max((samples - 1) * step, step) : 0;
    trigger = Number.isFinite(triggerIndex) && samples > 0
      ? clamp(Math.round(triggerIndex), 0, samples - 1)
      : null;
    cursors = null;
    fitRange();
    start = 0;
    span = total;
    report();
    render();
  }

  function zoom(factor) {
    if (destroyed || samples === 0) return;
    if (!Number.isFinite(factor) || factor <= 0) {
      throw new RangeError(`the zoom factor must be positive, got ${factor}`);
    }
    const min = Math.min(MIN_SPAN_SAMPLES * step, total);
    const centre = start + span / 2;
    span = clamp(span * factor, min, total);
    start = clamp(centre - span / 2, 0, total - span);
    report();
    render();
  }

  function pan(dx) {
    if (destroyed || samples === 0) return;
    if (!Number.isFinite(dx)) {
      throw new RangeError(`the pan must be a number of seconds, got ${dx}`);
    }
    start = clamp(start + dx, 0, total - span);
    report();
    render();
  }

  function setCursors(a, b) {
    if (destroyed || samples === 0) return;
    if (!Number.isFinite(a) || !Number.isFinite(b)) {
      throw new RangeError(`the cursors are sample indices, got ${a} and ${b}`);
    }
    cursors = {
      a: clamp(Math.round(a), 0, samples - 1),
      b: clamp(Math.round(b), 0, samples - 1),
    };
    onCursors?.({ ...cursors, dt: (cursors.b - cursors.a) * step });
    render();
  }

  function render() {
    const ctx = context();
    if (!ctx) return;
    const width = canvas.width;
    const height = canvas.height;
    if (!(width > 0) || !(height > 0)) return;
    ctx.clearRect(0, 0, width, height);
    const px = PAD.left;
    const py = PAD.top;
    const pw = width - PAD.left - PAD.right;
    const ph = height - PAD.top - PAD.bottom;
    if (pw <= 0 || ph <= 0) return;

    if (samples === 0) {
      ctx.fillStyle = TEXT_COLOR;
      ctx.font = "13px ui-monospace, monospace";
      ctx.textAlign = "center";
      ctx.fillText("No samples", width / 2, height / 2);
      return;
    }

    const x = (seconds) => px + ((seconds - start) / span) * pw;
    const y = (value) => py + (1 - (value - yMin) / (yMax - yMin)) * ph;

    /* Grid and axes. */
    ctx.strokeStyle = GRID_COLOR;
    ctx.fillStyle = TEXT_COLOR;
    ctx.font = "11px ui-monospace, monospace";
    ctx.lineWidth = 1;
    ctx.textAlign = "right";
    ctx.textBaseline = "middle";
    for (let i = 0; i <= GRID_LINES; i++) {
      const value = yMin + ((yMax - yMin) * i) / GRID_LINES;
      const line = Math.round(y(value)) + 0.5;
      ctx.beginPath();
      ctx.moveTo(px, line);
      ctx.lineTo(px + pw, line);
      ctx.stroke();
      ctx.fillText(formatValue(value), px - 6, line);
    }
    ctx.textAlign = "center";
    ctx.textBaseline = "top";
    for (let i = 0; i <= GRID_LINES; i++) {
      const at = start + (span * i) / GRID_LINES;
      const line = Math.round(x(at)) + 0.5;
      ctx.beginPath();
      ctx.moveTo(line, py);
      ctx.lineTo(line, py + ph);
      ctx.stroke();
      ctx.fillText(formatTime(at), clamp(line, px + 20, px + pw - 20), py + ph + 5);
    }

    /* The channels, only the samples the window can show. */
    const from = clamp(Math.floor(start / step) - 1, 0, Math.max(samples - 1, 0));
    const to = clamp(Math.ceil((start + span) / step) + 1, 0, Math.max(samples - 1, 0));
    channels.forEach((channel, index) => {
      ctx.strokeStyle = channel.color;
      ctx.lineWidth = 1.5;
      ctx.beginPath();
      let open = false;
      for (let i = from; i <= to; i++) {
        const value = channel.samples[i];
        if (!Number.isFinite(value)) {
          open = false;
          continue;
        }
        const point = [x(i * step), y(value)];
        if (open) ctx.lineTo(point[0], point[1]);
        else ctx.moveTo(point[0], point[1]);
        open = true;
      }
      ctx.stroke();
      if (channel.label) {
        ctx.fillStyle = channel.color;
        ctx.textAlign = "left";
        ctx.textBaseline = "top";
        ctx.fillText(channel.label, px + 6, py + 4 + index * 14);
      }
    });

    /* The trigger, and the cursors with their dt. */
    if (trigger !== null) {
      ctx.strokeStyle = TRIGGER_COLOR;
      ctx.setLineDash([5, 3]);
      ctx.beginPath();
      ctx.moveTo(x(trigger * step), py);
      ctx.lineTo(x(trigger * step), py + ph);
      ctx.stroke();
      ctx.setLineDash([]);
    }
    if (cursors !== null) {
      ctx.strokeStyle = CURSOR_COLOR;
      ctx.setLineDash([3, 3]);
      for (const index of [cursors.a, cursors.b]) {
        ctx.beginPath();
        ctx.moveTo(x(index * step), py);
        ctx.lineTo(x(index * step), py + ph);
        ctx.stroke();
      }
      ctx.setLineDash([]);
      const dt = (cursors.b - cursors.a) * step;
      ctx.fillStyle = CURSOR_COLOR;
      ctx.textAlign = "left";
      ctx.textBaseline = "top";
      ctx.fillText(`Δ ${formatTime(Math.abs(dt))}`, px + 6, py + ph - 16);
    }
  }

  function destroy() {
    destroyed = true;
    channels = [];
    cursors = null;
    trigger = null;
    samples = 0;
    total = 0;
    start = 0;
    span = 0;
  }

  return { setData, zoom, pan, setCursors, render, destroy };
}
