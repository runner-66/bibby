/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 runner-66
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

// Runs bibby-processor.js and bibby_worklet.wasm in Node and measures the audio that comes out.
// BIBBY_WASM overrides where the module is.

import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { test } from "node:test";
import { runInThisContext } from "node:vm";

const RATE = 44100;
const START = 8 * RATE;
const wasm = readFileSync(process.env.BIBBY_WASM ?? new URL("../../build-wasm/bibby_worklet.wasm", import.meta.url));

// The few things an AudioWorkletGlobalScope provides
let Processor;
Object.assign(globalThis, {
  sampleRate: RATE,
  currentTime: 0,
  AudioWorkletProcessor: class {
    // What the processor posted, copied because it reuses its state message
    messages = [];
    port = { postMessage: (message) => this.messages.push(structuredClone(message)) };
  },
  registerProcessor: (name, processor) => (Processor = processor),
});
runInThisContext(readFileSync(new URL("../bibby-processor.js", import.meta.url), "utf8"));

const tone = (rate = RATE) => Float32Array.from({ length: 20 * rate }, (_, i) => 0.5 * Math.sin((2 * Math.PI * 440 * i) / rate));

function create(processorOptions = { wasm }) {
  const processor = new Processor({ processorOptions });
  const send = (message) => processor.port.onmessage({ data: message });
  return { processor, send };
}

function start(settings = {}, channels = 2, { rate = RATE, processorOptions } = {}) {
  const { processor, send } = create(processorOptions);
  send({ type: "load", channels: Array.from({ length: channels }, () => tone(rate)), rate });
  send({ type: "settings", settings: { gain: 1, ...settings } });
  send({ type: "seek", position: (START / RATE) * rate });
  return { processor, send };
}

// Renders like the audio thread, moving currentTime on by a quantum each time. Returns the first output channel,
// or every channel with `all`.
function render(processor, seconds, { all = false, outputs = 2 } = {}) {
  const out = Array.from({ length: outputs }, () => []);
  const block = Array.from({ length: outputs }, () => new Float32Array(128));
  for (let n = 0; n < (seconds * RATE) / 128; n++) {
    for (const channel of block) channel.fill(0);
    processor.process([], [block]);
    globalThis.currentTime += 128 / RATE;
    block.forEach((channel, c) => out[c].push(...channel));
  }
  return all ? out : out[0];
}

// Counts the sources the processor makes. The allocator hands a freed block straight back, so a pointer that stays
// the same proves nothing.
function countCreates(processor) {
  const counter = { creates: 0 };
  const create = processor.wasm.web_create;
  processor.wasm = {
    ...processor.wasm,
    web_create: (...args) => {
      counter.creates++;
      return create(...args);
    },
  };
  return counter;
}

const sent = (processor, type) => processor.messages.filter((message) => message.type === type);

// Frequency from rising zero crossings, and RMS, over the second half
function measure(samples) {
  const half = samples.slice(samples.length / 2);
  const crossings = [];
  for (let i = 1; i < half.length; i++) {
    if (half[i - 1] < 0 && half[i] >= 0) crossings.push(i - 1 - half[i - 1] / (half[i] - half[i - 1]));
  }
  const rms = Math.sqrt(half.reduce((sum, v) => sum + v * v, 0) / half.length);
  const hz = crossings.length > 1 ? ((crossings.length - 1) * RATE) / (crossings.at(-1) - crossings[0]) : 0;
  return { hz, rms };
}

const near = (actual, expected, tolerance) =>
  assert.ok(Math.abs(actual - expected) <= tolerance, `${actual} is not within ${tolerance} of ${expected}`);
// Where the sound is. With the pitch lock on, the playhead (position) runs a latency ahead of it while it moves.
const heardAt = (processor) => processor.heard();

