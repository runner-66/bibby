# Bibby for the Web Audio API

[Bibby](https://github.com/runner-66/bibby) is a real-time time-stretch, pitch-shift and formant engine. This package
runs it on the audio thread as an AudioWorklet processor. A track can play at any speed, forwards or backwards, with or
without the pitch locked. It can also follow a pointer like a platter: it plays the audio in reverse when dragged
backwards, and holds the sound under the playhead when the pointer stops.

| export | file | what |
|---|---|---|
| `bibby` | `bibby.js`, `bibby.d.ts` | main-thread wrapper |
| `bibby/processor` | `bibby-processor.js` | the processor; it imports nothing, so serve it as it is |
| `bibby/wasm` | `bibby_worklet.wasm` | the engine and its JavaScript input callback |

```js
import { compileBibby, createBibbyNode } from "bibby";
// With a bundler, import the two files as URLs (Vite: "bibby/processor?url", "bibby/wasm?url").
import processorUrl from "bibby/processor?url";
import wasmUrl from "bibby/wasm?url";

const context = new AudioContext();
// Compile once, while the audio decodes
const [module, audio] = await Promise.all([compileBibby(wasmUrl), decode(context)]);
const node = await createBibbyNode(context, { module, processorUrl });
node.connect(context.destination);

const channels = Array.from({ length: audio.numberOfChannels }, (_, c) => audio.getChannelData(c));
await node.load(channels, { rate: audio.sampleRate }); // moves the samples to the audio thread
node.set({ speed: 0.75, pitchLock: true });
node.play();

// Scrubbing: follow the pointer, in frames of the track. Let go with null.
node.set({ scrubHold: 0.12 }); // or let a pointer that stops sending moves let go after 120 ms
node.set({ scrubTime: 0.02, scrubRestart: 0.015 }); // follow the pointer closely, see "Scrub latency" below
node.scrub(seconds * audio.sampleRate, 250);
node.scrub(null);

node.addEventListener("state", ({ detail }) => {
  // detail.position (track frames) reaches the output at detail.time (context time)
});
```

- **Loading:** creating an engine takes 15 to 25 ms of the audio thread. A track with the same channel count and rate
  as the one before reuses its engine. A stereo track at the context's rate reuses the warm-up engine. Either way the
  load costs about nothing, and the stream cuts to the new track with no crossfade from the old one.
- **Warm-up:** the processor runs every engine path once over its first 30 or so quanta, so the first played block is
  not slow. Messages are answered during warm-up. Pass `warmUp: false` to skip it.
- **Channels:** a track has 1 to 8 channels. A mono track plays on every output channel. Track channels with no
  output channel are left out (`outputChannelCount`, 2 by default).
- **Scrubbing with `pitchLock` off is a record:** the speed is heard as pitch, so the platter has weight and eases
  to the pointer's speed over 30 ms. A held scrub is silent, as a held record is. A turn reads back over what was just
  played, so a scratch turns without restarting the stream.
- **Held scrub with `pitchLock` on:** it keeps sounding the slice under the playhead.
- **Scrub latency:** the playhead follows the pointer's speed, fitted to the pointer's moves (pass `at`, the pointer
  event's `timeStamp`, to `scrub`), and closes the rest of the gap in about `scrubTime`. It never runs ahead of the
  pointer, so it does not overshoot one that stops. With `pitchLock` on, the engine has about half a frame of audio
  queued (`bibby_latency`, 46 ms at 44.1 kHz), made at the speed it had, so a change of scrub speed is heard that late.
  `scrubFrame: 2` or `4` scrubs with an engine of half or a quarter of the frame, heard in about 23 or 12 ms, which
  sounds rougher. `scrubRestart` restarts the stream at the new speed when a drag starts from rest, once waiting for
  the queued audio would leave the sound more than this many seconds behind. Measured with pointer messages at 60 Hz,
  a steady drag is heard 47 ms behind the pointer with the defaults and 37 ms with
  `{ scrubTime: 0.02, scrubRestart: 0.015 }`, which starts it within 17 ms.
- **Drift:** each state report has `drift`, how far the sound runs from `position` in frames, and `speed`, the speed
  of the last block. The sound heard is at about `position + drift`.

MIT licensed. See `LICENSE.txt`.
