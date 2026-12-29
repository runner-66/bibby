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

// Unit tests for Bibby. Run: build/bibby_tests [-j JOBS] (4 by default)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <sys/resource.h>
#endif

#include "bibby.h"
#include "fft.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// The replaced operator new and delete below use malloc and free. GCC cannot see that they pair up.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif

// Allocations made by this thread: the tests run on several threads, and each checks its own
static thread_local long g_allocs = 0;
void *operator new(size_t n)
{
    g_allocs++;
    if (void *p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void *operator new(size_t n, const std::nothrow_t &) noexcept
{
    g_allocs++;
    return std::malloc(n ? n : 1);
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, size_t) noexcept { std::free(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { std::free(p); }

// What a test prints goes into its own buffer, printed whole once the test is done, so that tests on different
// threads do not interleave their lines
static thread_local std::string *g_out = nullptr;
#if defined(__GNUC__)
__attribute__((format(printf, 1, 2)))
#endif
static void say(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (g_out) g_out->append(buf);
    else std::fputs(buf, stdout);
}

static std::atomic<int> g_fail{0};
#define CHECK(cond, ...)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            say("FAIL %s:%d: ", __FILE__, __LINE__);                                                                   \
            say(__VA_ARGS__);                                                                                          \
            say("\n");                                                                                                 \
            g_fail++;                                                                                                  \
        }                                                                                                              \
    } while (0)

struct Input {
    std::vector<std::vector<float>> ch;
    int64_t pulls = 0, zeroPullsAfterFirst = 0, nonzeroPulls = 0;
};

static void fillCb(void *u, int64_t pos, int frames, float **chans)
{
    auto *in = (Input *)u;
    in->pulls++;
    if (frames != 0) in->nonzeroPulls++;
    int dir = frames < 0 ? -1 : 1, n = std::abs(frames);
    for (size_t c = 0; c < in->ch.size(); c++)
        for (int i = 0; i < n; i++) {
            int64_t s = pos + (int64_t)i * dir;
            chans[c][i] = (s >= 0 && s < (int64_t)in->ch[c].size()) ? in->ch[c][s] : 0.f;
        }
}

// Where the sound is on the track: the position leads it by the latency in follow mode, the default
static double heardPos(const bibby_source *s)
{
    bibby_stats st{};
    st.struct_size = (int)sizeof st;
    bibby_get_stats(s, &st);
    return bibby_get_position(s) + st.heard;
}

static Input sine(int channels, double sec, double f, double sr = 44100, double amp = 0.5)
{
    Input in;
    int n = (int)(sec * sr);
    in.ch.assign(channels, std::vector<float>(n));
    for (int c = 0; c < channels; c++)
        for (int i = 0; i < n; i++) in.ch[c][i] = (float)(amp * std::sin(2 * M_PI * f * i / sr + c));
    return in;
}

static std::vector<std::vector<float>> render(Input &in, double tr, double pitch, int total, int block,
                                              int firstBlock = 0, double sr = 44100, long *allocs = nullptr)
{
    int C = (int)in.ch.size();
    bibby_source *s = bibby_create(fillCb, &in, C, sr, sr, 0.1f, 0, 0);
    bibby_set_ratios(s, tr, pitch, 1.0);  // formant hold off
    bibby_seek(s, 0);
    std::vector<std::vector<float>> out(C, std::vector<float>(total + block));
    std::vector<float *> p(C);
    long before = g_allocs;
    int done = 0;
    while (done < total) {
        int n = (done == 0 && firstBlock) ? firstBlock : block;
        for (int c = 0; c < C; c++) p[c] = out[c].data() + done;
        bibby_process(s, p.data(), n);
        done += n;
    }
    if (allocs) *allocs = g_allocs - before;
    bibby_destroy(s);
    for (auto &o : out) o.resize(total);
    return out;
}

static double rms(const std::vector<float> &x, size_t a, size_t b)
{
    double s = 0;
    for (size_t i = a; i < b; i++) s += (double)x[i] * x[i];
    return std::sqrt(s / (b - a));
}

static const double FFT_TOL = 2e-7;  // the error grows with n, float arithmetic

static void testFFT()
{
    for (int n : {4, 8, 16, 32, 64, 2048, 4096}) {
        bibby::RealFFT f;
        f.init(n);
        std::vector<float> x(n), X(n / 2 + 1), Y(n / 2 + 1), z(n);
        for (int i = 0; i < n; i++) x[i] = (float)std::sin(i * 0.37) + (float)(i % 7) * 0.1f;
        f.forward(x.data(), X.data(), Y.data());
        double err = 0;
        for (int k = 0; k <= n / 2; k++) {
            double re = 0, im = 0;
            for (int i = 0; i < n; i++) {
                re += x[i] * std::cos(2 * M_PI * k * i / n);
                im -= x[i] * std::sin(2 * M_PI * k * i / n);
            }
            err = std::max(err, std::hypot(re - X[k], im - Y[k]));
        }
        say("  fft n=%d forward error %g\n", n, err);
        CHECK(err < FFT_TOL * n, "fft n=%d forward error %g", n, err);
        f.inverse(X.data(), Y.data(), z.data());
        double e2 = 0;
        for (int i = 0; i < n; i++) e2 = std::max(e2, (double)std::fabs(z[i] - x[i]));
        CHECK(e2 < 1e-4, "fft n=%d roundtrip error %g", n, e2);
    }
}

static void testLevelAndNoAlloc()
{
    for (double st : {0.5, 0.75, 1.0, 1.5, 2.0, 3.0, 4.0, 8.0}) {
        Input in = sine(2, 3.0, 440);
        int total = (int)(3.0 * 44100 * st);
        long allocs = -1;
        auto out = render(in, 1.0 / st, 1.0, total, 512, 0, 44100, &allocs);
        CHECK(allocs == 0, "stretch %g: %ld allocations during process", st, allocs);
        double ri = rms(in.ch[0], 22050, 3 * 44100 - 22050);
        double ro = rms(out[0], (size_t)(22050 * st), (size_t)(total - 22050 * st));
        double db = 20 * std::log10(ro / ri);
        CHECK(std::fabs(db) < 0.5, "stretch %g: level %+.2f dB", st, db);
        say("  level stretch %-4g %+.3f dB\n", st, db);
    }
}

static void testBlockIndependence()
{
    for (double st : {1.3, 1.5, 2.0, 2.71, 6.5}) {
        Input a = sine(2, 2.0, 523.25), b = a, c = a;
        int total = (int)(2.0 * 44100 * st);
        auto o1 = render(a, 1 / st, 1.0, total, 64);
        auto o2 = render(b, 1 / st, 1.0, total, 4096);
        auto o3 = render(c, 1 / st, 1.0, total, 512, 100);
        double d12 = 0, d13 = 0;
        for (int i = 0; i < total; i++) {
            d12 = std::max(d12, (double)std::fabs(o1[0][i] - o2[0][i]));
            d13 = std::max(d13, (double)std::fabs(o1[0][i] - o3[0][i]));
        }
        CHECK(d12 == 0 && d13 == 0, "stretch %g: block size changes output (%g, %g)", st, d12, d13);
    }
}

static void testFreeze()
{
    Input in = sine(1, 2.0, 440);
    bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 11050, 0);
    bibby_set_ratios(s, 1.0, 1.0, 1.0);
    bibby_seek(s, 22050);
    std::vector<float> out(512);
    float *p = out.data();
    for (int i = 0; i < 20; i++) bibby_process(s, &p, 512);
    bibby_set_ratios(s, 0.0, 1.0, 1.0);
    for (int i = 0; i < 4; i++) bibby_process(s, &p, 512);  // drain
    int64_t pullsBefore = in.pulls;
    double pos0 = bibby_get_position(s);
    double e = 0;
    for (int i = 0; i < 200; i++) {
        bibby_process(s, &p, 512);
        if (i > 20) e += rms(out, 0, 512);
    }
    CHECK(in.pulls == pullsBefore, "freeze pulled %lld times", (long long)(in.pulls - pullsBefore));
    CHECK(bibby_get_position(s) == pos0, "freeze moved the position");
    e /= 179;
    CHECK(e > 0.25 && e < 0.45, "freeze level rms %g (sine rms 0.354)", e);
    bibby_destroy(s);
}

static void testReverse()
{
    Input in = sine(2, 2.0, 440);
    bibby_source *s = bibby_create(fillCb, &in, 2, 44100, 44100, 0.1f, 11050, 0);
    bibby_set_ratios(s, -0.5, 1.0, 1.0);
    bibby_seek(s, 80000);
    std::vector<float> a(512), b(512);
    float *p[2] = {a.data(), b.data()};
    double e = 0;
    for (int i = 0; i < 100; i++) {
        bibby_process(s, p, 512);
        if (i > 10) e += rms(a, 0, 512);
    }
    double pos = heardPos(s);
    CHECK(std::fabs(pos - (80000 - 0.5 * 51200)) < 1, "reverse position %g", pos);
    e /= 89;
    CHECK(e > 0.3 && e < 0.4, "reverse level rms %g", e);
    bibby_destroy(s);
}

// A host that loads a new track into the same source cuts to it: no crossfade from the old one
static void testSeekCut()
{
    for (int cut = 0; cut < 2; cut++) {
        Input in = sine(1, 2.0, 440);
        bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 0, 512);
        bibby_set_ratios(s, 1.0, 1.0, 1.0);
        bibby_seek(s, 0);
        std::vector<float> out(512);
        float *p = out.data();
        for (int i = 0; i < 20; i++) bibby_process(s, &p, 512);
        for (auto &x : in.ch[0]) x = 0;  // the new track is silence
        if (cut) bibby_seek_cut(s, 0);
        else bibby_seek(s, 0);
        double peak = 0;
        for (int i = 0; i < 4; i++) {
            bibby_process(s, &p, 512);
            for (float x : out) peak = std::max(peak, (double)std::fabs(x));
        }
        if (cut) CHECK(peak == 0, "seek_cut: the old track is still heard (peak %g)", peak);
        else CHECK(peak > 0.1, "seek: no crossfade from the old track (peak %g)", peak);
        bibby_destroy(s);
    }
}

