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
- **Held scrub:** a held scrub always sounds at the source pitch, even with `pitchLock` off. A freeze with the lock off
  would sound three octaves down.

MIT licensed. See `LICENSE.txt`.