const cases = [
  { name: "unchanged", settings: {}, hz: 440, moved: 2 },
  { name: "half speed keeps the pitch", settings: { speed: 0.5 }, hz: 440, moved: 1 },
  { name: "speed moves the pitch without pitch lock", settings: { speed: 1.5, pitchLock: false }, hz: 660, moved: 3 },
  { name: "reverse", settings: { speed: -1 }, hz: 440, moved: -2 },
  { name: "octave up", settings: { pitch: 12 }, hz: 880, moved: 2 },
  { name: "mono, octave down", settings: { pitch: -12 }, channels: 1, hz: 220, moved: 2 },
];

for (const { name, settings, channels, hz, moved } of cases) {
  test(name, () => {
    const { processor, send } = start(settings, channels);
    send({ type: "play" });
    const result = measure(render(processor, 2));
    near(result.hz, hz, 1);
    near(result.rms, 0.354, 0.02);
    near((heardAt(processor) - START) / RATE, moved, 0.05);
  });
}

test("pause goes silent", () => {
  const { processor, send } = start();
  send({ type: "play" });
  render(processor, 0.5);
  send({ type: "pause" });
  render(processor, 0.1);
  assert.ok(render(processor, 0.5).every((v) => v === 0));
});

// The fade after a pause still renders: a seek made at once would play on from there and, with the pitch lock on, start
// a latency ahead, so the position would rest past where it was sent
test("a seek just after a pause rests where it was sent, and play goes on from there", () => {
  const { processor, send } = start();
  send({ type: "play" });
  render(processor, 0.5);
  send({ type: "pause" });
  send({ type: "seek", position: 6 * RATE });
  render(processor, 0.002);
  assert.equal(heardAt(processor), 6 * RATE);
  render(processor, 0.5);
  assert.equal(processor.position, 6 * RATE);
  assert.equal(heardAt(processor), 6 * RATE);
  send({ type: "play" });
  render(processor, 0.5);
  near(heardAt(processor) / RATE, 6.5, 0.01);
});

test("scrubbing lands on the target", () => {
  const { processor, send } = start();
  send({ type: "scrub", position: 3 * RATE });
  render(processor, 2);
  near(processor.position / RATE, 3, 0.01);
});

test("loops at the end, or stops there", () => {
  for (const loop of [true, false]) {
    const { processor, send } = start({ loop });
    send({ type: "seek", position: 19.5 * RATE });
    send({ type: "play" });
    render(processor, 1);
    assert.equal(processor.playing, loop);
    if (loop) near(heardAt(processor) / RATE, 0.5, 0.05);
  }
});

// What the page sends while a pointer is down: a target, and how far (in samples) the pointer has to move
// before it counts. One pixel of the close-up is about 250 samples.
const PIXEL = 250;
const resyncs = (processor) => processor.wasm.web_stat(processor.source, 0);
const rms = (samples) => Math.sqrt(samples.reduce((sum, v) => sum + v * v, 0) / samples.length);

test("holding the scrubber still keeps the sound", () => {
  const { processor, send } = start();
  send({ type: "scrub", position: 3 * RATE, slack: 0 });
  render(processor, 2);
  const held = render(processor, 0.5);
  near(rms(held), 0.354, 0.05);
  near(processor.position / RATE, 3, 0.01);
});

test("a slow reverse drag with pointer jitter does not resync over and over", () => {
  const { processor, send } = start();
  let seed = 7;
  const noise = () => ((seed = (seed * 16807) % 2147483647) / 2147483647) * 2 - 1;
  const origin = 12 * RATE;
  send({ type: "seek", position: origin });
  const drag = (seconds, pixelsPerSecond) => {
    // Pointer events about every 8 ms. The pointer reports whole pixels, and wobbles by up to a pixel
    for (let event = 0; event < (seconds * RATE) / 384; event++) {
      const x = Math.round(-pixelsPerSecond * ((event * 384) / RATE) + noise());
      send({ type: "scrub", position: origin + x * PIXEL, slack: PIXEL });
      render(processor, 384 / RATE);
    }
  };
  drag(4, 30); // about 0.15x, backwards
  const count = resyncs(processor);
  console.log(`  ${count} resyncs in 4 s of slow reverse scrubbing`);
  assert.ok(count <= 3, `${count} resyncs`);
  assert.ok(processor.position < origin - 0.3 * RATE, "it went backwards");
});

