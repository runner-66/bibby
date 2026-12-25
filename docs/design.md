# How Bibby works, and why

## Goal

Bibby is the time-stretch engine intended to be used in a free and open-source DJ app across Android, iOS and web platforms.

## Signal path

```
fill()  ->  front end  ->  low split  ->  phase vocoder  ->  limiter  ->  sinc resampler  ->  out
            formant          |               ^    ^         (gain)         pitch
            high-pass        +-> low vocoder +    |
                  |                               |
                  +-------->  grains (optional, highs only)
```

1. **Front end.** Short frames (N/4 long, N/8 apart) with sine windows. It moves the spectral
   envelope for the formant controls and makes the high-passed copy for the grains. With both off
   it passes the input through.
2. **Phase vocoder.** FFT size N is the power of two closest to 89 ms of input: 4096 at 44.1 and
   48 kHz, 32768 at 384 kHz. Phases are locked around spectral peaks, and a transient rule treats
   onsets separately. Above 6x each frame is synthesised more than once.
3. **Low band.** Everything under about 1 kHz is split off, decimated by N/512 and stretched by
   its own vocoder, which sees twice as much time per frame. Kicks in this band are locked to
   their onset. See below.
4. **Grains** (`bibby_set_crisp`). Above a crossover (1.5 kHz up to 2x stretch) steady bins are
   taken from a time-domain grain stretcher. This keeps hits sharp.
5. **Limiter** (`bibby_set_limiter`, off by default). A stretch can push peaks over full scale. When it is on, the vocoder output
   passes a 20 ms lookahead limiter that keeps clipping the input already had. See below.
6. **Resampler.** Pitch and varispeed are a resampling of the stretched signal. The vocoder
   stretches by `tempo change x pitch`, then the resampler brings the length back.

Stereo is processed as a weighted mid/side pair (`M = 0.6L + 0.4R`, `S = 0.6L - 0.4R`) with one
set of phase decisions, so the channels can't drift against each other.

## Design decisions

### C++ behind a C interface, no dependencies

Kotlin, Swift and JavaScript can all call C. A few source files and a small FFT header build for
every target without bringing a library's license or build system along. The FFT is plain C++
with no hand-written SIMD. A faster FFT is the obvious thing to try if phones need it.

### Nothing allocates while processing

A memory allocation on the audio thread can stall long enough to drop out. All memory is taken in
`bibby_create`, as one block, and a test counts allocations during processing. A source takes
about 2.2 MB in stereo at 44.1 kHz (`bibby_memory_size` gives the exact figure). All sources share
the 32 KB resampler table. The four window shapes (analysis power 3 or 4, compression window on or
off) are built here too, so a tempo change that switches shape costs nothing on the audio thread.

### The host pulls, the engine asks for input

The host asks for exactly the number of frames its audio callback needs, and Bibby requests input
by position through `fill`. Positions can run backwards, which is what a platter needs.

### Work is spread across calls

Bibby cuts a frame into steps and pays for them as output is consumed, which lowers the worst-case
time of a single callback. Callbacks have deadlines, so the worst block matters more than the average.

### One engine

The formant and grain stages sit around the vocoder, so Bibby has one engine with switches. A track can
turn formant hold or crisp highs on and off while playing.

### Crisp highs are an amount, off by default

The grains keep hats and consonants sharp but add side bands about 30 dB down to steady high tones,
which can sound scratchy on dense music. `bibby_set_crisp` takes 0 to 1. It moves the frequency the
grains start at, from 22.05 kHz (off) down to 1.5 kHz, evenly in octaves. Everything below that
frequency stays clean.

Mixing the two methods in the same bins was tried and dropped. Their phases differ, so they cancel:
highs fell 2 to 3 dB and single tones by up to 24 dB.

### The same at every rate

The engine was tuned at 44.1 and 48 kHz with N = 4096. At other rates it keeps the same frame in
seconds and the same limits in Hz:

- N is the power of two closest to 89 ms, so the frame is 85 or 93 ms at every common rate from
  11.025 to 384 kHz. The bins are then about 11 Hz wide at all of them.
- Hop sizes, windows and the low band are fractions of N, so they follow the frame.
- Spectral limits are fixed counts of those bins, as at N = 4096. The peak rules start at 172 Hz,
  690 Hz and 5.5 kHz, and the crisp amount is spread up to 22.05 or 24 kHz.
- Times are in seconds: the drift tolerance, the kick lock and the formant lifter.

