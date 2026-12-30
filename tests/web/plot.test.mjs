// SPDX-License-Identifier: Apache-2.0
/* The capture plot, headlessly against a stub canvas: the sample-to-x math, the
 * zoom clamps and the cursors' dt. Stage 3 drives it from real captures. */
import assert from "node:assert/strict";
import test from "node:test";

import { createPlot } from "../../components/app_web/web/plot.js";

/* Records every drawn call and answers every method with nothing. */
function stubCanvas({ width = 640, height = 320 } = {}) {
  const calls = [];
  const context = new Proxy({}, {
    get(target, name) {
      if (typeof name === "symbol") return undefined;
      if (!(name in target)) target[name] = (...args) => { calls.push({ name, args }); };
      return target[name];
    },
    set(target, name, value) {
      target[name] = value;
      return true;
    },
  });
  const canvas = {
    width,
    height,
    getContext: (type) => (type === "2d" ? context : null),
    addEventListener() {},
    removeEventListener() {},
  };
  return { canvas, context, calls };
}

const wave = (n, phase = 0) => Array.from({ length: n }, (_, i) => Math.sin((i + phase) / 3));

test("setData with 2 channels and a rate computes the per-sample x step", () => {
  const { canvas } = stubCanvas();
  const views = [];
  const plot = createPlot(canvas, { onView: (view) => views.push(view) });
  plot.setData([
    { label: "ch1", samples: wave(5) },
    { label: "ch2", samples: wave(4) },
  ], 1000, 2);
  const view = views.at(-1);
  assert.equal(view.step, 0.001, "one sample per millisecond");
  assert.equal(view.samples, 5, "the longest channel sets the window");
  assert.equal(view.start, 0);
  assert.ok(Math.abs(view.end - 0.004) < 1e-9, "the window spans the samples");
  assert.ok(Math.abs(view.span - 0.004) < 1e-9);
  assert.ok(views.length >= 1);
});

test("zoom clamps the span to the smallest and the full window", () => {
  const { canvas } = stubCanvas();
  const views = [];
  const plot = createPlot(canvas, { onView: (view) => views.push(view) });
  plot.setData([{ samples: wave(100) }], 1000, -1);
  const full = views.at(-1).span; /* 99 samples at 1 kHz. */
  assert.ok(Math.abs(full - 0.099) < 1e-9);

  plot.zoom(1e-9);
  const floor = views.at(-1).span;
  assert.ok(floor > 0 && floor < full, "clamped to a smallest window, not to nothing");
  plot.zoom(0.25);
  assert.equal(views.at(-1).span, floor, "still at the floor");
  plot.zoom(1e9);
  assert.ok(Math.abs(views.at(-1).span - full) < 1e-9, "clamped to the full window");
  plot.zoom(1e-6);
  assert.ok(Math.abs(views.at(-1).span - floor) < 1e-9, "and back to the floor");
  /* Inside the limits it scales the span by the factor, around the window's centre. */
  plot.zoom(1e9); /* back to the full window */
  const span = views.at(-1).span;
  const centre = views.at(-1).start + span / 2;
  plot.zoom(0.5);
  assert.ok(Math.abs(views.at(-1).span - span / 2) < 1e-12);
  assert.ok(Math.abs(views.at(-1).start + views.at(-1).span / 2 - centre) < 1e-9,
    "the centre stays put");
});

test("pan moves the window and keeps it inside the data", () => {
  const { canvas } = stubCanvas();
  const views = [];
  const plot = createPlot(canvas, { onView: (view) => views.push(view) });
  plot.setData([{ samples: wave(100) }], 1000, -1);
  plot.zoom(0.5); /* half the window, so panning has room */
  const { span } = views.at(-1);
  plot.pan(-1000);
  assert.equal(views.at(-1).start, 0, "clamped at the left edge");
  plot.pan(1e9);
  const end = views.at(-1);
  assert.ok(Math.abs(end.end - 0.099) < 1e-9, "clamped at the right edge");
  assert.ok(Math.abs(end.span - span) < 1e-12, "the span survives the pan");
  plot.pan(-0.02);
  assert.ok(views.at(-1).start > 0 && views.at(-1).start < 0.099 - span);
});

