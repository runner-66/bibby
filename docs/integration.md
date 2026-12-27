# Using Bibby in the DJ app

## One source per track or stem

```c
static void fill(void *user, int64_t pos, int frames, float **chans);  // your decoder's buffer

bibby_source *s = bibby_create(fill, track, 2, 44100, deviceRate,
                               0.1f /*minFactor*/, 0 /*driftTol: default*/, 0 /*xfade*/);
bibby_seek(s, cuePoint);

// in the audio callback
bibby_set_deck(s, speed, pitchLock, pitchSemitones, formantHold, formantShift);
bibby_set_crisp(s, crisp);
bibby_process(s, out, frames);
```

## Memory

One source is one block, allocated in `bibby_create` and freed in `bibby_destroy`. `bibby_memory_size`
gives its size without creating it. The wasm modules have a fixed 32 MB heap (`BIBBY_WASM_MEMORY` in
`CMakeLists.txt`, `-DBIBBY_WASM_MEMORY=<bytes>` to change it), which holds about 15 stereo sources at 44.1 kHz.
Each AudioWorklet node gets a heap of its own. `bibby_create` returns NULL when the memory is not there. Create
sources outside the audio callback.

Creating a source takes milliseconds (15 to 25 ms in wasm), longer than an audio block. To put a different track
on a deck, keep the source and call `bibby_seek_cut`: it restarts the stream with no crossfade from the old track,
and costs nothing. The web processor does this for any track with the channels and rate of the one before.

## Block sizes and rates

At 44.1 to 96 kHz any block size works. At 192 kHz and above one internal step can take longer
than a 256-frame block lasts, so use 1024 frames or more there. Leave `drift_tol` at 0 to get a
quarter of a second at every rate. A fixed 11050 at 384 kHz is only 29 ms, and a tempo jump then
resyncs.

## Threads

Calls on one source must never overlap. There are no locks or atomics inside. Have the UI write
its knob values somewhere thread-safe, and read them in the audio callback just before
`bibby_process`. Different sources are independent.

`fill` runs on the audio thread. It must not block, allocate or touch the disk. Decode ahead into
memory. A negative `frames` means read backwards.

## Controls

| argument | meaning |
|---|---|
| `speed` | signed playback rate from the tempo fader or platter. 0 holds, negative is reverse |
| `pitch_lock` | 1: speed changes tempo only. 0: pitch follows speed like a record |
| `pitch_semitones` | pitch knob, added on top |
| `formant_hold` | 1: the spectral envelope stays with the source. 0: it follows the pitch |
| `formant_shift_semitones` | formant knob, used only while `formant_hold` is 1 |
| `bibby_set_crisp` | 0 to 1, sharper highs from grains. A slider fits better than a button |
| `bibby_set_limiter` | output ceiling, linear. 0 (off) by default. See below |

Formant hold is meant for vocal stems. Sparse tonal material pitched an octave or more under it
comes out a few dB quieter (3 to 9 dB for a lone tone an octave up), so don't switch it on for
every stem.

## Peaks above full scale

Stretching moves the phases of a mix against each other, so a loud master with no headroom can
come out several dB over full scale (up to about 6 dB on a loud, clipped master, 3 to 4 dB on
most). **By default bibby does not limit, and `bibby_process` can return samples above 1.0.** A
host that writes 16-bit audio or hands the samples to a device without headroom will clip them,
and that clipping is audible as distortion. Turn each deck down (3 to 6 dB covers most
material), or limit on the master bus after the decks are mixed. The mixer is the right place for
this, since it knows how loud the sum is.

`bibby_set_limiter(s, ceiling)` switches on an optional limiter for hosts that send bibby's output
straight to a device with no mixer in between. It can affect the output quality. Its gain
moves over 20 ms, so a loud drum hit gets its peak cut more than its body, and on a hot master that
softens snares and lowers the level by 2 dB or more. On a loud rock master a snare's
peak to body ratio fell by about 0.3 to 0.5 dB, and by 4 dB or more for the loudest hits, and the
snares were audibly buried when compared with the unlimited output. Use it only when nothing
downstream can take the overshoot. The limiter's 20 ms lookahead brings
peaks down to the ceiling and leaves everything under it alone. Where the input was hard clipped
its clipping is kept (see below for what counts), so a track that was
clipped on purpose does not pump. Those regions pass through a soft knee that starts 1 dB under
the clip level and never goes above it, which takes the plateau down by about 0.2 dB. With no
stretch and no pitch change, input within the ceiling comes out unchanged, clipped or not. Clipping
means runs of three or more equal samples at 0.9 or above, with a second run at the same level
within 100 ms. One such run alone does not count, since music has them by chance. A synthetic
square wave that stays at one level above 0.9 is treated like a clipped one. To turn it on or off, call
`bibby_set_limiter` before the first `bibby_seek`. Pitch shift and varispeed can still
overshoot the ceiling by a fraction of a dB, from the resampler.

## How soon a change is heard

Bibby's own delay at 44.1 kHz, on top of the device's output buffer:

| change | delay |
|---|---|
| platter reverse or stop | under 1 ms |
| pitch knob, or speed with pitch lock off | about 4 ms |
| speed with pitch lock on | about 45 ms |
| formant knob or formant hold | 80 to 105 ms |

The formant delay comes from the stage sitting ahead of the vocoder. It is short enough for a knob but not for a rhythmic on/off effect.

## Things the app has to handle

- **Standstill with pitch lock off.** Pitch is limited to three octaves either way. Below 1/8
  speed the sound stays three octaves down, and at speed 0 Bibby holds it as a drone. A real
  record goes silent. Fade the track out as the platter speed approaches zero.
- **Standstill with pitch lock on.** Speed 0 holds the current sound. Mute it if a stopped deck
  should be quiet.
- **Turns.** A change of direction reads back over what was just played, about a quarter second of
  output, so a scratch turns without a restart. Reading back past that, or past where the stream
  started at a seek, restarts the stream there, with the crossfade.
- **Speed is pitch with the lock off.** A platter's speed is heard as its pitch, so give it some
  weight: a speed that steps with every pointer or jog message buzzes. The worklet eases it over
  30 ms.
- **Position.** `bibby_get_position` is where the output should be. For a few seconds after a
  large tempo jump the audio trails or leads it by a few milliseconds.
- **Resyncs.** If the position error ever exceeds `drift_tol`, Bibby restarts at the right spot.
  Pass a non-zero `xfade` (512 is reasonable) so such restarts and your own seeks fade.