Rates between the families (8, 16, 32 and 64 kHz) get a 64 ms frame. Only a frame size that is not
a power of two would do better there, and the masks of the ring buffers assume one.

Measured with the same sounds rendered at each rate, as band levels against 48 kHz, the error at
96 to 384 kHz is now under that of adding -80 dB of noise to the input (`testRateEquality`). The
peak rules and the grain crossover were fractions of N before. At 384 kHz every candidate peak
under 6 kHz was kept, which put 192 and 384 kHz up to 3.6 times as far from 48 kHz. Rates under
32 kHz all used N = 2048, which is a 256 ms frame at 8 kHz.

### A second, longer vocoder for the lows

At N=4096 the main vocoder resolves 10.8 Hz. That is coarse for an 808 at 45 Hz with twenty
strong overtones. Neighbouring harmonics share peaks, the missed ones lock to the wrong peak, and
the note wobbles in level. A larger N for the whole engine helps the lows but blurs everything
else, and costs more.

So the lows get their own vocoder. The input is lowpassed and decimated by N/512 (8 at 44.1 kHz).
What the lowpass removes is exactly what the main path keeps, so the two add back to the input.
The low vocoder takes 2N input samples per frame at the low rate, a 1024-point FFT, with the main
path's frame centres and hops, so both move together. At 1.0x both return their input and the
sum is exact.

The long frame is only right for some sounds. Harmonics closer together than about 100 Hz, the
overtones of a bass note, need it. A voice does not, and a long frame smears its vibrato and its
syllables. So every frame the low path looks at its spectrum and picks a window per region.
Peaks with a neighbour within 100 Hz, no more than 20 dB weaker and with a dip between them, form
dense regions that keep the long window. Everything else is analysed with a window half as long.
Weak peaks (under 3% of the strongest) stay long, because flipping them between windows cost an
808 note level. Both windows are synthesised so that analysis times synthesis is the same
product, and both go into one overlap-add with one normalisation. So a bin can change window
from one frame to the next without a step.

The two paths overlap from about 800 to 1600 Hz. Where they overlap they would cancel if their
phases differed, so both use one phase per bin there. Dense regions take the low path's phase.
Anything else takes the main path's.

The low path has no onset rules of its own below 800 Hz. Re-anchoring onsets there bent the pitch
of a voice at each syllable. It takes the main path's decisions above 800 Hz, around a kick (see
below) and at 1.0x, where they keep the output identical to the input after a tempo change. When
compressing below 0.75x, the low path uses the same compression window as the main path.

Measured on synthetic 808s against an ideal render, the level error of the harmonics is 0.08 to
0.12 dB and the slow wobble 0.3 to 0.6 dB. On
a rapped vocal stem the level error of the voice's harmonics is 0.19 to 0.46 dB from 0.92x to
1.5x, against 0.31 to 0.60 before the low band. Two
cases are worse than before the low band. A very wide vibrato (80 cents at 6.5 Hz) wobbles
slightly more from 1.25x. And at 0.5x a tone with a 4 Hz tremolo comes out 1.4 dB quiet. 0.5x is
rare in a DJ set.

### Kicks are locked to their onset

A phase vocoder smears a kick's attack and moves its phase, so the click and the thump stop
lining up. Bibby finds kicks in the decimated low band in the time domain (energy over the recent
maximum, refined to the first sample above a fifth of the peak). The frames around a kick read
the bins that carry it from the input time-locked to the onset, so for 30 ms the kick plays as
recorded. Then those bins glide back to the stretched position over a few frames. The detector
fires when the energy rises by half over the last 35 ms. A higher bar missed most 808 notes that
start on top of the previous note's tail, and those attacks then went through the long frame and
smeared.

Only bins that rise by 6 dB or more at the onset are locked. A sustained 808 under the kick does
not rise, so it keeps being stretched normally (the K2 gate). Across 1.08x to 2x a kick's shape
matches the original by 0.98 to 0.998, with nothing ahead of it above
-30 dB.

A syllable also raises the energy in the low band, and locking it bent the voice's pitch. So an
onset is only locked when at least half of its low-band energy in the 46 ms after it lies below
120 Hz. On the test material syllables of a male voice had at most 40% there and kicks and 808
notes at least 60%. An 808 tuned above about 120 Hz would fail this test and be stretched like
any other note. The lock skips it, it is not damaged.

### Grains placed to a fraction of a sample