static void testTiming()
{
    // A click at 1.0 s must come out at stretch seconds, within a few samples.
    for (double st : {0.5, 1.0, 1.5, 2.0, 3.0, 4.0}) {
        Input in;
        in.ch.assign(1, std::vector<float>(44100 * 3, 0.f));
        in.ch[0][44100] = 0.9f;
        int total = (int)(3 * 44100 * st);
        auto out = render(in, 1 / st, 1.0, total, 512);
        // energy-weighted 5% onset
        int c = (int)(44100 * st);
        double tot = 0;
        for (int i = c - 6000; i < c + 6000; i++) tot += out[0][i] * out[0][i];
        double acc = 0;
        int on = 0;
        for (int i = c - 6000; i < c + 6000; i++) {
            acc += out[0][i] * out[0][i];
            if (acc >= 0.05 * tot) {
                on = i - c;
                break;
            }
        }
        say("  click stretch %-4g onset %+d samples\n", st, on);
        CHECK(std::abs(on) < 64, "stretch %g: click at %+d samples", st, on);
    }
}

// Shared rotations keep linear channel relations exact.
static void testChannels()
{
    const int sr = 44100, n = sr * 2;
    auto run = [&](Input in, double st) { return render(in, 1 / st, 1.0, (int)(n * st), 512); };
    Input in;
    in.ch.assign(2, std::vector<float>(n));
    for (int i = 0; i < n; i++) {
        float v = (float)(0.4 * std::sin(2 * M_PI * 330 * i / sr) + 0.2 * std::sin(2 * M_PI * 1234 * i / sr));
        if ((i / 11025) % 2 == 0) v *= 0.2f;  // some onsets too
        in.ch[0][i] = v;
        in.ch[1][i] = 0.f;
    }
    // left only -> right stays silent
    auto o = run(in, 1.7);
    double l = rms(o[0], 0, o[0].size()), r = rms(o[1], 0, o[1].size());
    CHECK(r < 1e-5 * l, "left-only input leaks into right: %g vs %g", r, l);
    // right = 0.25 * left stays 0.25
    for (int i = 0; i < n; i++) in.ch[1][i] = 0.25f * in.ch[0][i];
    o = run(in, 2.3);
    double err = 0;
    for (size_t i = 0; i < o[0].size(); i++) err = std::max(err, (double)std::fabs(o[1][i] - 0.25f * o[0][i]));
    CHECK(err < 1e-5, "scaled channel not preserved, max error %g", err);
    // anti-phase stays anti-phase
    for (int i = 0; i < n; i++) in.ch[1][i] = -in.ch[0][i];
    o = run(in, 1.5);
    err = 0;
    for (size_t i = 0; i < o[0].size(); i++) err = std::max(err, (double)std::fabs(o[1][i] + o[0][i]));
    CHECK(err < 1e-5, "anti-phase not preserved, max error %g", err);
    // more than two channels: per-channel content stays in its channel
    Input m;
    m.ch.assign(4, std::vector<float>(n, 0.f));
    for (int i = 0; i < n; i++) m.ch[2][i] = (float)(0.4 * std::sin(2 * M_PI * 220 * i / sr));
    o = run(m, 1.3);
    double c2 = rms(o[2], 0, o[2].size()),
           others = rms(o[0], 0, o[0].size()) + rms(o[1], 0, o[1].size()) + rms(o[3], 0, o[3].size());
    CHECK(c2 > 0.2 && others < 1e-5 * c2, "4-channel leak: ch2 %g, others %g", c2, others);
}

static void testDeterminism()
{
    Input a = sine(2, 2.0, 440), b = a;
    auto o1 = render(a, 1 / 2.7, 1.12, 44100 * 5, 300);
    auto o2 = render(b, 1 / 2.7, 1.12, 44100 * 5, 300);
    CHECK(o1 == o2, "two identical runs differ");
}

static double peakFreq(const std::vector<float> &x, size_t a, size_t n, double sr)
{
    // parabolic peak of a Hann-windowed DFT around the strongest bin, by brute-force scan
    double best = 0, bf = 0;
    // the coarse scan reads every 4th sample, fewer at low rates so 2 kHz does not alias
    const size_t step = (size_t)std::min(4, std::max(1, (int)(sr / 5000)));
    for (int fi = 100; fi < 2000; fi++) {
        const double f = fi;
        double re = 0, im = 0;
        for (size_t i = 0; i < n; i += step) {
            double w = 0.5 - 0.5 * std::cos(2 * M_PI * i / n);
            re += w * x[a + i] * std::cos(2 * M_PI * f * i / sr);
            im += w * x[a + i] * std::sin(2 * M_PI * f * i / sr);
        }
        double m = re * re + im * im;
        if (m > best) {
            best = m;
            bf = f;
        }
    }
    double lo = bf - 1, hi = bf + 1;
    for (int it = 0; it < 40; it++) {  // golden-ish refine
        double m1 = lo + (hi - lo) / 3, m2 = hi - (hi - lo) / 3;
        auto mag = [&](double f) {
            double re = 0, im = 0;
            for (size_t i = 0; i < n; i++) {
                double w = 0.5 - 0.5 * std::cos(2 * M_PI * i / n);
                re += w * x[a + i] * std::cos(2 * M_PI * f * i / sr);
                im += w * x[a + i] * std::sin(2 * M_PI * f * i / sr);
            }
            return re * re + im * im;
        };
        if (mag(m1) < mag(m2)) lo = m1;
        else hi = m2;
    }
    return 0.5 * (lo + hi);
}

static void testPitch()
{
    for (double st : {-12.0, -0.5, 7.0, 12.0}) {
        for (double stretch : {1.0, 2.0}) {
            Input in = sine(1, 3.0, 440);
            double p = std::pow(2, st / 12);
            int total = (int)(3 * 44100 * stretch);
            auto o = render(in, 1 / stretch, p, total, 512);
            double f = peakFreq(o[0], total / 4, 32768, 44100);
            double ct = 1200 * std::log2(f / (440 * p));
            say("  pitch %+5.1f st at %gx: %+.3f cents\n", st, stretch, ct);
            CHECK(std::fabs(ct) < 0.5, "pitch %+g st at %gx: %+.2f cents", st, stretch, ct);
        }
    }
}

static void testLowTones()
{
    // a kick-like sweep and a 60 Hz tone keep their level
    const int sr = 44100, n = sr * 2;
    Input in;
    in.ch.assign(1, std::vector<float>(n, 0.f));
    double ph = 0;
    for (int i = sr / 2; i < n; i++) {
        double t = (i - sr / 2) / (double)sr;
        ph += 2 * M_PI * (50 + 100 * std::exp(-30 * t)) / sr;
        in.ch[0][i] = (float)(0.8 * std::sin(ph) * std::exp(-8 * t));
    }
    for (double st : {1.5, 2.0, 3.0}) {
        Input a = in;
        auto o = render(a, 1 / st, 1.0, (int)(n * st), 512);
        double es = 0, eo = 0;
        for (int i = (int)(0.55 * sr); i < (int)(0.75 * sr); i++) es += in.ch[0][i] * in.ch[0][i];
        for (int i = (int)(0.55 * sr * st); i < (int)(0.75 * sr * st); i++) eo += o[0][i] * o[0][i];
        double db = 10 * std::log10(eo / st / es);
        say("  kick body at %gx: %+.2f dB\n", st, db);
        CHECK(std::fabs(db) < 1.0, "kick body at %gx: %+.2f dB", st, db);
    }
}

// Kicks keep their attack: each stretched kick matches the original over its first 40 ms
// (the kick lock), and nothing of it arrives early.
static void testKickShape()
{
    const int sr = 44100, every = sr * 3 / 4, kicks = 8, n = every * (kicks + 1);
    Input in;
    in.ch.assign(1, std::vector<float>(n, 0.f));
    for (int k = 0; k < kicks; k++) {
        double ph = 0;
        for (int i = 0; i < every; i++) {
            const double t = i / (double)sr;
            ph += 2 * M_PI * (48 + 112 * std::exp(-25 * t)) / sr;
            in.ch[0][every / 2 + k * every + i] = (float)(0.7 * std::sin(ph) * std::exp(-7 * t));
        }
    }
    const int len = sr / 25;
    for (double st : {1.25, 1.5, 2.0}) {
        Input a = in;
        auto o = render(a, 1 / st, 1.0, (int)(n * st), 256);
        double worst = 1, pre = -200;
        for (int k = 1; k < kicks - 1; k++) {
            const int at = every / 2 + k * every, want = (int)std::lround(at * st);
            const float *x = in.ch[0].data() + at;
            double best = -1;
            for (int l = -60; l <= 60; l++) {
                const float *y = o[0].data() + want + l;
                double xy = 0, xx = 0, yy = 0;
                for (int i = 0; i < len; i++) xy += x[i] * y[i], xx += x[i] * x[i], yy += y[i] * y[i];
                best = std::max(best, xy / std::sqrt(xx * yy + 1e-20));
            }
            worst = std::min(worst, best);
            // before the kick only the previous kick's tail, which is far below the attack
            double e = 0, r = 0;
            for (int i = want - sr / 50; i < want - sr / 200; i++) e += o[0][i] * o[0][i];
            for (int i = want; i < want + sr / 100; i++) r += o[0][i] * o[0][i];
            pre = std::max(pre, 10 * std::log10(e / r + 1e-20));
        }
        say("  kick shape at %gx: %.3f, before it %.1f dB\n", st, worst, pre);
        CHECK(worst > 0.9, "kick shape at %gx: %.3f", st, worst);
        CHECK(pre < -20, "kick pre-echo at %gx: %.1f dB", st, pre);
    }
}

// Tones that swell or glide through the low band keep their shape: a tremolo follows its
// envelope and a vibrato keeps a steady level. The low band's long frame and its onset rules
// once cost these up to 1.4 dB.
static void testModulated()
{
    const int sr = 44100, n = sr * 3;
    const double st = 2.0;
    {
        Input in;
        in.ch.assign(1, std::vector<float>(n));
        for (int i = 0; i < n; i++)
            in.ch[0][i] =
                (float)(0.5 * std::sin(2 * M_PI * 330 * i / sr) * (0.5 + 0.5 * std::sin(2 * M_PI * 4.0 * i / sr)));
        auto o = render(in, 1 / st, 1.0, (int)(n * st), 256);
        const int a = (int)(0.3 * st * sr), b = (int)(2.7 * st * sr), L = sr / 100;
        double e2 = 0, r2 = 0;
        for (int c = a; c < b; c += 64) {
            double re = 0, im = 0;
            for (int i = c - L / 2; i < c + L / 2; i++) {
                re += o[0][i] * std::cos(2 * M_PI * 330 * i / sr);
                im -= o[0][i] * std::sin(2 * M_PI * 330 * i / sr);
            }
            const double env = 2 * std::hypot(re, im) / L, want = 0.25 * (1 + std::sin(2 * M_PI * 4.0 * c / sr / st));
            e2 += (env - want) * (env - want);
            r2 += want * want;
        }
        const double err = std::sqrt(e2 / r2);
        say("  tremolo at %gx: envelope error %.3f\n", st, err);
        CHECK(err < 0.15, "tremolo at %gx: envelope error %.3f", st, err);
    }
    {
        Input in;
        in.ch.assign(1, std::vector<float>(n));
        double ph = 0;
        for (int i = 0; i < n; i++) {
            ph += 2 * M_PI * (440 + 15 * std::sin(2 * M_PI * 6.0 * i / sr)) / sr;
            in.ch[0][i] = (float)(0.5 * std::sin(ph));
        }
        auto o = render(in, 1 / st, 1.0, (int)(n * st), 256);
        const int a = (int)(0.3 * st * sr), b = (int)(2.7 * st * sr), L = sr / 50;
        double lo = 1e9, hi = -1e9;
        for (int c = a; c + L < b; c += L) {
            double e = 0;
            for (int i = c; i < c + L; i++) e += o[0][i] * o[0][i];
            const double db = 10 * std::log10(2 * e / L / 0.25);
            lo = std::min(lo, db);
            hi = std::max(hi, db);
        }
        say("  vibrato at %gx: level %+.2f to %+.2f dB\n", st, lo, hi);
        CHECK(lo > -1.0 && hi < 0.5, "vibrato at %gx: level %+.2f to %+.2f dB", st, lo, hi);
    }
}

