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

// Low band: the bass on a frame twice as long, with its own vocoder and the kick lock.

#include "source.h"

namespace bibby {

void Source::lowInit()
{
    lD = std::max(1, N / 512);
    lDSh = 0;
    while ((1 << lDSh) < lD) lDSh++;
    lM = 2 * N / lD;  // 1024: the frame spans 2N input samples
    lNB = lM / 2 + 1;
    // Lowpass at 0.236 of the low rate (1.3 kHz at 44.1 kHz), 75 dB Kaiser, flat to about
    // 650 Hz and closed by 1.95 kHz. What folds over in the decimation lands above that.
    lT = 20 * lD + 1;
    lHalf = lT / 2;
    lH.assign(lT, 0.f);
    const double fc = kLowCut / lD, beta = kLowBeta;
    double sum = 0;
    double h[kMaxLT];  // lT <= kMaxLT: lD is at most 64
    for (int i = 0; i < lT; i++) {
        const double x = i - lHalf, u = x / (lHalf + 1.0), a = kTwoPi * fc * x;
        h[i] = (a == 0 ? 2 * fc : std::sin(a) / (kPi * x)) * SincTable::besselI0(beta * std::sqrt(1 - u * u));
        sum += h[i];
    }
    for (int i = 0; i < lT; i++) lH[i] = (float)(h[i] / sum);
    lP = ((lT + lD - 1) / lD + 7) / 8 * 8;
    lG.assign(lD * lP, 0.f);
    lBlk.assign(C, kLowBlk);
    for (auto *vec : {&eNorm, &eHbNorm}) vec->assign(kLowBlk, 0.f);
    lBlkX.assign(kLowBlk / lD + lP + 1, 0.f);
    for (int fp = 0; fp < lD; fp++)
        for (int t = 0; t < lP; t++)
            if (fp + lD * t < lT) lG[fp * lP + lP - 1 - t] = (float)(lD * h[fp + lD * t] / sum);
    // Synthesis covers what can be finished in time for the output (see lowFinalize).
    lS = H2 / lD - lHalf / lD - 4;
    lDec.assign(C, kDecRing);
    lFft.init(lM);
    lFrame.assign(C, lM);
    lXr.assign(C, lNB);
    lXi.assign(C, lNB);
    for (auto *vec : {&lMag, &lPh, &lPhPrev, &lOmega, &lOmegaKeep, &lPhs, &lRotc, &lRots, &lPeakTh, &lYr, &lYi})
        vec->assign(lNB, 0.f);
    lOut.assign(lM, 0.f);
    lTh.assign(lNB, 0.f);
    kMask.assign(lNB, 0);
    lHeld.assign(C, lNB);
    lHoldMode.assign(lNB, 0);
    kXr.assign(C, lNB);
    kXi.assign(C, lNB);
    for (auto *vec : {&kPh, &kPhPrev, &kOmega, &kB, &kA}) vec->assign(lNB, 0.f);
    // Where both paths carry the sound (about 800 to 1600 Hz at 44.1 kHz) one rotation per
    // frequency serves both, or the two copies drift apart and cancel. Which one leads is
    // decided per bin (lowLeads). Above lMirror this path also takes the main path's onset
    // decisions, as the main path's share is no longer negligible there.
    lMirror = (int)std::lround(kLowMirror * lM);
    lFollow = std::min(NB, (int)std::lround(kLowFollow * lM / 2));
    mTh.assign(NB, 0.f);
    rotTh.assign(std::max(NB, lNB), 0.0);
    rotG.assign(std::max(NB, lNB), 0.f);
    rotBase.assign(std::max(NB, lNB), 0.f);
    lSparse.assign(lNB, 0);
    lFrame2.assign(C, lM);
    for (auto *vec : {&lXr2, &lXi2, &lXmr, &lXmi}) vec->assign(C, lNB);
    lYr2.assign(lNB, 0.f);
    lYi2.assign(lNB, 0.f);
    lPeaks.assign(lNB, 0);
    lRegion.assign(lNB, 0);
    lOla.assign(C, kLowRing);
    lFin.assign(C, kLowRing);
    lOlaW.assign(kLowRing, 0.f);
}

void Source::buildLowWindows(WinSet &w, int p, bool comp)
{
    const size_t T = (size_t)lD * (2 * lS + 1);
    w.lWa.assign(lM);
    w.lWa2.assign(lM);
    w.lWsT.assign(T);
    w.lWsLT.assign(T);
    w.lWpT.assign(T);
    float *oWa = w.lWa.data(), *oWa2 = w.lWa2.data(), *oWsT = w.lWsT.data(), *oWsLT = w.lWsLT.data(),
          *oWpT = w.lWpT.data();
    for (int t = 0; t < lM; t++) oWa[t] = (float)std::pow(0.53836 + 0.46164 * std::cos(kTwoPi * (t - lM / 2) / lM), p);
    // The short window spans N input samples like the main path's, scaled so a steady tone
    // has the same value in both spectra.
    auto shortWin = [&](double x) {
        return std::fabs(x) >= lM / 4 ? 0.0 : std::pow(0.53836 + 0.46164 * std::cos(kTwoPi * x / (lM / 2)), p);
    };
    double sl = 0, ss = 0;
    for (int t = 0; t < lM; t++) {
        sl += oWa[t];
        ss += shortWin(t - lM / 2);
    }
    const double scale = sl / ss;
    for (int t = 0; t < lM; t++) oWa2[t] = (float)(shortWin(t - lM / 2) * scale);
    // A frame lands on the output a fraction f/lD of a low-rate sample late (f = 0..lD-1).
    const int W = 2 * lS + 1;
    for (int f = 0; f < lD; f++)
        for (int t = -lS; t <= lS; t++) {
            const double x = t - (double)f / lD;
            // Below 0.75x the main path's compression window, on the short frame's span.
            // The plain one smoothed fast level changes away: a tremolo lost 1.6 dB at 0.5x.
            const double u = std::fabs(x) >= lM / 4 ? 0.0 : 0.5 + 0.5 * std::cos(kTwoPi * x / (lM / 2));
            const double wsv =
                comp ? (x < 0 ? std::pow(u, 10) : std::pow(u, 3)) : 0.5 + 0.5 * std::cos(kPi * x / (lS + 1));
            const double wl = std::pow(0.53836 + 0.46164 * std::cos(kTwoPi * x / lM), p), w2 = shortWin(x) * scale;
            oWsT[f * W + t + lS] = (float)wsv;               // short part
            oWsLT[f * W + t + lS] = (float)(wsv * w2 / wl);  // long part
            oWpT[f * W + t + lS] = (float)(wsv * w2);        // what either part adds per sample
        }
}

void Source::lowInterpBlock(const Vec2<float> &rings, int mask, int64_t j, int count)
{
    // Positions one phase apart in the polyphase filter read consecutive ring samples, so per phase the
    // interpolation is a plain FIR over the ring. It runs tap by tap over those positions, which vectorises.
    // Each output keeps dotN's eight partial sums and their order, the same sum as a dotN per position.
    const int64_t a0 = j + lHalf, m0 = a0 >> lDSh, mLast = (a0 + count - 1) >> lDSh;
    const int64_t s0 = m0 - lP + 1;
    const int span = (int)(mLast - s0 + 1);
    for (int c = 0; c < C; c++) {
        const float *ring = rings[c].data();
        float *x = lBlkX.data(), *out = lBlk[c].data();
        if ((s0 & mask) + span <= mask + 1) std::memcpy(x, ring + (s0 & mask), sizeof(float) * (size_t)span);
        else
            for (int t = 0; t < span; t++) x[t] = ring[(s0 + t) & mask];
        for (int p = 0; p < lD; p++) {
            const int i0 = (int)((p - a0) & (lD - 1));
            if (i0 >= count) continue;
            const int n = (count - 1 - i0) / lD + 1;
            const float *g = lG.data() + p * lP;
            const float *xb = x + (((a0 + i0) >> lDSh) - m0);
            for (int e0 = 0; e0 < n; e0 += kLowTile) {
                const int en = std::min(kLowTile, n - e0);
                float s[8][kLowTile];
                for (int k = 0; k < 8; k++)
                    for (int e = 0; e < en; e++) s[k][e] = 0.f + g[k] * xb[e0 + e + k];
                for (int t = 8; t < lP; t += 8)
                    for (int k = 0; k < 8; k++) {
                        const float gk = g[t + k];
                        const float *xt = xb + e0 + t + k;
                        for (int e = 0; e < en; e++) s[k][e] += gk * xt[e];
                    }
                for (int e = 0; e < en; e++)
                    out[i0 + (e0 + e) * lD] =
                        ((s[0][e] + s[4][e]) + (s[1][e] + s[5][e])) + ((s[2][e] + s[6][e]) + (s[3][e] + s[7][e]));
            }
        }
    }
}

// One sample of the decimated low band, at lDecNext. The front end must reach lD * lDecNext - lHalf + lT.
void Source::lowDecimateOne()
{
    const int64_t p0 = lD * lDecNext - lHalf;
    const int64_t o = lDecNext & (kDecRing - 1);
    if (p0 >= 0 && (p0 & feMask) + lT <= feMask + 1) {
        int c = 0;
        for (; c + 1 < C; c += 2)
            dotPair(lH.data(), feFifo[c].data() + (p0 & feMask), feFifo[c + 1].data() + (p0 & feMask), lT, lDec[c][o],
                    lDec[c + 1][o]);
        if (c < C) lDec[c][o] = dotN(lH.data(), feFifo[c].data() + (p0 & feMask), lT);
    } else {
        for (int c = 0; c < C; c++) {
            const float *x = feFifo[c].data();
            float s = 0.f;
            for (int i = 0; i < lT; i++)
                if (p0 + i >= 0) s += lH[i] * x[(p0 + i) & feMask];
            lDec[c][o] = s;
        }
    }
    lDecNext++;
}

void Source::lowAnalyse()
{
    BIBBY_PROF(P_LOW);
    const int64_t mc = floorDiv(feRd - H2, lD);
    lMc = mc;
    for (int t = 0; t < lM; t++) {
        const int64_t m = mc - lM / 2 + t;
        for (int c = 0; c < C; c++) chTmp[c] = lDec[c][m & (kDecRing - 1)];
        forwardTransform(chTmp.data());
        const int i = (t + lM / 2) & (lM - 1);
        for (int c = 0; c < C; c++) {
            lFrame[c][i] = chTmp[c] * lWa[t];
            lFrame2[c][i] = chTmp[c] * lWa2[t];
        }
    }
    for (int c = 0; c < C; c++) lFft.forward(lFrame[c].data(), lXr[c].data(), lXi[c].data());
    lowChoose();
    for (int c = 0; c < C; c++) {
        if (lAnySparse) lFft.forward(lFrame2[c].data(), lXr2[c].data(), lXi2[c].data());
        for (int j = 0; j < lNB; j++) {
            lXmr[c][j] = lSparse[j] ? lXr2[c][j] : lXr[c][j];
            lXmi[c][j] = lSparse[j] ? lXi2[c][j] : lXi[c][j];
        }
    }
}

void Source::lowFrameAt(double u, Vec2<float> &Xr_, Vec2<float> &Xi_)
{
    const int64_t mc = (int64_t)std::floor(u + 0.5);
    for (int t = 0; t < lM; t++) {
        const int64_t m = mc - lM / 2 + t;
        for (int c = 0; c < C; c++) chTmp[c] = lDec[c][m & (kDecRing - 1)];
        forwardTransform(chTmp.data());
        const int i = (t + lM / 2) & (lM - 1);
        for (int c = 0; c < C; c++) lFrame[c][i] = chTmp[c] * lWa[t];
    }
    for (int c = 0; c < C; c++) {
        lFft.forward(lFrame[c].data(), Xr_[c].data(), Xi_[c].data());
        lowShift(Xr_[c].data(), Xi_[c].data(), u - (double)mc);
    }
}

void Source::lowShift(float *xr, float *xi, double eps) const
{
    if (eps == 0) return;
    // Advance by eps: bin j turns by +2 pi j eps / lM
    const double a = kTwoPi * eps / lM, cr = std::cos(a), ci = std::sin(a);
    double wr = 1, wi = 0;
    for (int j = 1; j < lNB; j++) {
        const double t = wr * cr - wi * ci;
        wi = wr * ci + wi * cr;
        wr = t;
        const float re = (float)(xr[j] * wr - xi[j] * wi), im = (float)(xr[j] * wi + xi[j] * wr);
        xr[j] = re;
        xi[j] = im;
    }
    xi[lNB - 1] = 0.f;
}

void Source::kickScan()
{
    const int mask = kDecRing - 1;
    auto x = [&](int64_t m) {
        float acc = 0.f;
        for (int c = 0; c < C; c++) acc += lDec[c][m & mask];
        return acc;
    };
    while ((kScan + 3) * kBlk <= lDecNext) {
        const int64_t b0 = kScan * kBlk;
        double e = 0;
        for (int i = 0; i < kBlk; i++) e += (double)x(b0 + i) * x(b0 + i);
        e /= kBlk;
        float before = 0.f;
        for (const float level : kE) before = std::max(before, level);
        kPeakE = std::max(e, kPeakE * 0.998);
        if (e > kThr * before && e > 1e-4 * kPeakE && e > 1e-10 && (double)b0 * lD - kLast > 0.06 * inRate) {
            float top = 0.f;
            for (int i = 0; i < 2 * kBlk; i++) top = std::max(top, std::fabs(x(b0 + i)));
            int64_t m = b0 - kBlk;
            while (m < b0 + 2 * kBlk && std::fabs(x(m)) < 0.2f * top) m++;
            kLast = (double)m * lD;
            if (kQn < kQ) kQueue[kQn++] = kLast;
            TRACE("onset at %.0f (fe), e/before %.1f\n", kLast, e / std::max(1e-20f, before));
        }
        kE[kEi] = (float)e;
        kEi = (kEi + 1) % kHistB;
        kScan++;
    }
}

bool Source::kickMask(double o, bool apply)
{
    const int W = lM / 4;
    const int64_t u = (int64_t)std::floor(o / lD + 0.5);
    for (int half = 0; half < 2; half++) {
        std::fill(lOut.begin(), lOut.end(), 0.f);
        for (int t = 0; t < W; t++) {
            const int64_t m = half == 0 ? u - W + t : u + t;
            for (int c = 0; c < C; c++) chTmp[c] = lDec[c][m & (kDecRing - 1)];
            forwardTransform(chTmp.data());
            lOut[t] = chTmp[0] * (float)(0.5 - 0.5 * std::cos(kTwoPi * (t + 0.5) / W));
        }
        lFft.forward(lOut.data(), lYr.data(), lYi.data());
        float *dst = half == 0 ? kB.data() : kA.data();
        for (int j = 0; j < lNB; j++) dst[j] = std::sqrt(lYr[j] * lYr[j] + lYi[j] * lYi[j]);
    }
    float top = 0.f;
    for (int j = 0; j < lMirror; j++) top = std::max(top, kA[j]);
    // A kick or 808 note puts most of its onset below 120 Hz. A sung or rapped syllable puts
    // its harmonics higher (at most 40% below 120 Hz on a male voice, at least 60% on the
    // test songs' kicks and 808s), and locking it bends its pitch. Skip it.
    double lo = 0, all = 0;
    for (int j = 1; j < lMirror; j++) {
        const double a2 = (double)kA[j] * kA[j];
        all += a2;
        if (j * ((double)inRate / lD / lM) < kKickBelowHz) lo += a2;
    }
    if (lo < 0.5 * all || !apply) return lo >= 0.5 * all;
    if (kPhase == 0) std::fill(kMask.begin(), kMask.end(), 0);  // gliding: keep the old bins too
    for (int j = 1; j < lMirror; j++)
        if (kA[j] > kGate * kB[j] && kA[j] > 1e-3f * top) kMask[j] = 1;
    return true;
}

void Source::kickPop()
{
    std::memmove(kQueue, kQueue + 1, sizeof(double) * --kQn);
    kChk = std::max(0, kChk - 1);
}

void Source::kickFrame()
{
    BIBBY_PROF(P_LOW);
    if (kPhase == 3) kPhase = 0;
    kickScan();
    const double a = (double)(feRd - H2), c = (double)sCur, reach = (double)lS * lD;
    if (freeze || passes > 1 || noStretch()) {
        kPhase = 0;
        kDelta = kDeltaPrev = 0;
        kQn = kChk = 0;
        return;
    }
    // Test each onset as soon as the 46 ms after it are in, so one that is not a kick
    // leaves no trace (the queue also quiets the frames before a lock).
    while (kChk < kQn && (int64_t)std::floor(kQueue[kChk] / lD + 0.5) + lM / 4 <= lDecNext) {
        if (kickMask(kQueue[kChk], false)) kChk++;
        else std::memmove(kQueue + kChk, kQueue + kChk + 1, sizeof(double) * (--kQn - kChk));
    }
    while (kQn > 0 && kPhase != 1) {
        const double o = kQueue[0], oo = c + r * (o - a);
        if (oo + reach < c) {  // passed already
            kickPop();
            continue;
        }
        if (c + reach < oo || kChk == 0) break;  // not yet within this frame's output
        kickMask(o, true);
#ifdef BIBBY_TRACE
        {
            int nm = 0;
            for (int j = 0; j < lMirror; j++) nm += kMask[j];
            TRACE("lock at %.0f, %d bins, oo %.0f c %.0f\n", o, nm, oo, c);
        }
#endif
        kO = o;
        kOO = oo;
        kPhase = 1;
        kickPop();
    }
    const double maxDelta = H2 - 2.0 * lD;
    if (kPhase == 1) {
        const double d = kO + (c - kOO) - a;
        if (c > kOO + kLockS * inRate || std::fabs(d) > maxDelta) kPhase = 2;
        else kDelta = d;
    }
    if (kPhase == 2) {
        const double step = kGlide * Ha;
        kDelta -= std::clamp(kDelta, -step, step);
    }
    if (kPhase == 0) return;
    lowFrameAt((a + kDelta) / lD, kXr, kXi);
    const double hop = (Ha + kDelta - kDeltaPrev) / lD;
    for (int j = 0; j < lNB; j++) {
        const float p = atan2F(kXi[0][j], kXr[0][j]);
        const double d = wrapPhase(p - kPhPrev[j] - kTwoPi * j * hop / lM);
        kOmega[j] = (float)(hop > 0.5 ? kTwoPi * j / lM + d / hop : kTwoPi * j / lM);
        kPhPrev[j] = kPh[j] = p;
    }
    kDeltaPrev = kDelta;
    if (kPhase == 2 && kDelta == 0) kPhase = 3;  // this frame still reads the locked spectrum, then off
}

void Source::lowPolar()
{
    BIBBY_PROF(P_LOW);
    // Low-rate samples since lPhPrev's frame. Frames sit on the low rate's grid (lowAnalyse), so this is how far
    // apart the two are, a whole number even when the input between them is not a multiple of lD (follow mode).
    // Divided by phSpan / lD instead, every frequency is off by up to half a low-rate sample's phase per hop,
    // differently in each bin of a partial, which a held frame turns into a slow fade.
    const double HaL =
        lMcPrev != kNoFrame && lMc > lMcPrev ? (double)(lMc - lMcPrev) : (phSpan > 0 ? phSpan : Ha) / (double)lD;
    const double expect = kTwoPi * HaL / lM;
    const float *xr = lXmr[0].data(), *xi = lXmi[0].data();
    float *__restrict om = lOmega.data();
    if (keepOmega) std::memcpy(lOmegaKeep.data(), om, sizeof(float) * lNB);
    polar(lNB, xr, xi, lPhPrev.data(), expect, lMag.data(), lPh.data(), om);
    const double binW = kTwoPi / lM, invH = 1.0 / HaL;
    if (keepOmega) std::memcpy(om, lOmegaKeep.data(), sizeof(float) * lNB);  // see unitPolar
    else
        for (int j = 0; j < lNB; j++) om[j] = (float)(binW * j + om[j] * invH);  // radians per low-rate sample
    lOmega[0] = 0.f;
}

void Source::lowPhase()
{
    BIBBY_PROF(P_LOW);
    const double HsL = lastHs / (double)lD;
    if (frameCount == 0) {
        std::fill(lTh.begin(), lTh.end(), 0.f);  // a fresh stream starts at the analysis phases
        return;
    }
    if (freeze) {
        for (int j = 0; j < lNB; j++) lTh[j] = (float)wrapPhase(lPhs[j] + lOmega[j] * HsL - lPh[j]);
        return;
    }
    for (int i = 0; i < lNPeaks; i++) {
        const int P = lPeaks[i];
        lPeakTh[i] = (float)wrapPhase(lPhs[P] + lOmega[P] * HsL - lPh[P]);
    }
    for (int k = 0; k < lNB; k++) {
        const int P = lPeaks[lRegion[k]];
        // a locked peak's phase belongs to the locked reading: free bins of its region
        // advance on their own
        lTh[k] = kPhase && kMask[P] && !kMask[k] ? (float)wrapPhase(lPhs[k] + lOmega[k] * HsL - lPh[k])
                                                 : lPeakTh[lRegion[k]];
    }
}

void Source::lowPeaks()
{
    BIBBY_PROF(P_LOW);
    const float *m = lMag.data();
    float top = 0.f;
    for (int j = 0; j < lNB; j++) top = std::max(top, m[j]);
    const float floorMag = top * 1e-5f;
    int n = 0;
    for (int j = 1; j < lNB - 1; j++)
        if (m[j] > m[j - 1] && m[j] >= m[j + 1] && (j < 2 || m[j] >= m[j - 2]) && (j + 2 >= lNB || m[j] >= m[j + 2]) &&
            m[j] > floorMag)
            lPeaks[n++] = j;
    if (n == 0) lPeaks[n++] = (int)(std::max_element(m, m + lNB) - m);
    lNPeaks = n;
    // regions: split at the quietest bin between neighbouring peaks
    int j = 0;
    for (int i = 0; i < n; i++) {
        int end = lNB;
        if (i + 1 < n) {
            end = lPeaks[i] + 1;
            for (int k = lPeaks[i] + 1; k < lPeaks[i + 1]; k++)
                if (m[k] < m[end]) end = k;
        }
        for (; j < end; j++) lRegion[j] = i;
    }
}

void Source::lowChoose()
{
    const float *xr = lXr[0].data(), *xi = lXi[0].data();
    float *m = lYr2.data();  // scratch
    float top = 0.f;
    for (int j = 0; j < lNB; j++) top = std::max(top, m[j] = std::sqrt(xr[j] * xr[j] + xi[j] * xi[j]));
    const float floorMag = top * 1e-5f;
    int *pk = lPeaks.data(), n = 0;
    for (int j = 2; j < lNB - 2; j++)
        if (m[j] > m[j - 1] && m[j] >= m[j + 1] && m[j] >= m[j - 2] && m[j] >= m[j + 2] && m[j] > floorMag) pk[n++] = j;
    const int near = std::max(2, (int)std::lround(kDenseHz * 2 * N / inRate));
    auto dense = [&](int a, int b) {  // peaks pk[a] < pk[b]
        const int P = pk[a], Q = pk[b];
        if (Q - P >= near || std::min(m[P], m[Q]) < 0.1f * std::max(m[P], m[Q])) return false;
        float valley = m[P];
        for (int j = P + 1; j < Q; j++) valley = std::min(valley, m[j]);
        return valley <= 0.5f * std::min(m[P], m[Q]);
    };
    lAnySparse = false;
    std::fill(lSparse.begin(), lSparse.end(), (uint8_t)0);
    // At 1.0x the long part alone returns the input exactly. Two parts split by bin would not.
    if (noStretch()) return;
    int j = 0;
    for (int i = 0; i < n; i++) {
        // Weak peaks (30 dB under the frame's strongest) stay long. On a bass note's faint
        // upper harmonics the choice flickered from frame to frame, and every change of
        // window cost them level.
        const bool d = m[pk[i]] < 0.03f * top || (i > 0 && dense(i - 1, i)) || (i + 1 < n && dense(i, i + 1));
        int end = lNB;
        if (i + 1 < n) {
            end = pk[i] + 1;
            for (int k = pk[i] + 1; k < pk[i + 1]; k++)
                if (m[k] < m[end]) end = k;
        }
        for (; j < end; j++) lSparse[j] = !d;
    }
    lSparse[0] = 0;  // DC stays with the long frame
    for (int k = 1; k < lNB; k++) lAnySparse |= lSparse[k] != 0;
}

void Source::lowRotations()
{
    BIBBY_PROF(P_LOW);
    double gain2 = 1.0, rampK = 0.0;
    transientParams(gain2, rampK);
    const bool unity = noStretch();
    const double HsLf = lastHs / (double)lD;
    // An onset the lock handles (now or within this frame) needs no other treatment.
    const bool quiet = (kPhase == 1 || (kQn > 0 && kQueue[0] - (double)(feRd - H2) < N));
    for (int j = 0; j < lNB; j++) {
        double th = lTh[j], gain = 1.0;
        rotBase[j] = lPh[j];
        const int k = std::min(j / 2, NB - 1);
        // Held magnitude (see unitRotOla): refreshed from state 0 and 3 bins, played by state 1
        // bins where the onset rules apply.
        lHoldMode[j] = !freeze && state[k] != 1 && state[k] != 2 && prevState[k] != 2 ? 2 : 0;
        if (kPhase && kMask[j]) {
            lHoldMode[j] = 0;
            th = kPhase == 1 ? 0.0 : wrapPhase(lPhs[j] + kOmega[j] * HsLf - kPh[j]);
            lTh[j] = (float)th;
            rotBase[j] = kPh[j];
            rotTh[j] = th;
            rotG[j] = 1.f;
            continue;
        }
        // Below lMirror, away from kicks, nothing: each bin keeps its running phase and level.
        // The main path's onset rules on this path's own frames cost a voice up to 0.2 dB of
        // harmonic level and an 808 up to 0.25 dB of wobble. Above lMirror, and around a
        // kick, the main path's onset decisions apply. Its share below lMirror is tiny, but
        // the decisions compare levels, not amounts, so they still find the kick. Muting
        // ahead of it and re-anchoring at it keeps the kick from sounding early (-34 dB
        // ahead of it, -20 dB without). At 1.0x they apply too: re-anchoring at an onset is
        // how the band becomes an exact copy of the input again after a tempo change.
        if (!freeze && (j >= lMirror || quiet || unity)) {
            if (!lowLeads(k)) th = mTh[k];
            if (state[k] == 2) {
                th = rampK * (j * 0.5);
                gain = gain2;
            } else if (state[k] == 1 && !unity) {
                lHoldMode[j] = 1;
            }
        }
        rotTh[j] = th;
        rotG[j] = (float)gain;
    }
    rotate(lNB, rotBase.data(), lPhs.data(), lRotc.data(), lRots.data(), nullptr);
}

void Source::lowSynth(int c)
{
    BIBBY_PROF(P_LOW);
    const float *xr = lXmr[c].data(), *xi = lXmi[c].data();
    const float *kr = kXr[c].data(), *ki = kXi[c].data();
    float *yr = lYr.data(), *yi = lYi.data();
    float *hm = lHeld[c].data();
    for (int j = 1; j < lNB - 1; j++) {
        const bool k = kPhase && kMask[j];
        const float a = k ? kr[j] : xr[j], b = k ? ki[j] : xi[j];
        yr[j] = a * lRotc[j] - b * lRots[j];
        yi[j] = a * lRots[j] + b * lRotc[j];
        if (lHoldMode[j]) {
            const float m = std::sqrt(a * a + b * b);
            if (lHoldMode[j] == 2) {
                hm[j] = m;
            } else {
                const float f = m > 1e-30f ? hm[j] / m : 0.f;
                yr[j] *= f;
                yi[j] *= f;
            }
        }
    }
    yr[0] = xr[0];
    yi[0] = 0.f;
    yr[lNB - 1] = yi[lNB - 1] = 0.f;
    const int64_t u0 = floorDiv(sCur, lD);
    const double fr = (double)(sCur - u0 * lD) / lD;
    if (fr != 0) {
        // delay by fr: bin j turns by -2 pi j fr / lM
        const double a = -kTwoPi * fr / lM;
        const double cr = std::cos(a), ci = std::sin(a);
        double wr = 1, wi = 0;
        for (int j = 1; j < lNB - 1; j++) {
            const double t = wr * cr - wi * ci;
            wi = wr * ci + wi * cr;
            wr = t;
            const float rr = (float)(yr[j] * wr - yi[j] * wi), i = (float)(yr[j] * wi + yi[j] * wr);
            yr[j] = rr;
            yi[j] = i;
        }
    }
    const int W = 2 * lS + 1, f = (int)(sCur - u0 * lD);
    const float *wsT = lWsT.data() + f * W + lS, *wl = lWsLT.data() + f * W + lS, *wp = lWpT.data() + f * W + lS;
    float *o = lOla[c].data();
    // The short part goes out on its own window. A locked bin reads a long frame, so it stays long.
    if (lAnySparse) {
        float *y2r = lYr2.data(), *y2i = lYi2.data();
        for (int j = 0; j < lNB; j++) {
            const bool sh = lSparse[j] && !(kPhase && kMask[j]);
            y2r[j] = sh ? yr[j] : 0.f;
            y2i[j] = sh ? yi[j] : 0.f;
            if (sh) yr[j] = yi[j] = 0.f;
        }
        lFft.inverse(y2r, y2i, lOut.data());
        for (int t = -lS; t <= lS; t++) o[(u0 + t) & (kLowRing - 1)] += lOut[t & (lM - 1)] * wsT[t];
    }
    lFft.inverse(yr, yi, lOut.data());
    for (int t = -lS; t <= lS; t++) {
        const int ri = (int)((u0 + t) & (kLowRing - 1));
        o[ri] += lOut[t & (lM - 1)] * wl[t];
        if (c == 0) lOlaW[ri] += wp[t];
    }
}

void Source::lowFinalize(int64_t vEnd)
{
    BIBBY_PROF(P_LOW);
    for (; lFinNext < vEnd; lFinNext++) {
        const int i = (int)(lFinNext & (kLowRing - 1));
        const float g = 1.0f / std::max(lOlaW[i], kMinWeight);
        for (int c = 0; c < C; c++) {
            lFin[c][i] = lOla[c][i] * g;
            lOla[c][i] = 0.f;
        }
        lOlaW[i] = 0.f;
    }
}

float Source::lowSampleAny(int c, int64_t idx) const
{
    float t[64];
    const int64_t a = idx + lHalf, m1 = a >> lDSh;
    for (int k = 0; k < lP; k++) {
        const int64_t vi = m1 - lP + 1 + k;
        const int i = (int)(vi & (kLowRing - 1));
        t[k] = vi < lFinNext ? lFin[c][i] : lOla[c][i] / std::max(lOlaW[i], kMinWeight);
    }
    return dotN(lG.data() + (a - lD * m1) * lP, t, lP);
}

}  // namespace bibby