The grains are cut at pitch marks found by correlation. Whole-sample marks left every join up to
half a sample out, which on a 6 kHz tone is a phase jump of 0.4 rad many times a second. That was
most of the side bands. The correlation peak is now refined with a parabola, marks are kept as
fractions, and each grain is read through the resampler's sinc taps. Side bands on steady tones
fell from about 31 dB below the tone to 45 to 55 dB below.

The grain nearest the read point repeats or skips in a fixed pattern on noise, which shows as a
buzz at the repeat rate (a line 20 to 25 dB over the noise around 40 to 90 Hz). Bibby now picks
between the two marks either side of the read point at random, the nearer one more often. The
line drops to 11 to 17 dB. The random sequence restarts with the stream, so renders repeat.

Grains spanning several pitch periods where the highs are steady were tried and dropped. Side
bands and the buzz both got worse.

### The formant stage costs next to nothing when unused

With the formant argument at 1 the front end is a windowed copy, so it is safe to leave in every
track's path.

### The formant envelope adapts its smoothing

The envelope is a true envelope (iterated cepstral smoothing that settles on the spectral
peaks). Its smoothing has to match the spacing of the harmonics, an order of about fs / (2 F0).
A fixed order fits harmonics up to about 170 Hz apart, and a lone tone saw its envelope as a
narrow bump: a 1 kHz tone pitched up 5 semitones under formant hold lost 14 dB, an octave up
43 dB. Each frame now takes the order from the first strong peak and the median spacing of the
strong peaks (within 20 dB of the largest), and never more than the fixed one. Pure tones from
300 Hz to 3 kHz then stay within 2.3 dB at -5 and +5 semitones and lose 3 to 9 dB an octave up.
Low voices, chords and noise are unchanged, and a resonance lands where it did
(`tools/formant_check.py`).

The warp reads the envelope between bins, in the log domain, and holds its last value past
Nyquist. It used to read the nearest bin and set everything past Nyquist to zero, which cut the
top octave of noise by 48 dB when the formants moved down 6 semitones.

### A 32-tap sinc instead of a cubic

A cubic loses 1.5 dB at 15 kHz whenever it reads between samples, and its distortion
on high tones is loud. Measured on a 12 kHz tone, everything that isn't the tone is 21 dB below it
with the cubic and at least 86 dB below with the sinc. Because the vocoder already removes what
would alias when pitching up, the filter can have a fixed length at any speed.

| resampler | level at 15 kHz | level at 18 kHz |
|---|---|---|
| cubic | -1.5 dB | -2.4 dB |
| 16-tap sinc | 0.0 dB | -0.9 dB |
| **32-tap sinc** | 0.0 dB | 0.0 dB |
| 64-tap sinc | 0.0 dB | 0.0 dB |

Around 20 kHz the 32-tap filter is still imperfect. The table holds 128 positions between two
samples. More positions made no measurable difference. A 16-tap option saved only 2 to 3% of the
whole engine on a Pixel 9a, because most of the resampler's cost is per sample, not per tap.

### Accurate playback at 1.0x

A DJ plays at 1.0x much of the time. With no stretch and no pitch shift, Bibby's output matches
the input to about 92 dB. Transient handling and grains step aside there. After a pitch move the
read position slides back onto whole samples (at most 0.2 cents) and the resampler is skipped.

After a tempo change, a phase vocoder keeps phase offsets on steady material until an onset or a
seek resets them. The level is right but the waveform is not a copy of the input.

### A limiter that keeps the input's clipping

The vocoder keeps the level of every component but not how their peaks line up, so a loud master
comes out up to 5 dB over full scale at 1.5x. The engine has no way to know whether the host will
clip it. It is off by default: it was first on by default, but comparisons against Elastique (which
never limits and returns float above 1.0) showed the limiter burying and smearing snares. Its gain
dips are 40 ms wide triangles, so a hit's peak is cut harder than its body. On dense metal it was
engaged for most of the track (median gain -2.1 dB). A shorter window only trades level for flatter
peaks, and a phase-based peak reduction tried offline cost too much CPU and left its own artifacts.
So the default leaves headroom to the host's mixer, and the limiter stays for hosts that need a
guarantee.

The limiter is its own class (`src/limiter.h`, `src/limiter.cpp`). It sits between the overlap-add and the FIFO and works one sample at a time. A sample's wanted
gain is the ceiling over its linked peak, the gain at each point is the minimum over 10 ms either
side, and the output gain is the mean of that over the same span. Every value in the mean is at
or below the sample's own wanted gain, so no peak stays above the ceiling, and the gain moves
slowly enough not to distort bass. The FIFO keeps the raw samples. `render` applies the gain at the read
position, so pitch shifts and the crossfade tail see the same signal. The price is a 20 ms
lookahead: the vocoder runs that much further ahead of the output (`Limiter::lookahead()`, added to `needEnd` in `Source::process`).