static void testRates()
{
    // the power of two nearest 89 ms: 85 or 93 ms at the common rates, 64 ms between them
    struct {
        double sr;
        int n;
    } cases[] = {{8000, 512},     {11025, 1024},   {16000, 1024},   {22050, 2048},  {32000, 2048},
                 {44100, 4096},   {48000, 4096},   {64000, 4096},   {88200, 8192},  {96000, 8192},
                 {176400, 16384}, {192000, 16384}, {352800, 32768}, {384000, 32768}};
    Input in = sine(1, 0.1, 440);
    for (auto &c : cases) {
        bibby_source *s = bibby_create(fillCb, &in, 1, c.sr, c.sr, 0.1f, 11050, 0);
        CHECK(s && bibby_fft_size(s) == c.n, "rate %g: fft size %d, expected %d", c.sr, s ? bibby_fft_size(s) : 0, c.n);
        bibby_destroy(s);
    }
    // rate conversion: 44.1k in, 48k out, length follows outRate, level kept
    Input a = sine(1, 2.0, 1000);
    bibby_source *s = bibby_create(fillCb, &a, 1, 44100, 48000, 0.1f, 11050, 0);
    bibby_set_ratios(s, 1.0, 1.0, 1.0);
    bibby_seek(s, 0);
    std::vector<float> o(96000);
    float *p = o.data();
    for (int i = 0; i < 96000; i += 480) {
        p = o.data() + i;
        bibby_process(s, &p, 480);
    }
    double f = peakFreq(o, 24000, 32768, 48000);
    CHECK(std::fabs(1200 * std::log2(f / 1000)) < 0.5, "rate conversion pitch: %g Hz", f);
    double lv = rms(o, 24000, 72000);
    CHECK(std::fabs(20 * std::log10(lv / 0.35355)) < 0.2, "rate conversion level %g", lv);
    CHECK(std::fabs(heardPos(s) - 96000 * 44100.0 / 48000) < 1, "position %g", heardPos(s));
    bibby_destroy(s);
}

// ---- DJ deck control: pitch lock, scrubbing, live formant switching ----
struct Deck {
    Input in;
    bibby_source *s = nullptr;
    std::vector<float> out;
    explicit Deck(double f)
        : in(sine(1, 40, f, 44100, 0.5)), s(bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 11050, 0))
    { bibby_seek(s, 44100.0 * 5); }
    Deck(const Deck &) = delete;
    Deck &operator=(const Deck &) = delete;
    Deck(Deck &&) = delete;
    Deck &operator=(Deck &&) = delete;
    ~Deck() { bibby_destroy(s); }
    // one 256 frame block per call, with the knobs given for that block
    void block(double speed, int lock, double st, int hold, double fst)
    {
        float buf[256], *p = buf;
        bibby_set_deck(s, speed, lock, st, hold, fst);
        bibby_process(s, &p, 256);
        out.insert(out.end(), buf, buf + 256);
    }
    double hz(size_t from, size_t to) const
    {
        int zc = 0;
        double first = 0, last = 0;
        for (size_t i = from + 1; i < to; i++)
            if (out[i - 1] < 0 && out[i] >= 0) {
                double t = i - 1 + -out[i - 1] / (double)(out[i] - out[i - 1]);
                if (!zc++) first = t;
                last = t;
            }
        return zc > 2 ? 44100.0 * (zc - 1) / (last - first) : 0;
    }
    double maxStep(size_t from, size_t to) const
    {
        double m = 0;
        for (size_t i = from + 1; i < to; i++) m = std::max(m, (double)std::fabs(out[i] - out[i - 1]));
        return m;
    }
};

static void testDeck()
{
    const double step = 2 * M_PI * 440 / 44100 * 0.5;  // largest sample step of the clean sine
    // locked: the speed changes the tempo only, the tone stays at 440 Hz
    {
        Deck d(440);
        for (int i = 0; i < 80; i++) d.block(0.8, 1, 0, 0, 0);
        double f = d.hz(256 * 40, 256 * 80);
        CHECK(std::fabs(f / 440 - 1) < 0.003, "locked at 0.8x: %g Hz", f);
        CHECK(std::fabs(heardPos(d.s) - (44100.0 * 5 + 0.8 * 256 * 80)) < 2, "locked position %g", heardPos(d.s));
    }
    // unlocked: the tone follows the speed like a record
    {
        Deck d(440);
        for (int i = 0; i < 80; i++) d.block(0.8, 0, 0, 0, 0);
        double f = d.hz(256 * 40, 256 * 80);
        CHECK(std::fabs(f / 352 - 1) < 0.003, "unlocked at 0.8x: %g Hz", f);
    }
    // locked scrub: back and forth, through a stop, the lock stays on and nothing jumps
    {
        Deck d(440);
        for (int i = 0; i < 40; i++) d.block(1, 1, 0, 0, 0);
        double worst = 0;
        for (int i = 0; i < 200; i++) {
            double v = 1.5 * std::sin(i * 0.12);  // swings through 0 and negative speeds
            d.block(v, 1, 0, 0, 0);
        }
        for (const float y : d.out) CHECK(std::isfinite(y) && std::fabs(y) < 1.5, "bad sample");
        worst = d.maxStep(256 * 40, d.out.size());
        CHECK(worst < 0.25, "scrub step %g", worst);
        for (int i = 0; i < 60; i++) d.block(1, 1, 0, 0, 0);
        double f = d.hz(d.out.size() - 256 * 20, d.out.size());
        CHECK(std::fabs(f / 440 - 1) < 0.003, "after the scrub, locked tone %g Hz", f);
    }
    // flipping the lock and the formant hold while playing does not click
    {
        Deck d(440);
        for (int i = 0; i < 40; i++) d.block(1, 1, 0, 0, 0);
        size_t a = d.out.size();
        for (int i = 0; i < 20; i++) d.block(1, 1, 0, 1, 0);
        for (int i = 0; i < 20; i++) d.block(1, 1, 3, 1, 0);
        for (int i = 0; i < 20; i++) d.block(1, 1, 3, 0, 0);
        for (int i = 0; i < 20; i++) d.block(1.0, 1, 3, 1, 2);
        double w = d.maxStep(a, d.out.size());
        CHECK(w < step * 1.3, "knob switching step %g, a plain sine step is %g", w, step);
    }
    // formant hold off costs nothing at 1: the output equals the plain engine
    {
        Deck a(440), b(440);
        for (int i = 0; i < 60; i++) {
            a.block(0.9, 1, 0, 0, 0);
            b.block(0.9, 1, 0, 1, 0);  // hold on, no pitch change: formant argument is 1 too
        }
        double e = 0;
        for (size_t i = 0; i < a.out.size(); i++) e = std::max(e, (double)std::fabs(a.out[i] - b.out[i]));
        CHECK(e < 1e-3, "hold with no pitch change differs by %g", e);
    }
}

// ---- a deck as a record: with the pitch lock off the speed is the pitch, turns read back over what was played ----
static int64_t resyncsOf(bibby_source *s)
{
    bibby_stats st{};
    st.struct_size = (int)sizeof st;
    bibby_get_stats(s, &st);
    return st.resyncs;
}

static void testRecord()
{
    const double step = 2 * M_PI * 440 / 44100 * 0.5;  // largest sample step of the clean sine at 1x
    // Unlocked, a change of speed moves the pitch with it, so the queued output just plays slower or faster: the
    // position moves by exactly the speed every block, never jumps by the queue's length
    {
        Deck d(440);
        for (int i = 0; i < 20; i++) d.block(0.7, 0, 0, 0, 0);
        double worst = 0, pos = bibby_get_position(d.s);
        for (int i = 0; i < 200; i++) {
            const double v = i % 20 < 10 ? 0.3 : 0.7;
            d.block(v, 0, 0, 0, 0);
            const double now = bibby_get_position(d.s);
            worst = std::max(worst, std::fabs(now - pos - v * 256));
            pos = now;
        }
        say("  unlocked speed changes: position off by at most %.2f samples a block\n", worst);
        CHECK(worst < 1, "unlocked speed change moved the position %g samples off the speed", worst);
    }
    // A turn reads back over what was played, unlocked or locked: no restart, the position goes back exactly, and
    // the sound does not step
    for (int lock = 0; lock < 2; lock++) {
        Deck d(440);
        for (int i = 0; i < 40; i++) d.block(0.7, lock, 0, 0, 0);
        const int64_t r0 = resyncsOf(d.s);
        const double p0 = bibby_get_position(d.s);
        const size_t from = d.out.size();
        for (int i = 0; i < 10; i++) d.block(-0.7, lock, 0, 0, 0);
        const double back = bibby_get_position(d.s) - p0;
        for (int i = 0; i < 10; i++) d.block(0.7, lock, 0, 0, 0);
        const double there = bibby_get_position(d.s) - p0;
        const double w = d.maxStep(from - 256, d.out.size());
        say("  %s turn: %lld restarts, back %.0f and there again %.0f, step %.3f\n", lock ? "locked" : "unlocked",
            (long long)(resyncsOf(d.s) - r0), back, there, w);
        CHECK(resyncsOf(d.s) == r0, "a %s turn restarted the stream", lock ? "locked" : "unlocked");
        CHECK(std::fabs(back + 0.7 * 2560) < 1 && std::fabs(there) < 1, "turn position: back %g, there %g", back,
              there);
        CHECK(w < step * 1.3, "a %s turn steps %g, a plain sine step is %g", lock ? "locked" : "unlocked", w, step);
    }
    // Reading back stops where the stream started: past it, the stream restarts the way it is heard, once
    {
        Deck d(440);
        for (int i = 0; i < 4; i++) d.block(1, 0, 0, 0, 0);
        const int64_t r0 = resyncsOf(d.s);
        const double p0 = bibby_get_position(d.s);
        for (int i = 0; i < 40; i++) d.block(-1, 0, 0, 0, 0);
        const double moved = bibby_get_position(d.s) - p0;
        CHECK(resyncsOf(d.s) == r0 + 1, "reading back past the start: %lld restarts, expected 1",
              (long long)(resyncsOf(d.s) - r0));
        CHECK(std::fabs(moved + 40 * 256) < 2, "reading back past the start moved %g", moved);
        for (const float y : d.out) CHECK(std::isfinite(y) && std::fabs(y) < 1.5, "bad sample");
    }
}