test("letting go while playing carries on at once", () => {
  const { processor, send } = start();
  send({ type: "play" });
  render(processor, 0.2);
  send({ type: "scrub", position: 5 * RATE, slack: 0 });
  render(processor, 2);
  send({ type: "scrub", position: null });
  const first = render(processor, 128 / RATE);
  assert.ok(rms(first) > 0.28, `first block rms ${rms(first)}`);
  assert.equal(processor.playing, true);
});

test("letting go while paused goes quiet", () => {
  const { processor, send } = start();
  send({ type: "scrub", position: 5 * RATE, slack: 0 });
  render(processor, 1);
  send({ type: "scrub", position: null });
  render(processor, 0.05);
  assert.ok(render(processor, 0.1).every((v) => v === 0));
});

test("takes a compiled module instead of bytes", () => {
  const { processor, send } = start({}, 2, { processorOptions: { module: new WebAssembly.Module(wasm) } });
  send({ type: "play" });
  near(measure(render(processor, 1)).hz, 440, 1);
});

test("warms up over the first quanta, and a load cuts it short at once", () => {
  const idle = create();
  render(idle.processor, 0.1);
  assert.deepEqual(sent(idle.processor, "warm"), [{ type: "warm", finished: true }]);

  const busy = create();
  busy.send({ type: "load", channels: [tone()], id: 1 });
  assert.deepEqual(
    busy.processor.messages.map((message) => message.type),
    ["warm", "ready"],
  );
  assert.equal(sent(busy.processor, "warm")[0].finished, false);
  assert.equal(sent(busy.processor, "ready")[0].id, 1);
});

test("a track at another rate keeps its pitch and its own clock", () => {
  const half = RATE / 2;
  const { processor, send } = start({}, 2, { rate: half });
  const from = processor.position;
  send({ type: "play" });
  near(measure(render(processor, 2)).hz, 440, 1);
  near((heardAt(processor) - from) / half, 2, 0.05);
  assert.equal(sent(processor, "ready")[0].rate, half);
});

test("plays up to eight channels, a mono track on every output, and refuses more", () => {
  const { processor, send } = start({}, 4);
  send({ type: "play" });
  const [left, right] = render(processor, 0.5, { all: true });
  near(measure(left).rms, 0.354, 0.02);
  near(measure(right).rms, 0.354, 0.02);

  const mono = start({}, 1);
  mono.send({ type: "play" });
  const outputs = render(mono.processor, 0.5, { all: true, outputs: 3 });
  for (const channel of outputs) near(measure(channel).rms, 0.354, 0.02);

  const wide = create();
  wide.send({ type: "load", id: 2, channels: Array.from({ length: 9 }, () => new Float32Array(RATE)) });
  const [error] = sent(wide.processor, "error");
  assert.equal(error.id, 2);
  assert.match(error.message, /1 to 8 channels/);
});

test("a scrub with no news for scrubHold seconds lets go", () => {
  const { processor, send } = start({ scrubHold: 0.1 });
  send({ type: "scrub", position: 3 * RATE, slack: 0 });
  near(rms(render(processor, 0.08)), 0.3, 0.1);
  assert.notEqual(processor.scrubTarget, null);
  render(processor, 0.05);
  assert.equal(processor.scrubTarget, null);
  assert.ok(render(processor, 0.1).every((v) => v === 0));
});

