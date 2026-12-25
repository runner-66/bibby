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

// Small numeric helpers shared by the engine's source files: per-bin math that vectorises,
// the resampler's sinc table and the dot products the filters use.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "fft.h"

namespace bibby {

constexpr double kTwoPi = 6.283185307179586476925286766559;
constexpr double kMaxFactor = 256.0;
constexpr double kMaxQ = 8.0;
constexpr double kMaxSpeed = 1e4;  // largest |time_ratio| accepted
constexpr double kMaxPos = 1e15;   // largest |position| accepted, well inside double precision
constexpr int kChunk = 256;        // output frames per inner render step
constexpr float kInf = 1e30f;
// Floor for the overlap-add weight. Normal operation never gets near it, it only matters
// at the very start of a stream and keeps the division safe.
constexpr float kMinWeight = 0.05f;

constexpr double kInvTwoPi = 1.0 / kTwoPi;

// The per-bin math below avoids library calls so that the loops using it vectorise. Each
// function is branch-free and accurate well beyond the float precision phases are kept in.

// floor(y) for |y| < 2^31
inline double floorI(double y)
{
#ifdef __wasm__
    // wasm has a floor instruction. The truncation below made the phase step about 60% slower in V8.
    return __builtin_floor(y);
#else
    const double n = (double)(int)y;
    return n - (n > y ? 1.0 : 0.0);
#endif
}

// x wrapped to [-pi, pi)
inline double wrapPhase(double x) { return x - kTwoPi * floorI(x * kInvTwoPi + 0.5); }

// sin and cos for |x| <= pi in float, error under 6e-7. Four lanes on NEON and SSE where sinCos gets two.
inline void sinCosF(float x, float &s, float &c)
{
    const float t = x * x;
    s = x * (0.9999996039f +
             t * (-0.1666655344f +
                  t * (8.332407583e-3f + t * (-1.980873976e-4f + t * (2.699822465e-6f + t * -2.036621757e-8f)))));
    c = 0.9999999891f +
        t * (-0.4999998918f +
             t * (4.166649019e-2f +
                  t * (-1.388780782e-3f + t * (2.476996601e-5f + t * (-2.707977304e-7f + t * 1.724759613e-9f)))));
}

// sin and cos of any angle, error under 5e-9
inline void sinCos(double th, double &s, double &c)
{
    const double x = wrapPhase(th), t = x * x;
    s = x *
        (0.99999999596999967 +
         t * (-0.16666665043983611 +
              t * (0.0083333145152420032 +
                   t * (-0.00019840311268423498 +
                        t * (2.7532295264489325e-06 + t * (-2.4701639129987019e-08 + t * 1.3533374421115241e-10))))));
    c = 1.000000000835666 +
        t * (-0.49999999978282345 +
             t * (0.041666666477287249 +
                  t * (-0.0013888888763921789 +
                       t * (2.4801580786533052e-05 +
                            t * (-2.7556884359374988e-07 +
                                 t * (2.0866899553759199e-09 +
                                      t * (-1.1361349361305173e-11 + t * 4.1522341120980855e-14)))))));
}

// atan2(y, x), error under 1e-7
inline float atan2F(float y, float x)
{
    const float ax = std::fabs(x), ay = std::fabs(y);
    const float mx = std::max(ax, ay), mn = std::min(ax, ay);
    const float a = mn / std::max(mx, 1e-37f), t = a * a;
    float r = a * (0.99999989999406635f +
                   t * (-0.33332674467068713f +
                        t * (0.19987155360554223f +
                             t * (-0.14170082701091929f +
                                  t * (0.10531722142761907f +
                                       t * (-0.073028571525701635f +
                                            t * (0.04057691209383564f +
                                                 t * (-0.014891471622623491f + t * 0.0025802113163678544f))))))));
    r = ay > ax ? 1.5707963267948966f - r : r;
    r = x < 0.f ? 3.1415926535897932f - r : r;
    return std::copysign(r, y);
}

// Polar form of n bins, and how far each phase moved from expect * k since prev (wrapped)
inline void polar(int n, const float *__restrict xr, const float *__restrict xi, const float *__restrict prev,
                  double expect, float *__restrict mag, float *__restrict ph, float *__restrict dev)
{
    for (int k = 0; k < n; k++) {
        mag[k] = std::sqrt(xr[k] * xr[k] + xi[k] * xi[k]);
        const float p = atan2F(xi[k], xr[k]);
        ph[k] = p;
        dev[k] = (float)wrapPhase(p - prev[k] - expect * k);
    }
}

// The frame size: the power of two closest to 89 ms of input, so the frame is 85 or 93 ms at
// every common rate (4096 at 44.1 and 48 kHz, 32768 at 352.8 and 384 kHz, 1024 at 11.025 kHz).
// The limits fall halfway between powers of two, so rates between the families (8, 16, 32 and
// 64 kHz) get 64 ms, which measured closer to the common rates than 128 ms. 512 is the
// smallest size the low band supports (lD = N / 512).
inline int fftSizeFor(double inRate)
{
    int n = 512;
    double lim = 8150;
    while (inRate >= lim && n < 32768) {
        n *= 2;
        lim *= 2;
    }
    return n;
}

inline int64_t nextPow2(int64_t v)
{
    int64_t p = 1;
    while (p < v) p <<= 1;
    return p;
}

// Resampler: a 32-tap Kaiser-windowed sinc, flat to 18 kHz at 44.1 kHz. A Hermite
// cubic would cost 1.5 dB at 15 kHz as soon as it reads between samples.
// The table holds kSincPhases positions between two samples, blended linearly.
constexpr int kTaps = 32;
constexpr int kSincPhases = 128;
constexpr int kZeros = kTaps / 2;

struct SincTable {
    float h[kSincPhases * kTaps];  // taps
    float d[kSincPhases * kTaps];  // step to the taps of the next phase