// bibby_create_frame: a smaller frame for scrubbing, heard sooner
static void testCreateFrame()
{
    Input in = sine(2, 2, 440);
    bibby_source *base = bibby_create_frame(fillCb, &in, 2, 44100, 44100, 0.1f, 0, 0, 0);
    CHECK(base && bibby_fft_size(base) == 4096, "fft_size 0: frame %d", base ? bibby_fft_size(base) : 0);
    bibby_source *half = bibby_create_frame(fillCb, &in, 2, 44100, 44100, 0.1f, 0, 0, 2048);
    CHECK(half && bibby_fft_size(half) == 2048, "fft_size 2048: frame %d", half ? bibby_fft_size(half) : 0);
    if (base && half)
        CHECK(bibby_latency(half) < bibby_latency(base), "a half frame is not heard sooner: %d against %d",
              bibby_latency(half), bibby_latency(base));
    for (int bad : {256, 3000, 8192, -1})
        CHECK(bibby_create_frame(fillCb, &in, 2, 44100, 44100, 0.1f, 0, 0, bad) == nullptr, "fft_size %d accepted",
              bad);
    // a small frame plays like the default one, a sine at its own pitch and level
    if (half) {
        bibby_set_ratios(half, 0.8, 1.0, 1.0);
        bibby_seek(half, 0);
        std::vector<float> a(512), b(512);
        float *p[2] = {a.data(), b.data()};
        double e = 0;
        for (int i = 0; i < 60; i++) {
            bibby_process(half, p, 512);
            if (i > 10) e += rms(a, 0, 512);
        }
        e /= 49;
        CHECK(std::fabs(20 * std::log10(e / 0.35355)) < 0.5, "half frame level %g", e);
    }
    bibby_destroy(base);
    bibby_destroy(half);
}

// ---- crisp highs (grain path) ----
static double bandRms(const std::vector<float> &x, size_t from, size_t to)
{
    double e = 0;  // second difference: a cheap high-pass
    for (size_t i = from + 2; i < to; i++) e += std::pow(x[i] - 2.0 * x[i - 1] + x[i - 2], 2);
    return std::sqrt(e / (to - from));
}

static Input noiseInput(int C, int n)
{
    Input in;
    in.ch.assign(C, std::vector<float>(n));
    unsigned s = 7;
    for (auto &ch : in.ch)
        for (auto &v : ch) {
            s = s * 1664525u + 1013904223u;
            v = ((s >> 9) / 4194304.0f - 1) * 0.2f;
        }
    return in;
}

// At 1.0x the engine returns the input, drum hits included
static void testUnity()
{
    Input in = noiseInput(1, 44100 * 14);
    for (size_t i = 0; i < in.ch[0].size(); i++) in.ch[0][i] *= (float)std::exp(-(double)(i % 9000) / 700);
    for (int crisp = 0; crisp < 2; crisp++)
        for (double v0 : {1.0, 1.3}) {
            bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 11050, 0);
            bibby_seek(s, 0);
            bibby_set_crisp(s, crisp);
            const int B = 2200;
            std::vector<float> out(256 * B);
            for (int b = 0; b < B; b++) {
                float *p = out.data() + b * 256;
                bibby_set_deck(s, b < 40 ? v0 : 1.0, 1, 0, 0, 0);
                bibby_process(s, &p, 256);
            }
            const int n = 40000, from = 256 * B - n;
            const int64_t at = std::llround(heardPos(s)) - n;
            double best = 1e9;
            for (int l = -3; l <= 3; l++) {
                double e = 0, r = 0;
                for (int i = 0; i < n; i++) {
                    e += std::pow(out[from + i] - in.ch[0][at + l + i], 2);
                    r += std::pow(in.ch[0][at + l + i], 2);
                }
                best = std::min(best, 10 * std::log10(e / r + 1e-20));
            }
            say("  1.0x null, started at %gx, crisp %d: %.1f dB\n", v0, crisp, best);
            CHECK(best < -80, "1.0x is not transparent: %.1f dB", best);
            bibby_destroy(s);
        }
}

// The treble must not depend on whether the pitch is moving
static void testTreble()
{
    auto level = [](const std::vector<float> &o, size_t from, double ref) {
        double e = 0;
        for (size_t i = from; i < o.size(); i++) e += (double)o[i] * o[i];
        return 10 * std::log10(2 * e / (o.size() - from)) - 20 * std::log10(ref);
    };
    for (double f : {800.0, 1000.0, 1300.0, 9000.0, 15000.0}) {  // the first three cross the low band
        Input in = sine(1, 12, f, 44100, 0.4);
        for (double st : {0.0, -1.0, 1.0, -3.0, -12.0}) {
            auto o = render(in, 1, std::pow(2, st / 12), 100000, 256);
            o[0].resize(100000);
            const double db = level(o[0], 20000, 0.4);
            CHECK(std::fabs(db) < 0.1, "%g Hz at %+g st: %+.2f dB", f, st, db);
        }
    }
    // nudge a deck without pitch lock and let go: back to a bright, exact copy
    Input in = sine(1, 30, 15000, 44100, 0.4);
    bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 11050, 0);
    bibby_seek(s, 44100);
    std::vector<float> out(256 * 1200);
    for (int b = 0; b < 1200; b++) {
        float *p = out.data() + b * 256;
        bibby_set_deck(s, b >= 100 && b < 117 ? 1.01 : 1.0, 0, 0, 0, 0);
        bibby_process(s, &p, 256);
    }
    const double db = level(out, 256 * 130, 0.4);
    CHECK(std::fabs(db) < 0.05, "15 kHz after a nudge: %+.2f dB", db);
    bibby_destroy(s);
}

static void testCrisp()
{
    auto run = [](Input &in, double tr, int block, int total) {
        const int C = (int)in.ch.size();
        bibby_source *s = bibby_create(fillCb, &in, C, 44100, 44100, 0.1f, 11050, 0);
        bibby_set_ratios(s, tr, 1, 1);
        bibby_set_crisp(s, 1);
        bibby_seek(s, 0);
        std::vector<std::vector<float>> out(C, std::vector<float>(total + block));
        std::vector<float *> p(C);
        const long before = g_allocs;
        for (int done = 0; done < total; done += block) {
            for (int c = 0; c < C; c++) p[c] = out[c].data() + done;
            bibby_process(s, p.data(), block);
        }
        CHECK(g_allocs == before, "crisp: allocated while processing");
        bibby_destroy(s);
        for (auto &o : out) o.resize(total);
        return out;
    };
    Input nz = noiseInput(2, 44100 * 6);
    // block size independence and level
    for (double tr : {1.5, 1 / 1.08, 0.5, 0.4}) {
        auto a = run(nz, tr, 64, 64000), b = run(nz, tr, 1000, 64000);
        CHECK(a == b, "crisp at %g depends on the block size", tr);
        double lv = 20 * std::log10(bandRms(a[0], 20000, 60000) / bandRms(nz.ch[0], 20000, 60000));
        CHECK(std::fabs(lv) < 1.5, "crisp noise level at time ratio %g: %+.2f dB", tr, lv);
    }
    // stereo: an anti-phase input stays anti-phase
    {
        Input in = nz;
        for (size_t i = 0; i < in.ch[0].size(); i++) in.ch[1][i] = -in.ch[0][i];
        auto o = run(in, 0.7, 256, 50000);
        double e = 0;
        for (size_t i = 0; i < o[0].size(); i++) e = std::max(e, (double)std::fabs(o[0][i] + o[1][i]));
        CHECK(e < 1e-5, "crisp: anti-phase not preserved, %g", e);
    }
    // a steady high tone: back at 1.0x after a tempo change, then switching live
    {
        Input in = sine(1, 40, 6000, 44100, 0.5);
        const double step = 2 * 0.5 * std::sin(M_PI * 6000 / 44100);
        bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 11050, 0);
        bibby_seek(s, 44100);
        bibby_set_crisp(s, 1);
        std::vector<float> out;
        auto go = [&](int blocks, double sp) {
            float buf[256], *p = buf;
            for (int i = 0; i < blocks; i++) {
                bibby_set_deck(s, sp, 1, 0, 0, 0);
                bibby_process(s, &p, 256);
                out.insert(out.end(), buf, buf + 256);
            }
        };
        go(60, 1.3);
        go(1000, 1.0);  // long enough for the drift to settle
        size_t n = out.size();
        double lo = 1e9, hi = 0;
        for (size_t i = n - 20480; i + 512 <= n; i += 512) {
            double e = 0;
            for (int j = 0; j < 512; j++) e += out[i + j] * out[i + j];
            e = std::sqrt(e / 512);
            lo = std::min(lo, e);
            hi = std::max(hi, e);
        }
        CHECK(hi / lo < 1.03, "crisp at 1.0x after a tempo change: level swings %g", hi / lo);
        n = out.size();
        for (int k = 0; k < 10; k++) {
            bibby_set_crisp(s, k & 1);
            go(30, 0.93);
        }
        // a click would show as a jump much larger than the tone's own largest step
        double w = 0;
        for (size_t i = n + 1; i < out.size(); i++) w = std::max(w, (double)std::fabs(out[i] - out[i - 1]));
        CHECK(w < step * 1.25, "crisp switching: step %g, the tone's own is %g", w, step);
        // scrubbing through zero, hold, reverse, then normal play again
        for (int i = 0; i < 300; i++) go(1, i % 50 < 5 ? 0.0 : 3 * std::sin(i * 0.1));
        for (float v : out) CHECK(std::isfinite(v) && std::fabs(v) < 2, "crisp scrub: bad sample %g", v);
        go(200, 1.0);
        double e = 0;
        for (size_t i = out.size() - 8192; i < out.size(); i++) e += out[i] * out[i];
        CHECK(std::fabs(std::sqrt(e / 8192) / 0.35355 - 1) < 0.03, "crisp after scrub: rms %g", std::sqrt(e / 8192));
        bibby_destroy(s);
    }
}