test("tells the host when playback runs off the end", () => {
  const { processor, send } = start({ loop: false });
  send({ type: "seek", position: 19.5 * RATE });
  send({ type: "play" });
  render(processor, 1);
  const ended = sent(processor, "ended");
  assert.equal(ended.length, 1);
  // Counted like a report's, so a host can tell an end that a seek made from one it has seeked away from
  assert.equal(ended[0].handled, processor.handled);
});

test("drop frees the track and answers", () => {
  const { processor, send } = start();
  send({ type: "drop", id: 3 });
  assert.deepEqual(sent(processor, "dropped"), [{ type: "dropped", id: 3 }]);
  send({ type: "play" });
  assert.ok(render(processor, 0.1).every((v) => v === 0));
});

test("a like track reuses the source and cuts to it with nothing of the old one", () => {
  const { processor, send } = start();
  send({ type: "play" });
  render(processor, 0.5);
  const counter = countCreates(processor);
  const silence = () => new Float32Array(20 * RATE);
  send({ type: "load", channels: [silence(), silence()], position: START });
  assert.equal(counter.creates, 0);
  send({ type: "play" });
  assert.ok(render(processor, 0.2).every((v) => v === 0), "the old track was heard after the load");
});

test("a stereo track at the context rate takes over the warm-up source", () => {
  const { processor, send } = create();
  const counter = countCreates(processor);
  send({ type: "load", channels: [tone(), tone()] });
  assert.equal(counter.creates, 0);
  send({ type: "settings", settings: { gain: 1 } });
  send({ type: "seek", position: START });
  send({ type: "play" });
  near(measure(render(processor, 1)).hz, 440, 1);
});

test("reports count the messages handled, so a host can tell a report follows its seek", () => {
  const { processor, send } = start({ reportInterval: 0.01 });
  const before = processor.handled;
  send({ type: "seek", position: 2 * RATE });
  render(processor, 0.02);
  const report = sent(processor, "state").at(-1);
  assert.equal(report.handled, before + 1);
  near(report.position / RATE, 2, 0.01);
});

// A linear chirp: with the pitch lock on, the frequency coming out says which part of the track is heard
const CHIRP_FROM = 300;
const CHIRP_SLOPE = 1500; // Hz per second of track
const chirp = Float32Array.from({ length: 6 * RATE }, (_, i) => {
  const t = i / RATE;
  return 0.5 * Math.sin(2 * Math.PI * (CHIRP_FROM * t + (CHIRP_SLOPE / 2) * t * t));
});

// The track second heard at each 5 ms of `samples`, from the frequency over 512 samples; NaN where it is quiet
function heard(samples) {
  const positions = [];
  for (let centre = 256; centre + 256 < samples.length; centre += 220) {
    const window = samples.slice(centre - 256, centre + 256);
    const { hz, rms: level } = measure([...new Float32Array(512), ...window]);
    positions.push({ time: centre / RATE, track: level > 0.05 ? (hz - CHIRP_FROM) / CHIRP_SLOPE : Number.NaN });
  }
  return positions;
}

// Drags along `path` (seconds of context time to seconds of track) with a pointer message every 1/60 s, and counts
// the restarts the processor makes on its own (seeks it was not sent)
function drag(settings, path, seconds) {
  const { processor, send } = create();
  send({ type: "load", channels: [chirp, chirp] });
  send({ type: "settings", settings: { gain: 1, ...settings } });
  send({ type: "seek", position: path(0) * RATE });
  const counter = { restarts: 0 };
  const seek = processor.seek.bind(processor);
  processor.seek = (position) => {
    counter.restarts++;
    seek(position);
  };
  const out = [];
  let next = 0;
  for (let n = 0; n < (seconds * RATE) / 128; n++) {
    const time = (n * 128) / RATE;
    if (time >= next) {
      send({ type: "scrub", position: path(time) * RATE, slack: 0 });
      next += 1 / 60;
    }
    out.push(...render(processor, 128 / RATE));
  }
  return { processor, out, restarts: counter.restarts };
}

