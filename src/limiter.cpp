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

// Limiter: see limiter.h.

#include "limiter.h"

#include <algorithm>
#include <cmath>

namespace bibby {

namespace {

constexpr double kWindowSeconds = 0.010;  // w, in time
constexpr double kRepeatSeconds = 0.1;    // a second run at the same level must follow within this
constexpr float kMinPlateau = 0.9f;       // flat tops below this are not clipping
constexpr float kFlatTolerance = 2e-5f;   // samples this close count as equal
constexpr int kMinRun = 3;                // equal samples in a row that make a clipped run
constexpr float kMaskShare = 0.5f;        // a sample is clipped if this much of its weight is
constexpr float kKneeRatio = 0.8912509f;  // knee start under the clip level, -1 dB

int64_t powerOfTwoAtLeast(int64_t n)
{
    int64_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

}  // namespace

void Limiter::init(int nChannels, int nHalfFrame, int64_t rawFifo, int64_t outFifo, int olaSize, double rate)
{
    channels = nChannels;
    halfFrame = nHalfFrame;
    rawMask = rawFifo - 1;
    outMask = outFifo - 1;
    olaMask = olaSize - 1;
    repeatWindow = std::max<int64_t>(1, std::lround(kRepeatSeconds * rate));
    half = std::max(1, static_cast<int>(std::lround(kWindowSeconds * rate)));
    queueMask = powerOfTwoAtLeast(2 * static_cast<int64_t>(half) + 2) - 1;

    rawMark.assign(static_cast<size_t>(rawFifo), 0);
    curMark.assign(static_cast<size_t>(halfFrame), 0);
    prevMark.assign(static_cast<size_t>(halfFrame), 0);
    run.assign(static_cast<size_t>(channels), 0);
    confirmed.assign(static_cast<size_t>(channels), 0);
    last.assign(static_cast<size_t>(channels), 0.f);
    clipWeight.assign(static_cast<size_t>(olaSize), 0.f);
    for (auto *vec : {&wanted0, &mins, &gains}) vec->assign(static_cast<size_t>(outFifo), 1.f);
    clipped.assign(static_cast<size_t>(outFifo), 0);
    queue.assign(static_cast<size_t>(queueMask + 1), 0);
}

void Limiter::beginStream()
{
    active = ceiling > 0;
    look = active ? 2 * half : 0;
    queueHead = queueTail = 0;
    doneUpTo = 0;
    sum = half;  // the window before the first frame counts as unity gain
    frameClipped = false;
    level = static_cast<float>(std::min(1.0, ceiling));
    std::fill(clipWeight.begin(), clipWeight.end(), 0.f);
}

void Limiter::scanReset()
{
    std::fill(rawMark.begin(), rawMark.end(), 0);
    std::fill(curMark.begin(), curMark.end(), 0);
    std::fill(prevMark.begin(), prevMark.end(), 0);
    std::fill(run.begin(), run.end(), 0);
    std::fill(confirmed.begin(), confirmed.end(), 0);
    scanned = 0;
    seenPos = -1;
}

void Limiter::scan(const Vec2<float> &in)
{
    std::fill(curMark.begin(), curMark.end(), 0);
    for (int c = 0; c < channels; c++) {
        const float *x = in[static_cast<size_t>(c)].data();
        int n = run[static_cast<size_t>(c)];
        bool isConfirmed = confirmed[static_cast<size_t>(c)] != 0;
        float prev = last[static_cast<size_t>(c)];
        for (int i = 0; i < halfFrame; i++) {
            const float a = std::fabs(x[i]);
            if (a < kMinPlateau) n = 0;
            else n = (n > 0 && std::fabs(x[i] - prev) <= kFlatTolerance) ? n + 1 : 1;
            prev = x[i];
            if (n == kMinRun) {
                // One run of equal samples can happen in music. Clipping repeats at the same
                // level, so a run counts once another one at its level came shortly before.
                const int64_t pos = scanned + i;
                isConfirmed =
                    seenPos >= 0 && pos - seenPos <= repeatWindow && std::fabs(a - seenLevel) <= kFlatTolerance;
                seenLevel = a;
                seenPos = pos;
            }
            if (n >= kMinRun && isConfirmed) {
                curMark[static_cast<size_t>(i)] = 1;
                level = std::min(a, static_cast<float>(ceiling));
            }
        }
        run[static_cast<size_t>(c)] = n;
        confirmed[static_cast<size_t>(c)] = isConfirmed ? 1 : 0;
        last[static_cast<size_t>(c)] = prev;
    }
    scanned += halfFrame;
}

void Limiter::scanCommit(int64_t at, bool haveFrame)
{
    if (haveFrame)
        for (int i = 0; i < halfFrame; i++)
            rawMark[static_cast<size_t>((at + i) & rawMask)] = prevMark[static_cast<size_t>(i)];
    prevMark.swap(curMark);
}

void Limiter::beginFrame(int64_t end, int len, bool passThrough)
{
    frameClipped = false;
    if (!active || passThrough) return;
    for (int64_t p = end - len; p < end; p++)
        if (rawMark[static_cast<size_t>(p & rawMask)]) {
            frameClipped = true;
            return;
        }
}

void Limiter::addFrame(int64_t start, const float *window, int len)
{
    if (!frameClipped) return;
    for (int i = 0; i < len; i++) clipWeight[static_cast<size_t>((start + i) & olaMask)] += window[i];
}

bool Limiter::takeMask(int64_t slot, float norm)
{
    float &w = clipWeight[static_cast<size_t>(slot & olaMask)];
    const bool masked = w * norm >= kMaskShare;
    w = 0.f;
    return masked;
}

void Limiter::step(int64_t n, float peak, bool masked)
{
    const int64_t M = outMask, Q = queueMask;
    const float want = (!masked && peak > ceiling) ? static_cast<float>(ceiling / peak) : 1.f;
    wanted0[static_cast<size_t>(n & M)] = want;
    clipped[static_cast<size_t>(n & M)] = masked ? 1 : 0;
    // sliding minimum over [j - w, j + w], kept as a queue of rising values
    while (queueTail > queueHead &&
           wanted0[static_cast<size_t>(queue[static_cast<size_t>((queueTail - 1) & Q)] & M)] >= want)
        queueTail--;
    queue[static_cast<size_t>(queueTail++ & Q)] = n;
    const int64_t j = n - half;
    if (j < 0) return;
    while (queue[static_cast<size_t>(queueHead & Q)] < j - half) queueHead++;
    const float minimum = wanted0[static_cast<size_t>(queue[static_cast<size_t>(queueHead & Q)] & M)];
    mins[static_cast<size_t>(j & M)] = minimum;
    sum += minimum;
    // mean of the minimum over [i - w, i + w]
    const int64_t i = j - half;
    if (i < 0) return;
    gains[static_cast<size_t>(i & M)] = static_cast<float>(sum / (2 * half + 1));
    sum -= i - half >= 0 ? static_cast<double>(mins[static_cast<size_t>((i - half) & M)]) : 1.0;
    doneUpTo = i + 1;
}

float Limiter::gainAt(int64_t xi, double frac) const
{
    float g = gains[static_cast<size_t>(xi & outMask)];
    if (frac != 0.0) g += (gains[static_cast<size_t>((xi + 1) & outMask)] - g) * static_cast<float>(frac);
    return g;
}

// Untouched up to 1 dB under the clip level c, then a quadratic that reaches c with zero slope
// at c + (c - k), so nothing passes c.
float Limiter::knee(float x) const
{
    const float c = level, k = c * kKneeRatio, d = c - k;
    const float a = std::fabs(x);
    if (a <= k) return x;
    const float t = a - k;
    const float y = t >= 2 * d ? c : k + t - t * t / (4 * d);
    return x < 0 ? -y : y;
}

}  // namespace bibby
