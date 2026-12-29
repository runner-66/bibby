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

// The C API (bibby.h): creating a source in one block of memory, and the calls that forward to it.

#include "source.h"

using bibby::Arena;
using bibby::ArenaScope;
using bibby::Source;

struct bibby_source {
    Source s;
    void *block = nullptr;  // every buffer of s lives in here
};

namespace {

void dummyFill(void *, int64_t, int, float **) {}

// Build a source in `a`. Counting mode: only measure. Carving mode: use the block in `a`.
bool buildSource(bibby_source *b, Arena &a, bibby_fill_fn fill, void *user, int channels, double in_rate,
                 double out_rate, float min_factor, int drift_tol, int xfade, int fft_size)
{
    ArenaScope scope(&a);
    return b->s.init(fill, user, channels, in_rate, out_rate, min_factor, drift_tol, xfade, fft_size) && !a.failed;
}

// Bytes a source needs, 0 if the arguments are bad
size_t measure(bibby_fill_fn fill, void *user, int channels, double in_rate, double out_rate, float min_factor,
               int drift_tol, int xfade, int fft_size)
{
    if (!(in_rate >= 8000 && in_rate <= 384000)) return 0;
    Arena a;
    a.counting = true;
    // Every buffer aliases this one, so it must hold the largest single row: 4 N floats or so, or the FIFO's, which
    // also keeps the history a turn reads back over and is rounded up to a power of 2
    a.scratchCap = (size_t)32 * bibby::fftSizeFor(in_rate) + 65536 +
                   (size_t)8 * (size_t)std::ceil(in_rate * bibby::Source::kHistorySeconds);
    a.scratch = (char *)std::malloc(a.scratchCap);
    bibby_source *probe = new (std::nothrow) bibby_source;
    size_t need = 0;
    if (a.scratch && probe &&
        buildSource(probe, a, fill, user, channels, in_rate, out_rate, min_factor, drift_tol, xfade, fft_size))
        need = a.used;
    delete probe;
    std::free(a.scratch);
    return need;
}

}  // namespace

