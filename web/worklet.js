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

// Runs Bibby on the audio thread. The page posts settings and transport commands, and this
// posts back the position and a few meters.

const QUANTUM = 128;
const MAX_SPEED = 8;
const SCRUB_TIME = 0.04; // seconds the playhead takes to close most of the gap to the pointer
const HOLD_TIME = 0.001; // closer than this to the pointer (seconds of audio), the platter counts as held still

class BibbyProcessor extends AudioWorkletProcessor {
  constructor(options) {
    super();
    const module = new WebAssembly.Module(options.processorOptions.wasm);
    const instance = new WebAssembly.Instance(module, {
      env: { fill: (pos, frames, chans) => this.fill(pos, frames, chans) },
    });
    this.wasm = instance.exports;
    this.wasm._initialize?.();
    // Views and messages are made once, so the audio thread creates no garbage of its own. The wasm
    // memory cannot grow, so the views stay valid.
    this.floats = new Float32Array(this.wasm.memory.buffer);
    this.words = new Uint32Array(this.wasm.memory.buffer);
    this.outputs = [this.wasm.web_output(0) / 4, this.wasm.web_output(1) / 4];
    this.state = { type: "state", position: 0, time: 0, playing: false, peak: 0, latency: 0, resyncs: 0, stalls: 0 };

    this.source = 0;
    this.track = null;
    this.length = 0;
    this.position = 0;
    this.playing = false;
    this.scrubTarget = null;
    this.gate = 0;
    this.peak = 0;
    this.sinceReport = 0;
    this.settings = {
      speed: 1,
      pitchLock: true,
      pitch: 0,
      formantHold: false,
      formant: 0,
      crisp: 0,
      limiter: false,
      gain: 0.7,
      loop: true,
    };
    this.warmUp();
    this.port.onmessage = (event) => this.onMessage(event.data);
  }

  // V8 runs wasm from a quick first compile and swaps in optimised code once a function has run for a while. A
  // cold engine made the first block after play take 13 to 18 ms in Node, against 2.9 ms of audio. So every
  // path runs here once, on a made-up signal, before a track can play. It takes about 75 ms on a desktop.
  warmUp() {
    const length = sampleRate;
    let seed = 1;
    const signal = Float32Array.from({ length }, (_, i) => {
      seed = (seed * 1664525 + 1013904223) >>> 0;
      return 0.3 * Math.sin(i * 0.05) + 0.2 * (seed / 2 ** 32 - 0.5);
    });
    this.track = [signal, signal];
    this.length = length;
    const source = this.wasm.web_create(2, sampleRate, 512);
    if (!source) return;
    // speed, pitch lock, pitch, formant hold, formant, crisp, limiter
    const decks = [
      [1, true, 0, false, 0, 0, 0],
      [0.8, true, 3, true, 0, 1, 0.98],
      [-1.3, true, -5, true, 4, 0.5, 0],
      [0, true, 0, false, 0, 0, 0],
      [2.5, false, 0, false, 0, 0, 0],
    ];
    for (const [speed, lock, pitch, hold, formant, crisp, limiter] of decks) {
      this.wasm.bibby_set_limiter(source, limiter);
      this.wasm.bibby_seek(source, length / 2);
      this.wasm.bibby_set_deck(source, speed, lock, pitch, hold, formant);
      this.wasm.bibby_set_crisp(source, crisp);
      for (let n = 0; n < 24; n++) this.wasm.web_process(source, QUANTUM);
    }
    this.wasm.bibby_destroy(source);
    this.track = null;
    this.length = 0;
  }

  onMessage(message) {
    switch (message.type) {
      case "load":
        this.load(message.channels, message.position ?? 0);
        break;
      case "settings": {
        const limiterChanged = message.settings.limiter !== this.settings.limiter;
        Object.assign(this.settings, message.settings);
        // The limiter switches on or off only at a seek
        if (limiterChanged && this.source) {
          this.applyLimiter();
          this.seek(this.position);
        }
        break;
      }
      case "play":
        if (this.atEnd()) this.seek(this.settings.speed < 0 ? this.length - 1 : 0);
        this.playing = true;
        break;
      case "pause":
        this.playing = false;
        break;
      case "seek":
        this.seek(message.position);
        break;
      case "scrub":
        this.scrub(message.position, message.slack ?? 0);
        break;
    }
  }

  load(channels, start) {
    if (this.source) this.wasm.bibby_destroy(this.source);
    this.track = channels;
    this.length = channels[0].length;
    // 512 samples of crossfade, so seeks and limiter changes do not click
    this.source = this.wasm.web_create(channels.length, sampleRate, 512);
    this.playing = false;
    this.scrubTarget = null;
    this.gate = 0;
    if (!this.source) {
      this.port.postMessage({ type: "error", message: `Bibby could not start at ${sampleRate} Hz.` });
      return;
    }
    this.applyLimiter();
    this.seek(start);
    this.port.postMessage({
      type: "ready",
      fftSize: this.wasm.bibby_fft_size(this.source),
    });
  }

