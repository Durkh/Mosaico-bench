// SPDX-License-Identifier: Apache-2.0
import assert from "node:assert/strict";
import test from "node:test";

import { Sender } from "../../components/app_web/web/sender.js";

const RETRY_MS = 50;
const bytes = (text) => new TextEncoder().encode(text);

/* A UART that records what it accepts. Timers run only when told to. */
function setUp({ accept = true } = {}) {
  const sent = [];
  const timers = [];
  const failures = [];
  const cancelled = [];
  const sender = new Sender(
    (chunk) => {
      if (accept) sent.push(Uint8Array.from(chunk));
      return accept;
    },
    (callback, delay) => timers.push({ callback, delay }),
    { onFailed: (unsent) => failures.push(unsent), onCancelled: (unsent) => cancelled.push(unsent) },
  );
  return { sender, sent, timers, failures, cancelled };
}

test("20000 bytes arrive unchanged with every third reply busy, one chunk at a time", () => {
  const input = Uint8Array.from({ length: 20000 }, (_, i) => (i * 7) % 256);
  const { sender, sent, timers } = setUp();
  const accepted = [];
  sender.push(input);
  let answered = 0;
  while (sender.pending > 0) {
    assert.equal(sent.length, answered + 1, "exactly one unanswered chunk");
    const chunk = sent[answered];
    assert.ok(chunk.length >= 1 && chunk.length <= 512);
    answered++;
    if (answered % 3 === 0) {
      sender.onReply({ t: "busy" });
      assert.equal(sent.length, answered, "nothing is sent before the retry time");
      assert.equal(sender.waiting, true);
      const { callback, delay } = timers.shift();
      assert.equal(delay, RETRY_MS);
      callback();
    } else {
      accepted.push(...chunk);
      sender.onReply({ t: "sent", n: chunk.length });
    }
  }
  assert.deepEqual(Uint8Array.from(accepted), input);
});

test("busy is retried without limit", () => {
  const { sender, sent, timers } = setUp();
  sender.push(bytes("x"));
  for (let i = 0; i < 1000; i++) {
    sender.onReply({ t: "busy" });
    timers.shift().callback();
  }
  assert.equal(sent.length, 1001);
  assert.equal(sender.pending, 1);
});

test("small pushes made while waiting share one chunk", () => {
  const { sender, sent } = setUp();
  sender.push(bytes("a"));
  sender.push(bytes("b"));
  sender.push(bytes("c"));
  sender.onReply({ t: "sent", n: 1 });
  assert.deepEqual(sent.map((chunk) => new TextDecoder().decode(chunk)), ["a", "bc"]);
});

test("reset drops everything and nothing is sent afterwards", () => {
  const { sender, sent, timers } = setUp();
  sender.push(new Uint8Array(2000));
  sender.onReply({ t: "busy" });
  assert.equal(sender.reset(), 2000);
  assert.equal(sender.pending, 0);
  timers.forEach(({ callback }) => callback());
  sender.onReply({ t: "sent", n: 512 });
  assert.equal(sent.length, 1);
});

test("a retry left over from before a reset does not resend a new chunk", () => {
  const { sender, sent, timers } = setUp();
  sender.push(bytes("old"));
  sender.onReply({ t: "busy" });
  sender.reset();
  sender.push(bytes("new"));
  timers.shift().callback();
  assert.equal(sent.length, 2);
});

test("errors with op and bad_settings do not answer a chunk", () => {
  const { sender, sent, failures } = setUp();
  sender.push(new Uint8Array(600));
  sender.onReply({ t: "error", code: "uart", op: "set" });
  sender.onReply({ t: "error", code: "uart", op: "break" });
  sender.onReply({ t: "error", code: "bad_settings" });
  sender.onReply({ t: "status" });
  assert.equal(sent.length, 1);
  assert.equal(sender.pending, 600);
  assert.deepEqual(failures, []);
  sender.onReply({ t: "sent", n: 512 });
  assert.equal(sent.length, 2);
});

test("an error for a chunk drops it and the rest, and reports how much", () => {
  const { sender, sent, failures } = setUp();
  sender.push(new Uint8Array(1500));
  sender.onReply({ t: "sent", n: 512 });
  sender.onReply({ t: "error", code: "uart" });
  assert.deepEqual(failures, [988]);
  assert.equal(sender.pending, 0);
  sender.push(bytes("next"));
  assert.equal(sent.length, 3);
});

test("cancel still waits for the reply that is due, and does not retry", () => {
  const { sender, sent, timers, cancelled } = setUp();
  sender.push(new Uint8Array(1500));
  sender.cancel();
  assert.deepEqual(cancelled, [], "the fate of the chunk on its way is not known yet");
  sender.push(bytes("\x03"));
  assert.equal(sent.length, 1, "never two chunks in flight");
  sender.onReply({ t: "busy" });
  assert.equal(timers.length, 0);
  assert.deepEqual(cancelled, [1500]);
  assert.deepEqual([...sent[1]], [3]);
  sender.onReply({ t: "sent", n: 1 });
  assert.equal(sender.pending, 0);
});

test("cancel does not count a chunk that was still sent", () => {
  const { sender, sent, cancelled } = setUp();
  sender.push(new Uint8Array(1500));
  sender.cancel();
  sender.onReply({ t: "sent", n: 512 });
  assert.deepEqual(cancelled, [988]);
  assert.equal(sent.length, 1);
});

test("a connection lost after cancel counts everything that may be missing", () => {
  const { sender, cancelled } = setUp();
  sender.push(new Uint8Array(1500));
  sender.cancel();
  assert.equal(sender.reset(), 1500);
  assert.deepEqual(cancelled, []);
});

test("cancel during a retry wait drops that chunk too", () => {
  const { sender, sent, timers, cancelled } = setUp();
  sender.push(new Uint8Array(1500));
  sender.onReply({ t: "busy" });
  sender.cancel();
  assert.deepEqual(cancelled, [1500]);
  timers.shift().callback();
  assert.equal(sent.length, 1);
  sender.push(bytes("a"));
  assert.equal(sent.length, 2);
});

test("a chunk that cannot be handed over is reported, not kept", () => {
  const { sender, failures } = setUp({ accept: false });
  sender.push(bytes("lost"));
  assert.deepEqual(failures, [4]);
  assert.equal(sender.pending, 0);
});
