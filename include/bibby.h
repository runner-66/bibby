/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 runner-66
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * Bibby: a real-time time-stretch, pitch-shift and formant source.
 *
 * The interface is a pull-based resample source: the engine asks the host for input through a fill callback
 * and renders exactly the number of output frames it is asked for.
 *
 * Real-time rules: bibby_create allocates everything. bibby_process, bibby_set_ratios,
 * bibby_seek and bibby_get_position never allocate, lock or make system calls.
 *
 * Threads: calls on one source must not overlap. Call the setters from the audio thread.
 */

#ifndef BIBBY_H
#define BIBBY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32) && defined(BIBBY_BUILD_DLL)
#define BIBBY_API __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define BIBBY_API __attribute__((visibility("default")))
#else
#define BIBBY_API
#endif

typedef struct bibby_source bibby_source;

/*
 * Input callback. Fill chans[c][0..|frames|) with input starting at `pos`.
 * frames < 0 means reverse reading: chans[c][i] = input[pos - i].
 * Positions outside the input should be filled with zeros.
 */
typedef void (*bibby_fill_fn)(void *user, int64_t pos, int frames, float **chans);

/*
 * channels  1..48
 * in_rate   8000..384000, picks the FFT size: the power of two nearest 89 ms of input
 * out_rate  output rate, 1000..768000. in_rate/out_rate becomes a constant speed factor.
 *           in_rate/out_rate must lie within 1/8..8. pitch * in_rate/out_rate is also
 *           clamped to 1/8..8, so at a rate ratio of 4 pitch can go at most 1 octave up.
 * min_factor  smallest time stretch the source will run at. 0.1 is a good default.
 *             Values that are not finite or not positive give 0.1, values above 1 give 1.
 * drift_tol   input samples of position error before a hard resync. 0 picks the default, a quarter of
 *             a second of input (11050 at 44.1 kHz, 96209 at 384 kHz). A fixed 11050 at high rates
 *             makes tempo jumps resync, which is audible and costly.
 *             Bibby measures drift without the analysis pre-roll, so any value works at every rate.
 * xfade       output samples of crossfade from the old stream after a seek or resync. 0 = none.
 *             Capped at N. Fades shorter than asked when less old output is available.
 * Returns NULL on bad arguments or allocation failure, in every build. The source takes one block
 * of memory of bibby_memory_size(channels, in_rate) bytes plus the small source object itself.
 */
BIBBY_API bibby_source *bibby_create(bibby_fill_fn fill, void *user, int channels, double in_rate, double out_rate,
                                     float min_factor, int drift_tol, int xfade);

/*
 * bibby_create with a smaller frame. fft_size 0 is the default (bibby_fft_size of a source made by bibby_create);
 * otherwise a power of two from 512 up to the default, or NULL. With pitch lock, a change of speed is heard after half
 * a frame, about 46 ms at the default 4096 at 44.1 kHz, so a host that scrubs can follow the pointer much more
 * closely with a second source at a quarter of the frame. The sound is rougher, low voices and bass most. Takes no
 * more memory than bibby_memory_size.
 */
BIBBY_API bibby_source *bibby_create_frame(bibby_fill_fn fill, void *user, int channels, double in_rate,
                                           double out_rate, float min_factor, int drift_tol, int xfade, int fft_size);
BIBBY_API void bibby_destroy(bibby_source *s);

/*
 * Memory one source needs, in bytes, for planning a heap (a wasm module has a fixed one). 0 if
 * channels or in_rate are out of range. Depends on nothing else. Takes a few milliseconds,
 * so do not call it from the audio thread.
 */
BIBBY_API size_t bibby_memory_size(int channels, double in_rate);

/*
 * time_ratio  input samples per output sample, before the in_rate/out_rate factor.
 *             0.5 = twice as long. Negative plays backwards. Exactly 0 freezes.
 * pitch       frequency factor, 2^(semitones/12).
 * formant     1 leaves the spectral envelope to move with the pitch. Any other value moves the
 *             envelope by pitch/formant instead, so formant == pitch keeps the source's formants.
 *             Changes take effect at once, click free, at any time. At 1 the formant stage costs
 *             next to nothing. For a DJ deck prefer bibby_set_deck.
 */
BIBBY_API void bibby_set_ratios(bibby_source *s, double time_ratio, double pitch, double formant);

/*
 * DJ deck control, one call for the whole control surface. Cheap enough to call before every
 * block, also while the platter is scrubbed.
 *   speed             signed varispeed or platter rate, 1 = normal, 0 = hold, < 0 = backwards.
 *                     A turn reads back over the output of the last quarter second or so, the way a
 *                     record turns back: no restart. Further back than that, or than where the stream
 *                     started (a seek), it restarts there with the crossfade.
 *   pitch_lock        1: speed changes the tempo only. 0: speed changes the pitch too (record
 *                     style). Flipping it never restarts the stream. Unlocked, speed and pitch move
 *                     together and the output already made just plays slower or faster, so the
 *                     position follows the speed exactly, as a record's does.
 *   pitch_semitones   pitch knob, added on top.
 *   formant_hold      1: the spectral envelope stays where the source had it (voices keep their
 *                     character when pitched). 0: the envelope follows the pitch.
 *   formant_shift_semitones  formant knob, only used with formant_hold. 0 = source formants.
 */