Material that was clipped to begin with should stay clipped, not be pulled down by 2 to 5 dB. The
front end looks for hard clipping in the raw left and right channels (three or more equal samples
at 0.9 or above, repeated at the same level within 100 ms), since the vocoder frame is a mid/side mix with the low band taken out and no
longer has flat tops. A frame that contains clipping adds its window weight to the limiter's `clipWeight`, next to
`olaW`, so the flag is smeared by the same overlap-add as the audio. A FIFO sample is "clipped" if
at least half its weight came from such frames, which spreads the clipping about 45 ms either side.
Those samples are not limited. They pass through a soft knee that starts 1 dB under the clip level
and is flat at the clip level, so the vocoder's overshoot around a clipped passage goes back to a
flat top. With no stretch and no pitch change nothing is flagged, so input within the ceiling passes
unchanged. A square wave or a rectangular pulse that repeats at one level above 0.9 looks the same as clipping and gets the same treatment.

One run of equal samples is not enough. Real music has them by chance (a loud unclipped track had
five, at levels from 0.6 to 0.8), and a flagged frame is limited to its plateau level, which is a
flat top at that level for 100 ms. Clipping repeats, so a run counts only when another one at the
same level came within 100 ms, and the plateau has to be near full scale.

## Cost

Measured on a Ryzen 5 5600, one stereo track at 44.1 kHz:

| case | share of one core |
|---|---|
| typical | 0.9 to 3.9 % |
| crisp highs on | 1.2 to 5.8 % |

Before the optimisations below it took 2 to 4 times as long.

What made the difference, with the output unchanged to within 16-bit rounding:

- **FFT.** Every stage after the first two reads its twiddles from its own contiguous table, so
  the compiler vectorises the butterflies. The first two stages run as one pass without
  multiplies. 2.1 to 2.4 times faster, with bit-identical results. That held for GCC only. Clang,
  which builds for wasm, Android and iOS, ignores `restrict` on local pointers, so it checked for
  overlap on every butterfly group and left the reordering and the real-FFT passes scalar. The
  loops now take `restrict` parameters, and the first pass reads its input in bit-reversed order
  itself. With Clang the FFT runs in half the time, with the output unchanged to the bit.
- **Per-bin math.** The phase step called `atan2`, `sin`, `cos` and `floor` from the C library
  for every bin of every frame. They are now short polynomials, accurate to 1e-7 or better, in
  loops the compiler vectorises. The build passes `-fno-math-errno -fno-trapping-math` for this.
  The engine reads neither errno nor floating-point flags. In wasm `floor` is one instruction,
  cheaper than the truncation the polynomials use elsewhere, so the wasm build uses it.
- **Per-sample filters.** The sinc resampler, the low band's decimation and its interpolation
  compute their taps once for a pair of channels. The interpolation divided by the decimation
  factor for every sample, and now shifts.
- **Small things.** Bins find their nearest peak in one sweep instead of a binary search each.
  Transient sums stay in registers while neighbouring bins share a region. The grain band's sine
  taper comes from a table.

The FFT change and `floor` together cut the wasm engine's time by 18%. The FFT change alone cut
the native GCC build's by 20%.
In V8 the wasm build runs at 1.2 to 1.4 times the time of the same code built natively with Clang.

The worst 256-frame block stayed under 1 ms of the 5.8 ms available before these changes, and
the work per block has only gone down. `bibby_bench spikes` measures the worst block while the
tempo crosses the window boundaries, with crisp highs and with formant hold: about 0.3 to 0.4 ms
at 44.1 kHz and 0.4 to 0.9 ms at 96 kHz. At 384 kHz (N = 32768) a single step such as one FFT
takes about 0.75 ms, more than a 256-frame block lasts (0.67 ms), so hosts at that rate need blocks
of 1024 frames or more, where the worst block was 2.3 ms of 2.7 ms. The first block after a seek
or resync primes the engine and runs several frames at once (about 16 ms at 384 kHz). No phone has
been measured. An estimate for a 2020 mid-range phone with 8 stereo stems is a quarter to half of
one big core, or 1.5 to 3% of battery per hour. That estimate rests on assumed core speed and
power, and it should be replaced by a measurement before the app commits to that many stems.
