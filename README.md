# Bibby

A real-time time-stretch, pitch-shift and formant engine. It is a pull-based resample source:
the engine asks the host for input through a callback and renders exactly the number of output
frames it is asked for.

- C++17, a handful of source files (`src/`, see the top of `source.h`) and a header-only FFT, no dependencies.
- C API (`include/bibby.h`), so Kotlin/JNI, Swift and JavaScript/wasm can all call it directly.
- `bibby_process` never allocates, locks or makes system calls. All memory is allocated in
  `bibby_create`, as one block, and a failed allocation is a NULL return in every build, with or
  without exceptions. `bibby_memory_size(channels, in_rate)` tells a host how much that is (a stereo
  source at 44.1 kHz takes 1.9 MB, at 96 kHz 3.6 MB, at 384 kHz 14 MB). A unit test counts `operator new` calls during processing and requires zero.
- Output is independent of the host block size and bit-identical between runs.
- Pitch changes and varispeed run through a 32-tap windowed sinc, flat to 18 kHz at 44.1 kHz. At
  the source pitch it is a plain copy.

There is one engine, not two. The formant stage sits in front of the vocoder and is a plain copy
while the formant argument is 1, so it can be switched on and off per track, at any time, without
a click. `bibby_set_crisp` switches on
the grain path for the highs by an amount from 0 to 1. It is off by default.

A stretch can push a loud master past full scale, by 3 to 6 dB on a master with no headroom. Bibby
does not limit by default and can return samples above 1.0, so turn the deck down or limit on the
mixer's master bus. An optional lookahead limiter is there for hosts with no mixer, and it can soften
drum hits. See `bibby_set_limiter` in [docs/integration.md](docs/integration.md).

Two parts go further than a plain vocoder. Below about 1 kHz a second vocoder with twice the time per frame
stretches the lows, so 808s keep their overtones steady. Kicks found in that band play as recorded
for their first 30 ms. See [docs/design.md](docs/design.md).

## Try it in a browser

The demo is online at https://runner-66.github.io/bibby/. To run it yourself, with [Emscripten](https://emscripten.org) installed:

```sh
emcmake cmake -B build-wasm -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build-wasm
python3 web/serve.py
```