BIBBY_API void bibby_set_deck(bibby_source *s, double speed, int pitch_lock, double pitch_semitones, int formant_hold,
                              double formant_shift_semitones);

/*
 * Crisp highs, an amount from 0 to 1. Highs are stretched as short grains instead of by the
 * vocoder, which keeps hits and consonants sharp but can sound scratchy on busy material.
 *   0    off, the vocoder does everything (default)
 *   1    grains from 1.5 kHz up
 * In between, the grains start higher: about 2.9 kHz at 0.75, 5.7 kHz at 0.5 and 11 kHz at 0.25
 * (at 44.1 kHz). From 2x stretch up they also start no lower than the 1.0 crossover, so they are
 * gone from about 3.5x. They are idle while frozen and at 1.0x. Can be changed at any time
 * without a click.
 */
BIBBY_API void bibby_set_crisp(bibby_source *s, double amount);

/*
 * The output is not limited: stretching can push a loud master past full scale, by 3 to 6 dB on a loud master with no
 * headroom, because it moves the phases of the mix against each other. bibby_process can return samples above 1.0,
 * so the host must leave headroom (turn the deck down, or limit on its master bus) or the converter will clip them.
 */

/*
 * Follow mode. 1 (default): the output follows the position's path exactly, one latency (bibby_latency) late, and
 * never runs ahead of it: a change of speed is heard a latency later and then at once, the output stops where the
 * position stopped and turns where it turned. Turns read the input the other way within the stream: no restart, no
 * crossfade, no limit on how far back. A seek is heard at once from where it went: while the position moves, it jumps
 * a latency's worth of movement ahead of that, so that the output can follow it from there. While the position moves,
 * the output is behind it by that much (bibby_stats.heard).
 * 0: the output is where the position is, also right after a change of speed, because the engine aims its frames
 * where the position will be when they are heard. A change of speed then shows as the output running ahead or behind
 * for a while (the latency, then a glide back), and a stop as the output holding past the position.
 * With bibby_set_deck follow mode applies only with the pitch lock on; a record (lock off) is where the position is
 * already. Can be changed at any time, also while the position moves, and so can the pitch lock: the output goes on
 * where it is at the same speed, and the position moves to where the new mode puts it against the output (ahead of it
 * by a latency's worth of movement in follow mode, on it otherwise). A held position stays where the output is to
 * stop. A change of the pitch lock also changes the pitch of the output already made, about 50 ms of it, which plays
 * that much faster or slower until it has played out.
 */
BIBBY_API void bibby_set_follow(bibby_source *s, int follow);

/* Render exactly n frames per channel into out[c][0..n). Returns the new input position. */
BIBBY_API double bibby_process(bibby_source *s, float **out, int n);

/* The position, in input samples. In follow mode (the default) the output is this minus bibby_stats.heard, a latency
   behind while the position moves; otherwise it is about here. */
BIBBY_API double bibby_get_position(const bibby_source *s);

/* Restart the stream at an input position, heard at once from there. The next bibby_process call primes the engine.
   In follow mode a position that moves when it primes starts a latency's worth of movement ahead (bibby_set_follow). */
BIBBY_API void bibby_seek(bibby_source *s, double pos);

/* bibby_seek with no crossfade from the old stream, whatever xfade the source was made with. For a host that loads a
   different track into the same source: creating a source costs milliseconds, a cut costs nothing. */
BIBBY_API void bibby_seek_cut(bibby_source *s, double pos);

/* Processing latency in output samples. In follow mode, how late the output follows the position's path: (N/2)/pitch
   at equal rates and a little more (about 51 ms at 44.1 kHz with the 4096 frame). Otherwise (N/2)/pitch, which the
   engine compensates by aiming its frames ahead. */
BIBBY_API int bibby_latency(const bibby_source *s);

/* FFT size in use. */
BIBBY_API int bibby_fft_size(const bibby_source *s);

/*
 * Debug counters, for tests. Set struct_size to sizeof(bibby_stats) before the call. The library
 * writes only the fields that fit in the size you give, so a host built against an older header
 * keeps working when fields are added at the end. 0 means the full current size.
 */
typedef struct {
    int struct_size; /* in: size of the caller's struct */
    int fft_size;
    int analysis_hop; /* current Ha */
    int passes;       /* current multi-pass count k */
    double factor;    /* current vocoder factor r */
    /* Where the output is, measured from the frames it is made of: the input position at the output's read point
       minus the position (bibby_get_position), input samples. In follow mode minus the distance the position moved
       in the last bibby_latency; without it about 0, off by a little for a while after a speed change. */
    double heard;
    int64_t frames;  /* analysis frames since the last seek */
    int64_t pulls;   /* fill calls since creation */
    int64_t resyncs; /* hard resyncs since creation */
    int64_t stalls;  /* blocks rendered as silence because the engine fell behind, should stay 0 */
    int64_t turns;   /* follow mode: turns of the stream in place, since creation */
} bibby_stats;
BIBBY_API void bibby_get_stats(const bibby_source *s, bibby_stats *out);

#ifdef __cplusplus
}
#endif
#endif