extern "C" {

bibby_source *bibby_create(bibby_fill_fn fill, void *user, int channels, double in_rate, double out_rate,
                           float min_factor, int drift_tol, int xfade)
{ return bibby_create_frame(fill, user, channels, in_rate, out_rate, min_factor, drift_tol, xfade, 0); }

bibby_source *bibby_create_frame(bibby_fill_fn fill, void *user, int channels, double in_rate, double out_rate,
                                 float min_factor, int drift_tol, int xfade, int fft_size)
{
    const size_t need = measure(fill, user, channels, in_rate, out_rate, min_factor, drift_tol, xfade, fft_size);
    if (!need) return nullptr;
    Arena a;
    a.base = (char *)std::malloc(need);
    a.cap = need;
    bibby_source *b = new (std::nothrow) bibby_source;
    if (!a.base || !b ||
        !buildSource(b, a, fill, user, channels, in_rate, out_rate, min_factor, drift_tol, xfade, fft_size)) {
        delete b;
        std::free(a.base);
        return nullptr;
    }
    b->block = a.base;
    return b;
}

size_t bibby_memory_size(int channels, double in_rate)
{ return measure(dummyFill, nullptr, channels, in_rate, in_rate, 0.1f, 0, 0, 0); }

void bibby_destroy(bibby_source *s)
{
    if (!s) return;
    void *block = s->block;
    delete s;
    std::free(block);
}

void bibby_set_ratios(bibby_source *s, double time_ratio, double pitch, double formant)
{
    if (!s) return;
    s->s.setFollowLocked(true);
    s->s.setRatios(time_ratio, pitch, formant);
}

void bibby_set_deck(bibby_source *s, double speed, int pitch_lock, double pitch_semitones, int formant_hold,
                    double formant_shift_semitones)
{
    if (!s) return;
    if (!std::isfinite(speed)) speed = 1;
    if (!std::isfinite(pitch_semitones)) pitch_semitones = 0;
    if (!std::isfinite(formant_shift_semitones)) formant_shift_semitones = 0;
    // The engine limits the pitch to 3 octaves anyway. This keeps pow() finite.
    pitch_semitones = std::clamp(pitch_semitones, -120.0, 120.0);
    formant_shift_semitones = std::clamp(formant_shift_semitones, -120.0, 120.0);
    // Locked: the pitch knob alone sets the pitch. Unlocked: the varispeed rate moves it too,
    // like a record. The magnitude is used, so scrubbing backwards keeps the same mapping.
    double pitch = std::pow(2.0, pitch_semitones / 12.0);
    if (!pitch_lock) pitch *= std::max(std::fabs(speed), 1e-3);
    // With the hold on the formant argument cancels the pitch, so the envelope stays where the
    // source had it, shifted only by the knob. With it off the envelope follows the pitch.
    double formant = formant_hold ? pitch * std::pow(2.0, -formant_shift_semitones / 12.0) : 1.0;
    s->s.setFollowLocked(pitch_lock != 0);
    s->s.setRatios(speed, pitch, formant);
}

void bibby_set_follow(bibby_source *s, int follow)
{
    if (s) s->s.setFollow(follow != 0, s->s.followLocked);
}

void bibby_set_crisp(bibby_source *s, double amount)
{
    if (!s) return;
    s->s.crisp = amount > 0 ? std::min(amount, 1.0) : 0.0;  // NaN counts as off
}

double bibby_process(bibby_source *s, float **out, int n) { return s && out ? s->s.process(out, n) : 0.0; }
double bibby_get_position(const bibby_source *s) { return s ? s->s.E : 0.0; }
void bibby_seek(bibby_source *s, double pos)
{
    if (s) s->s.seek(pos);
}
void bibby_seek_cut(bibby_source *s, double pos)
{
    if (s) s->s.seek(pos, false);
}
int bibby_latency(const bibby_source *s) { return s ? s->s.latency() : 0; }
int bibby_fft_size(const bibby_source *s) { return s ? s->s.N : 0; }

void bibby_get_stats(const bibby_source *s, bibby_stats *o)
{
    if (!s || !o) return;
    const Source &x = s->s;
    bibby_stats t;
    std::memset(&t, 0, sizeof t);
    t.struct_size = (int)sizeof t;
    t.fft_size = x.N;
    t.analysis_hop = x.Ha;
    t.passes = x.passes;
    t.factor = x.r;
    t.heard = x.primed ? x.inputAt(x.resPos) - x.E : 0.0;
    t.frames = x.frameCount;
    t.pulls = x.pulls;
    t.resyncs = x.resyncs;
    t.stalls = x.stalls;
    t.turns = x.turns;
    const size_t n = o->struct_size > 0 ? std::min((size_t)o->struct_size, sizeof t) : sizeof t;
    std::memcpy(o, &t, n);
}

#ifdef BIBBY_PROFILE
// Not part of the public header: nanoseconds per stage since the last reset, in the order of bibby::ProfSlot.
// Returns the number of stages.
BIBBY_API int bibby_profile_read(bibby_source *s, double *out, int n, int reset)
{
    if (!s) return 0;
    double *ns = s->s.prof.ns;
    for (int i = 0; i < n && i < bibby::P_SLOTS; i++) out[i] = ns[i];
    if (reset)
        for (int i = 0; i < bibby::P_SLOTS; i++) ns[i] = 0;
    return bibby::P_SLOTS;
}

// Per scheduler unit, three numbers each: runs, total ns and slowest ns, since the last reset. Returns the units.
BIBBY_API int bibby_profile_units(bibby_source *s, double *out, int n, int reset)
{
    if (!s) return 0;
    bibby::Profile &p = s->s.prof;
    for (int i = 0; i < bibby::Profile::kUnits; i++) {
        if (3 * i + 2 < n) {
            out[3 * i] = (double)p.unitCount[i];
            out[3 * i + 1] = p.unitNs[i];
            out[3 * i + 2] = p.unitMax[i];
        }
        if (reset) p.unitCount[i] = 0, p.unitNs[i] = p.unitMax[i] = 0;
    }
    return bibby::Profile::kUnits;
}
#endif

}  // extern "C"
