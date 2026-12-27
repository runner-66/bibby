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

// Resampler (32-tap sinc) from the vocoder FIFO to the host output, and the crossfade tail
// kept for seeks and resyncs.

#include "source.h"

namespace bibby {

void Source::captureTail(int fade)
{
    BIBBY_PROF(P_PRIME);
    if (fade <= 0) {
        tailLeft = 0;
        return;
    }
    // Not primed: a second seek before any output. Keep the crossfade already captured.
    if (!primed) return;
    // A frame may be half overlap-added (some channels done). Finish it, so every channel
    // and the shared weights describe the same frames.
    if (unit == U_ROT && (unitCh > 0 || rotStep > 0)) {
        // the channel in progress first, from the step it is at (rotStep says which is next, and 1 or more means
        // its grains are done or there were none)
        if (rotStep > 0) {
            if (rotStep <= 1) unitRot(unitCh);
            if (rotStep <= 2) bandOla(unitCh);
            lowSynth(unitCh++);
            rotStep = 0;
        }
        while (unitCh < C) unitRotOla(unitCh++);
        finishPass();
    }
    const int need = std::min(tailCap, (int)std::ceil(fade * q) + 4);
    const int64_t start = (int64_t)std::floor(resPos);
    // Read back (rdir -1), the tail runs down the FIFO from the sample above the read point
    const double frac = rdir > 0 ? resPos - start : 1.0 - (resPos - start);
    // Pending overlap-add samples are usable while enough frames cover them.
    const float minW = (float)std::max<double>(kMinWeight, 0.25 * sumProd / std::max(1.0, hsNom));
    int n = 0;
    for (; n < need; n++) {
        int64_t idx = rdir > 0 ? start + n : start + 1 - n;
        if (rdir < 0 && (idx < oldestKept() || idx >= emitted)) break;
        if (idx < emitted) {
            const float g = lim.gain(idx);
            for (int c = 0; c < C; c++) tail2[c][n] = fifo[c][idx & fifoMask] * g;
        } else if (idx < emitted + N && olaW[idx & olaMask] >= minW) {
            float norm = 1.0f / olaW[idx & olaMask];
            const float hbNorm = 1.0f / std::max(hbW[idx & olaMask], kMinWeight);
            for (int c = 0; c < C; c++)
                chTmp[c] = ola[c][idx & olaMask] * norm + hbOla[c][idx & olaMask] * hbNorm + lowSampleAny(c, idx);
            inverseTransform(chTmp.data());
            for (int c = 0; c < C; c++) tail2[c][n] = chTmp[c];
        } else {
            break;
        }
    }
    // A crossfade still running: the new tail is what the listener would have heard,
    // that is the stream being left blended with the older tail.
    if (tailLeft > 0) {
        for (int k = 0; k < n; k++) {
            double i = (k - frac) / q;  // output samples ahead
            double w = (tailTotal - tailLeft + i + 0.5) / tailTotal;
            if (w >= 1) break;
            if (w < 0) w = 0;
            double tp = tailPos + i * tailQ;
            int64_t ti = (int64_t)std::floor(tp);
            double tf = tp - ti;
            for (int c = 0; c < C; c++) {
                float x0 = ti >= 0 && ti < tailLen ? tail[c][ti] : 0.f;
                float x1 = ti + 1 >= 0 && ti + 1 < tailLen ? tail[c][ti + 1] : 0.f;
                float old = (float)(x0 + (x1 - x0) * tf);
                tail2[c][k] = (float)(tail2[c][k] * w + old * (1 - w));
            }
        }
    }
    tail.swap(tail2);
    tailLen = n;
    tailPos = frac;
    tailQ = q;
    // Fade over what is actually available, so a short tail still fades rather than steps.
    int avail = n > 2 ? (int)std::floor((n - 2 - frac) / q) : 0;
    tailTotal = std::min(fade, avail);
    tailLeft = tailTotal > 0 ? tailTotal : 0;
}

void Source::render(float **out, int off, int m)
{
    BIBBY_PROF(P_RENDER);
    for (int i = 0; i < m; i++) {
        const int64_t xi = (int64_t)std::floor(resPos);
        const double frac = resPos - (double)xi;
        if (frac == 0.0) {
            for (int c = 0; c < C; c++) out[c][off + i] = fifo[c][xi & fifoMask];
        } else {
            const double sph = frac * kSincPhases;
            const int p = std::min((int)sph, kSincPhases - 1);
            const float f = (float)(sph - p);
            const float *h = sinc->h + p * kTaps, *d = sinc->d + p * kTaps;
            const int64_t i0 = (xi - (kTaps / 2 - 1)) & fifoMask;
            const bool wraps = i0 + kTaps > fifoMask + 1;
            float t0[kTaps], t1[kTaps], o1 = 0.f;
            auto src = [&](int c, float *t) -> const float * {
                const float *x = fifo[c].data();
                if (!wraps) return x + i0;
                for (int j = 0; j < kTaps; j++) t[j] = x[(i0 + j) & fifoMask];
                return t;
            };
            for (int c = 0; c < C; c += 2) {
                const float *x0 = src(c, t0), *x1 = c + 1 < C ? src(c + 1, t1) : x0;
                sincPair(h, d, f, x0, x1, out[c][off + i], o1);
                if (c + 1 < C) out[c + 1][off + i] = o1;
            }
        }
        if (lim.on()) {
            // limiter gain at the read position, and the soft knee on clipped material
            const float g = lim.gainAt(xi, frac);
            const bool knee = lim.clippedAt(xi);
            if (g != 1.f || knee)
                for (int c = 0; c < C; c++) {
                    const float y = out[c][off + i] * g;
                    out[c][off + i] = knee ? lim.knee(y) : y;
                }
        }
        resPos += rdir * q;
        if (q == 1.0 && frac != 0.0) {
            // Back at the source pitch, but reading between samples. Slide onto a whole
            // sample (at most 5000 samples, 0.2 cents), after which the output is a plain copy.
            const double whole = std::floor(resPos + 0.5), gap = whole - resPos;
            resPos = std::fabs(gap) <= 1e-4 ? whole : resPos + std::copysign(1e-4, gap);
        }
    }
    // crossfade from the previous stream after a seek or resync
    for (int i = 0; i < m && tailLeft > 0; i++) {
        double w = (tailTotal - tailLeft + 0.5) / tailTotal;
        int64_t ti = (int64_t)tailPos;
        double tf = tailPos - ti;
        for (int c = 0; c < C; c++) {
            float a = ti < tailLen ? tail[c][ti] : 0.f;
            float b = ti + 1 < tailLen ? tail[c][ti + 1] : 0.f;
            float old = (float)(a + (b - a) * tf);
            out[c][off + i] = (float)(out[c][off + i] * w + old * (1 - w));
        }
        tailPos += tailQ;
        tailLeft--;
    }
}

}  // namespace bibby
