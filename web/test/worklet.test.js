// Runs worklet.js and bibby_web.wasm in Node and measures the audio that comes out.
// BIBBY_WASM overrides where the module is.

/*
/  Copyright 2026 runner-66.
/  Licensed under the Apache License, Version 2.0 (the "License");
/  you may not use this file except in compliance with the License.
/  You may obtain a copy of the License at
/  
/  http://www.apache.org/licenses/LICENSE-2.0
/  
/  Unless required by applicable law or agreed to in writing, software
/  distributed under the License is distributed on an "AS IS" BASIS,
/  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
/  See the License for the specific language governing permissions and
/  limitations under the License.
*/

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

test("scrubbing lands on the target and goes quiet when held", () => {
  const { processor, send } = start();
  send({ type: "scrub", position: 3 * RATE });
  render(processor, 2);
  near(processor.position / RATE, 3, 0.01);
  near(measure(render(processor, 0.5)).rms, 0, 0.001);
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
