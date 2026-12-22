// Runs Bibby on the audio thread. The page posts settings and transport commands, and this
// posts back the position and a few meters.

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

const QUANTUM = 128;
const MAX_SPEED = 8;
const SCRUB_TIME = 0.04; // seconds the playhead takes to close most of the gap to the pointer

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
    this.state = { type: "state", position: 0, playing: false, peak: 0, latency: 0, resyncs: 0, stalls: 0 };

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
    this.port.onmessage = (event) => this.onMessage(event.data);
  }

  onMessage(message) {
    switch (message.type) {
      case "load":
        this.load(message.channels);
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
        this.scrubTarget = message.position === null ? null : this.clamp(message.position);
        break;
    }
  }

  load(channels) {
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
    this.seek(0);
    this.port.postMessage({
      type: "ready",
      fftSize: this.wasm.bibby_fft_size(this.source),
    });
  }

  applyLimiter() {
    this.wasm.bibby_set_limiter(this.source, this.settings.limiter ? 0.98 : 0);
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
    let level = running ? 1 : 0;
    if (scrubbing) {
      // Turn the distance to the pointer into a platter speed, as a jog wheel would
      speed = (this.scrubTarget - this.position) / (sampleRate * SCRUB_TIME);
      speed = Math.min(Math.max(speed, -MAX_SPEED), MAX_SPEED);
      if (Math.abs(speed) < 0.005) speed = 0;
      // A platter held still is silent. Without this Bibby holds the sound as a drone.
      level = Math.min(Math.abs(speed) / 0.1, 1);
    }

    this.wasm.bibby_set_deck(this.source, speed, s.pitchLock, s.pitch, s.formantHold, s.formant);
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