// Crisp amount: the grains start higher as it goes down, and 0 is off
static void testCrispAmount()
{
    auto run = [](Input &in, double amount, bool call) {
        bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 11050, 0);
        bibby_set_ratios(s, 1 / 1.5, 1, 1);
        if (call) bibby_set_crisp(s, amount);
        bibby_seek(s, 0);
        std::vector<float> out(256 * 400);
        for (int b = 0; b < 400; b++) {
            float *p = out.data() + b * 256;
            bibby_process(s, &p, 256);
        }
        bibby_destroy(s);
        return out;
    };
    Input nz = noiseInput(1, 44100 * 4);
    CHECK(run(nz, 0, true) == run(nz, 0, false), "amount 0 is not the same as off");
    CHECK(run(nz, 7, true) == run(nz, 1, true), "amounts above 1 are not clamped");
    CHECK(run(nz, std::nan(""), true) == run(nz, 0, true), "a NaN amount is not off");
    // half way the grains start near 5.7 kHz: a 3 kHz tone is left to the vocoder, 10 kHz is not
    for (double f : {3000.0, 10000.0}) {
        Input in = sine(1, 4, f);
        auto off = run(in, 0, true), half = run(in, 0.5, true);
        double e = 0, r = 0;
        for (size_t i = 30000; i < off.size(); i++) e += std::pow(half[i] - off[i], 2), r += std::pow(off[i], 2);
        const double db = 10 * std::log10(e / r + 1e-20);
        CHECK(f < 5000 ? db < -60 : db > -40, "amount 0.5 at %g Hz differs from off by %.1f dB", f, db);
    }
    // turning the knob while playing does not click
    Input in = sine(1, 30, 6000);
    bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 11050, 0);
    bibby_set_ratios(s, 1 / 1.3, 1, 1);
    bibby_seek(s, 44100);
    std::vector<float> out(256 * 600);
    for (int b = 0; b < 600; b++) {
        float *p = out.data() + b * 256;
        bibby_set_crisp(s, 0.5 + 0.5 * std::sin(b * 0.07));
        bibby_process(s, &p, 256);
    }
    double w = 0;
    for (size_t i = 20000; i < out.size(); i++) w = std::max(w, (double)std::fabs(out[i] - out[i - 1]));
    const double step = 2 * 0.5 * std::sin(M_PI * 6000 / 44100);
    CHECK(w < step * 1.25, "turning crisp: step %g, the tone's own is %g", w, step);
    bibby_destroy(s);
}

// Bad input must not break the engine for good
static void testRobustness()
{
    // one NaN and one Inf sample from the host: the output must be finite again soon after
    Input in = sine(1, 12, 440);
    in.ch[0][44100] = std::nanf("");
    in.ch[0][44100 + 5000] = INFINITY;
    auto o = render(in, 1 / 1.5, 1.0, 44100 * 8, 512);
    bool finite = true;
    for (float v : o[0]) finite = finite && std::isfinite(v);
    CHECK(finite, "a NaN or Inf in the input reached the output");
    // min_factor out of range: still a sane stretch factor
    for (float mf : {1e30f, INFINITY, std::nanf(""), -1.f}) {
        Input a = sine(1, 2, 440);
        bibby_source *s = bibby_create(fillCb, &a, 1, 44100, 44100, mf, 11050, 0);
        CHECK(s != nullptr, "min_factor %g rejected", (double)mf);
        if (!s) continue;
        bibby_set_deck(s, 1.0, 1, 12.0, 0, 0);
        std::vector<float> out(512);
        float *p = out.data();
        for (int i = 0; i < 40; i++) bibby_process(s, &p, 512);
        bibby_stats st;
        st.struct_size = (int)sizeof st;
        bibby_get_stats(s, &st);
        CHECK(st.factor >= 0.02 && st.factor <= 256, "min_factor %g: factor %g", (double)mf, st.factor);
        CHECK(st.stalls == 0, "min_factor %g: %lld stalls", (double)mf, (long long)st.stalls);
        bibby_destroy(s);
    }
    // NULL and absurd knob values are harmless
    bibby_destroy(nullptr);
    bibby_seek(nullptr, 0);
    bibby_set_ratios(nullptr, 1, 1, 1);
    bibby_set_deck(nullptr, 1, 1, 0, 0, 0);
    bibby_set_crisp(nullptr, 1);
    CHECK(bibby_process(nullptr, nullptr, 10) == 0.0, "process(NULL)");
    Input b = sine(1, 2, 440);
    bibby_source *s = bibby_create(fillCb, &b, 1, 44100, 44100, 0.1f, 11050, 0);
    bibby_set_deck(s, 1.0, 1, 1e4, 1, -1e4);
    std::vector<float> out(512);
    float *p = out.data();
    for (int i = 0; i < 20; i++) bibby_process(s, &p, 512);
    bool ok = true;
    for (float v : out) ok = ok && std::isfinite(v);
    CHECK(ok, "huge semitone values gave a non-finite output");
    bibby_destroy(s);
}

// ---- other sample rates: level and pitch survive a stretch at every FFT size ----
static void testRatesAudio()
{
    for (double sr : {8000.0, 11025.0, 22050.0, 32000.0, 96000.0, 192000.0, 384000.0}) {
        Input in = sine(1, 3.0, 1000, sr, 0.5);
        const double st = 1.5;
        const int total = (int)(3.0 * sr * st);
        auto o = render(in, 1 / st, 1.0, total, 512, 0, sr);
        const double lv = rms(o[0], (size_t)(0.5 * sr * st), (size_t)(total - 0.5 * sr * st));
        const double db = 20 * std::log10(lv / 0.35355);
        // the longest power of two that fits in the render
        auto fit = [](size_t len, size_t a) {
            size_t n = 32768;
            while (a + n > len) n /= 2;
            return n;
        };
        const double f = peakFreq(o[0], total / 4, fit(o[0].size(), total / 4), sr);
        const double ct = 1200 * std::log2(f / 1000);
        say("  rate %g stretch %g: level %+.2f dB, pitch %+.2f cents\n", sr, st, db, ct);
        CHECK(std::fabs(db) < 0.5, "rate %g: level %+.2f dB", sr, db);
        CHECK(std::fabs(ct) < 3, "rate %g: pitch %+.2f cents", sr, ct);
        // and a pitch shift and a different output rate at the same time
        auto o2 = render(in, 1.0, std::pow(2, 7 / 12.0), (int)(2 * sr), 512, 0, sr);
        const double f2 = peakFreq(o2[0], (size_t)(sr / 2), fit(o2[0].size(), (size_t)(sr / 2)), sr);
        CHECK(std::fabs(1200 * std::log2(f2 / (1000 * std::pow(2, 7 / 12.0)))) < 3, "rate %g: +7 st gives %g Hz", sr,
              f2);
    }
}

// ---- the same sound at 48, 96, 192 and 384 kHz comes out the same ----
// A mix of sines under smooth envelopes (a falling kick, a bass, a voice with vibrato, short
// bursts high up) is the same sound at every rate. Its renders are compared on band levels:
// 1/3-octave bands, 42.7 ms frames, the same in seconds and Hz at every rate. Spectral limits
// written as fractions of N moved with the rate and put 192 and 384 kHz up to 3.6 times further
// from 48 kHz than -80 dB of noise added to the input. Now they are closer than that.
static Input rateMix(double sr)
{
    const double dur = 4.0;
    Input in;
    const int n = (int)(dur * sr);
    in.ch.assign(1, std::vector<float>(n, 0.f));
    auto env = [](double u, double att, double dec) {
        return u < 0 ? 0.0 : (0.5 - 0.5 * std::cos(M_PI * std::min(u / att, 1.0))) * std::exp(-u / dec);
    };
    uint32_t rng = 12345;
    auto uni = [&]() {
        rng = rng * 1664525u + 1013904223u;
        return (rng >> 8) / 16777216.0;
    };
    double bassPh[12], hatF[60], hatPh[60], voicePh[30];
    for (double &p : bassPh) p = 6.28 * uni();
    for (int i = 0; i < 60; i++) {
        hatF[i] = 4000 + 5500 * uni();
        hatPh[i] = 6.28 * uni();
    }
    for (double &p : voicePh) p = 6.28 * uni();
    double kickPh = 0, vib = 0, lastBeat = 1;
    for (int i = 0; i < n; i++) {
        const double t = i / sr;
        const double beat = std::fmod(t - 0.1, 0.5);
        double x = 0;
        if (t >= 0.1) {
            const double f = 45 + 115 * std::exp(-beat / 0.03);
            kickPh = beat < lastBeat ? 2 * M_PI * f * beat : kickPh + 2 * M_PI * f / sr;
            lastBeat = beat;
            x += 0.5 * std::sin(kickPh) * env(beat, 0.002, 0.18);
            const double hb = beat - 0.25;
            if (hb >= 0) {
                double h = 0;
                for (int k = 0; k < 60; k++) h += std::sin(2 * M_PI * hatF[k] * t + hatPh[k]);
                x += 0.02 * h * env(hb, 0.001, 0.04);
            }
        }
        for (int h = 1; h <= 11; h++)
            x += 0.12 / h * std::sin(2 * M_PI * 55 * h * t + bassPh[h]) * env(t - 0.35, 0.01, 0.8);
        vib += 2 * M_PI * 220 * (1 + 0.01 * std::sin(2 * M_PI * 5.5 * t)) / sr;
        for (int h = 1; h < 30; h++) {
            const double fh = 220.0 * h;
            const double g =
                std::exp(-std::pow((fh - 800) / 400, 2)) + 0.5 * std::exp(-std::pow((fh - 2500) / 600, 2)) + 0.03;
            x += 0.15 * g * std::sin(h * vib + voicePh[h]) * env(t - 1.0, 0.05, 1.5);
        }
        in.ch[0][i] = (float)(0.2 * x);
    }
    return in;
}

