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

// Grain path for the highs (bibby_set_crisp): pitch marks, grains, and the masked overlap-add.

#include "source.h"

namespace bibby {

void Source::placeMarks()
{
    BIBBY_PROF(P_MARKS);
    const int L = gL;
    const double aN = dir * (aCur - (double)feOrigin);
    const int64_t start = std::max<int64_t>(hpFrom, (int64_t)std::floor(aN) - 3 * L);
    // Fallen behind (the path was idle): start again close to the current frame.
    if (mCount > 0 && marks[(mCount - 1) & (kMarks - 1)] < (double)start) mCount = 0;
    if (mCount == 0) {
        marks[0] = (double)start;
        mCount = 1;
        gLag = 0;
    }
    for (;;) {
        const double mf = marks[(mCount - 1) & (kMarks - 1)];
        const int64_t m = (int64_t)std::floor(mf);
        if (m + L / 2 + L + kTaps > feWr) break;
        float peak = 0.f;
        double ea = 0, eb = 0;
        for (int i = 0; i < L; i++) {
            const float a = hpMono[(m + i) & feMask], b = hpMono[(m + L / 2 + i) & feMask];
            gA[i] = a;
            gB[i] = b;
            ea += a * a;
            eb += b * b;
            peak = std::max(peak, std::fabs(a));
        }
        if (peak > 1e-24f && ea > 0 && eb > 0) {
            std::fill(gA.begin() + L, gA.end(), 0.f);
            std::fill(gB.begin() + L, gB.end(), 0.f);
            gFft.forward(gA.data(), gAr.data(), gAi.data());
            gFft.forward(gB.data(), gBr.data(), gBi.data());
            // corr[lag] = sum a[t] b[t - lag]
            for (int k = 0; k <= L; k++) {
                const float re = gAr[k] * gBr[k] + gAi[k] * gBi[k];
                gAi[k] = gAi[k] * gBr[k] - gAr[k] * gBi[k];
                gAr[k] = re;
            }
            gAi[0] = gAi[L] = 0.f;
            gFft.inverse(gAr.data(), gAi.data(), gA.data());
            const float scale = (float)(1e4 / std::sqrt(ea * eb));
            const int g = (int)std::lround(gLag);
            const int lo = std::max(-(L - 1), g - (L / 2 - 1)), hi = std::min(L - 1, g + (L / 2 - 1));
            float best = -kInf;
            int bl = g;
            for (int l = lo; l <= hi; l++) {
                const float corr = std::floor(gA[l & (2 * L - 1)] * scale + 0.5f);
                if (corr > best) {
                    best = corr;
                    bl = l;
                }
            }
            // The peak to a fraction of a sample (a parabola through it and its neighbours):
            // whole-sample marks leave every join up to half a sample out, which on a 6 kHz
            // tone is 0.4 rad, many times a second.
            const float c0 = gA[(bl - 1) & (2 * L - 1)], c1 = gA[bl & (2 * L - 1)], c2 = gA[(bl + 1) & (2 * L - 1)];
            const float den = c0 - 2 * c1 + c2;
            const double frac = den < 0 ? std::clamp(0.5 * (c0 - c2) / den, -0.5, 0.5) : 0.0;
            const double lag = bl + frac;
            if (L / 2 - lag >= L / 16) gLag = lag;
        }
        marks[mCount & (kMarks - 1)] = mf + L / 2 - gLag;
        mCount++;
    }
}

int64_t Source::nearestMark(double p) const
{
    int64_t lo = std::max<int64_t>(0, mCount - kMarks + 1), hi = mCount - 2;
    while (lo < hi) {
        const int64_t mid = (lo + hi) / 2;
        const double a = marks[mid & (kMarks - 1)], b = marks[(mid + 1) & (kMarks - 1)];
        if (p - a <= b - p) hi = mid;
        else lo = mid + 1;
    }
    return lo;
}

void Source::makeGrains(double upto)
{
    nGrains = 0;
    const double aN = dir * (aCur - (double)feOrigin);
    while (gW < upto && nGrains < kMaxGrains) {
        // The frame's own position anchors the read point, so both bands stay together.
        const double P = aN + (double)(gW - sCur) / r;
        int64_t i = nearestMark(P);
        if (gJit > 0) {
            // G2: pick between the marks either side of P at random, the nearer one more
            // often, so repeats and skips stop falling into a fixed pattern
            const int64_t lo = std::max<int64_t>(0, mCount - kMarks + 1);
            int64_t f = (double)marks[i & (kMarks - 1)] <= P ? i : i - 1;
            if (f >= lo && f + 1 <= mCount - 2) {
                const double a0 = (double)marks[f & (kMarks - 1)], a1 = (double)marks[(f + 1) & (kMarks - 1)];
                const double frac = (P - a0) / std::max(1.0, a1 - a0);
                gRng ^= gRng << 13;
                gRng ^= gRng >> 17;
                gRng ^= gRng << 5;
                const double u = (gRng >> 8) * (1.0 / 16777216.0);
                i = frac + gJit * (u - 0.5) > 0.5 ? f + 1 : f;
            }
        }
        const double m = marks[i & (kMarks - 1)], len = marks[(i + 1) & (kMarks - 1)] - m;
        const double a = gFadeIn, S = gW;
        // Output position t reads the source at t + d, through the resampler's sinc taps.
        const double d = m - S;
        const int64_t di = (int64_t)std::floor(d);
        // The grain is fixed here, once for every channel: where it sits, its fades and its 32 taps. Each channel
        // then filters the same list (grainsChannel), so all channels get the same grains.
        Grain &gr = grains[nGrains++];
        {
            const double sph = (d - di) * kSincPhases;
            const int p = std::min((int)sph, kSincPhases - 1);
            const float f = (float)(sph - p);
            const float *h = sinc->h + p * kTaps, *dd = sinc->d + p * kTaps;
            for (int j = 0; j < kTaps; j++) gr.w[j] = h[j] + f * dd[j];
        }
        gr.di = di;
        gr.S = S;
        gr.a = a;
        gr.len = len;
        gr.t0 = (int64_t)std::ceil(S - a);
        gr.t1 = (int64_t)std::ceil(S);
        gr.t2 = (int64_t)std::ceil(S + len);
        gFadeIn = len;
        gW += len;
    }
}

// One channel through the grains makeGrains listed
void Source::grainsChannel(int c)
{
    BIBBY_PROF(P_GRAINS);
    auto fade = [&](double u) { return gFade[std::clamp((int)std::lround(u * kFade), 0, kFade)]; };
    const float *x = hpFifo[c].data();
    float *o = gOut[c].data();
    for (int gi = 0; gi < nGrains; gi++) {
        const Grain &gr = grains[gi];
        const float *w = gr.w;
        const double S = gr.S, a = gr.a, len = gr.len;
        const int64_t di = gr.di, t0 = gr.t0, t1 = gr.t1, t2 = gr.t2;
        // The grain is one fixed fractional delay over a run of samples: a 32-tap filter. It runs a tile of
        // outputs at a time, tap by tap, which vectorises without a horizontal sum per sample. Each output keeps
        // dotTaps' eight partial sums and their order, so the result is the same as a dotTaps per sample.
        for (int64_t tb = t0; tb < t2; tb += kGrainTile) {
            const int cnt = (int)std::min<int64_t>(kGrainTile, t2 - tb);
            const int64_t b = tb + di - (kTaps / 2 - 1);
            float *xs = gXs.data();
            if (b >= hpFrom && (b & feMask) + cnt + kTaps <= feMask + 1) {
                std::memcpy(xs, x + (b & feMask), sizeof(float) * (size_t)(cnt + kTaps));
            } else {
                for (int j = 0; j < cnt + kTaps; j++) xs[j] = b + j >= hpFrom ? x[(b + j) & feMask] : 0.f;
            }
            float s[8][kGrainTile];
            for (int k = 0; k < 8; k++) {
                const float wk = w[k];
                for (int u = 0; u < cnt; u++) s[k][u] = 0.f + wk * xs[u + k];  // dotTaps starts from +0
            }
            for (int j = 8; j < kTaps; j += 8)
                for (int k = 0; k < 8; k++) {
                    const float wk = w[j + k];
                    const float *xj = xs + j + k;
                    for (int u = 0; u < cnt; u++) s[k][u] += wk * xj[u];
                }
            for (int u = 0; u < cnt; u++) {
                const float sum =
                    ((s[0][u] + s[4][u]) + (s[1][u] + s[5][u])) + ((s[2][u] + s[6][u]) + (s[3][u] + s[7][u]));
                const int64_t t = tb + u;
                if (t < t1) o[t & olaMask] += sum * fade((t - (S - a)) / a);
                else o[t & olaMask] = sum * (1.f - fade((t - S) / len));
            }
        }
    }
}

void Source::bandPrepare()
{
    BIBBY_PROF(P_BAND);
    bandWas = bandOn;
    bandOn = false;
    // Below full crisp the grains start higher, evenly in octaves from 1.5 kHz (amount 1)
    // up to the reference Nyquist (amount 0), 22.05 or 24 kHz at every rate. Up to the rate's
    // own Nyquist, half crisp started at 5.7 kHz at 44.1 kHz and at 17 kHz at 384 kHz.
    // What is under the start stays on the clean vocoder path.
    const double topHz = kRefTop * inRate / N;
    const double from = kGrainFromHz * std::pow(std::max(1.0, topHz / kGrainFromHz), 1.0 - crisp);
    bandBin = std::max(bandBinRatio, (int)std::min<double>(NB, std::ceil(N * from / inRate)));
    if (crisp <= 0 || !hpOn || freeze || passes > 1 || bandBin >= bandTop()) return;
    if (noStretch()) return;  // the vocoder returns the input as it is, grains could only harm
    const int Hs = bandHop();
    const double aN = dir * (aCur - (double)feOrigin);
    // After switching on mid-stream the copy must reach back far enough first.
    if (hpFrom > 0 && aN - Ha - 2 * gL < (double)hpFrom) return;
    placeMarks();
    if (mCount < 2) return;
    bandOn = true;
    if (!bandWas || gW < (double)(sCur - Hs)) {
        gW = (double)(sCur - Hs);
        gFadeIn = 0;
        if (frameCount == 0) gW = (double)sCur;
        for (int c = 0; c < C; c++)
            for (int64_t j = sCur - Hs; j < (int64_t)gW; j++) gOut[c][j & olaMask] = 0.f;
    }
    makeGrains((double)(sCur + Hs));
}

void Source::bandMask()
{
    BIBBY_PROF(P_BAND);
    std::fill(hbMask.begin(), hbMask.end(), 0);
    if (!bandOn) return;
    // When most bins take the grains, all do. Only the reference band counts, or at 96 kHz and
    // up the near-empty bins above it would outnumber the audible ones and decide.
    const int top = bandTop() + 1;
    int n = 0;
    for (int k = bandBin; k < NB; k++) {
        const bool ok = state[k] == 0 && prevState[k] != 2 && rCen[rid[k]] < 0.3;
        hbMask[k] = ok;
        if (k < top) n += ok;
    }
    if (n > 0.75 * (top - bandBin)) std::fill(hbMask.begin() + bandBin, hbMask.end(), 1);
}

const float *Source::bandTaper(int P)
{
    for (int i = 0; i < 2; i++)
        if (bandWinP[i] == P) return bandWin[i].data();
    const int s = bandWinNext;
    bandWinNext ^= 1;
    bandWinP[s] = P;
    // A new hop length means a new taper on the audio thread. The polynomial sinCos (error under
    // 5e-9) vectorises and is several times faster than std::sin here.
    float *bw = bandWin[s].data();
    const double step = kPi / (2 * P);
    for (int i = 0; i < 2 * P; i++) {
        double sn = 0, cs = 0;
        sinCos(step * (i + 0.5), sn, cs);
        bw[i] = (float)sn;
    }
    return bandWin[s].data();
}

void Source::bandOla(int c)
{
    BIBBY_PROF(P_BANDOLA);
    const int P = bandHop();
    const int64_t start = sCur - P;
    const float *win = bandTaper(P);
    if (bandOn) {
        std::fill(tmp.begin(), tmp.end(), 0.f);
        for (int i = 0; i < 2 * P; i++) tmp[(i - P) & (N - 1)] = gOut[c][(start + i) & olaMask] * win[i];
        fft.forward(tmp.data(), yBufR.data(), yBufI.data());
        for (int k = 0; k < NB; k++)
            if (!hbMask[k] || k > cutBin) yBufR[k] = yBufI[k] = 0.f;
        yBufI[NB - 1] = 0.f;
        fft.inverse(yBufR.data(), yBufI.data(), tOut.data());
        float *o = hbOla[c].data();
        for (int i = 0; i < 2 * P; i++) o[(start + i) & olaMask] += tOut[(i - P) & (N - 1)] * win[i];
    }
    if (c == 0)
        for (int i = 0; i < 2 * P; i++) hbW[(start + i) & olaMask] += win[i] * win[i];
}

}  // namespace bibby