  applyLimiter() {
    this.wasm.bibby_set_limiter(this.source, this.settings.limiter ? 0.98 : 0);
  }

  // The pointer has to move more than `slack` samples (about a pixel) before the target follows. A wobble of the
  // hand, or of a touch screen, then cannot flip the direction, and every flip would be a resync.
  scrub(position, slack) {
    if (position === null) {
      this.scrubTarget = null;
      return;
    }
    const target = this.clamp(position);
    if (this.scrubTarget === null) this.scrubTarget = target;
    else if (target > this.scrubTarget + slack) this.scrubTarget = target - slack;
    else if (target < this.scrubTarget - slack) this.scrubTarget = target + slack;
  }

  clamp(position) {
    return Math.min(Math.max(position, 0), Math.max(this.length - 1, 0));
  }

  seek(position) {
    if (!this.source) return;
    this.position = this.clamp(position);
    this.wasm.bibby_seek(this.source, this.position);
  }

  atEnd() {
    return this.settings.speed < 0 ? this.position <= 0 : this.position >= this.length;
  }

  // The engine's input callback. frames < 0 reads backwards from pos.
  fill(pos, frames, chans) {
    const count = Math.abs(frames);
    const step = frames < 0 ? -1 : 1;
    const heap = this.floats;
    for (let c = 0; c < this.track.length; c++) {
      const input = this.track[c];
      const out = this.words[chans / 4 + c] / 4;
      // Sample by sample: subarray() would make a new object on every call
      if (pos >= 0 && pos < input.length && pos + step * (count - 1) >= 0 && pos + step * (count - 1) < input.length) {
        for (let i = 0; i < count; i++) heap[out + i] = input[pos + i * step];
      } else {
        for (let i = 0; i < count; i++) heap[out + i] = input[pos + i * step] ?? 0;
      }
    }
  }

  process(inputs, outputs) {
    const output = outputs[0];
    const scrubbing = this.scrubTarget !== null;
    const running = this.source && (this.playing || scrubbing);
    if (running || (this.source && this.gate > 0)) this.render(output, running, scrubbing);
    this.report();
    return true;
  }

  render(output, running, scrubbing) {
    const s = this.settings;
    let speed = s.speed;
    let pitchLock = s.pitchLock;
    let level = running ? 1 : 0;
    if (scrubbing) {
      // Turn the distance to the pointer into a platter speed, as a jog wheel would
      const gap = this.scrubTarget - this.position;
      if (Math.abs(gap) < HOLD_TIME * sampleRate) {
        // Held still: Bibby freezes and keeps sounding the slice under the playhead. With the pitch lock off
        // a freeze would drop three octaves, so a held platter always sounds at the source pitch.
        speed = 0;
        pitchLock = true;
      } else {
        speed = Math.min(Math.max(gap / (sampleRate * SCRUB_TIME), -MAX_SPEED), MAX_SPEED);
      }
      level = 1;
    }

    this.wasm.bibby_set_deck(this.source, speed, pitchLock, s.pitch, s.formantHold, s.formant);
    this.wasm.bibby_set_crisp(this.source, s.crisp);
    this.position = this.wasm.web_process(this.source, QUANTUM);

    const step = 1 / (0.005 * sampleRate); // 5 ms fades for play, pause and a held platter
    const start = this.gate;
    for (let c = 0; c < output.length; c++) {
      const from = Math.min(c, this.track.length - 1);
      const rendered = this.outputs[from];
      let gate = start;
      for (let i = 0; i < QUANTUM; i++) {
        gate += Math.min(Math.max(level - gate, -step), step);
        const sample = this.floats[rendered + i] * gate * s.gain;
        output[c][i] = sample;
        this.peak = Math.max(this.peak, Math.abs(sample));
      }
      this.gate = gate;
    }

    if (!scrubbing && this.playing) {
      const past = speed > 0 ? this.position >= this.length : speed < 0 && this.position <= 0;
      if (past && s.loop) this.seek(speed > 0 ? 0 : this.length - 1);
      else if (past) this.playing = false;
    }
  }

  report() {
    this.sinceReport += QUANTUM;
    if (!this.source || this.sinceReport < sampleRate / 60) return;
    this.sinceReport = 0;
    const state = this.state;
    state.position = this.position;
    state.time = currentTime + QUANTUM / sampleRate; // when this position reaches the output, in context time
    state.playing = this.playing;
    state.peak = this.peak;
    state.latency = this.wasm.bibby_latency(this.source);
    state.resyncs = this.wasm.web_stat(this.source, 0);
    state.stalls = this.wasm.web_stat(this.source, 1);
    this.port.postMessage(state);
    this.peak = 0;
  }
}

registerProcessor("bibby", BibbyProcessor);
