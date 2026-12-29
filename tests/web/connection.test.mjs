// SPDX-License-Identifier: Apache-2.0
import assert from "node:assert/strict";
import test from "node:test";

import { Connection } from "../../components/app_web/web/connection.js";

const BOOT_A = "a".repeat(16);
const BOOT_B = "b".repeat(16);
const settle = () => new Promise((resolve) => setImmediate(resolve));

function entry(next, text = "x") {
  const data = new TextEncoder().encode(text);
  const frame = new DataView(new ArrayBuffer(20 + data.length));
  frame.setUint8(0, 1);
  frame.setUint8(1, 1);
  frame.setBigUint64(4, BigInt(next), true);
  new Uint8Array(frame.buffer, 20).set(data);
  return frame.buffer;
}

/* A capture wire frame: type 3, the u16 LE sequence, then the payload bytes. */
function captureFrame(seq, payload) {
  const frame = new DataView(new ArrayBuffer(3 + payload.length));
  frame.setUint8(0, 3);
  frame.setUint16(1, seq, true);
  new Uint8Array(frame.buffer, 3).set(payload);
  return frame.buffer;
}

/* A device with scripted answers, and timers that run only when told to. */
function setUp({ session = 204, login = 204, onCapture } = {}) {
  const device = { session, login, sockets: [], timers: [], states: [], entries: [], messages: [], posts: [] };
  class FakeSocket {
    constructor(url) {
      this.url = url;
      this.sent = [];
      this.closed = false;
      device.sockets.push(this);
    }
    send(data) { this.sent.push(data); }
    close() { this.closed = true; }
    /* From the device: */
    open() { this.onopen?.({}); }
    text(message) { this.onmessage?.({ data: JSON.stringify(message) }); }
    binary(data) { this.onmessage?.({ data }); }
    drop() { this.onclose?.({}); }
    hello(boot, resumed, head = 0) { this.open(); this.text({ t: "hello", boot, resumed, head }); }
  }
  device.connection = new Connection({
    WebSocketImpl: FakeSocket,
    fetchImpl: async (path, options = {}) => {
      if (device.session === "unreachable") throw new TypeError("network");
      if (path === "/api/login") {
        device.posts.push(options.body);
        return { status: device.login, headers: new Map([["Retry-After", "30"]]) };
      }
      return { status: device.session };
    },
    setTimeoutImpl: (callback, delay) => device.timers.push({ callback, delay }),
    onEntry: (item, live) => device.entries.push({ ...item, live }),
    onMessage: (message) => device.messages.push(message),
    onState: (state) => device.states.push(state),
    onCapture,
  });
  /* Runs the retry, not the timers that watch for silence. */
  device.retry = async () => {
    const index = device.timers.findIndex(({ delay }) => delay !== 5000 || device.expectLongRetry);
    const [timer] = device.timers.splice(index, 1);
    timer.callback();
    await settle();
    return timer.delay;
  };
  device.socket = () => device.sockets.at(-1);
  return device;
}

async function connected(options) {
  const device = setUp(options);
  device.connection.start();
  await settle();
  device.socket().hello(BOOT_A, false, options?.head);
  return device;
}

test("opens with an empty boot and cursor 0", async () => {
  const device = await connected();
  assert.deepEqual(JSON.parse(device.socket().sent[0]), { t: "open", proto: 2, boot: "", cursor: 0 });
  assert.deepEqual(device.states, ["connecting", "open"]);
});

test("reopens after a drop with the last boot and cursor", async () => {
  const device = await connected();
  device.socket().binary(entry(100));
  device.socket().binary(entry(250));
  device.socket().drop();
  assert.equal(device.states.at(-1), "lost");
  await device.retry();
  device.socket().hello(BOOT_A, true);
  assert.deepEqual(JSON.parse(device.socket().sent[0]), { t: "open", proto: 2, boot: BOOT_A, cursor: 250 });
  assert.equal(device.states.at(-1), "open");
});

test("nothing typed while lost is sent, then or later", async () => {
  const device = await connected();
  device.socket().drop();
  assert.equal(device.connection.send(Uint8Array.of(1)), false);
  assert.equal(device.connection.command({ t: "break" }), false);
  await device.retry();
  assert.equal(device.connection.send(Uint8Array.of(1)), false, "not before hello");
  device.socket().hello(BOOT_A, true);
  assert.equal(device.socket().sent.length, 1, "only the open message");
  assert.equal(device.connection.send(Uint8Array.of(2)), true);
  assert.deepEqual([...device.socket().sent[1]], [2]);
});

