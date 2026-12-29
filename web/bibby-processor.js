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
const FOLLOW_TIME = 0.05; // seconds the pointer's speed is followed after its last move
const CRAWL_SPEED = 0.1; // a moving pointer slower than this holds the playhead: Bibby stretches no further than 10 times
const STOP_TIME = 0.1; // seconds with no move after which a pointer has stopped, not just paused between two pixels
const FIT_TIME = 0.06; // seconds of pointer moves the pointer's speed is fitted to
const FIT_MOVES = 16; // at most this many of them
// With the pitch lock off a scrub is a record, and its speed is heard as pitch. The platter's speed eases towards the
// follower's over this long, as a platter with weight would: the follower steps its speed at every pointer move, a
// ripple at the pointer's rate that would be heard as a buzz of falling pitch sweeps.
const PLATTER_TIME = 0.03;
const PLATTER_STOP = 0.02; // slower than this, the platter counts as stopped
const PLATTER_FADE = 1.5; // times the slowest speed a record is run at, below which it fades out
const FOLLOW_AIM = 0.5; // pitch lock on: message intervals a moving playhead aims behind the pointer
const HOLD_TIME = 0.001; // closer than this to the pointer (seconds of audio), the platter counts as held still
const FADE_TIME = 0.005; // fades for play, pause, a held platter and the end of a scrub
const XFADE = 512; // samples of crossfade, so seeks do not click
const WARM_BLOCKS = 24; // blocks rendered per warm-up setting
const WARM_BLOCKS_PER_QUANTUM = 4;
// speed, pitch lock, pitch, formant hold, formant, crisp: every path of the engine
const WARM_DECKS = [
  [1, true, 0, false, 0, 0],
  [0.8, true, 3, true, 0, 1],
  [-1.3, true, -5, true, 4, 0.5],
  [0, true, 0, false, 0, 0],
  [2.5, false, 0, false, 0, 0],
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
      heard: 0,
      speed: 0,
      time: 0,
      playing: false,
      scrubbing: false,
      peak: 0,
      latency: 0,
      fftSize: 0,
      resyncs: 0,
      turns: 0,
      stalls: 0,
      handled: 0,
    };
    this.handled = 0; // messages taken from the port, so the host can tell which of its commands a report follows

    this.source = 0;
    this.sourceChannels = 0; // what the source was made for, so a like track can reuse it
    this.sourceRate = 0;
    this.sourceFft = 0; // the fftSize setting the source was made for
    this.track = null;
    this.rate = sampleRate; // of the track
    this.length = 0;
    this.position = 0;
    this.way = 1; // the direction the engine last played, which a record too slow to run keeps
    this.speed = 0; // the speed set for the last block
    this.platter = 0; // the platter's speed while a scrub with the pitch lock off eases it, see PLATTER_TIME
    this.playing = false;
    this.scrubTarget = null;
    this.scrubAt = 0; // context time of the last scrub message
    // The pointer's speed in frames per second, from the target's moves, and where and when the last estimate ended
    this.scrubVelocity = 0;
    this.scrubMovedFrom = 0;
    this.scrubMovedAt = 0;
    this.scrubInterval = 1 / 60; // seconds between the target's moves
    this.scrubDelay = 0; // seconds from a pointer move until its message is taken here
    // The last pointer moves: context time and target, a ring of FIT_MOVES
    this.fitTimes = new Float64Array(FIT_MOVES);
    this.fitTargets = new Float64Array(FIT_MOVES);
    this.fitCount = 0;
    this.fitNext = 0;
    this.scrubWay = 0; // the direction the pointer last moved, -1, 0 or 1
    this.scrubPointer = 0; // where the pointer last was, without the slack
    this.scrubStillSince = 0; // context time the pointer was last somewhere else
    this.scrubSettled = true; // the playhead was sent to where the pointer stopped
    this.gate = 0;
    // A seek sent while paused and still fading out, made once the fade ends. Made at once, the fade would play on
    // from there, and with the pitch lock on a moving stream starts a latency ahead (Bibby's follow mode), so the
    // position would come to rest past where it was sent.
    this.parked = null;
    this.peak = 0;
    this.sinceReport = 0;
    this.settings = {
      speed: 1,
      pitchLock: true,
      pitch: 0,
      formantHold: false,
      formant: 0,
      crisp: 0,
      gain: 1,
      loop: false,
      // Seconds a scrub lasts with no new message before it ends as if released. 0: until released.
      scrubHold: 0,
      // Seconds the playhead takes to close most of the gap to the pointer
      scrubTime: 0.04,
      // The engine's FFT frame: 0 for the default (4096 at 44.1 or 48 kHz), or a power of two from 512 up to it. With
      // the pitch lock on the sound trails the playhead by about half a frame: a smaller one is heard sooner and sounds
      // rougher, low voices and bass most.
      fftSize: 0,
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
    const source = this.wasm.web_create(2, sampleRate, sampleRate, XFADE, 0);
    if (!source) return null;
    return { source, track: [signal, signal], deck: 0, block: 0 };
  }

  stepWarmUp() {
    const warm = this.warm;
    this.track = warm.track;
    for (let n = 0; n < WARM_BLOCKS_PER_QUANTUM && warm.deck < WARM_DECKS.length; n++) {
      if (warm.block === 0) {
        const [speed, lock, pitch, hold, formant, crisp] = WARM_DECKS[warm.deck];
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
      case "settings":
        Object.assign(this.settings, message.settings);
        if (this.track && this.settings.fftSize !== this.sourceFft) this.remake();
        break;
      case "play":
        this.unpark();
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
        if (message.position !== null) this.unpark();
        this.scrub(message.position, message.slack ?? 0, message.time);
        break;
    }
  }

  // Making a source takes 15 to 25 ms of this thread, several quanta. So a track with the channels and rate of the
  // one before reuses its source, and a stereo track at the context's rate takes over the warm-up source. The
  // stream cuts to the new track with no crossfade from the old one.
  load({ id, channels, rate = sampleRate, position = 0 }) {
    this.parked = null;
    const fail = (text) => this.port.postMessage({ type: "error", id, message: text });
    if (!Array.isArray(channels) || channels.length < 1 || channels.length > this.maxChannels) {
      this.endWarmUp(false);
      fail(`Bibby takes 1 to ${this.maxChannels} channels, not ${channels?.length}.`);
      return;
    }
    let source = 0;
    const fft = this.settings.fftSize;
    if (this.source && this.sourceChannels === channels.length && this.sourceRate === rate && this.sourceFft === fft) {
      source = this.source;
      this.source = 0;
    } else if (this.warm && channels.length === 2 && rate === sampleRate && !fft) {
      source = this.warm.source;
      this.warm.source = 0;
    }
    this.endWarmUp(false);
    this.drop();
    source ||= this.create(channels.length, rate, fft);
    if (!source) {
      fail(`Bibby could not start ${channels.length} channels at ${rate} Hz into ${sampleRate} Hz.`);
      return;
    }
    this.source = source;
    this.sourceChannels = channels.length;
    this.sourceRate = rate;
    this.sourceFft = fft;
    this.track = channels;
    this.rate = rate;
    this.length = channels[0].length;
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

  // A source of `fft` frames, or of the default where the engine refuses that size (above its default for this rate)
  create(channels, rate, fft) {
    return (
      this.wasm.web_create(channels, rate, sampleRate, XFADE, fft) ||
      this.wasm.web_create(channels, rate, sampleRate, XFADE, 0)
    );
  }

  drop() {
    if (this.source) this.wasm.bibby_destroy(this.source);
    this.source = 0;
    this.sourceChannels = 0;
    this.sourceRate = 0;
    this.sourceFft = 0;
    this.track = null;
    this.length = 0;
    this.position = 0;
    this.playing = false;
    this.scrubTarget = null;
    this.gate = 0;
    this.parked = null;
  }

  // Remakes the source for settings.fftSize and carries on where the sound is. Takes 15 to 25 ms of this thread, like
  // any source, and is heard as a cut.
  remake() {
    const made = this.create(this.track.length, this.rate, this.settings.fftSize);
    if (!made) return;
    const heard = this.heard();
    this.parked = null;
    this.wasm.bibby_destroy(this.source);
    this.source = made;
    this.sourceFft = this.settings.fftSize;
    this.wasm.bibby_seek_cut(made, heard);
    this.position = this.wasm.bibby_get_position(made);
  }

  // Track frame of the sound, measured from the frames the output is made of (bibby_stats.heard)
  heard() {
    if (this.parked !== null) return this.parked;
    return this.position + this.wasm.web_stat(this.source, 4);
  }

  // The pointer has to move more than `slack` frames (about a pixel) before the target follows. A wobble of the
  // hand, or of a touch screen, then cannot flip the direction, and every flip would be a resync.
  // `time` is when the pointer was at `position`, in context time at the speakers (bibby.js sends it). The pointer's
  // speed is the slope of a straight line fitted to its moves over the last FIT_TIME, at those times, which smooths out
  // whole-pixel steps. Without `time`, a move counts from when its message is taken here, a quantum or more off.
  scrub(position, slack, time) {
    if (position === null) {
      this.scrubTarget = null;
      this.scrubVelocity = 0;
      this.scrubWay = 0;
      this.fitCount = 0;
      return;
    }
    const at = Number.isFinite(time) ? Math.min(time, currentTime) : currentTime;
    this.scrubDelay = (this.scrubDelay + (currentTime - at)) / 2;
    if (this.scrubTarget === null) this.platter = 0;
    const target = this.clamp(position);
    if (target !== this.scrubPointer || this.scrubTarget === null) {
      this.scrubStillSince = at;
      this.scrubSettled = this.scrubTarget === null;
    }
    this.scrubPointer = target;
    const before = this.scrubTarget;
    if (before === null) this.scrubTarget = target;
    else if (target > this.scrubTarget + slack) this.scrubTarget = target - slack;
    else if (target < this.scrubTarget - slack) this.scrubTarget = target + slack;
    if (before !== null && this.scrubTarget !== before) this.scrubWay = Math.sign(this.scrubTarget - before);
    // A move long after the last one starts over from rest
    if (before === null || at - this.scrubMovedAt > FOLLOW_TIME) this.fitCount = 0;
    if (this.fitCount > 0) this.scrubInterval = (this.scrubInterval + Math.max(at - this.scrubMovedAt, 0)) / 2;
    this.scrubMovedAt = at;
    this.fitTimes[this.fitNext] = at;
    this.fitTargets[this.fitNext] = this.scrubTarget;
    this.fitNext = (this.fitNext + 1) % FIT_MOVES;
    this.fitCount = Math.min(this.fitCount + 1, FIT_MOVES);
    this.fitLine(at);
    this.scrubAt = currentTime;
  }

  // The pointer's speed, scrubVelocity: least squares over its moves in the fit time before `now`
  fitLine(now) {
    let n = 0, sumT = 0, sumX = 0;
    for (let k = 0; k < this.fitCount; k++) {
      const i = (this.fitNext - 1 - k + FIT_MOVES) % FIT_MOVES;
      if (now - this.fitTimes[i] > FIT_TIME) break;
      n++;
      sumT += this.fitTimes[i];
      sumX += this.fitTargets[i];
    }
    const meanT = sumT / n, meanX = sumX / n;
    let tt = 0, tx = 0;
    for (let k = 0; k < n; k++) {
      const i = (this.fitNext - 1 - k + FIT_MOVES) % FIT_MOVES;
      tt += (this.fitTimes[i] - meanT) ** 2;
      tx += (this.fitTimes[i] - meanT) * (this.fitTargets[i] - meanX);
    }
    const limit = MAX_SPEED * this.rate;
    // Moves less than a millisecond apart give no speed
    this.scrubVelocity = tt > 1e-6 * n ? Math.min(Math.max(tx / tt, -limit), limit) : 0;
  }

  clamp(position) {
    return Math.min(Math.max(position, 0), Math.max(this.length - 1, 0));
  }

  seek(position) {
    if (!this.source) return;
    if (!this.playing && this.scrubTarget === null && this.gate > 0) {
      this.parked = this.clamp(position);
      return;
    }
    this.parked = null;
    this.position = this.clamp(position);
    this.wasm.bibby_seek(this.source, this.position);
  }

  // Makes a parked seek (see `parked`)
  unpark() {
    if (this.parked === null) return;
    const position = this.parked;
    this.parked = null;
    this.position = position;
    this.wasm.bibby_seek(this.source, position);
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
    if (this.gate === 0) this.unpark();
    this.report(scrubbing);
    return true;
  }

  render(output, running, scrubbing) {
    const s = this.settings;
    let speed = s.speed;
    let pitchLock = s.pitchLock;
    let level = running ? 1 : 0;
    let waiting = false; // a record too slow to run: the engine waits and the output is silent
    if (scrubbing) {
      // Turn the distance to the pointer into a platter speed, as a jog wheel would. While the pointer moves, its
      // own speed carries the playhead and the gap closes in scrubTime. The playhead aims at where the pointer is,
      // never ahead of it: a playhead sent on ahead overshoots a pointer that slows down onto a spot.
      const late = this.scrubInterval + this.scrubDelay + QUANTUM / sampleRate;
      const since = currentTime - this.scrubMovedAt;
      // Settled where the pointer stopped, it stays until the pointer goes somewhere else
      const following =
        !this.scrubSettled && this.scrubVelocity !== 0 && since <= Math.min(late, FOLLOW_TIME + this.scrubDelay);
      if (!following) this.scrubVelocity = 0;
      // A pointer still for STOP_TIME has stopped, and the playhead goes to exactly where it is, not a slack short
      const stopped = !following && currentTime - this.scrubStillSince >= STOP_TIME;
      // With the pitch lock on the sound replays the playhead's path a latency late (Bibby's follow mode), so the
      // playhead must not run on past the pointer between its moves and come back: it never passes the pointer's last
      // position. Aimed right at a moving pointer it would reach that position before the next move and stop and go at
      // the pointer's rate; aimed half a message interval behind, it rarely does, and moves as smoothly as a whole
      // interval behind (0.13 against 0.12 of speed change per quantum, 0.41 aimed at the pointer) for 10 ms less lag.
      const lag = pitchLock && following ? this.scrubVelocity * late * FOLLOW_AIM : 0;
      const aim = stopped ? this.scrubPointer : this.scrubTarget - lag;
      const gap = this.clamp(aim) - this.position;
      const time = Math.max(s.scrubTime, QUANTUM / sampleRate);
      let pulled = Math.min(Math.max(this.scrubVelocity / this.rate + gap / (this.rate * time), -MAX_SPEED), MAX_SPEED);
      if (pitchLock) {
        // No faster than lands exactly on the pointer within this quantum
        const last = this.clamp(stopped ? this.scrubPointer : this.scrubTarget);
        const room = (last - this.position) / ((this.rate * QUANTUM) / sampleRate);
        if (pulled > 0) pulled = Math.min(pulled, Math.max(room, 0));
        else if (pulled < 0) pulled = Math.max(pulled, Math.min(room, 0));
      }
      // Past the pointer in the way it moves, the playhead slows down to a hold rather than turn back: a turn the
      // pointer did not make is heard as a wobble. It gets no further past than about scrubTime at the pointer's speed.
      const passed = !stopped && this.scrubWay !== 0 && Math.sign(pulled) === -this.scrubWay;
      // Once the pointer stops after moving, the playhead has to end up exactly there. With the pitch lock on it glides
      // the rest of the way, to the last half sample, and the sound follows it there. A record (the lock off) restarts
      // there if it stopped off the pointer: one fade, where the record is silent anyway.
      const near = Math.abs(gap) < (pitchLock && stopped ? 0.5 : HOLD_TIME * this.rate);
      if (stopped && !this.scrubSettled) {
        if (!pitchLock && !near) this.seek(this.scrubPointer);
        this.scrubTarget = this.scrubPointer;
        this.scrubSettled = true;
        this.fitCount = 0;
        speed = pitchLock && !near ? pulled : 0;
      } else if ((following ? Math.abs(pulled) < CRAWL_SPEED : near) || passed) {
        // Held still. With the pitch lock on, Bibby freezes and keeps sounding the slice under the playhead. With it
        // off the deck is a record, and a held record is silent: the level fades out, and the pitch lock is not
        // switched on, which would move the position the stream reports.
        speed = 0;
      } else {
        speed = pulled;
      }
      level = 1;
      if (!pitchLock) {
        // A settled scrub stops the platter at once: the stream was just restarted where the pointer is, or is there
        this.platter = this.scrubSettled && speed === 0 ? 0 : this.platter;
        this.platter += (speed - this.platter) * (1 - Math.exp(-QUANTUM / sampleRate / PLATTER_TIME));
        // Bibby keeps the pitch within 3 octaves of the source. A slower record would be stretched instead, and at
        // 0 frozen, and either would put in the engine's output what the record does not hold, which a turn then
        // reads back. A record that slow is near silent anyway: it fades out just above, and below it the engine
        // waits, still sounding only while the fade ends.
        const slowest = Math.max(PLATTER_STOP, 1 / (8 * 2 ** (s.pitch / 12) * (this.rate / sampleRate)));
        const slow = Math.abs(this.platter) < slowest;
        speed = slow ? (Math.sign(this.platter) || this.way) * slowest : this.platter;
        level = Math.abs(this.platter) < slowest * PLATTER_FADE ? 0 : 1;
        waiting = slow && this.gate === 0;
      }
    }

    if (waiting) {
      this.speed = 0;
      for (const out of output) out.fill(0);
      return;
    }
    if (speed !== 0) this.way = Math.sign(speed);
    this.speed = speed;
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
      // The end is where the sound reaches it: the playhead gets there a latency earlier with the pitch lock on
      const heard = this.heard();
      const past = speed > 0 ? heard >= this.length : speed < 0 && heard <= 0;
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
    state.position = this.parked ?? this.position;
    // Where the sound is, measured from the frames the output is made of: a latency behind `position` while it moves
    state.heard = this.heard();
    state.speed = this.speed;
    state.time = currentTime + QUANTUM / sampleRate; // when this position reaches the output, in context time
    state.playing = this.playing;
    state.scrubbing = scrubbing;
    state.peak = this.peak;
    state.latency = this.wasm.bibby_latency(this.source);
    state.fftSize = this.wasm.bibby_fft_size(this.source);
    state.resyncs = this.wasm.web_stat(this.source, 0);
    state.turns = this.wasm.web_stat(this.source, 5);
    state.stalls = this.wasm.web_stat(this.source, 1);
    state.handled = this.handled;
    this.port.postMessage(state);
    this.peak = 0;
  }
}

registerProcessor("bibby", BibbyProcessor);
