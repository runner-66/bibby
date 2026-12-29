# Changelog

## 0.4.0

Scrubbing that stops and turns exactly where the position did, as the default. No limiter.

### Engine

- **Follow mode, the default.** With the pitch lock on, the output follows the position's path one latency late
  (`bibby_latency`, 51 ms at 44.1 kHz with the 4096 frame). A change of speed is heard that late and then at once,
  a stop lands exactly where the position stopped, and a turn exactly where it turned, within the stream: no restart,
  no crossfade, no resync. A tempo step settles within 70 ms of being heard. `bibby_set_follow(s, 0)` aims the output
  at the position instead, as before.
- **A tempo step settles in about 250 ms instead of 1 s** where the output aims at the position (`bibby_set_follow(s, 0)`,
  and always with the pitch lock off): the stretch factor closes a share of the error with every frame, falling off
  exponentially, where it was nudged a fixed amount.
- **Follow mode can be switched while the position moves**, by `bibby_set_follow` or the pitch lock: the output goes
  on where it is, and the position moves to where the new mode puts it, a latency's movement ahead of the output or on
  it. It used to jump ahead or stall for a latency to meet the position.
- **A seek is heard at once from the seek point.** In follow mode a position that moves when the stream starts jumps
  a latency's worth of movement ahead of the seek point, so the output can follow it from there.
- **`bibby_stats.heard` replaces `drift`**, in the same place in the struct: where the output is against the position,
  measured from the frames it is made of. Minus the distance moved in the last latency, in follow mode.
- **The limiter is gone**, with `bibby_set_limiter` and `bibby_run --limit`. It buried and smeared snares on loud
  masters; limit on the host's master bus instead.

### Web worklet and npm package

- **The playhead never passes the pointer** and the sound trails the playhead by the latency, stopping and turning where
  it did. Removed with that: the `follow`, `scrubFrame`, `scrubRestart` and `limiter` settings.
- **`fftSize`**: the engine's FFT frame, 512 up to the default. A smaller frame is heard sooner (26, 14 or 8 ms at
  2048, 1024 or 512) and sounds rougher. A change remakes the engine where the sound is.
- **Reports carry `heard`** in place of `drift`: the track frame of the sound, not an offset. Also `turns` and
  `fftSize`.
- **A track ends, or loops, when the sound reaches its end**, not when the playhead does a latency earlier.
- **A seek during the fade after a pause rests where it was sent.** It used to be made at once, the fade played on from
  there, and with the pitch lock on the position came to rest a few milliseconds past the seek point.

### Tests

- `bibby_tests` runs 4 tests at a time (`-j N` for another number), in about a third of the time.

### Builds and releases

- **Version tags stage the npm package instead of publishing it**, as the package's trusted publisher allows, and only
  once every build of the release has passed. A maintainer approves the staged version on npm, with 2FA. A tag with a
  suffix (v0.5.0-rc1) stages that version under `next`; it used to take the plain version from `CMakeLists.txt`.
- **The shared library's soname carries the minor version** (`libbibby.so.0.4`), since 0.4.0 changes the API, and the
  CMake package has a version file, so `find_package(bibby 0.4)` works and rejects other minor versions.
- CI also builds for Windows on ARM64, as releases do.
- **Releases no longer have macOS and iOS builds**, and CI no longer builds for them: nobody uses them yet, and the
  macOS runners kept stalling releases. The CMake build for them is unchanged, see the README.

## 0.3.0

Scrubbing that keeps up with the pointer, and a deck that plays like a record with the pitch lock off.

### Engine

- **Turns read back instead of restarting.** A change of direction plays back over the output of the last quarter
  second, the way a record turns back, so a scratch turns without a skip or a click. Going back past that, or past
  where the stream started at a seek, restarts the stream there with the crossfade, as before.
- **Exact position through speed changes with the pitch lock off.** Speed and pitch move together, and the output
  already made plays slower or faster, so the position follows the speed exactly. Before, each change could make the
  position jump by 30 to 40 ms.
- **`bibby_create_frame`**: `bibby_create` with a smaller frame, a power of two from 512 up to the default. With the
  pitch lock on, a speed change is heard after half a frame, so a source with a quarter of the frame follows a scrub
  about four times sooner and sounds rougher. It takes no more memory than `bibby_memory_size`.
- **Memory:** the read-back history makes a source larger. A stereo source at 44.1 kHz takes 2.9 MB (was 2.6 MB),
  and 5.6 MB at 96 kHz (was 5.0 MB). Hosts with a fixed heap should check `bibby_memory_size`.

### Web worklet and npm package

- **The scrub follows the pointer's speed.** The speed is fitted over the pointer's recent moves, and the remaining
  gap closes in about `scrubTime` (new setting, default 0.04 s). The playhead never runs ahead of the pointer, so it
  does not overshoot a pointer that stops. Once the pointer stops, the sound settles exactly where it stopped.
- **`scrub(position, slack, at)`**: `at` is when the pointer was there, such as a pointer event's `timeStamp`, so
  the speed is fitted to when the moves happened rather than when the messages arrived.
- **`scrubFrame`** (1, 2 or 4) scrubs on an engine with a half or a quarter of the frame. Experimental.
- **`scrubRestart`** restarts the stream at the new speed when a scrub starts moving from rest with the pitch lock
  on, instead of waiting for the queued audio. Default 0, off.
- **Reports carry `drift` and `speed`**: the sound heard is at about `position + drift`, and `speed` is the speed of
  the block heard. With these a host can draw where the sound is during a scrub.
- **Scrubbing with the pitch lock off plays like a record.** The platter has weight: its speed eases to the pointer's
  over 30 ms, instead of stepping at every pointer message, which buzzed. Below the slowest speed Bibby can play
  without stretching, the sound fades out, and the engine stops running.

#### Changed behavior

- **A held scrub with the pitch lock off is now silent**, as a held record is. Before, it sounded the slice under the
  playhead at the source pitch. With the pitch lock on, a held scrub still sounds that slice.

### Demos

- **Pitch follows speed while the lock is off.** In the web demo and the Android app, with the pitch lock off the
  pitch moves with the speed. When the lock goes back on, the pitch stays where the speed took it. This is app logic
  on top of `bibby_set_deck`, and the demos show how to do it.
- **The Android app scrubs like the web demo**: the same pointer follower, record-style scrubbing and silent holds.

### Releases

- CI packs the npm package on every push, as the `bibby-npm` artifact.
- Each version tag publishes the package to npm with trusted publishing, with provenance. The GitHub release notes
  come from this file.

## 0.2.1

- State reports and `ended` count the messages handled, so a host can tell when a seek has landed, and whether an
  end follows its seek.
- The node's events are typed with an event map, for `addEventListener` and `removeEventListener`.

## 0.2.0

- The AudioWorklet host is released as `bibby_worklet.wasm`, with a reusable processor, a wrapper and the `bibby`
  npm package.
- `bibby_seek_cut`, and sources are reused across loads of like tracks.
- The worklet warms up over its first quanta, instead of in its constructor.
- Relicensed under the MIT License.

## 0.1.0

- First release: the C API, `bibby_run`, the web demo and the experimental Android support and bench app, with
  prebuilt binaries for Linux, macOS, Windows, Android, iOS and wasm.