test("waits 0.5, 1, 2, 4 and then 5 seconds, and starts over after a success", async () => {
  const device = await connected();
  device.session = "unreachable";
  device.socket().drop();
  const delays = [];
  for (let i = 0; i < 4; i++) delays.push(await device.retry());
  assert.deepEqual(delays, [500, 1000, 2000, 4000]);
  device.timers = device.timers.slice(-1);
  assert.equal(device.timers[0].delay, 5000);
  device.expectLongRetry = true;
  device.session = 204;
  await device.retry();
  device.expectLongRetry = false;
  device.socket().hello(BOOT_A, true);
  device.socket().drop();
  assert.equal(await device.retry(), 500);
});

test("asks for the PIN after a device restart, then starts at 0", async () => {
  const device = await connected();
  device.socket().binary(entry(100));
  device.session = 401;
  device.socket().drop();
  await device.retry();
  assert.equal(device.states.at(-1), "login");
  assert.equal(device.sockets.length, 1);

  device.session = 204;
  assert.deepEqual(await device.connection.login("000042"), { result: "ok" });
  assert.equal(device.posts[0], '{"pin":"000042"}');
  await settle();
  device.socket().hello(BOOT_B, false);
  assert.equal(device.states.at(-1), "open");
  assert.deepEqual(device.messages.at(-1), { t: "hello", boot: BOOT_B, resumed: false, head: 0, restarted: true });

  device.socket().drop();
  await device.retry();
  assert.deepEqual(JSON.parse(openMessage(device)), { t: "open", proto: 2, boot: BOOT_B, cursor: 0 });
});

function openMessage(device) {
  device.socket().open();
  return device.socket().sent[0];
}

test("the first hello is not a restart", async () => {
  const device = await connected();
  assert.equal(device.messages[0].restarted, false);
});

test("the protocol follows the hello: 2 when announced, 1 when absent", async () => {
  const device = setUp();
  device.connection.start();
  await settle();
  assert.equal(device.connection.proto, 1, "conservative before any hello");
  device.socket().open();
  device.socket().text({ t: "hello", boot: BOOT_A, proto: 2, resumed: false, head: 0 });
  assert.equal(device.connection.proto, 2, "the device announced the tool channels");
  device.socket().drop();
  await device.retry();
  assert.equal(device.connection.proto, 1, "a new socket knows nothing yet");
  device.socket().hello(BOOT_A, true); /* No proto: a version-1 device. */
  assert.equal(device.connection.proto, 1, "and the hello keeps it there");
});

test("reports why a login failed", async () => {
  const device = setUp({ session: 401 });
  device.connection.start();
  await settle();
  assert.deepEqual(device.states, ["connecting", "login"]);
  device.login = 403;
  assert.deepEqual(await device.connection.login("111111"), { result: "wrong" });
  device.login = 429;
  assert.deepEqual(await device.connection.login("111111"), { result: "locked", seconds: 30 });
  device.session = "unreachable";
  assert.deepEqual(await device.connection.login("111111"), { result: "unreachable" });
  assert.equal(device.sockets.length, 0);
});

test("a silent connection counts as lost", async () => {
  const device = await connected();
  const watch = () => device.timers.splice(device.timers.findIndex(({ delay }) => delay === 5000), 1)[0].callback();
  watch(); /* The hello was heard. */
  device.socket().text({ t: "status" });
  watch();
  assert.equal(device.states.at(-1), "open");
  const silent = device.socket();
  watch();
  assert.equal(device.states.at(-1), "lost");
  assert.equal(silent.closed, true);
  silent.binary(entry(999));
  assert.equal(device.entries.length, 0, "a given up socket is not listened to");
});

test("replay starts over at 0 without calling it a restart", async () => {
  const device = await connected();
  device.socket().binary(entry(100));
  const old = device.socket();
  device.connection.replay();
  await settle();
  assert.equal(old.closed, true);
  assert.deepEqual(JSON.parse(openMessage(device)), { t: "open", proto: 2, boot: BOOT_A, cursor: 0 });
  device.socket().text({ t: "hello", boot: BOOT_A, resumed: true, head: 100 });
  assert.equal(device.messages.at(-1).restarted, false);
});

test("entries up to the head of hello are history, later ones are live", async () => {
  const device = await connected({ head: 200 });
  assert.equal(device.connection.replaying, true);
  device.socket().binary(entry(100));
  device.socket().binary(entry(200));
  assert.equal(device.connection.replaying, false);
  device.socket().binary(entry(201));
  assert.deepEqual(device.entries.map(({ live }) => live), [false, false, true]);
});