// Band levels in dB, [frame][band]: frames of L samples every L/4, bands of 1/3 octave from 50 Hz
// to 9 kHz.
static std::vector<std::vector<double>> bandLevels(const std::vector<float> &y, double sr, int L)
{
    bibby::RealFFT f;
    f.init(L);
    std::vector<float> x(L), X(L / 2 + 1), Y(L / 2 + 1);
    std::vector<std::vector<double>> out;
    for (size_t c = 0; c + L <= y.size(); c += L / 4) {
        for (int i = 0; i < L; i++) x[i] = y[c + i] * (float)(0.5 - 0.5 * std::cos(2 * M_PI * i / L));
        f.forward(x.data(), X.data(), Y.data());
        std::vector<double> row;
        const double third = std::pow(2, 1 / 3.0);
        double lo = 50;
        while (lo < 9000) {
            const int a = (int)(lo * L / sr), b = (int)(lo * std::pow(2, 1 / 3.0) * L / sr);
            double e = 1e-20;
            for (int k = a; k < std::max(b, a + 1); k++) e += (double)X[k] * X[k] + (double)Y[k] * Y[k];
            row.push_back(10 * std::log10(e / ((double)L * L)));
            lo *= third;
        }
        out.push_back(row);
    }
    return out;
}

static double levelDistance(const std::vector<std::vector<double>> &A, const std::vector<std::vector<double>> &B)
{
    double top = -1e9;
    for (auto &r : B)
        for (double v : r) top = std::max(top, v);
    double sum = 0;
    long cnt = 0;
    for (size_t i = 0; i < std::min(A.size(), B.size()); i++)
        for (size_t j = 0; j < A[i].size(); j++)
            if (std::max(A[i][j], B[i][j]) > top - 60) {
                sum += std::fabs(A[i][j] - B[i][j]);
                cnt++;
            }
    return cnt ? sum / cnt : 0;
}

// The same job at a higher rate against 48 kHz: one case (0 1.5x, 1 3x, 2 +4 st) at one rate, so that the slow 384 kHz
// renders run in parallel
template <int K, int SR> static void testRateEquality()
{
    struct Case {
        const char *name;
        double tr, pitch;
    };
    const Case cases[] = {{"1.5x", 1 / 1.5, 1.0}, {"3x", 1 / 3.0, 1.0}, {"+4 st", 1.0, std::pow(2, 4 / 12.0)}};
    const Case &k = cases[K];
    auto levels = [&](double sr, float noise) {
        Input in = rateMix(sr);
        uint32_t g = 99;
        for (float &v : in.ch[0]) {
            g = g * 1664525u + 1013904223u;
            v += noise * (float)((g >> 8) / 16777216.0 - 0.5);
        }
        const int total = (int)(4.0 * sr / std::fabs(k.tr));
        auto o = render(in, k.tr, k.pitch, total, 512, 0, sr);
        return bandLevels(o[0], sr, (int)std::lround(2048 * sr / 48000));
    };
    auto ref = levels(48000, 0.f);
    const double floor = levelDistance(levels(48000, 3e-4f), ref);  // -80 dB of noise added
    const double d = levelDistance(levels(SR, 0.f), ref);
    say("  same sound, %s at %d kHz: %.3f dB from 48 kHz, input noise gives %.3f dB\n", k.name, SR / 1000, d, floor);
    CHECK(d < 2 * floor + 0.05, "%s at %d Hz: %.3f dB from 48 kHz, input noise gives %.3f", k.name, SR, d, floor);
}

// ---- stretch factors past the multi-pass limit, odd channel counts ----
static void testExtremeStretch()
{
    for (double st : {10.0, 30.0, 100.0}) {  // above 24 the peak search is bypassed
        Input in = sine(1, 1.0, 440);
        const int total = (int)(1.0 * 44100 * st);
        auto o = render(in, 1 / st, 1.0, total, 512);
        bool ok = true;
        for (float v : o[0]) ok = ok && std::isfinite(v) && std::fabs(v) < 1.5f;
        const double db = 20 * std::log10(rms(o[0], (size_t)(0.2 * 44100 * st), (size_t)(0.8 * 44100 * st)) / 0.35355);
        say("  stretch %g: level %+.2f dB\n", st, db);
        CHECK(ok, "stretch %g: bad samples", st);
        CHECK(std::fabs(db) < 1.5, "stretch %g: level %+.2f dB", st, db);
    }
    for (int C : {3, 5}) {
        Input m;
        m.ch.assign(C, std::vector<float>(44100 * 2, 0.f));
        for (size_t i = 0; i < m.ch[1].size(); i++) m.ch[1][i] = (float)(0.4 * std::sin(2 * M_PI * 220 * i / 44100.0));
        auto o = render(m, 1 / 1.4, 1.0, (int)(44100 * 2 * 1.4), 512);
        double others = 0;
        for (int c = 0; c < C; c++)
            if (c != 1) others += rms(o[c], 0, o[c].size());
        CHECK(rms(o[1], 0, o[1].size()) > 0.2 && others < 1e-5, "%d channels: leak %g", C, others);
    }
}

// ---- seeks, crossfades, resyncs, min_factor and drift_tol ----
static void testSeekAndResync()
{
    const double nat = 2 * M_PI * 440 / 44100 * 0.5;  // the sine's own largest step
    auto jumpStep = [&](int xfade) {
        Input in = sine(1, 10, 440);
        bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 11050, xfade);
        bibby_set_ratios(s, 1.0, 1.0, 1.0);
        bibby_seek(s, 0);
        std::vector<float> out(256 * 80);
        for (int b = 0; b < 40; b++) {
            float *p = out.data() + b * 256;
            bibby_process(s, &p, 256);
        }
        bibby_seek(s, 100000 + 17);  // a different phase
        for (int b = 40; b < 80; b++) {
            float *p = out.data() + b * 256;
            bibby_process(s, &p, 256);
        }
        bibby_destroy(s);
        double w = 0;
        for (size_t i = 256 * 20 + 1; i < out.size(); i++) w = std::max(w, (double)std::fabs(out[i] - out[i - 1]));
        return w;
    };
    const double hard = jumpStep(0), soft = jumpStep(512);
    say("  seek to another phase: step %.3f without xfade, %.3f with (the tone's own %.3f)\n", hard, soft, nat);
    CHECK(hard > 2 * nat, "a seek to another phase should jump without a crossfade (%g)", hard);
    CHECK(soft < 1.5 * nat, "a seek with xfade 512 still clicks: step %g, the tone's own is %g", soft, nat);

    // direction change, follow mode off: the engine restarts where it is and fades
    {
        Input in = sine(1, 20, 440);
        bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 11050, 0);
        bibby_set_follow(s, 0);
        bibby_seek(s, 44100 * 5);
        std::vector<float> out;
        float buf[256], *p = buf;
        for (int b = 0; b < 120; b++) {
            bibby_set_deck(s, b < 40 ? 1.0 : -1.0, 1, 0, 0, 0);
            bibby_process(s, &p, 256);
            out.insert(out.end(), buf, buf + 256);
        }
        bibby_stats st;
        st.struct_size = (int)sizeof st;
        bibby_get_stats(s, &st);
        CHECK(st.resyncs >= 1, "reversing did not restart the stream");
        double w = 0;
        for (size_t i = 256 * 20 + 1; i < out.size(); i++) w = std::max(w, (double)std::fabs(out[i] - out[i - 1]));
        CHECK(w < 1.6 * nat, "reversal click: step %g, the tone's own is %g", w, nat);
        CHECK(std::fabs(bibby_get_position(s) - (44100 * 5 + 40 * 256 - 80 * 256)) < 4, "reverse position %g",
              bibby_get_position(s));
        bibby_destroy(s);
    }

    // direction change in follow mode (the default): the stream turns where the position turned, a latency later,
    // with no restart, and is heard a latency behind the position the way it now moves
    {
        Input in = sine(1, 20, 440);
        bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 11050, 0);
        bibby_seek(s, 44100 * 5);
        std::vector<float> out;
        float buf[256], *p = buf;
        for (int b = 0; b < 120; b++) {
            bibby_set_deck(s, b < 40 ? 1.0 : -1.0, 1, 0, 0, 0);
            bibby_process(s, &p, 256);
            out.insert(out.end(), buf, buf + 256);
        }
        bibby_stats st;
        st.struct_size = (int)sizeof st;
        bibby_get_stats(s, &st);
        double w = 0;
        for (size_t i = 256 * 20 + 1; i < out.size(); i++) w = std::max(w, (double)std::fabs(out[i] - out[i - 1]));
        const double behind = heardPos(s) - bibby_get_position(s);
        say("  follow turn: %lld turns, %lld resyncs, step %.3f, heard %.0f behind\n", (long long)st.turns,
            (long long)st.resyncs, w, behind);
        CHECK(st.resyncs == 0 && st.turns >= 1, "follow turn: %lld resyncs, %lld turns", (long long)st.resyncs,
              (long long)st.turns);
        CHECK(w < 1.6 * nat, "follow turn click: step %g, the tone's own is %g", w, nat);
        CHECK(std::fabs(behind - bibby_latency(s)) < 4, "follow turn: heard %g behind, latency %d", behind,
              bibby_latency(s));
        bibby_destroy(s);
    }

    // a large tempo jump with follow mode off: a small drift_tol resyncs, a large one does not
    for (int tol : {300, 200000}) {
        Input in = sine(1, 30, 440);
        bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, tol, 512);
        bibby_set_follow(s, 0);
        bibby_seek(s, 44100);
        std::vector<float> out;
        float buf[256], *p = buf;
        for (int b = 0; b < 400; b++) {
            bibby_set_deck(s, b < 100 ? 1.0 : (b < 110 ? 3.0 : 1.0), 1, 0, 0, 0);
            bibby_process(s, &p, 256);
            out.insert(out.end(), buf, buf + 256);
        }
        bibby_stats st;
        st.struct_size = (int)sizeof st;
        bibby_get_stats(s, &st);
        bool ok = true;
        for (float v : out) ok = ok && std::isfinite(v) && std::fabs(v) < 1.6f;
        say("  tempo jump with drift_tol %d: %lld resyncs, heard %.0f off\n", tol, (long long)st.resyncs, st.heard);
        CHECK(ok, "drift_tol %d: bad samples", tol);
        CHECK(std::fabs(st.heard) <= (tol < 1000 ? tol : 11050), "drift_tol %d: heard %g off", tol, st.heard);
        CHECK(tol > 1000 || st.resyncs >= 1 || std::fabs(st.heard) < 200,
              "drift_tol %d: neither a resync nor a small drift", tol);
        CHECK(tol < 1000 || st.resyncs == 0, "drift_tol %d: %lld resyncs", tol, (long long)st.resyncs);
        bibby_destroy(s);
    }

    // min_factor limits how fast the vocoder may run: at 4x speed with 0.5 the factor stops at 0.5,
    // the audio plays at 1/0.5 = 2x, and the position follows what is played (a latency ahead of it)
    {
        Input in = sine(1, 60, 440);
        bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.5f, 4000, 0);
        bibby_seek(s, 0);
        bibby_set_deck(s, 4.0, 1, 0, 0, 0);
        std::vector<float> out(256);
        float *p = out.data();
        for (int b = 0; b < 400; b++) bibby_process(s, &p, 256);
        bibby_stats st;
        st.struct_size = (int)sizeof st;
        bibby_get_stats(s, &st);
        say("  min_factor 0.5 at 4x: factor %.3f, heard at %.0f (2x would be %.0f)\n", st.factor, heardPos(s),
            2.0 * 256 * 400);
        CHECK(std::fabs(st.factor - 0.5) < 0.02, "min_factor 0.5: factor %g", st.factor);
        CHECK(std::fabs(heardPos(s) - 2.0 * 256 * 400) < 8000, "min_factor 0.5: heard at %g", heardPos(s));
        bibby_destroy(s);
    }
}

