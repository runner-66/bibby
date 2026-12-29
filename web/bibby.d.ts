// SPDX-License-Identifier: MIT
// Copyright (c) 2026 runner-66

/** Engine settings. Every field is optional in `set`; the defaults are shown. */
export interface BibbySettings {
  /** Signed play speed. 1 */
  speed: number;
  /** Keep the pitch while the speed changes, as HTMLMediaElement.preservesPitch. true */
  pitchLock: boolean;
  /** Pitch shift in semitones. 0 */
  pitch: number;
  /** Keep the spectral envelope where the source had it. false */
  formantHold: boolean;
  /** Formant shift in semitones, while formantHold is on. 0 */
  formant: number;
  /** Grain path for the highs, 0 to 1. 0 */
  crisp: number;
  /** Output gain, linear. 1 */
  gain: number;
  /** Jump back to the start at the end instead of stopping. false */
  loop: boolean;
  /** Seconds a scrub lasts with no new scrub call before it ends as if released. 0: until released. */
  scrubHold: number;
  /** Seconds the playhead takes to close most of the gap to a scrub's pointer. 0.04 */
  scrubTime: number;
  /**
   * The engine's FFT frame: 0 for the default (4096 at 44.1 or 48 kHz), or a power of two from 512 up to the default;
   * a larger one gets the default. With pitch lock the sound trails the playhead by about half a frame (`latency`),
   * so a smaller frame is heard sooner and sounds rougher, low voices and bass most. A change remakes the engine,
   * heard as a cut. 0
   */
  fftSize: number;
  /** Seconds between state reports. 1/60 */
  reportInterval: number;
}

export interface BibbyState {
  type: "state";
  /** Track frame of the output at `time` */
  position: number;
  /**
   * Track frame of the sound at `time`, measured from the frames the output is made of. With the pitch lock on the sound
   * replays the playhead's path `latency` frames of output late: it trails a moving playhead, stops where the playhead
   * stopped and turns where it turned, and never runs past it. With the lock off it is at `position`.
   */
  heard: number;
  /** Speed of the block that reached the output at `time`: signed, 0 while held. With `time`, carries the heard
   * position on between reports. */
  speed: number;
  /** Context time at which `position` reaches the output */
  time: number;
  playing: boolean;
  scrubbing: boolean;
  /** Peak output level since the last report */
  peak: number;
  /** Output frames the sound trails the playhead by, with the pitch lock on */
  latency: number;
  /** FFT frame of the engine in use */
  fftSize: number;
  resyncs: number;
  /** Times the stream turned round in place with the pitch lock on, since the engine was made */
  turns: number;
  stalls: number;
  /** Messages the processor had handled when it made this report; compare with BibbyNode.sent */
  handled: number;
}

export interface BibbyTrack {
  /** Frames */
  length: number;
  /** Sample rate the track was loaded at */
  rate: number;
  fftSize: number;
  latency: number;
}

export interface BibbyLoadOptions {
  /** Sample rate of the channels. The context's rate by default. */
  rate?: number;
  /** Frame to start at. 0 */
  position?: number;
  /** Move the samples to the audio thread, leaving the arrays empty. true */
  transfer?: boolean;
}

export interface BibbyNodeOptions {
  /** bibby_worklet.wasm: a compiled module, its bytes, or a URL. Next to this file by default. */
  module?: WebAssembly.Module | BufferSource | Response | URL | string;
  /** URL of bibby-processor.js. Next to this file by default. */
  processorUrl?: URL | string;
  /** Warm the engine up on the first quanta, so the first played block is not slow. true */
  warmUp?: boolean;
  /** Output channels. A mono track plays on all of them. 2 */
  outputChannelCount?: number;
}

/** The `detail` of each event a BibbyNode dispatches */
export interface BibbyEventMap {
  /** Every reportInterval seconds while a track is loaded */
  state: BibbyState;
  /** Playback ran off the end with loop off, after `handled` messages, as in a state report */
  ended: { type: "ended"; handled: number };
  /** Warm-up is over: finished false if a load cut it short */
  warm: { type: "warm"; finished: boolean };
  /** An error that answers no request */
  error: { type: "error"; message: string };
}

export interface BibbyNode extends AudioWorkletNode {
  /** The last state report, null before the first */
  readonly state: BibbyState | null;
  /** Resolves when warm-up ends: true if it ran through, false if skipped or cut short by a load */
  readonly warmed: Promise<boolean>;
  /** Messages sent to the processor so far. A report with `handled` at least this, read after a command, follows it. */
  readonly sent: number;
  /** Up to 8 channels of equal length. Replaces the loaded track. */
  load(channels: Float32Array[], options?: BibbyLoadOptions): Promise<BibbyTrack>;
  /** Frees the track and its engine */
  drop(): Promise<void>;
  play(): void;
  pause(): void;
  /** Track frame */
  seek(position: number): void;
  /**
   * Follow a pointer at `position` frames; null lets go. The pointer must move more than `slack` frames to count.
   * `at` is when the pointer was there, on the performance.now() clock (a pointer event's timeStamp). Default: now.
   */
  scrub(position: number | null, slack?: number, at?: DOMHighResTimeStamp): void;
  set(settings: Partial<BibbySettings>): void;
  addEventListener<K extends keyof BibbyEventMap>(
    type: K,
    listener: (event: CustomEvent<BibbyEventMap[K]>) => void,
    options?: boolean | AddEventListenerOptions,
  ): void;
  addEventListener(
    type: string,
    listener: EventListenerOrEventListenerObject,
    options?: boolean | AddEventListenerOptions,
  ): void;
  removeEventListener<K extends keyof BibbyEventMap>(
    type: K,
    listener: (event: CustomEvent<BibbyEventMap[K]>) => void,
    options?: boolean | EventListenerOptions,
  ): void;
  removeEventListener(
    type: string,
    listener: EventListenerOrEventListenerObject,
    options?: boolean | EventListenerOptions,
  ): void;
}

export function compileBibby(source?: WebAssembly.Module | BufferSource | Response | URL | string): Promise<WebAssembly.Module>;
export function addBibbyProcessor(context: BaseAudioContext, url?: URL | string): Promise<void>;
export function createBibbyNode(context: BaseAudioContext, options?: BibbyNodeOptions): Promise<BibbyNode>;
