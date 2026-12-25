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

// Front end: the short-FFT stage ahead of the engine. Formant warp (true envelope) and the
// high-passed copy for the grains.

#include "source.h"

namespace bibby {

void Source::feStart(int64_t pos)
{
    for (int c = 0; c < C; c++) {
        std::fill(feBuf[c].begin(), feBuf[c].end(), 0.f);
        std::fill(feAcc[c].begin(), feAcc[c].end(), 0.f);
        std::fill(hpAcc[c].begin(), hpAcc[c].end(), 0.f);
    }
    hpOn = crisp > 0;
    hpFrom = 0;
    mCount = 0;
    gRng = 0x9e3779b9u;
    gLag = 0;
    fePos = feOrigin = pos;
    feStage = 0;
    feFrames = 0;
    lDecNext = -(lM / 2) - lP - 8;
    kPhase = 0;
    kDelta = kDeltaPrev = 0;
    kQn = kChk = 0;
    kScan = 0;
    kLast = -1e18;
    kPeakE = 0;
    std::fill(kE, kE + kHistB, 0.f);
    std::fill(kMask.begin(), kMask.end(), 0);
    feWr = feRd = 0;
    lim.scanReset();
    feValid = true;
}

void Source::setLifter(int K)
{
    feLiftK = K;
    for (int j = 0; j < K; j++) feLift[j] = (float)std::pow(std::cos(kPi * j / (2.0 * K - 1.0)), 2);
}

int Source::lifterLength(const float *A, int Hh)
{
    float amax = -1e30f;
    for (int k = 1; k < Hh; k++) amax = std::max(amax, A[k]);
    const float thr = amax - 2.302585f;  // 20 dB in natural log of magnitude
    int n = 0, prev = 0, first = 0;
    for (int k = 1; k < Hh; k++)
        if (A[k] > thr && A[k] >= A[k - 1] && A[k] > A[k + 1]) {
            if (n == 0) first = k;
            else fePk[n - 1] = k - prev;
            prev = k;
            n++;
        }
    if (n == 0) return feK;
    int d = first;
    if (n >= 2) {
        const int m = n - 1;
        std::nth_element(fePk.begin(), fePk.begin() + m / 2, fePk.begin() + m);
        d = std::min(d, fePk[m / 2]);
    }
    // The lifter is a length in time, so its floor scales with the rate like feK (4 at 44.1 kHz).
    const int lo = std::min(feK, std::max(2, (int)std::lround(4.0 * inRate / 44100.0)));
    return std::clamp(feM / (2 * std::max(d, 1)), lo, feK);
}

void Source::dct1(const float *x, float *T, int nz)
{
    // T[k] = x[0] / 2 + (-1)^k x[n] / 2 + sum over 0 < j < n of x[j] cos(pi j k / n), k = 0..n, for n = feM / 2.
    // That is half the real FFT of the even extension of x, 2n points, computed with a real FFT of n points:
    // the even outputs are that FFT of a folded x, the odd ones a running sum of its imaginary parts.
    // x[j] is 0 from j = nz on.
    const int n = feM / 2;
    float *y = feDy.data(), *Yr = feCr.data(), *Yi = feCi.data();
    float odd = 0.5f * (x[0] - x[n]);
    y[0] = 0.5f * (x[0] + x[n]);
    if (nz <= n / 2) {
        // x[j] is 0 from j = nz on, so only the two ends of the fold are left. Same arithmetic as below.
        for (int j = 1; j < nz; j++) {
            y[j] = 0.5f * x[j] - feDSin[j] * x[j];
            odd += feDCos[j] * x[j];
        }
        std::fill(y + std::max(nz, 1), y + n - nz + 1, 0.f);
        for (int j = std::max(n - nz + 1, nz); j < n; j++) y[j] = 0.5f * x[n - j] + feDSin[j] * x[n - j];
    } else {
        for (int j = 1; j < n; j++) {
            const float a = 0.5f * (x[j] + x[n - j]), d = x[j] - x[n - j];
            y[j] = a - feDSin[j] * d;
        }
        for (int j = 1; j < n / 2; j++) odd += feDCos[j] * (x[j] - x[n - j]);
    }
    feFftS.forward(y, Yr, Yi);
    T[0] = Yr[0];
    T[n] = Yr[n / 2];
    T[1] = odd;
    for (int k = 1; k < n / 2; k++) {
        T[2 * k] = Yr[k];
        T[2 * k + 1] = T[2 * k - 1] - Yi[k];
    }
}

void Source::trueEnvelope(const float *xr, const float *xi)
{
    const int M = feM, Hh = M / 2;
    float *A = feA.data(), *S = feS.data(), *Cc = feDT.data();
    for (int k = 0; k <= Hh; k++) A[k] = std::log(std::max(std::sqrt(xr[k] * xr[k] + xi[k] * xi[k]), 1e-24f));
    const int K = lifterLength(A, Hh);
    if (K != feLiftK) setLifter(K);
    // The log spectrum is real and even, so its cepstrum and the way back are both a DCT-I (dct1), at half
    // the cost of the full-size real FFTs. Same envelope as through those, to float rounding.
    const float back = 2.f / Hh;
    for (int it = 0; it < 48; it++) {
        dct1(A, Cc, Hh + 1);
        for (int j = 0; j < K; j++) Cc[j] *= feLift[j] * back;
        std::fill(Cc + K, Cc + Hh + 1, 0.f);
        dct1(Cc, S, K);
        float excess = -1e30f;
        for (int k = 0; k <= Hh; k++) excess = std::max(excess, A[k] - S[k]);
        feIter++;
        if (excess < 1.0f) break;
        for (int k = 0; k <= Hh; k++) A[k] = std::max(A[k], S[k]);
    }
    for (int k = 0; k <= Hh; k++) feEnv[k] = std::exp(S[k]);
    feEnvCalls++;
}

void Source::feWarp(float *xr, float *xi)
{
    const int Hh = feM / 2;
    trueEnvelope(xr, xi);
    const int keep = std::max(1, feM / feK);  // the lowest bins keep their own envelope
    const double f = feFormant;
    // Bin k takes the envelope from k * f, read between bins in the log domain (feS holds the
    // log envelope). Nearest-bin reading made the gain a staircase. Past Nyquist the envelope
    // holds its last value: zeroing there cut the top octave of a noise by 48 dB at -6 st.
    const float *S = feS.data();
    for (int k = keep; k <= Hh; k++) {
        const double x = k * f;
        float logSrc = 0.f;
        if (x >= Hh) {
            logSrc = S[Hh];
        } else {
            const int i = (int)x;
            const float t = (float)(x - i);
            logSrc = S[i] + t * (S[i + 1] - S[i]);
        }
        const float g = std::exp(logSrc - S[k]);
        xr[k] *= g;
        xi[k] *= g;
    }
}

// One front end hop: pull feH input samples and run each channel's formant stage and high-passed copy. It is
// split into slices, so the scheduler can run it a channel at a time: feIngestStep does one slice and returns true
// when the hop is done. The slices run in the order the one function used to, so the result is the same.
bool Source::feIngestStep()
{
    if (feStage == 0) {
        for (int c = 0; c < C; c++) pullPtr[c] = feIn[c].data();
        fill(user, fePos, dir > 0 ? feH : -feH, pullPtr.data());
        pulls++;
        // A NaN or Inf from the host would stay in the phase accumulators until the next seek.
        for (int c = 0; c < C; c++) {
            float *x = feIn[c].data();
            for (int i = 0; i < feH; i++)
                if (!std::isfinite(x[i])) x[i] = 0.f;
        }
        fePos += dir * (int64_t)feH;
        if (lim.wanted()) lim.scan(feIn);
        // Latched for the whole hop, so every channel gets the same formant factor
        feWarpOn = formantF != 1.0;
        feFormant = formantF;
        if (crisp > 0 && !hpOn) {
            // Switched on mid-stream: the first half frame lacks its overlap partner.
            for (int c = 0; c < C; c++) std::fill(hpAcc[c].begin(), hpAcc[c].end(), 0.f);
            hpFrom = feWr + (feFrames > 0 ? feH : 0);
            mCount = 0;
        }
        hpOn = crisp > 0;
        feStage = 1;
        feCh = 0;
        // Without the formant stage or the high-passed copy a channel is a windowed copy, so the hop is one slice
        if (feWarpOn || hpOn) return false;
        for (; feCh < C; feCh++) feChannel(feCh);
        feStage = 2;
    }
    if (feStage == 1) {
        feChannel(feCh);
        if (++feCh >= C) feStage = 2;
        return false;
    }
    if (hpOn && feFrames > 0)
        for (int i = 0; i < feH; i++) {
            const int64_t j = (feWr + i) & feMask;
            float sum = 0.f;
            for (int c = 0; c < C; c++) sum += chTmp[c] = hpFifo[c][j];
            hpMono[j] = sum;
            forwardTransform(chTmp.data());
            for (int c = 0; c < C; c++) hpFifo[c][j] = chTmp[c];
        }
    if (lim.wanted()) lim.scanCommit(feWr, feFrames > 0);
    if (feFrames > 0) feWr += feH;
    feFrames++;
    feStage = 0;
    return true;
}

void Source::feChannel(int c)
{
    const bool warp = feWarpOn;
    const int Hh = feM / 2;
    float *b = feBuf[c].data();
    std::memmove(b, b + feH, sizeof(float) * feH);
    std::memcpy(b + feH, feIn[c].data(), sizeof(float) * feH);
    float *y = feT2.data(), *acc = feAcc[c].data();
    if (warp || hpOn) {
        for (int i = 0; i < feM; i++) feT[i] = b[i] * feWin[i];
        BIBBY_PROF(P_FEFFT);
        feFft.forward(feT.data(), feXr.data(), feXi.data());
    }
    if (warp) {
        {
            BIBBY_PROF(P_FEENV);
            feWarp(feXr.data(), feXi.data());
        }
        {
            BIBBY_PROF(P_FEFFT);
            feFft.inverse(feXr.data(), feXi.data(), y);
        }
        for (int i = 0; i < feM; i++) y[i] *= feWin[i];
    } else {
        for (int i = 0; i < feM; i++) y[i] = b[i] * feWin[i] * feWin[i];
    }
    if (feFrames > 0)
        for (int i = 0; i < feH; i++) feFifo[c][(feWr + i) & feMask] = acc[i] + y[i];
    for (int i = 0; i < feH; i++) acc[i] = y[feH + i];
    if (!hpOn) return;
    // High-passed copy of the (formant corrected) frame
    for (int k = 0; k < hpCut; k++) {
        float g = std::max(0, k - (hpCut - hpRamp)) / (float)std::max(1, hpRamp);
        feXr[k] *= g;
        feXi[k] *= g;
    }
    feXi[Hh] = 0.f;
    {
        BIBBY_PROF(P_FEFFT);
        feFft.inverse(feXr.data(), feXi.data(), y);
    }
    acc = hpAcc[c].data();
    if (feFrames > 0)
        for (int i = 0; i < feH; i++) hpFifo[c][(feWr + i) & feMask] = acc[i] + y[i] * feWin[i];
    for (int i = 0; i < feH; i++) acc[i] = y[feH + i] * feWin[feH + i];
}

void Source::feIngest()
{
    while (!feIngestStep()) {}
}

// Raw input for pullCount samples at pullPos: the front end ahead of them, the low band decimated, then the
// transformed block into pullBuf. One slice per call, true when done. The scheduler runs it a slice at a time,
// pullEngine runs it through.
bool Source::pullStep()
{
    BIBBY_PROF(P_FRONT);
    if (pullStage == 0) {
        if (!feValid) feStart(pullPos);
        // The low band needs its whole frame around the centre this pull completes.
        pullMEnd = floorDiv(feRd + pullCount - H2, lD) + lM / 2 + 1 + H2 / lD;
        pullStage = 1;
    }
    if (feStage != 0) {  // a front end hop half done: finish it before anything reads its results
        feIngestStep();
        return false;
    }
    if (pullStage == 1) {
        while (lDecNext < pullMEnd) {
            if (feWr < lD * lDecNext - lHalf + lT) {
                feIngestStep();
                return false;
            }
            lowDecimateOne();
        }
        pullStage = 2;
    }
    if (pullStage == 2) {
        if (feWr - feRd < pullCount) {
            feIngestStep();
            return false;
        }
    }
    pullStage = 0;
    for (int b = 0; b < pullCount; b += kLowBlk) {
        const int n = std::min(kLowBlk, pullCount - b);
        lowInterpBlock(lDec, kDecRing - 1, feRd + b, n);
        for (int i = 0; i < n; i++) {
            for (int c = 0; c < C; c++) chTmp[c] = feFifo[c][(feRd + b + i) & feMask] + -1.f * lBlk[c][i];
            forwardTransform(chTmp.data());
            for (int c = 0; c < C; c++) pullBuf[c][b + i] = chTmp[c];
        }
    }
    feRd += pullCount;
    return true;
}

void Source::pullEngine(int64_t pos, int count)
{
    pullPos = pos;
    pullCount = count;
    pullStage = 0;
    while (!pullStep()) {}
}

}  // namespace bibby
