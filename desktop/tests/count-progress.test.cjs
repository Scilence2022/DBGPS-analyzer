const { test } = require("node:test");
const assert = require("node:assert/strict");
const { LineSplitter, describeCountProgress, formatReadCount, isHeartbeatLine, parseCountProgress } = require("../dist/count-progress.js");
const { AnalyzerQueryQueue } = require("../dist/analyzer-queue.js");

test("the C tools' counting lines parse into progress", () => {
  assert.deepEqual(parseCountProgress("Counting NGS file 2 ......"), { file: 2, reads: 0, done: false });
  assert.deepEqual(parseCountProgress("Counting NGS file 2: 12582912 reads so far"), { file: 2, reads: 12582912, done: false });
  assert.deepEqual(parseCountProgress("Counted NGS file 2: 400 reads, 40000 bases\r"), { file: 2, reads: 400, bases: 40000, done: true });
  assert.equal(parseCountProgress("Estimating Sm Kn Kd values ..."), null);
  assert.equal(isHeartbeatLine("Counting NGS file 1: 5 reads so far"), true);
  assert.equal(isHeartbeatLine("Counted NGS file 1: 5 reads, 9 bases"), false);
});

test("progress is described compactly", () => {
  assert.equal(formatReadCount(950), "950");
  assert.equal(formatReadCount(12_345), "12.3 k");
  assert.equal(formatReadCount(12_582_912), "12.6 M");
  assert.equal(formatReadCount(2_500_000_000), "2.50 G");
  assert.equal(describeCountProgress({ file: 1, reads: 0, done: false }, 3), "file 1 of 3 · starting");
  assert.equal(describeCountProgress({ file: 2, reads: 12_582_912, done: false }, 3), "file 2 of 3 · 12.6 M reads");
  assert.equal(describeCountProgress({ file: 4, reads: 10, done: true }, 3), "file 4 · 10 reads counted");
});

test("stderr chunks are split into whole lines", () => {
  const lines = new LineSplitter();
  assert.deepEqual(lines.push("Counting NGS fi"), []);
  assert.deepEqual(lines.push("le 1 ......\r\nCounted NGS file 1: 3 reads, 9 bases\nEst"), ["Counting NGS file 1 ......", "Counted NGS file 1: 3 reads, 9 bases"]);
  assert.deepEqual(lines.flush(), ["Est"]);
  assert.deepEqual(lines.flush(), []);
});

test("an idle request survives as long as progress arrives, and only then times out", async () => {
  const realSetTimeout = global.setTimeout;
  const timers = [];
  global.setTimeout = (callback, ms) => { const timer = { callback, ms, cleared: false }; timers.push(timer); return timer; };
  const realClear = global.clearTimeout;
  global.clearTimeout = (timer) => { if (timer) timer.cleared = true; };
  try {
    const stops = [];
    const queue = new AnalyzerQueryQueue((error) => stops.push(error.message));
    const counted = queue.enqueue((done) => done(), 1000, undefined, { idle: true });
    const behind = queue.enqueue((done) => done(), 1000);
    assert.equal(queue.touch(), true);
    assert.equal(queue.touch(), true);
    assert.equal(timers[0].cleared, true, "progress restarts the head request's limit");
    assert.equal(timers.filter((timer) => !timer.cleared).length, 2, "one live limit per request");
    queue.complete({ type: "summary" });
    assert.deepEqual(await counted, { type: "summary" });
    assert.equal(queue.touch(), false, "a fixed-limit request is not extended by progress");
    timers.filter((timer) => !timer.cleared).at(-1).callback();
    await assert.rejects(behind, /timed out/);
    assert.equal(stops.length, 1);
  } finally {
    global.setTimeout = realSetTimeout;
    global.clearTimeout = realClear;
  }
});