test("without history, live starts at once", async () => {
  const device = await connected({ head: 0 });
  assert.equal(device.connection.replaying, false);
  device.socket().binary(entry(30));
  assert.equal(device.entries.at(-1).live, true);

  device.socket().drop();
  assert.equal(device.connection.replaying, true, "unknown while there is no connection");
  await device.retry();
  device.socket().hello(BOOT_A, true, 30);
  assert.equal(device.connection.replaying, false, "resumed where the record ends");
});

test("what was missed is history after resuming", async () => {
  const device = await connected();
  device.socket().binary(entry(100));
  device.socket().drop();
  await device.retry();
  device.socket().hello(BOOT_A, true, 300);
  device.socket().binary(entry(300));
  device.socket().binary(entry(400));
  assert.deepEqual(device.entries.map(({ live }) => live), [true, false, true]);
});

test("after a clear during replay the next entry is live", async () => {
  const device = await connected({ head: 5000 });
  device.socket().binary(entry(100));
  device.socket().binary(entry(5035)); /* The clear moved on from 5000. */
  assert.deepEqual(device.entries.map(({ live }) => live), [false, true]);
  assert.equal(device.connection.replaying, false);
});

test("replay reads everything up to the new head as history", async () => {
  const device = await connected();
  device.socket().binary(entry(100));
  device.connection.replay();
  assert.equal(device.connection.replaying, true);
  await settle();
  device.socket().hello(BOOT_A, true, 150);
  device.socket().binary(entry(100));
  device.socket().binary(entry(150));
  device.socket().binary(entry(160));
  assert.deepEqual(device.entries.map(({ live }) => live), [true, false, false, true]);
});

test("a malformed entry counts as a lost connection, with a growing delay", async () => {
  const device = await connected({ head: 100 });
  device.socket().binary(entry(100));
  const delays = [];
  for (let i = 0; i < 3; i++) {
    const broken = device.socket();
    assert.doesNotThrow(() => broken.binary(new ArrayBuffer(3)));
    assert.equal(device.states.at(-1), "lost");
    assert.equal(broken.closed, true);
    assert.deepEqual(device.messages.at(-1), { t: "error", code: "bad_data" });
    delays.push(await device.retry());
    device.socket().hello(BOOT_A, true, 200);
    assert.deepEqual(JSON.parse(device.socket().sent[0]), { t: "open", proto: 2, boot: BOOT_A, cursor: 100 });
  }
  assert.deepEqual(delays, [500, 1000, 2000]);
  device.socket().binary(entry(200));
  device.socket().drop();
  assert.equal(await device.retry(), 500, "good data starts over");
});

test("malformed text counts as a lost connection too", async () => {
  const device = await connected();
  device.socket().binary("{");
  assert.equal(device.states.at(-1), "lost");
  await device.retry();
  device.socket().hello(BOOT_A, true);
  device.socket().binary("null");
  assert.equal(device.states.at(-1), "lost");
});

test("capture chunks reach the capture sink, not the record or the messages", async () => {
  const chunks = [];
  const device = await connected({ onCapture: (chunk) => chunks.push(chunk) });
  device.socket().binary(captureFrame(0, new Uint8Array([1, 2, 3, 4])));
  device.socket().binary(captureFrame(1, new Uint8Array([5, 6])));
  assert.deepEqual(chunks, [
    { seq: 0, payload: new Uint8Array([1, 2, 3, 4]) },
    { seq: 1, payload: new Uint8Array([5, 6]) },
  ]);
  assert.equal(device.states.at(-1), "open", "the connection stays up");
  assert.deepEqual(device.messages.filter((m) => m.t === "error"), [], "no error surfaces");
  assert.deepEqual(device.entries, [], "a capture chunk is not a record entry");
  /* The cursor moves only for record entries, so a capture never disturbs the resume. */
  device.socket().drop();
  await device.retry();
  device.socket().hello(BOOT_A, true);
  assert.deepEqual(JSON.parse(device.socket().sent[0]), { t: "open", proto: 2, boot: BOOT_A, cursor: 0 });
});

test("without a capture sink a capture chunk counts as bad data", async () => {
  const device = await connected();
  device.socket().binary(captureFrame(0, new Uint8Array([1])));
  assert.equal(device.states.at(-1), "lost", "the connection drops");
  assert.equal(device.socket().closed, true);
  assert.deepEqual(device.messages.at(-1), { t: "error", code: "bad_data" });
});