    static double besselI0(double x)
    {
        double s = 1, t = 1;
        for (int k = 1; k < 40; k++) {
            t *= (x / (2 * k)) * (x / (2 * k));
            s += t;
        }
        return s;
    }

    static void phase(double frac, double *out)
    {
        constexpr double beta = 8.0, cut = 0.97;
        double sum = 0;
        for (int j = 0; j < kTaps; j++) {
            const double x = (j - (kTaps / 2 - 1)) - frac, u = x / (kTaps / 2.0), a = kPi * cut * x;
            out[j] = std::fabs(u) >= 1 ? 0.0 : (a == 0 ? 1.0 : std::sin(a) / a) * besselI0(beta * std::sqrt(1 - u * u));
            sum += out[j];
        }
        for (int j = 0; j < kTaps; j++) out[j] /= sum;
    }

    SincTable()
    {
        double a[kTaps], b[kTaps];
        phase(0, a);
        for (int p = 0; p < kSincPhases; p++) {
            phase((p + 1.0) / kSincPhases, b);
            for (int j = 0; j < kTaps; j++) {
                h[p * kTaps + j] = (float)a[j];
                d[p * kTaps + j] = (float)(b[j] - a[j]);
                a[j] = b[j];
            }
        }
    }
};

// One table for every source. Built by the first bibby_create, never while processing.
inline const SincTable &sincTable()
{
    static const SincTable t;
    return t;
}

// Dot product in eight lanes, so compilers turn it into SIMD without -ffast-math.
inline float dotN(const float *a, const float *b, int n)
{
    float s[8] = {};
    int j = 0;
    for (; j + 8 <= n; j += 8)
        for (int k = 0; k < 8; k++) s[k] += a[j + k] * b[j + k];
    for (; j < n; j++) s[j & 7] += a[j] * b[j];
    return ((s[0] + s[4]) + (s[1] + s[5])) + ((s[2] + s[6]) + (s[3] + s[7]));
}
inline float dotTaps(const float *a, const float *b) { return dotN(a, b, kTaps); }

// dotN of a with x0 and with x1 in one loop, with the same result as two calls
inline void dotPair(const float *__restrict a, const float *__restrict x0, const float *__restrict x1, int n, float &o0,
                    float &o1)
{
    float s0[8] = {}, s1[8] = {};
    int j = 0;
    for (; j + 8 <= n; j += 8)
        for (int k = 0; k < 8; k++) {
            s0[k] += a[j + k] * x0[j + k];
            s1[k] += a[j + k] * x1[j + k];
        }
    for (; j < n; j++) {
        s0[j & 7] += a[j] * x0[j];
        s1[j & 7] += a[j] * x1[j];
    }
    o0 = ((s0[0] + s0[4]) + (s0[1] + s0[5])) + ((s0[2] + s0[6]) + (s0[3] + s0[7]));
    o1 = ((s1[0] + s1[4]) + (s1[1] + s1[5])) + ((s1[2] + s1[6]) + (s1[3] + s1[7]));
}

// One sinc read for two channels: taps h + f d, applied to x0 and x1. Computing the taps once
// for both, in the same order as dotN, keeps the result identical and halves the work.
inline void sincPair(const float *__restrict h, const float *__restrict d, float f, const float *__restrict x0,
                     const float *__restrict x1, float &o0, float &o1)
{
    float a0[8] = {}, a1[8] = {};
    for (int j = 0; j < kTaps; j += 8)
        for (int k = 0; k < 8; k++) {
            const float w = h[j + k] + f * d[j + k];
            a0[k] += w * x0[j + k];
            a1[k] += w * x1[j + k];
        }
    o0 = ((a0[0] + a0[4]) + (a0[1] + a0[5])) + ((a0[2] + a0[6]) + (a0[3] + a0[7]));
    o1 = ((a1[0] + a1[4]) + (a1[1] + a1[5])) + ((a1[2] + a1[6]) + (a1[3] + a1[7]));
}

inline int64_t floorDiv(int64_t a, int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

}  // namespace bibby