const median = (values) => values.toSorted((a, b) => a - b)[values.length >> 1];
const steady = (time) => (time < 0.2 ? 1 : Math.min(2, 1 + (time - 0.2)));

test("a steady drag is heard close to the pointer, with no restart", () => {
  const { out, restarts } = drag({}, steady, 1.6);
  const positions = heard(out);
  // How long ago the pointer was where the sound is now
  const lag = median(
    positions
      .filter(({ time, track }) => time > 0.45 && time < 1.15 && Number.isFinite(track))
      .map(({ time, track }) => time - (0.2 + track - 1)),
  );
  const onset = positions.find(({ time, track }) => time > 0.2 && track > 1.003).time - 0.203;
  console.log(`  steady drag: heard ${(1000 * lag).toFixed(0)} ms behind the pointer, starts ${(1000 * onset).toFixed(0)} ms late`);
  // Before the follower took the pointer's speed, the sound trailed by 93 ms and started 107 ms late. Now the sound
  // trails the playhead by the half frame and a little (51 ms), and the playhead trails the pointer by half a message
  // interval, so that it never runs past it.
  assert.ok(Math.abs(lag) < 0.075, `lag ${lag}`);
  assert.ok(onset < 0.09, `onset ${onset}`);
  assert.equal(restarts, 0);
});

test("a flick is heard at the pointer a latency or so after it", () => {
  const flick = (time) => (time < 0.2 ? 1 : 1.3);
  const { out } = drag({}, flick, 1);
  const at = heard(out).find(({ time, track }) => time > 0.2 && Math.abs(track - 1.3) < 0.005);
  const landed = at ? at.time - 0.2 : Infinity;
  console.log(`  flick lands after ${(1000 * landed).toFixed(0)} ms`);
  assert.ok(landed < 0.2, `${landed} s`);
});

// Drags along `path` with the pitch lock on and, after every quantum, notes the pointer, the playhead and where the
// sound is (the playhead plus the measured heard offset, web_stat 4)
function follow(path, seconds) {
  const { processor, send } = create();
  send({ type: "load", channels: [chirp, chirp] });
  send({ type: "settings", settings: { gain: 1 } });
  send({ type: "seek", position: path(0) * RATE });
  let restarts = 0;
  const seek = processor.seek.bind(processor);
  processor.seek = (position) => {
    restarts++;
    seek(position);
  };
  const trace = [];
  let next = 0;
  for (let n = 0; n < (seconds * RATE) / 128; n++) {
    const time = (n * 128) / RATE;
    if (time >= next) {
      send({ type: "scrub", position: path(time) * RATE, slack: 0 });
      next += 1 / 60;
    }
    render(processor, 128 / RATE);
    const sound = processor.position + processor.wasm.web_stat(processor.source, 4);
    trace.push({ time: time + 128 / RATE, pointer: path(time), sound: sound / RATE });
  }
  const turns = processor.wasm.web_stat(processor.source, 5);
  return { processor, trace, restarts, turns };
}

test("a drag that stops is never heard past the pointer, and rests on it", () => {
  const { processor, trace, restarts } = follow(steady, 1.8);
  // The pointer stops at 2 s of track at 1.2 s
  const past = Math.max(...trace.filter(({ time }) => time > 1.2).map(({ sound }) => sound - 2));
  const ahead = Math.max(...trace.map(({ pointer, sound }) => sound - pointer));
  const rest = trace.at(-1).sound - 2;
  console.log(`  follow stop: ${(1000 * past).toFixed(2)} ms past the stop at most, rests ${(1000 * rest).toFixed(2)} ms off`);
  assert.ok(past <= 0.5 / RATE, `${past} s past the stop`);
  assert.ok(ahead <= 0.5 / RATE, `${ahead} s ahead of the pointer`);
  assert.ok(Math.abs(rest) <= 1 / RATE, `rests ${rest} s off`);
  assert.equal(restarts, 0);
  assert.equal(resyncs(processor), 0);
});