// ---- follow mode, the default: the sound replays the position's path a latency late ----
// Per block: the position and where the sound is. What should be heard at block b is the position one latency before.
struct FollowRun {
    std::vector<double> pos, heard;
    int64_t resyncs = 0, turns = 0;
    int latency = 0;
    double intended(size_t b) const
    {
        const double t = (double)b - latency / 256.0;
        if (t <= 0) return pos[0];
        const size_t i = (size_t)t;
        const double f = t - (double)i;
        return i + 1 < pos.size() ? pos[i] + f * (pos[i + 1] - pos[i]) : pos.back();
    }
};

static FollowRun followRun(Input &in, int blocks, double (*speed)(int))
{
    bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 0, 0);
    bibby_seek(s, 44100 * 5);
    FollowRun R;
    float buf[256], *p = buf;
    for (int b = 0; b < blocks; b++) {
        bibby_set_deck(s, speed(b), 1, 0, 0, 0);
        R.pos.push_back(bibby_get_position(s));
        R.heard.push_back(heardPos(s));
        bibby_process(s, &p, 256);
    }
    bibby_stats st;
    st.struct_size = (int)sizeof st;
    bibby_get_stats(s, &st);
    R.resyncs = st.resyncs;
    R.turns = st.turns;
    R.latency = bibby_latency(s);
    bibby_destroy(s);
    return R;
}

// Switching follow mode on or off while the position moves, by bibby_set_follow or by the pitch lock (off is never
// follow mode): the sound goes on where it is at the same speed, and the position moves to where the new mode puts
// it, a latency's movement ahead of the sound (follow) or on it. A held position stays where the sound is to stop.
static void testFollowSwitch()
{
    Input in = sine(1, 30, 440);
    struct Case {
        double v;
        int from;  // 1: follow on, then off; 0: off, then on
        bool byLock;
    };
    const Case cases[] = {{1, 1, false},   {1, 0, false},   {0.5, 1, false}, {0.5, 0, false},
                          {2, 1, false},   {2, 0, false},   {-1, 1, false},  {-1, 0, false},
                          {1.25, 1, true}, {1.25, 0, true}, {0.8, 1, true},  {0.8, 0, true}};
    // How long the heard steps take to settle after a pitch-lock switch depends on where the engine's share of the
    // work falls in the block (Source::init's creditStart), which moves on with every engine made, so it is measured
    // on several engines in a row: one engine would check whichever share the tests before it left
    for (const Case &c : cases) {
        double worst = 0, settled = 0, offWorst = 0, want = 0;
        long long resyncs = 0;
        for (int run = 0; run < (c.byLock ? 8 : 1); run++) {
            bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 0, 0);
            bibby_seek(s, 44100 * 10);
            float buf[256], *p = buf;
            const int at = 120;
            double last = 0;
            int lastOff = at;
            for (int b = 0; b < 240; b++) {
                const int on = b < at ? c.from : 1 - c.from;
                if (c.byLock) {
                    bibby_set_deck(s, c.v, on, 0, 0, 0);
                } else {
                    bibby_set_follow(s, on);
                    bibby_set_deck(s, c.v, 1, 0, 0, 0);
                }
                bibby_process(s, &p, 256);
                const double h = heardPos(s);
                const double step = std::fabs(h - last - c.v * 256);
                if (b >= at - 20) worst = std::max(worst, step);
                if (b >= at && step > 2) lastOff = b + 1;
                last = h;
            }
            bibby_stats st;
            st.struct_size = (int)sizeof st;
            bibby_get_stats(s, &st);
            resyncs += st.resyncs;
            want = c.from ? 0.0 : -c.v * bibby_latency(s);
            const double off = heardPos(s) - bibby_get_position(s) - want;
            if (std::fabs(off) > std::fabs(offWorst)) offWorst = off;
            settled = std::max(settled, (lastOff - at) * 256 / 44.1);
            bibby_destroy(s);
        }
        say("  follow switch %s at %gx, %s: heard steps off by up to %.2f samples, within 2 after %.0f ms, heard - "
            "position %.1f (want %.1f)\n",
            c.from ? "off" : "on", c.v, c.byLock ? "by the pitch lock" : "by set_follow", worst, settled,
            want + offWorst, want);
        // The pitch lock moves the pitch too, and the output already made plays at the new pitch, so it moves that much
        // faster or slower until it has played out (about 50 ms), as it does on any change of the lock
        const double allowed = c.byLock ? 0.35 * std::fabs(c.v) * 256 : 1.0;
        CHECK(worst <= allowed, "follow switch %s at %gx: the sound jumped or stalled by %g samples",
              c.from ? "off" : "on", c.v, worst);
        // Settled as a tempo step must be, see testFollow
        CHECK(settled <= 150, "follow switch %s at %gx: heard steps still off by more than 2 samples %.0f ms on",
              c.from ? "off" : "on", c.v, settled);
        CHECK(resyncs == 0, "follow switch %s at %gx: %lld resyncs", c.from ? "off" : "on", c.v, resyncs);
        CHECK(std::fabs(offWorst) <= 1.5, "follow switch %s at %gx: heard %g from the position, want %g",
              c.from ? "off" : "on", c.v, want + offWorst, want);
    }
    // Turned off 10 ms after a stop, while the sound is still on its way there: it gets there, and no further
    {
        bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 0, 0);
        bibby_seek(s, 44100 * 10);
        float buf[256], *p = buf;
        double stop = 0, past = -1e9;
        for (int b = 0; b < 240; b++) {
            if (b == 122) bibby_set_follow(s, 0);
            bibby_set_deck(s, b < 120 ? 1.5 : 0.0, 1, 0, 0, 0);
            bibby_process(s, &p, 256);
            if (b == 120) stop = bibby_get_position(s);
            if (b >= 120) past = std::max(past, heardPos(s) - stop);
        }
        const double rest = heardPos(s) - stop;
        say("  follow switch off after a stop: passed it by %.1f, rests %.1f off\n", past, rest);
        CHECK(past <= 0.5, "follow switch off after a stop: passed it by %g samples", past);
        CHECK(rest > -4096 / 64.0, "follow switch off after a stop: rests %g samples short", rest);
        bibby_destroy(s);
    }
}

static void testFollow()
{
    Input in = sine(1, 30, 440);
    const double ms = 44.1;
    // A tempo step settles within 150 ms (at the full 4096 frame), never by a resync
    {
        FollowRun R = followRun(in, 300, [](int b) { return b < 100 ? 1.0 : 2.0; });
        size_t settled = 100;
        for (size_t b = 100; b < R.pos.size(); b++)
            if (std::fabs(R.heard[b] - R.intended(b)) > 1 * ms) settled = b + 1;
        const double after = (settled - 100) * 256 / ms - R.latency / ms;
        say("  follow: tempo 1x to 2x settles %.0f ms after it is heard, latency %.1f ms\n", std::max(after, 0.0),
            R.latency / ms);
        CHECK(after <= 150, "follow: tempo step settles %.0f ms after it is heard", after);
        CHECK(R.resyncs == 0, "follow: tempo step resynced");
    }
    // A stop is never passed: the sound comes to rest on it
    {
        FollowRun R = followRun(in, 300, [](int b) { return b < 120 ? 1.5 : 0.0; });
        const double stop = R.pos[121];
        double past = -1e9;
        for (double h : R.heard) past = std::max(past, h - stop);
        say("  follow: stop at 1.5x passed by %.2f samples, rests %.2f off\n", past, R.heard.back() - stop);
        CHECK(past <= 0.5, "follow: the sound passed the stop by %g samples", past);
        CHECK(std::fabs(R.heard.back() - stop) <= 1, "follow: rests %g samples off the stop", R.heard.back() - stop);
    }
    // A back and forth swing turns in the stream, with no resync, and never swings out past the position's turns
    {
        FollowRun R = followRun(in, 700, [](int b) { return 1.2 * std::sin(2 * M_PI * b / 172.0); });
        double lo = 1e18, hi = -1e18, out = 0;
        for (double x : R.pos) lo = std::min(lo, x), hi = std::max(hi, x);
        // From the fourth block: a source primed held warms up on a frame a hop before the position (prime)
        for (size_t b = 4; b < R.heard.size(); b++) out = std::max({out, R.heard[b] - hi, lo - R.heard[b]});
        say("  follow: swing, %lld turns, %lld resyncs, out past its ends by %.2f samples\n", (long long)R.turns,
            (long long)R.resyncs, out);
        CHECK(R.resyncs == 0 && R.turns >= 6, "follow: swing with %lld resyncs, %lld turns", (long long)R.resyncs,
              (long long)R.turns);
        CHECK(out <= 0.5, "follow: swing out past its ends by %g samples", out);
    }
    // A slow crawl plays as without follow mode: the same geometry, multi-pass included, and the same level. A stream
    // primed at a multi-pass speed once ran a sample per hop.
    for (double hz : {440.0, 3000.0}) {
        Input tone = sine(1, 30, hz);
        for (double speed : {0.1, 0.05}) {
            double level[2];
            for (int f = 0; f < 2; f++) {
                bibby_source *s = bibby_create(fillCb, &tone, 1, 44100, 44100, 0.1f, 0, 0);
                bibby_set_follow(s, f);
                bibby_seek(s, 44100 * 2);
                float buf[256], *p = buf;
                double sum = 0;
                for (int b = 0; b < 2 * 44100 / 256; b++) {
                    bibby_set_deck(s, speed, 1, 0, 0, 0);
                    bibby_process(s, &p, 256);
                    if (b >= 44100 / 256)
                        for (float x : buf) sum += (double)x * x;
                }
                level[f] = std::sqrt(sum / (44100 / 256 * 256));
                bibby_destroy(s);
            }
            const double db = 20 * std::log10(level[1] / level[0]);
            CHECK(std::fabs(db) < 0.2, "follow: %g Hz at %gx, %.2f dB from exact mode", hz, speed, db);
        }
    }
    // Held where a glide that slowed down to it stopped, as a scrub's playhead does: the held sound keeps its level.
    // A frame with many passes once asked for hops past what the windows overlap, and the low band measured
    // frequencies over a span that was not the frames' own, which faded a held low tone out.
    for (double hz : {150.0, 440.0, 3000.0}) {
        Input tone = sine(1, 30, hz);
        bibby_source *s = bibby_create(fillCb, &tone, 1, 44100, 44100, 0.1f, 0, 0);
        bibby_seek(s, 44100 * 2);
        float buf[128], *p = buf;
        double low = 1e9, sum = 0;
        int n = 0;
        for (int b = 0; b < 3 * 44100 / 128; b++) {
            const double gap = 44100 * 3 - bibby_get_position(s);
            double v = std::fabs(gap) < 0.5 ? 0 : std::min(gap / (44100 * 0.04), 4.0);
            if (gap > 0 && v * 128 > gap) v = gap / 128;
            bibby_set_deck(s, v, 1, 0, 0, 0);
            bibby_process(s, &p, 128);
            double r = 0;
            for (float x : buf) r += (double)x * x;
            r = std::sqrt(r / 128);
            // From the first 60 ms on: through the glide, its landing (about 0.55 s in) and the hold
            if (b >= 20) low = std::min(low, r), sum += r * r, n++;
        }
        bibby_destroy(s);
        const double held = std::sqrt(sum / n);
        say("  follow: %g Hz held after a glide at %.3f, lowest block %.3f\n", hz, held, low);
        CHECK(held > 0.3 && low > 0.25, "follow: %g Hz held at %g, lowest block %g (the tone is 0.354)", hz, held, low);
    }
}

