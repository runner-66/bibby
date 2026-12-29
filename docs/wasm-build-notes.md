# Notes: reworking the wasm build for app hosts

These notes came from planning a move of Composer (a lyrics/TTML editor) from Signalsmith Stretch to
Bibby, for both timeline scrubbing and normal playback at a changed speed, with or without pitch
lock. The current wasm targets are good enough for the demo but not for an app that embeds the
engine. This is the list of what to change here, so the app does not carry workarounds.

## Status in 0.2.0

Done:
- `bibby_worklet.wasm` (engine + `web/host.cpp`) replaces the demo-only `bibby_web.wasm`. It is built
  in the release, zipped with `bibby_wasm.wasm`, and shipped in the npm package.
- `web_create(channels, in_rate, out_rate, xfade)`, up to 8 channels, plus `web_max_channels`,
  `web_block_size`, and `web_stat` with four counters. Both modules export the same C API list
  (`BIBBY_WASM_API` in `CMakeLists.txt`). `bibby_get_stats` needs a struct in the heap, so the
  worklet host reads stats through `web_stat`.
- `web/bibby-processor.js` (reusable, no imports) and `web/bibby.js` + `bibby.d.ts` (wrapper). The
  demo runs on them. Messages, events and settings are listed in the wrapper and the types.
- The processor takes a precompiled `WebAssembly.Module`. Warm-up runs over the first quanta, not in
  the constructor, so messages are answered at once, and a load cuts it short.
- Scrub hold timeout (`scrubHold`), `ended`, `dropped`, load and drop answered by id, and input
  rate separate from the context rate.
- New C API `bibby_seek_cut`: a seek with no crossfade. The processor reuses a source for a track
  with the same channels and rate, and a stereo track at the context rate takes over the warm-up
  source. Most loads then skip the 15 to 25 ms create.
- `BIBBY_WASM_MEMORY` cache option for the heap size.
- The npm package is staged by `web/pack.mjs` (version from `CMakeLists.txt`), packed by CI on every
  push (the `bibby-npm` artifact), and attached to each release as a tarball. `bibby@0.2.0` was
  published by hand and 0.3.0 staged by hand. From 0.4.0 each version tag stages the package on npm
  from `release.yml`, once every build of the release has passed, with npm trusted publishing (no
  token): the package's npm settings name this repository and `release.yml` as a publisher that may
  only stage. A maintainer then approves the staged version, with 2FA, to publish it.

Still open:
- **`bibby_create` is slow in wasm** (15 to 25 ms). `measure()` builds the whole source once to
  count bytes, then builds it again. Counting without the work that fills tables, or caching the
  tables per rate, would cut it about in half. A track with a new channel count or rate still pays
  this on the audio thread.
- **The first `web_process` after a fresh create takes about 11 ms** (cold code). The warm-up covers
  this only for the source it warmed. In Node, the slowest warm-up quantum was 27 ms. The output is
  silent then, but messages wait for that quantum.
- No test yet runs the packed tarball through a bundler (Vite `?url` imports). Composer will be the
  first consumer that does.

## What is wrong with the current outputs

1. **`bibby_wasm.wasm` (the released artifact) cannot play a song.**
   - `bibby_create` takes `fill` as a C function pointer. A standalone module with no JS runtime has
     no way to turn a JS function into one, and the module imports nothing, so a host cannot supply
     input from JavaScript.
   - The heap is fixed at 32 MiB (`-sALLOW_MEMORY_GROWTH=0 -sINITIAL_MEMORY=33554432`). A song has
     to live outside it: a 4 minute stereo track at 48 kHz in float32 is about 92 MB, and Composer
     allows sources up to 1 hour.
   - So the only usable module is `bibby_web.wasm`, and that is built for the demo, not released.
2. **`web/host.cpp` is a demo host, not a supported API.**
   - `kChannels = 2` is a hard limit. `web_create` returns NULL for anything wider, and the caller
     gets no reason.
   - `web_create` passes the same rate as `in_rate` and `out_rate`. A host that decodes at the
     file's own rate and plays at the AudioContext rate cannot say so.
   - `kBlock = 1024` output frames per call is fine, but it is not documented as part of the API.
   - Exports differ between the two targets: `bibby_web` lacks `bibby_set_ratios` and
     `bibby_get_stats` (only `web_stat` reaches two counters).