test("a back and forth drag turns in the stream, with no restart or resync", () => {
  const wobble = (time) => 1.5 + 0.15 * Math.sin(2 * Math.PI * 1.5 * time);
  const { processor, trace, restarts, turns } = follow(wobble, 2.2);
  const span = trace.filter(({ time }) => time > 0.4);
  // The sound swings between the pointer's turning points, never out past them
  const out = Math.max(...span.map(({ sound }) => Math.max(sound - 1.65, 1.35 - sound)));
  console.log(`  follow wobble: ${turns} turns, ${(1000 * out).toFixed(2)} ms out past the pointer's swing at most`);
  assert.ok(out <= 0.5 / RATE, `${out} s out past the swing`);
  assert.ok(turns >= 5, `${turns} turns`);
  assert.equal(restarts, 0);
  assert.equal(resyncs(processor), 0);
});

test("fftSize remakes the engine at that frame where the sound is, and a size it refuses gets the default", () => {
  const { processor, send } = start();
  send({ type: "play" });
  render(processor, 0.2);
  const fft = () => processor.wasm.bibby_fft_size(processor.source);
  assert.equal(fft(), 4096);
  const latency = processor.wasm.bibby_latency(processor.source);
  const before = heardAt(processor);
  send({ type: "settings", settings: { fftSize: 1024 } });
  const at = heardAt(processor);
  near(at, before, 1);
  assert.equal(fft(), 1024);
  assert.ok(processor.wasm.bibby_latency(processor.source) < latency / 2);
  const after = render(processor, 0.3);
  near(heardAt(processor) - at, 0.3 * RATE, 256);
  assert.ok(rms(after.slice(4096)) > 0.1, "it plays on");
  send({ type: "settings", settings: { fftSize: 16384 } });
  assert.equal(fft(), 4096);
  // A new track is made at the size too
  send({ type: "settings", settings: { fftSize: 512 } });
  send({ type: "load", channels: [tone(RATE), tone(RATE)] });
  assert.equal(fft(), 512);
});

test("scrubTime sets how quickly the playhead closes in on a pointer at rest", () => {
  // One jump of a pointer that was at rest gives no speed to follow, only a gap to close
  const closed = {};
  for (const scrubTime of [0.01, 0.08]) {
    const { processor, send } = start({ scrubTime });
    send({ type: "seek", position: 1 * RATE });
    send({ type: "scrub", position: 1 * RATE, slack: 0 });
    render(processor, 0.2);
    send({ type: "scrub", position: 1.02 * RATE, slack: 0 });
    render(processor, 0.03);
    closed[scrubTime] = processor.position / RATE - 1;
  }
  assert.ok(closed[0.01] > 2 * closed[0.08], JSON.stringify(closed));
});

test("a back and forth drag follows the pointer, a latency late", () => {
  const wobble = (time) => 1.5 + 0.15 * Math.sin(2 * Math.PI * 1.5 * time);
  const { out, restarts } = drag({}, wobble, 2.2);
  const positions = heard(out).filter(({ time, track }) => time > 0.4 && Number.isFinite(track));
  const error = positions.reduce((sum, { time, track }) => sum + Math.abs(track - wobble(time)), 0) / positions.length;
  console.log(`  back and forth: ${(1000 * error).toFixed(1)} ms off on average, ${restarts} restarts in 2.2 s`);
  // The sound trails the pointer by about the half frame, which a swinging pointer turns into an error of that size
  assert.ok(error < 0.07, `${error} s off`);
  assert.equal(restarts, 0);
});