// ---- one block of memory per source, and a NULL when it cannot be had ----
#if defined(__SANITIZE_ADDRESS__)
#define BIBBY_TEST_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define BIBBY_TEST_ASAN 1
#endif
#endif

static void testMemory()
{
    const size_t m = bibby_memory_size(2, 44100);
    say("  stereo at 44.1 kHz needs %.2f MB, 48 channels at 384 kHz %.1f MB\n", m / 1048576.0,
        bibby_memory_size(48, 384000) / 1048576.0);
    CHECK(m > 500000 && m < 20000000, "memory size %zu", m);
    CHECK(bibby_memory_size(0, 44100) == 0 && bibby_memory_size(49, 44100) == 0 && bibby_memory_size(2, 7999) == 0 &&
              bibby_memory_size(2, 384001) == 0,
          "bad arguments must give size 0");
    CHECK(bibby_memory_size(2, 96000) > m, "a higher rate needs more memory");
    Input in = sine(2, 1, 440);
    const long before = g_allocs;
    bibby_source *s = bibby_create(fillCb, &in, 2, 44100, 44100, 0.1f, 11050, 0);
    const long calls = g_allocs - before;
    CHECK(s != nullptr, "create failed");
    CHECK(calls <= 4, "create made %ld allocations, expected the source object and nothing per buffer", calls);
    bibby_destroy(s);
    CHECK(bibby_create(fillCb, &in, 0, 44100, 44100, 0.1f, 11050, 0) == nullptr, "0 channels accepted");
    CHECK(bibby_create(nullptr, &in, 2, 44100, 44100, 0.1f, 11050, 0) == nullptr, "NULL fill accepted");
#if defined(__linux__) && !defined(BIBBY_TEST_ASAN)
    // No address space left: create must return NULL, not abort or throw
    {
        long pages = 0, rss = 0;
        if (FILE *f = std::fopen("/proc/self/statm", "r")) {
            // NOLINTNEXTLINE(bugprone-unchecked-string-to-number-conversion): the count is checked
            if (std::fscanf(f, "%ld %ld", &pages, &rss) != 2) pages = 0;
            std::fclose(f);
        }
        rlimit old;
        if (pages > 0 && getrlimit(RLIMIT_AS, &old) == 0) {
            rlimit lim = old;
            lim.rlim_cur = (rlim_t)pages * 4096 + 8 * 1024 * 1024;
            setrlimit(RLIMIT_AS, &lim);
            bibby_source *big = bibby_create(fillCb, &in, 48, 384000, 384000, 0.1f, 11050, 0);
            setrlimit(RLIMIT_AS, &old);
            CHECK(big == nullptr, "create with no memory left returned a source");
            bibby_destroy(big);
            bibby_source *ok = bibby_create(fillCb, &in, 2, 44100, 44100, 0.1f, 11050, 0);
            CHECK(ok != nullptr, "create after a failed create");
            bibby_destroy(ok);
        }
    }
#endif
}

// ---- formant hold: lone tones keep their level, moved formants keep the top octave ----
static void testFormant()
{
    auto run = [](Input &in, double pitch, double formant) {
        bibby_source *s = bibby_create(fillCb, &in, 1, 44100, 44100, 0.1f, 0, 0);
        bibby_set_ratios(s, 1.0, pitch, formant);
        bibby_seek(s, 0);
        std::vector<float> out(44100 * 3);
        for (size_t i = 0; i < out.size(); i += 512) {
            float *p = out.data() + i;
            bibby_process(s, &p, (int)std::min<size_t>(512, out.size() - i));
        }
        bibby_destroy(s);
        return out;
    };
    for (double f : {1000.0, 3000.0}) {
        Input in = sine(1, 4, f, 44100, 0.3);
        const double p = std::pow(2, 5 / 12.0);
        auto o = run(in, p, p);  // hold on, formants where the source had them
        const double db = 20 * std::log10(rms(o, 44100, 44100 * 3) / (0.3 / std::sqrt(2)));
        say("  formant hold, %g Hz tone up 5 st: %+.2f dB\n", f, db);
        CHECK(std::fabs(db) < 3, "formant hold: %g Hz tone up 5 st changes level by %+.2f dB", f, db);
    }
    Input nz = noiseInput(1, 44100 * 4);
    auto o = run(nz, 1.0, std::pow(2, 6 / 12.0));  // formants down 6 st
    const double db = 20 * std::log10(bandRms(o, 44100, 44100 * 3) / bandRms(nz.ch[0], 44100, 44100 * 3));
    say("  formants down 6 st on noise: highs %+.2f dB\n", db);
    CHECK(std::fabs(db) < 2, "formants down 6 st cut the highs of noise by %+.2f dB", db);
}

struct Test {
    const char *name;
    void (*run)();
};

// Longest first, so that the last to finish are short. testMemory lowers the process's address space limit, which
// would fail other tests' allocations, so it runs alone after the rest.
static const Test kTests[] = {
    {"RatesAudio", testRatesAudio},
    {"RateEquality0_384k", testRateEquality<0, 384000>},
    {"RateEquality1_384k", testRateEquality<1, 384000>},
    {"RateEquality2_384k", testRateEquality<2, 384000>},
    {"ExtremeStretch", testExtremeStretch},
    {"RateEquality0_192k", testRateEquality<0, 192000>},
    {"RateEquality1_192k", testRateEquality<1, 192000>},
    {"RateEquality2_192k", testRateEquality<2, 192000>},
    {"Pitch", testPitch},
    {"RateEquality0_96k", testRateEquality<0, 96000>},
    {"RateEquality1_96k", testRateEquality<1, 96000>},
    {"RateEquality2_96k", testRateEquality<2, 96000>},
    {"Crisp", testCrisp},
    {"Treble", testTreble},
    {"Formant", testFormant},
    {"Unity", testUnity},
    {"Deck", testDeck},
    {"Record", testRecord},
    {"KickShape", testKickShape},
    {"Modulated", testModulated},
    {"CrispAmount", testCrispAmount},
    {"LowTones", testLowTones},
    {"Robustness", testRobustness},
    {"SeekAndResync", testSeekAndResync},
    {"Rates", testRates},
    {"LevelAndNoAlloc", testLevelAndNoAlloc},
    {"BlockIndependence", testBlockIndependence},
    {"CreateFrame", testCreateFrame},
    {"Timing", testTiming},
    {"Channels", testChannels},
    {"Determinism", testDeterminism},
    {"Freeze", testFreeze},
    {"Reverse", testReverse},
    {"SeekCut", testSeekCut},
    {"Follow", testFollow},
    {"FollowSwitch", testFollowSwitch},
    {"FFT", testFFT},
};

static std::string runOne(const Test &t)
{
    std::string out;
    g_out = &out;
    const auto t0 = std::chrono::steady_clock::now();
    t.run();
    const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    g_out = nullptr;
    char head[128];
    std::snprintf(head, sizeof head, "%s (%.1f s)\n", t.name, sec);
    return head + out;
}

int main(int argc, char **argv)
{
    long jobs = 4;
    for (int i = 1; i + 1 < argc; i++) {
        if (std::strcmp(argv[i], "-j") != 0) continue;
        char *end = nullptr;
        jobs = std::strtol(argv[i + 1], &end, 10);
        if (end == argv[i + 1] || *end != '\0' || jobs < 1) {
            std::fprintf(stderr, "-j wants a number of jobs, 1 or more\n");
            return 2;
        }
    }
    // Each test's output is printed whole, in the order above, as soon as it and the ones before it are done
    const int n = (int)(sizeof kTests / sizeof kTests[0]);
    std::vector<std::string> outs(n);
    std::vector<bool> done(n, false);
    std::atomic<int> next{0};
    std::mutex m;
    int printed = 0;
    auto worker = [&]() {
        for (int i = next++; i < n; i = next++) {
            std::string o = runOne(kTests[i]);
            std::lock_guard<std::mutex> lock(m);
            outs[i] = std::move(o);
            done[i] = true;
            for (; printed < n && done[printed]; printed++) std::fputs(outs[printed].c_str(), stdout);
            std::fflush(stdout);
        }
    };
    std::vector<std::thread> pool;
    pool.reserve((size_t)std::min<long>(jobs, n));
    for (long j = 0; j < std::min<long>(jobs, n); j++) pool.emplace_back(worker);
    for (auto &t : pool) t.join();
    std::fputs(runOne({"Memory", testMemory}).c_str(), stdout);
    say(g_fail ? "%d FAILED\n" : "all tests passed\n", g_fail.load());
    return g_fail ? 1 : 0;
}
