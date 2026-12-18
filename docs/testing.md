# Testing

Run from the project folder. The Python tools need numpy.

| command | what it checks |
|---|---|
| `cmake -B build -G Ninja && ninja -C build` | build |
| `build/bibby_tests` | unit tests |
| `build/bibby_bench` | CPU use and worst block. `spikes` measures the worst block while the controls move, at 44.1, 96 and 384 kHz. Any other argument turns crisp highs on |
| `./run_tests.sh` | renders the test corpus (made by `tools/gen_signals.py`) into `out/bibby` and `out/bibbyfull`, with metrics per render and a table in `REPORT.txt` |
| `python3 -I tools/analyze.py compare A.wav B.wav` | two renders of the same job against each other, for comparing builds |
| `python3 -I tools/click_metrics.py` | single clicks |
| `python3 -I tools/band_check.py` | crisp highs against plain. Also makes the signals `grain_check.py` needs |
| `python3 -I tools/grain_check.py` | grain side bands, buzz on noise, hats |
| `python3 -I tools/low_check.py` | kicks and 808s against the source and an ideal render |
| `python3 -I tools/formant_check.py` | where the formant stage puts a resonance |

The tools call the binaries in `build`. `low_check.py` and `grain_check.py` take
`bibby@exe=PATH` to measure another build next to the current one.

The unit tests cover level, timing, channels, pitch, sample rates, freeze, reverse, deck controls,
treble (including tones where the low band crosses over), transparency at 1.0x, kick shape and
pre-echo, tremolo and vibrato at 2x, crisp highs, block-size independence and allocations.
`testRateEquality` renders the same sound at 48, 96, 192 and 384 kHz and checks that the band
levels match 48 kHz more closely than -80 dB of added noise does.

## Not tested

- Android, iOS and web builds.
- Phone CPU and battery use.