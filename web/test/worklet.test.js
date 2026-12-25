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
    near((processor.position - START) / RATE, moved, 0.05);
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
    if (loop) near(processor.position / RATE, 0.5, 0.05);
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
  near((processor.position - from) / half, 2, 0.05);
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
