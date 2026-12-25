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

// Runs Bibby on the audio thread, as an AudioWorklet processor named "bibby". It needs bibby_worklet.wasm, and
// imports nothing, so a bundler can serve this file as it is. bibby.js is the main-thread side; the messages are
// listed there.
//
// processorOptions:
//   module   a compiled WebAssembly.Module of bibby_worklet.wasm (preferred: compile it on the main thread while
//            the audio decodes), or
//   wasm     its bytes, compiled here
//   warmUp   false to skip warming the engine up (default true)
//
// Positions are frames of the loaded track, at the rate it was loaded with.

const QUANTUM = 128;
const MAX_SPEED = 8;
const SCRUB_TIME = 0.04; // seconds the playhead takes to close most of the gap to the pointer
const HOLD_TIME = 0.001; // closer than this to the pointer (seconds of audio), the platter counts as held still
const FADE_TIME = 0.005; // fades for play, pause, a held platter and the end of a scrub
const XFADE = 512; // samples of crossfade, so seeks and limiter changes do not click
const WARM_BLOCKS = 24; // blocks rendered per warm-up setting
const WARM_BLOCKS_PER_QUANTUM = 4;
// speed, pitch lock, pitch, formant hold, formant, crisp, limiter: every path of the engine
const WARM_DECKS = [
  [1, true, 0, false, 0, 0, 0],
  [0.8, true, 3, true, 0, 1, 0.98],
  [-1.3, true, -5, true, 4, 0.5, 0],
  [0, true, 0, false, 0, 0, 0],
  [2.5, false, 0, false, 0, 0, 0],
];

