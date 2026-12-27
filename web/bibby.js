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

// The main-thread side of bibby-processor.js: compiles bibby_worklet.wasm, adds the processor to a context and
// wraps the node in promises and events. Types are in bibby.d.ts.
//
// Messages the node sends (port): "warm" when warm-up ends, "ready" or "error" in answer to a load, "dropped",
// "ended" when playback runs off the end with loop off, and "state" every reportInterval seconds.

const processorAdded = new WeakMap();
let NodeClass = null;

// A WebAssembly.Module of bibby_worklet.wasm. Compile it on the main thread, in parallel with decoding audio, and
// pass it to every node: the audio thread then only instantiates it.
export async function compileBibby(source = new URL("./bibby_worklet.wasm", import.meta.url)) {
  if (source instanceof WebAssembly.Module) return source;
  if (source instanceof ArrayBuffer || ArrayBuffer.isView(source)) return WebAssembly.compile(source);
  const response = source instanceof Response ? source : await fetch(source);
  if (!response.ok) throw new Error(`Could not fetch ${response.url}: ${response.status}`);
  // compileStreaming needs the application/wasm type; a server that sends another falls back to bytes
  if (WebAssembly.compileStreaming && response.headers.get("Content-Type")?.startsWith("application/wasm")) {
    return WebAssembly.compileStreaming(response);
  }
  return WebAssembly.compile(await response.arrayBuffer());
}

// Adds the processor to a context, once per context
export function addBibbyProcessor(context, url = new URL("./bibby-processor.js", import.meta.url)) {
  let added = processorAdded.get(context);
  if (!added) {
    added = context.audioWorklet.addModule(url);
    processorAdded.set(context, added);
    added.catch(() => processorAdded.delete(context));
  }
  return added;
}

export async function createBibbyNode(context, options = {}) {
  const { module, processorUrl, warmUp = true, outputChannelCount = 2 } = options;
  const [compiled] = await Promise.all([compileBibby(module), addBibbyProcessor(context, processorUrl)]);
  NodeClass ??= defineNodeClass();
  return new NodeClass(context, compiled, { warmUp, outputChannelCount });
}

// AudioWorkletNode exists only in browsers, so the class is made on first use: importing this file elsewhere
// (server rendering, tests) does not throw.
function defineNodeClass() {
  return class BibbyNode extends AudioWorkletNode {
    #pending = new Map();
    #nextId = 1;
    #sent = 0;
    #resolveWarm;

    constructor(context, module, { warmUp, outputChannelCount }) {
      super(context, "bibby", {
        numberOfInputs: 0,
        numberOfOutputs: 1,
        outputChannelCount: [outputChannelCount],
        processorOptions: { module, warmUp },
      });
      this.state = null;
      this.warmed = warmUp ? new Promise((resolve) => (this.#resolveWarm = resolve)) : Promise.resolve(false);
      this.port.onmessage = (event) => this.#onMessage(event.data);
      this.addEventListener("processorerror", () => {
        for (const { reject } of this.#pending.values()) reject(new Error("The Bibby processor stopped."));
        this.#pending.clear();
      });
    }

    // Resolves once the track is in the engine. Transferring (the default) moves the samples to the audio thread
    // and leaves the arrays empty here; transfer: false sends copies.
    load(channels, { rate = this.context.sampleRate, position = 0, transfer = true } = {}) {
      const buffers = transfer ? [...new Set(channels.map((channel) => channel.buffer))] : [];
      return this.#request({ type: "load", channels, rate, position }, buffers);
    }

    drop() {
      return this.#request({ type: "drop" }).then(() => undefined);
    }

    play() {
      this.#post({ type: "play" });
    }

    pause() {
      this.#post({ type: "pause" });
    }

    seek(position) {
      this.#post({ type: "seek", position });
    }

    // Follow a pointer at `position` frames, or let go with null. `at` is when the pointer was there, on the
    // performance.now() clock: a pointer event's timeStamp, or now. It is sent as context time at the speakers, so the
    // processor can tell the pointer's speed from its moves and aim at where it will be when the sound is heard.
    scrub(position, slack = 0, at = performance.now()) {
      const { contextTime, performanceTime } = this.context.getOutputTimestamp();
      const time = performanceTime > 0 && position !== null ? contextTime + (at - performanceTime) / 1000 : undefined;
      this.#post({ type: "scrub", position, slack, time });
    }

    set(settings) {
      this.#post({ type: "settings", settings });
    }

    // Messages sent so far. A state report whose `handled` has reached this count, read just after a command, follows
    // that command: a seek has landed, a play has started.
    get sent() {
      return this.#sent;
    }

    #post(message, transfer) {
      this.#sent++;
      this.port.postMessage(message, transfer);
    }

    #request(message, transfer = []) {
      const id = this.#nextId++;
      return new Promise((resolve, reject) => {
        this.#pending.set(id, { resolve, reject });
        this.#post({ ...message, id }, transfer);
      });
    }

    #onMessage(message) {
      const pending = message.id === undefined ? undefined : this.#pending.get(message.id);
      if (pending) this.#pending.delete(message.id);
      switch (message.type) {
        case "state":
          this.state = message;
          break;
        case "ready":
          pending?.resolve({
            length: message.length,
            rate: message.rate,
            fftSize: message.fftSize,
            latency: message.latency,
          });
          break;
        case "dropped":
          pending?.resolve();
          break;
        case "error":
          if (pending) pending.reject(new Error(message.message));
          break;
        case "warm":
          this.#resolveWarm?.(message.finished);
          break;
      }
      if (!pending) this.dispatchEvent(new CustomEvent(message.type, { detail: message }));
    }
  };
}