Then open http://localhost:8000 and load an audio file. You can change the settings while it plays
and drag either waveform to scrub. Ctrl and scroll over the close-up zooms it. The file is not uploaded anywhere. The page is in `web/`, and its
module is `bibby_worklet.wasm`: the engine plus `web/host.cpp`. The page runs it through `web/bibby.js` and
`web/bibby-processor.js`, the same files the npm package ships (see [Using it in a web page](#using-it-in-a-web-page)).

After building, test the page and its audio output with:

```sh
npm ci --prefix web
(cd web && npx playwright install chromium)
npm test --prefix web
```

## Using it in a web page

`web/bibby-processor.js` runs the engine as an AudioWorklet processor, and `web/bibby.js` is its main-thread side.
Together with `bibby_worklet.wasm` they make the npm package, which `node web/pack.mjs` stages in `build-npm/`. A
track stays in JavaScript memory and is read through the module's `env.fill` import, so its length is not limited
by the fixed wasm heap. The package README (`web/package/README.md`) shows the API. Hosts that need more than the
processor offers talk to `bibby_worklet.wasm` directly; `web/host.cpp` lists what it exports.

## Documentation

| file | contents |
|---|---|
| [docs/design.md](docs/design.md) | how it works and why |
| [docs/integration.md](docs/integration.md) | wiring it into the DJ app |
| [docs/testing.md](docs/testing.md) | how it is tested, and what is open |

## Releases

Each [release](../../releases) has prebuilt binaries. Every archive holds `bibby.h`, the license and this README.

| file | contents |
|---|---|
| `bibby-<version>-linux-x86_64.tar.gz`, `-linux-arm64` | `bibby_run`, `libbibby.a`, `libbibby.so`, a CMake package. Needs glibc 2.34 or newer, nothing else |
| `bibby-<version>-macos-universal.tar.gz` | the same for arm64 and x86_64 Macs, macOS 11 and up |
| `bibby-<version>-windows-x64.zip`, `-windows-arm64` | `bibby_run.exe` (no Visual C++ runtime needed), `bibby_static.lib`, `bibby.dll` with its import library `bibby.lib` |
| `bibby-<version>-android.zip` | `libbibby.so`, `libbibby.a` and `bibby_run` (for `adb shell`) per ABI, API 26 and up |
| `bibby-<version>-ios.zip` | `Bibby.xcframework`: the static library for devices and the simulator, iOS 13 and up |
| `bibby-<version>-wasm.zip` | `bibby_worklet.wasm` with `bibby-processor.js` and `bibby.js`, for an AudioWorklet; `bibby_wasm.wasm`, the bare C API |
| `bibby-<version>.tgz` | the npm package (`npm install <url of this file>`) |
| `bibby-bench-<version>.apk` | the Android app below |

To make one, set the version in `CMakeLists.txt` (`project(bibby VERSION x.y.z)`), commit, and push a tag
`vx.y.z`. `.github/workflows/release.yml` builds and tests everything and publishes the release once every
file is uploaded. A tag like `v0.2.0-rc1` makes a pre-release. The APK is signed with the keystore in the
repository secrets named at the top of that file; without them each release gets a different debug key.

## Building

```sh
# desktop (CLI, tests, benchmark)
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build
build/bibby_tests

# Android (needs the NDK, r30 is what CI uses). arm64-v8a, armeabi-v7a, x86_64 and x86, API 26 and up
cmake -B build-android -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26
ninja -C build-android   # -> libbibby.so, only the C API exported. Add -DBIBBY_TOOLS=ON for the tests and benchmark

# iOS (needs Xcode on a Mac, not tested yet)
cmake -B build-ios -G Xcode -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_ARCHITECTURES=arm64

# Web (needs Emscripten)
emcmake cmake -B build-wasm -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build-wasm   # -> bibby_worklet.wasm for an AudioWorklet, bibby_wasm.wasm with the bare C API
node web/pack.mjs     # -> build-npm/, the npm package
```

Build options:

| option | default | what it does |
|---|---|---|
| `BIBBY_TOOLS` | ON, OFF on Android, iOS and wasm | CLI, tests, benchmark. On Android they are programs for `adb shell` |
| `BIBBY_BUILD_SHARED` | ON on Android | also build `libbibby.so` or `bibby.dll`, exporting only the C API, for a JNI wrapper. With MSVC the static library is always `bibby_static.lib`, so it never clashes with the DLL's import library `bibby.lib` |
| `BIBBY_WARNINGS` | ON | `-Wall -Wextra -Wshadow` (`/W4` on MSVC) on every target |
| `BIBBY_WERROR` | OFF | warnings are errors, as in CI |
| `BIBBY_SANITIZE` | OFF | AddressSanitizer and UBSan, GCC and Clang |
| `BIBBY_INSTALL` | ON at top level | `cmake --install build --prefix DIR` installs the library, `bibby.h`, `bibby_run` and a CMake package |

Windows: `cmake -B build -A x64 && cmake --build build --config Release`. CI (`.github/workflows/ci.yml`)
builds with GCC and Clang, runs the tests under the sanitizers, builds with MSVC, builds and tests the
web demo with Emscripten, builds the library for the four Android ABIs, and runs the tests on an x86 emulator.

`android/` is a small app for trying the engine on a phone: pick a file, play it and move the controls like in the
web demo. It shows how long the audio callback takes and whether the stream underruns. Build it with
`cd android && ./gradlew assembleRelease` (JDK 17 or newer, the Android SDK in `ANDROID_HOME`) and install the
APK. Take numbers from the release build.

The core also builds with `-fno-exceptions -fno-rtti`. If you build it without CMake, pass
`-fno-math-errno -fno-trapping-math` as well. Without them the per-bin loops don't vectorise, and
the engine runs noticeably slower.

## API in one screen

```c
bibby_source *s = bibby_create(fill, user, channels, inRate, outRate,
                               0.1f /*minFactor*/, 0 /*driftTol: default*/, 0 /*xfade*/);
bibby_set_deck(s, speed, pitchLock, pitchSemitones, formantHold, formantShiftSemitones);
bibby_seek(s, 0);
bibby_process(s, out, n);          // out[c][0..n), returns the input position
```

`bibby_set_deck` is the whole DJ control surface. Call it from the thread that calls `bibby_process`:

- `speed` is signed. Varispeed and platter scrubbing both feed it. 0 holds, negative plays backwards. A turn reads
  back over the last quarter second or so of output, the way a record turns back, without restarting the stream.
- `pitchLock` 1 keeps the pitch while the speed changes. 0 lets the speed move the pitch like a record.
  Flipping it mid-stream, or scrubbing with it on, never restarts the stream.
- `formantHold` 1 keeps the spectral envelope where the source had it, so a pitched voice keeps
  its character. `formantShiftSemitones` moves it from there. `formantHold` 0 turns the stage off.

Lower level: `bibby_set_ratios(s, timeRatio, pitch, formant)` with `formant = pitch` for a hold.

`fill(user, pos, frames, chans)` must write `|frames|` samples per channel starting at input
position `pos`, reading backwards when `frames < 0`. A `time_ratio` of exactly 0 freezes.

## Tools

| command | what it does |
|---|---|
| `build/bibby_tests` | unit tests (FFT, level, timing, channels, pitch, rates, kick shape, freeze, reverse, deck controls, turns and record-style speed changes, frame size, no allocation, block-size independence, bad input, seeks and resyncs, memory, formant hold) |
| `build/bibby_bench` | CPU use and worst block time. `build/bibby_bench spikes`: worst block while the controls move |
| `build/bibby_run in.wav out.wav --stretch S --pitch ST` | render a file. Run it without arguments for the options (`--limit C` sets the output ceiling and turns the limiter on, the default 0 is off) |
| `./run_tests.sh` | the test corpus through Bibby, plain and with formant hold and crisp highs, measured |
| `tools/lint.sh` | the linters, as CI runs them: clang-format and clang-tidy, ruff, and for `web/` also ESLint, Stylelint and html-validate. Run `npm ci --prefix web` once first. `tools/lint.sh --fix` reformats C++ and Python in place. CI pins the versions in `tools/lint-requirements.txt` and `web/package-lock.json` |
| `python3 -I tools/click_metrics.py` | single-click transient table |
| `python3 -I tools/low_check.py` | kicks and 808s against the source and an ideal render |
| `python3 -I tools/band_check.py` | crisp highs against plain: tones, clicks, hats, noise |
| `python3 -I tools/grain_check.py` | grain side bands and buzz on noise |
| `python3 -I tools/formant_check.py` | where the formant stage puts a resonance |

Build with `-DBIBBY_TRACE` to print the transient decisions of every frame to stderr.

## AI use

All of the code in this repository was written with Claude models from Anthropic, through Claude
Code. That covers the engine, the tests, the tools and the build files. Treat it as you would any
code you did not write yourself: read it, run the tests and measure it on your own material before
you rely on it.

## License

Copyright (c) 2026 runner-66. MIT License, see [LICENSE.txt](LICENSE.txt). It allows use in closed source
projects and in GPL projects, GPLv2 included.

The Gradle wrapper in `android/` (`gradlew`, `gradlew.bat` and `gradle/wrapper/`) is Gradle's, under the
Apache License 2.0. It is only used to build the Android app and is not part of the engine.