class BibbyProcessor extends AudioWorkletProcessor {
  constructor(options) {
    super();
    const config = options.processorOptions ?? {};
    const module = config.module instanceof WebAssembly.Module ? config.module : new WebAssembly.Module(config.wasm);
    const instance = new WebAssembly.Instance(module, {
      env: { fill: (pos, frames, chans) => this.fill(pos, frames, chans) },
    });
    this.wasm = instance.exports;
    this.wasm._initialize?.();
    // Views and messages are made once, so the audio thread creates no garbage of its own. The wasm memory cannot
    // grow, so the views stay valid.
    this.floats = new Float32Array(this.wasm.memory.buffer);
    this.words = new Uint32Array(this.wasm.memory.buffer);
    this.maxChannels = this.wasm.web_max_channels();
    this.outputs = Array.from({ length: this.maxChannels }, (_, c) => this.wasm.web_output(c) / 4);
    this.state = {
      type: "state",
      position: 0,
      time: 0,
      playing: false,
      scrubbing: false,
      peak: 0,
      latency: 0,
      resyncs: 0,
      stalls: 0,
      handled: 0,
    };
    this.handled = 0; // messages taken from the port, so the host can tell which of its commands a report follows

    this.source = 0;
    this.sourceChannels = 0; // what this.source was made for, so a like track can reuse it
    this.sourceRate = 0;
    this.track = null;
    this.rate = sampleRate; // of the track
    this.length = 0;
    this.position = 0;
    this.playing = false;
    this.scrubTarget = null;
    this.scrubAt = 0; // context time of the last scrub message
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
      gain: 1,
      loop: false,
      // Seconds a scrub lasts with no new message before it ends as if released. 0: until released.
      scrubHold: 0,
      // Seconds between state reports
      reportInterval: 1 / 60,
    };
    this.warm = config.warmUp === false ? null : this.startWarmUp();
    this.port.onmessage = (event) => this.onMessage(event.data);
  }

  // V8 runs wasm from a quick first compile and swaps in optimised code once a function has run for a while. A
  // cold engine made the first block after play take 13 to 18 ms in Node, against 2.9 ms of audio. So every path
  // runs once on a made-up signal before a track plays. It is spread over the first quanta rather than done in the
  // constructor, so messages are answered at once; a track that loads first cuts it short.
  startWarmUp() {
    const length = sampleRate;
    let seed = 1;
    const signal = Float32Array.from({ length }, (_, i) => {
      seed = (seed * 1664525 + 1013904223) >>> 0;
      return 0.3 * Math.sin(i * 0.05) + 0.2 * (seed / 2 ** 32 - 0.5);
    });
    const source = this.wasm.web_create(2, sampleRate, sampleRate, XFADE);
    if (!source) return null;
    return { source, track: [signal, signal], deck: 0, block: 0 };
  }

  stepWarmUp() {
    const warm = this.warm;
    this.track = warm.track;
    for (let n = 0; n < WARM_BLOCKS_PER_QUANTUM && warm.deck < WARM_DECKS.length; n++) {
      if (warm.block === 0) {
        const [speed, lock, pitch, hold, formant, crisp, limiter] = WARM_DECKS[warm.deck];
        this.wasm.bibby_set_limiter(warm.source, limiter);
        this.wasm.bibby_seek(warm.source, warm.track[0].length / 2);
        this.wasm.bibby_set_deck(warm.source, speed, lock, pitch, hold, formant);
        this.wasm.bibby_set_crisp(warm.source, crisp);
      }
      this.wasm.web_process(warm.source, QUANTUM);
      if (++warm.block === WARM_BLOCKS) {
        warm.block = 0;
        warm.deck++;
      }
    }
    this.track = null;
    if (warm.deck === WARM_DECKS.length) this.endWarmUp(true);
  }

  endWarmUp(finished) {
    if (!this.warm) return;
    if (this.warm.source) this.wasm.bibby_destroy(this.warm.source);
    this.warm = null;
    this.port.postMessage({ type: "warm", finished });
  }

  onMessage(message) {
    this.handled++;
    switch (message.type) {
      case "load":
        this.load(message);
        break;
      case "drop":
        this.drop();
        this.port.postMessage({ type: "dropped", id: message.id });
        break;
      case "settings": {
        const limiterChanged =
          message.settings.limiter !== undefined && message.settings.limiter !== this.settings.limiter;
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

  // Making a source takes 15 to 25 ms of this thread, several quanta. So a track with the channels and rate of the
  // one before reuses its source, and a stereo track at the context's rate takes over the warm-up source. The
  // stream cuts to the new track with no crossfade from the old one.
  load({ id, channels, rate = sampleRate, position = 0 }) {
    const fail = (text) => this.port.postMessage({ type: "error", id, message: text });
    if (!Array.isArray(channels) || channels.length < 1 || channels.length > this.maxChannels) {
      this.endWarmUp(false);
      fail(`Bibby takes 1 to ${this.maxChannels} channels, not ${channels?.length}.`);
      return;
    }
    let source = 0;
    if (this.source && this.sourceChannels === channels.length && this.sourceRate === rate) {
      source = this.source;
      this.source = 0;
    } else if (this.warm && channels.length === 2 && rate === sampleRate) {
      source = this.warm.source;
      this.warm.source = 0;
    }
    this.endWarmUp(false);
    this.drop();
    source ||= this.wasm.web_create(channels.length, rate, sampleRate, XFADE);
    if (!source) {
      fail(`Bibby could not start ${channels.length} channels at ${rate} Hz into ${sampleRate} Hz.`);
      return;
    }
    this.source = source;
    this.sourceChannels = channels.length;
    this.sourceRate = rate;
    this.track = channels;
    this.rate = rate;
    this.length = channels[0].length;
    this.applyLimiter();
    this.position = this.clamp(position);
    this.wasm.bibby_seek_cut(source, this.position);
    this.port.postMessage({
      type: "ready",
      id,
      length: this.length,
      rate,
      fftSize: this.wasm.bibby_fft_size(this.source),
      latency: this.wasm.bibby_latency(this.source),
    });
  }

  drop() {
    if (this.source) this.wasm.bibby_destroy(this.source);
    this.source = 0;
    this.sourceChannels = 0;
    this.sourceRate = 0;
    this.track = null;
    this.length = 0;
    this.position = 0;
    this.playing = false;
    this.scrubTarget = null;
    this.gate = 0;
  }

  applyLimiter() {
    this.wasm.bibby_set_limiter(this.source, this.settings.limiter ? 0.98 : 0);
  }

  // The pointer has to move more than `slack` frames (about a pixel) before the target follows. A wobble of the
  // hand, or of a touch screen, then cannot flip the direction, and every flip would be a resync.
  scrub(position, slack) {
    if (position === null) {
      this.scrubTarget = null;
      return;
    }
    this.scrubAt = currentTime;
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
    if (this.warm && !this.source) this.stepWarmUp();
    const output = outputs[0];
    const s = this.settings;
    // A scrub with no news for scrubHold seconds ends as if it were released
    if (this.scrubTarget !== null && s.scrubHold > 0 && currentTime - this.scrubAt >= s.scrubHold) {
      this.scrubTarget = null;
    }
    const scrubbing = this.scrubTarget !== null;
    const running = this.source && (this.playing || scrubbing);
    if (running || (this.source && this.gate > 0)) this.render(output, running, scrubbing);
    this.report(scrubbing);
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
      if (Math.abs(gap) < HOLD_TIME * this.rate) {
        // Held still: Bibby freezes and keeps sounding the slice under the playhead. With the pitch lock off a
        // freeze would drop three octaves, so a held platter always sounds at the source pitch.
        speed = 0;
        pitchLock = true;
      } else {
        speed = Math.min(Math.max(gap / (this.rate * SCRUB_TIME), -MAX_SPEED), MAX_SPEED);
      }
      level = 1;
    }

    this.wasm.bibby_set_deck(this.source, speed, pitchLock, s.pitch, s.formantHold, s.formant);
    this.wasm.bibby_set_crisp(this.source, s.crisp);
    this.position = this.wasm.web_process(this.source, QUANTUM);

    const step = 1 / (FADE_TIME * sampleRate);
    const start = this.gate;
    const channels = this.track.length;
    for (let c = 0; c < output.length; c++) {
      // A mono track plays on every output channel; a track channel with no output channel is left out
      const from = channels === 1 ? 0 : c;
      const out = output[c];
      if (from >= channels) {
        out.fill(0);
        continue;
      }
      const rendered = this.outputs[from];
      let gate = start;
      for (let i = 0; i < QUANTUM; i++) {
        gate += Math.min(Math.max(level - gate, -step), step);
        const sample = this.floats[rendered + i] * gate * s.gain;
        out[i] = sample;
        this.peak = Math.max(this.peak, Math.abs(sample));
      }
      this.gate = gate;
    }

    if (!scrubbing && this.playing) {
      const past = speed > 0 ? this.position >= this.length : speed < 0 && this.position <= 0;
      if (past && s.loop) this.seek(speed > 0 ? 0 : this.length - 1);
      else if (past) {
        this.playing = false;
        this.port.postMessage({ type: "ended", handled: this.handled });
      }
    }
  }

  report(scrubbing) {
    this.sinceReport += QUANTUM;
    if (!this.source || this.sinceReport < sampleRate * this.settings.reportInterval) return;
    this.sinceReport = 0;
    const state = this.state;
    state.position = this.position;
    state.time = currentTime + QUANTUM / sampleRate; // when this position reaches the output, in context time
    state.playing = this.playing;
    state.scrubbing = scrubbing;
    state.peak = this.peak;
    state.latency = this.wasm.bibby_latency(this.source);
    state.resyncs = this.wasm.web_stat(this.source, 0);
    state.stalls = this.wasm.web_stat(this.source, 1);
    state.handled = this.handled;
    this.port.postMessage(state);
    this.peak = 0;
  }
}

registerProcessor("bibby", BibbyProcessor);
