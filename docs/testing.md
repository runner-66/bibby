# Testing

Run from the project folder. The Python tools need numpy.

| command | what it checks |
|---|---|
| `cmake -B build -G Ninja && ninja -C build` | build |
| `build/bibby_tests` | unit tests, 4 at a time, longest first; `-j N` runs N at a time (`-j 1` one after another). The memory test changes the process's address-space limit, so it runs alone at the end |
| `build/bibby_bench` | CPU use and worst block. `spikes` measures the worst block while the controls move, at 44.1, 96 and 384 kHz. Any other argument turns crisp highs on |
| `tools/android-run-tests.sh build-android-x86_64/bibby_tests` | the unit tests on a phone or emulator that `adb` sees. Build with the NDK toolchain and `-DBIBBY_TOOLS=ON` first (README) |
| `./run_tests.sh` | renders the test corpus (made by `tools/gen_signals.py`) into `out/bibby` and `out/bibbyfull`, with metrics per render and a table in `REPORT.txt` |
| `python3 -I tools/analyze.py compare A.wav B.wav` | two renders of the same job against each other, for comparing builds |
| `python3 -I tools/click_metrics.py` | single clicks |
| `python3 -I tools/band_check.py` | crisp highs against plain. Also makes the signals `grain_check.py` needs |
| `python3 -I tools/grain_check.py` | grain side bands, buzz on noise, hats |
| `python3 -I tools/low_check.py` | kicks and 808s against the source and an ideal render |
| `python3 -I tools/formant_check.py` | where the formant stage puts a resonance |

The tools call the binaries in `build`. `low_check.py` and `grain_check.py` take
`bibby@exe=PATH` to measure another build next to the current one.

The unit tests cover level, timing, channels, pitch, sample rates, freeze, reverse, deck controls, turns
that read back instead of restarting, record-style speed changes with the pitch lock off, frame size,
treble (including tones where the low band crosses over), transparency at 1.0x, kick shape and
pre-echo, tremolo and vibrato at 2x, crisp highs, block-size independence and allocations.
`testRateEquality` renders the same sound at 48, 96, 192 and 384 kHz and checks that the band
levels match 48 kHz more closely than -80 dB of added noise does.

## Android

CI builds the library for arm64-v8a, armeabi-v7a, x86_64 and x86 with warnings as errors, checks that
`libbibby.so` exports only the C API, and runs `bibby_tests` on an x86_64 emulator as a 64 bit and a 32 bit
program. The ARM builds are built and never run there. By hand, the arm64 build of `bibby_tests` also passed in
an x86_64 emulator's ARM translation, which takes 8 minutes. The armeabi-v7a build has not been run anywhere.

The app in `android/` is for measuring a real device: its stats show the audio callback's load as a share of one
core, the slowest callback against the length of a burst, late callbacks and stream underruns. An emulator on a
desktop CPU runs the engine at desktop speed, so its numbers say nothing about a phone.

## Not tested

- iOS.
- Battery use. Phone CPU load has been measured on one phone, a Pixel 9a, with the app in `android/`.