test("a slow jittery reverse drag neither restarts nor resyncs", () => {
  const { processor, send } = start();
  let seed = 7;
  const noise = () => ((seed = (seed * 16807) % 2147483647) / 2147483647) * 2 - 1;
  const origin = 12 * RATE;
  send({ type: "seek", position: origin });
  let restarts = 0;
  const seek = processor.seek.bind(processor);
  processor.seek = (position) => {
    restarts++;
    seek(position);
  };
  for (let event = 0; event < (4 * RATE) / 384; event++) {
    const x = Math.round(-30 * ((event * 384) / RATE) + noise());
    send({ type: "scrub", position: origin + x * PIXEL, slack: PIXEL });
    render(processor, 384 / RATE);
  }
  console.log(`  ${resyncs(processor)} resyncs and ${restarts} restarts in 4 s of slow reverse scrubbing`);
  // A pixel at a time is a real jump in speed, from holding to about 0.6x: the sound holds and goes on in the stream
  assert.equal(resyncs(processor), 0);
  assert.equal(restarts, 0);
  assert.ok(processor.position < origin - 0.3 * RATE, "it went backwards");
});

// Drags along `path` with a pointer message every 1/60 s, keeping the speed each block was played at
function dragSpeeds(settings, path, seconds) {
  const { processor, send } = create();
  send({ type: "load", channels: [chirp, chirp] });
  send({ type: "settings", settings: { gain: 1, ...settings } });
  send({ type: "seek", position: path(0) * RATE });
  const speeds = [], out = [];
  const t0 = globalThis.currentTime; // pointer times are context times, which run on from test to test
  let next = 0;
  for (let n = 0; n < (seconds * RATE) / 128; n++) {
    const time = (n * 128) / RATE;
    if (time >= next) {
      send({ type: "scrub", position: path(time) * RATE, slack: 0, time: t0 + time });
      next += 1 / 60;
    }
    out.push(...render(processor, 128 / RATE));
    speeds.push({ time, speed: processor.speed });
  }
  return { processor, speeds, out };
}

test("with the pitch lock off a drag plays like a record: its speed, heard as pitch, moves smoothly", () => {
  const { speeds } = dragSpeeds({ pitchLock: false }, steady, 1.6);
  const run = speeds.filter(({ time }) => time > 0.5 && time < 1.1);
  const held = run.filter(({ speed }) => speed === 0).length;
  const ripple = Math.max(...run.slice(1).map(({ speed }, i) => Math.abs(speed - run[i].speed)));
  // The pointer moves through the track at 1x
  const off = Math.max(...run.map(({ speed }) => Math.abs(speed - 1)));
  console.log(`  record drag: ${held} held blocks, speed steps at most ${ripple.toFixed(3)}, off the pointer by ${off.toFixed(2)}`);
  // The follower alone steps the speed at every pointer move, 20% or more: heard as a buzz of pitch sweeps
  assert.equal(held, 0);
  assert.ok(ripple < 0.03, `speed steps ${ripple} a block`);
  assert.ok(off < 0.05, `speed off the pointer's by ${off}`);
});

test("with the pitch lock off a held scrub is silent, as a held record is", () => {
  const { processor, send } = start({ pitchLock: false });
  send({ type: "scrub", position: 3 * RATE, slack: 0 });
  render(processor, 2);
  const held = render(processor, 0.5);
  assert.ok(rms(held) < 0.001, `held record sounds at ${rms(held)}`);
  near(processor.position / RATE, 3, 0.01);
});

test("a back and forth scratch turns by reading back over what it played, not by restarting", () => {
  // Forward from where the scrub starts, then swinging ahead of it: every turn reads back
  const scratch = (time) => (time < 0.3 ? 1.5 + 0.5 * time : 1.65 + 0.05 * Math.sin(2 * Math.PI * 3 * (time - 0.3)));
  for (const pitchLock of [false, true]) {
    const { processor } = dragSpeeds({ pitchLock }, scratch, 2.3);
    const turns = (2 * 3 * 2) | 0;
    console.log(`  ${pitchLock ? "locked" : "unlocked"} scratch: ${resyncs(processor)} resyncs over ${turns} turns`);
    assert.ok(resyncs(processor) <= 1, `${resyncs(processor)} resyncs`);
  }
});
