// Front end: the short-FFT stage ahead of the engine. Formant warp (true envelope) and the
// high-passed copy for the grains.

/*
/  Copyright 2026 runner-66.
/  Licensed under the Apache License, Version 2.0 (the "License");
/  you may not use this file except in compliance with the License.
/  You may obtain a copy of the License at
/  
/  http://www.apache.org/licenses/LICENSE-2.0
/  
/  Unless required by applicable law or agreed to in writing, software
/  distributed under the License is distributed on an "AS IS" BASIS,
/  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
/  See the License for the specific language governing permissions and
/  limitations under the License.
*/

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

void Source::trueEnvelope(const float *xr, const float *xi)
{
    const int M = feM, Hh = M / 2;
    float *A = feA.data(), *S = feS.data();
    for (int k = 0; k <= Hh; k++) A[k] = std::log(std::max(std::sqrt(xr[k] * xr[k] + xi[k] * xi[k]), 1e-24f));
    const int K = lifterLength(A, Hh);
    if (K != feLiftK) setLifter(K);
    for (int it = 0; it < 48; it++) {
        for (int k = 0; k <= Hh; k++) feT[k] = A[k];
        for (int k = 1; k < Hh; k++) feT[M - k] = A[k];
        feFft.forward(feT.data(), feCr.data(), feCi.data());
        for (int j = 0; j <= Hh; j++) {
            float w = j < K ? feLift[j] : 0.f;
            feCr[j] *= w;
            feCi[j] *= w;
        }
        feFft.inverse(feCr.data(), feCi.data(), feU.data());
        float excess = -1e30f;
        for (int k = 0; k <= Hh; k++) {
            S[k] = feU[k];
            excess = std::max(excess, A[k] - S[k]);
        }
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
    const double f = formantF;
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

void Source::feIngest()
{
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
    const bool warp = formantF != 1.0;
    if (crisp > 0 && !hpOn) {
        // Switched on mid-stream: the first half frame lacks its overlap partner.
        for (int c = 0; c < C; c++) std::fill(hpAcc[c].begin(), hpAcc[c].end(), 0.f);
        hpFrom = feWr + (feFrames > 0 ? feH : 0);
        mCount = 0;
    }
    hpOn = crisp > 0;
    const int Hh = feM / 2;
    for (int c = 0; c < C; c++) {
        float *b = feBuf[c].data();
        std::memmove(b, b + feH, sizeof(float) * feH);
        std::memcpy(b + feH, feIn[c].data(), sizeof(float) * feH);
        float *y = feT2.data(), *acc = feAcc[c].data();
        if (warp || hpOn) {
            for (int i = 0; i < feM; i++) feT[i] = b[i] * feWin[i];
            feFft.forward(feT.data(), feXr.data(), feXi.data());
        }
        if (warp) {
            feWarp(feXr.data(), feXi.data());
            feFft.inverse(feXr.data(), feXi.data(), y);
            for (int i = 0; i < feM; i++) y[i] *= feWin[i];
        } else {
            for (int i = 0; i < feM; i++) y[i] = b[i] * feWin[i] * feWin[i];
        }
        if (feFrames > 0)
            for (int i = 0; i < feH; i++) feFifo[c][(feWr + i) & feMask] = acc[i] + y[i];
        for (int i = 0; i < feH; i++) acc[i] = y[feH + i];
        if (!hpOn) continue;
        // High-passed copy of the (formant corrected) frame
        for (int k = 0; k < hpCut; k++) {
            float g = std::max(0, k - (hpCut - hpRamp)) / (float)std::max(1, hpRamp);
            feXr[k] *= g;
            feXi[k] *= g;
        }
        feXi[Hh] = 0.f;
        feFft.inverse(feXr.data(), feXi.data(), y);
        acc = hpAcc[c].data();
        if (feFrames > 0)
            for (int i = 0; i < feH; i++) hpFifo[c][(feWr + i) & feMask] = acc[i] + y[i] * feWin[i];
        for (int i = 0; i < feH; i++) acc[i] = y[feH + i] * feWin[feH + i];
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
}

void Source::pullEngine(int64_t pos, int count)
{
    if (!feValid) feStart(pos);
    // The low band needs its whole frame around the centre this pull completes.
    lowDecimateTo(floorDiv(feRd + count - H2, lD) + lM / 2 + 1 + H2 / lD);
    while (feWr - feRd < count) feIngest();
    for (int i = 0; i < count; i++) {
        for (int c = 0; c < C; c++) chTmp[c] = feFifo[c][(feRd + i) & feMask];
        lowInterpAll(lDec, kDecRing - 1, feRd + i, -1.f, chTmp.data());
        forwardTransform(chTmp.data());
        for (int c = 0; c < C; c++) pullBuf[c][i] = chTmp[c];
    }
    feRd += count;
}

}  // namespace bibby