test("cursors report dt from the sample indices", () => {
  const { canvas } = stubCanvas();
  const cursors = [];
  const plot = createPlot(canvas, { onCursors: (pair) => cursors.push(pair) });
  plot.setData([{ samples: wave(100) }], 1000, -1);
  plot.setCursors(10, 40);
  assert.equal(cursors.at(-1).a, 10);
  assert.equal(cursors.at(-1).b, 40);
  assert.ok(Math.abs(cursors.at(-1).dt - 0.03) < 1e-12, "30 samples at 1 kHz");
  plot.setCursors(40, 10);
  assert.ok(Math.abs(cursors.at(-1).dt + 0.03) < 1e-12, "the sign follows the order");
  plot.setCursors(-5, 1000);
  assert.equal(cursors.at(-1).a, 0, "clamped to the samples");
  assert.equal(cursors.at(-1).b, 99);
  assert.ok(Math.abs(cursors.at(-1).dt - 0.099) < 1e-12);
  plot.setCursors(50, 50);
  assert.equal(cursors.at(-1).dt, 0);
});

test("render draws to the canvas, and destroy stops the plot", () => {
  const { canvas, calls } = stubCanvas();
  const plot = createPlot(canvas, {});
  plot.setData([{ label: "ch1", samples: wave(50) }, { label: "ch2", samples: wave(50) }], 1000, 7);
  assert.ok(calls.length > 0, "setData draws at once");
  const drawn = calls.length;
  plot.render();
  assert.ok(calls.length > drawn, "render draws again");
  plot.destroy();
  const after = calls.length;
  plot.destroy(); /* twice is fine */
  plot.render();
  plot.setData([{ samples: wave(3) }], 100, 0);
  plot.zoom(0.5);
  plot.pan(1);
  plot.setCursors(0, 2);
  assert.equal(calls.length, after, "a destroyed plot neither draws nor reports");
});

test("setData rejects a rate that is not positive", () => {
  const { canvas } = stubCanvas();
  const plot = createPlot(canvas, {});
  for (const rate of [0, -1, Number.NaN, "1000", undefined]) {
    assert.throws(() => plot.setData([{ samples: [1] }], rate, -1), RangeError);
  }
});

test("empty channels draw nothing and report an empty window", () => {
  const { canvas } = stubCanvas();
  const views = [];
  const plot = createPlot(canvas, { onView: (view) => views.push(view) });
  plot.setData([], 1000, -1);
  assert.equal(views.at(-1).samples, 0);
  plot.setCursors(0, 5); /* Without data there is no dt to report. */
  assert.doesNotThrow(() => plot.render());
});

test("the trigger line lands at the triggered sample, clamped into the window", () => {
  const { canvas, calls } = stubCanvas();
  const plot = createPlot(canvas, {});
  /* The first horizontal grid line spans the plot area, so it gives px and pw. */
  const plotArea = () => {
    const move = calls.find(({ name }) => name === "moveTo");
    const line = calls.find(({ name }) => name === "lineTo");
    return { px: move.args[0], pw: line.args[0] - move.args[0] };
  };
  /* The trigger is the dashed [5, 3] line; its moveTo carries the x. */
  const triggerX = () => {
    const dash = calls.findIndex(({ name, args }) => name === "setLineDash" && String(args[0]) === "5,3");
    if (dash < 0) return null;
    const move = calls.slice(dash + 1).find(({ name }) => name === "moveTo");
    return move?.args[0] ?? null;
  };

  /* Ten samples at 1 kHz: the full window is nine steps, sample 5 sits at 5/9. */
  plot.setData([{ samples: wave(10) }], 1000, 5);
  const { px, pw } = plotArea();
  assert.ok(Math.abs(triggerX() - (px + (5 / 9) * pw)) < 1e-6,
    "the line sits at sample 5 of the window");

  calls.length = 0;
  plot.setData([{ samples: wave(10) }], 1000, 99);
  const wide = plotArea();
  assert.ok(Math.abs(triggerX() - (wide.px + wide.pw)) < 1e-6, "clamped to the last sample");

  calls.length = 0;
  plot.setData([{ samples: wave(10) }], 1000, undefined);
  assert.equal(triggerX(), null, "no trigger index, no trigger line");
});
