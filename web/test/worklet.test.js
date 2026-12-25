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

// Runs worklet.js and bibby_web.wasm in Node and measures the audio that comes out.
// BIBBY_WASM overrides where the module is.

import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { test } from "node:test";
import { runInThisContext } from "node:vm";

const RATE = 44100;
const START = 8 * RATE;
const wasm = readFileSync(process.env.BIBBY_WASM ?? new URL("../../build-wasm/bibby_web.wasm", import.meta.url));

// The few things an AudioWorkletGlobalScope provides
let Processor;
Object.assign(globalThis, {
  sampleRate: RATE,
  currentTime: 0,
  AudioWorkletProcessor: class {
    port = { postMessage: () => {} };
  },
  registerProcessor: (name, processor) => (Processor = processor),
});
runInThisContext(readFileSync(new URL("../worklet.js", import.meta.url), "utf8"));

const tone = () => Float32Array.from({ length: 20 * RATE }, (_, i) => 0.5 * Math.sin((2 * Math.PI * 440 * i) / RATE));

function start(settings = {}, channels = 2) {
  const processor = new Processor({ processorOptions: { wasm } });
  const send = (message) => processor.port.onmessage({ data: message });
  send({ type: "load", channels: Array.from({ length: channels }, tone) });
  send({ type: "settings", settings: { gain: 1, ...settings } });
  send({ type: "seek", position: START });
  return { processor, send };
}

function render(processor, seconds) {
  const out = [];
  const block = [new Float32Array(128), new Float32Array(128)];
  for (let n = 0; n < (seconds * RATE) / 128; n++) {
    for (const channel of block) channel.fill(0);
    processor.process([], [block]);
    out.push(...block[0]);
  }
  return out;
}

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