3. **There is no package.** `web/worklet.js` mixes engine hosting with demo concerns (loop,
   settings object, meters). An app has to copy it and maintain a fork.
4. **Start-up cost sits in the worklet constructor.**
   - The processor receives wasm *bytes* and compiles them synchronously
     (`new WebAssembly.Module`) on the audio thread.
   - `warmUp()` then runs for about 75 ms on a desktop, before the processor answers any message.
     Composer requires a track to be ready to scrub about as fast as with Signalsmith, whose
     worklet is plain JS and starts immediately.

## Changes to make

1. **Promote the web host to a released target.** Rename it to something like
   `bibby_worklet.wasm` (engine + host, `env.fill` import), build it in `release.yml` and ship it
   next to `bibby_wasm.wasm`. Keep `bibby_wasm.wasm` for hosts that keep input in the wasm heap,
   and document that limit in `integration.md`.
2. **Widen the host API.**
   - `web_create(channels, in_rate, out_rate, xfade)`.
   - Raise or remove the channel cap (or document "downmix to 2 first" and return a distinct error
     code).
   - Export the same C API surface from both targets: `set_ratios`, `get_stats`.
   - Expose the output block size as a constant export (`web_block_size()`).
3. **Make a reusable worklet** (`web/bibby-processor.js` or similar), with no imports so a bundler
   can serve it verbatim:
   - Accept a precompiled `WebAssembly.Module` in `processorOptions` (fall back to bytes). The host
     can then `compileStreaming` on the main thread in parallel with audio decoding.
   - Messages: `load(channels, rate)` with transferable channels, `drop`, `play`, `pause`,
     `seek(frame)`, `deck(speed, pitchLock, pitch, formantHold, formant)`,
     `scrub(frame | null, slack)`, `gain(value)`.
   - Scrub and play share one source and one copy of the track, as in the demo: scrub overrides
     the deck speed while a target is set.
   - A **scrub hold timeout**: with no new target for N ms, the gate ramps to 0 on the audio thread.
     App hosts want a short sustain, not an indefinite freeze, once the pointer stops sending
     moves.
   - Position reports: `{ frame, contextTime, playing }` at a configurable rate. The app derives
     its media clock from them, so the pair must be exact (position at a known output time). The
     demo already does this; keep it in the reusable version.
   - `ended` event when the transport passes the end with looping off.
   - **Warm-up off the critical path:** post `ready` before warming up, and warm up in slices
     across the first quanta, or make it opt-in (`processorOptions.warmUp`). Measure that the first
     real block still meets the deadline.
4. **Publish an npm package** from `release.yml` on the same `v*` tag. The name and scope are to be
   decided (the Composer maintainer will review). Contents:
   - `exports["./wasm"]`: the worklet module
   - `exports["./worklet"]`: the processor script
   - `exports["."]`: a small typed main-thread wrapper, `createBibbyNode(context, module)`, returning
     an `AudioWorkletNode` subclass or wrapper with promise-returning `load` and `drop`
   - `.d.ts`, the license and the README section on hosting.
   - Test it in `web/test` with Playwright by loading the packed tarball, not the demo files.
5. **Memory per instance.** Each worklet instance gets its own 32 MiB heap. One stereo source needs
   about 2 MB at 48 kHz, so consider lowering `INITIAL_MEMORY` for the worklet target, or make it
   a build option, and document the per-node cost.

## Pitch behaviour an app host relies on

- `pitchLock = 1` matches `HTMLMediaElement.preservesPitch = true`. `pitchLock = 0` must sound like
  a media element with `preservesPitch = false`: speed moves the pitch. Composer maps its
  "Preserve pitch" setting to this flag for playback and scrubbing alike.
- A held scrub (speed 0) with the lock on keeps sounding the slice under the playhead. With the lock
  off the deck is a record and a held scrub is silent: the worklet fades it out, and runs no engine
  below the slowest speed Bibby plays a record at without stretching it. Keep these rules inside the
  reusable worklet, so every host gets them.
