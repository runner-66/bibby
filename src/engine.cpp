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

// The vocoder core: configuration, geometry and windows, the analysis and synthesis units, the
// scheduler that spreads them over process calls, and position control.

#include <atomic>

#include "source.h"

namespace bibby {

bool Source::init(bibby_fill_fn f, void *u, int channels, double inR, double outR, float minF, int dTol, int xf,
                  int fftN)
{
    // Successive engines take shares spread by the golden ratio, so any number of them stay apart
    static std::atomic<uint32_t> engines{0};
    creditStart = std::fmod(0.6180339887498949 * engines.fetch_add(1, std::memory_order_relaxed), 1.0);
    if (!f || channels < 1 || channels > 48 || !(inR >= 8000 && inR <= 384000) || !(outR >= 1000 && outR <= 768000))
        return false;
    // The resampler steps at most kMaxQ input samples per output sample either way.
    if (inR / outR > kMaxQ || outR / inR > kMaxQ) return false;
    fill = f;
    user = u;
    C = channels;
    inRate = inR;
    outRate = outR;
    rateRatio = inR / outR;
    // Not finite or not positive: the default. Capped so that minFactor * pitch stays under kMaxFactor.
    minFactor = std::isfinite(minF) && minF > 0 ? std::min(minF, 1.0f) : 0.1f;
    // Default: a quarter of a second of input (11050 at 44.1 kHz), so it means the same at every rate
    driftTol = dTol > 0 ? dTol : (int)std::lround(11050.0 * inR / 44100.0);
    // A smaller frame on request: a power of two from 512, the smallest the low band supports, up to the default.
    // Every rate and frequency stays as it is, so only the time per frame changes.
    N = fftSizeFor(inR);
    if (fftN != 0) {
        if (fftN < 512 || fftN > N || (fftN & (fftN - 1)) != 0) return false;
        N = fftN;
    }
    H2 = N / 2;
    NB = N / 2 + 1;
    xfade = std::clamp(xf, 0, N);

    fft.init(N);
    ramp.resize(N);
    for (int i = 0; i < N; i++) ramp[i] = (float)(2.0 * i / N - 1.0);  // 7.2 time ramp
    frame.assign(C, N);
    Xr.assign(C, NB);
    held.assign(C, NB);
    Xi.assign(C, NB);
    Rr.assign(NB, 0.f);
    Ri.assign(NB, 0.f);
    for (auto *vec : {&mag, &ph, &phPrev, &fbin, &omega, &omegaKeep, &phs, &rotc, &rots, &peakTheta})
        vec->assign(NB, 0.f);
    histCap = N / (4 * (N / 64)) + 2;  // L <= N/(4*Ha)+1 with Ha >= N/64
    hist.assign(histCap, NB);
    fIdx.assign(NB, 0);
    for (int i = 0; i < 2; i++) {
        bandWin[i].assign(N, 0.f);
        bandWinP[i] = 0;
    }
    nearPeak.assign(N / 2, 0);
    cand.assign(NB, 0);
    rid.assign(NB, 0);
    peakRid.assign(NB + 1, 0);
    state.assign(NB, 0);
    prevState.assign(NB, 0);
    peaks.assign(NB, 0);
    region.assign(NB, 0);
    rEnew.assign(NB + 1, 0);
    rEold.assign(NB + 1, 0);
    rFlux.assign(NB + 1, 0);
    rCnum.assign(NB + 1, 0);
    rState.assign(NB + 1, 0);

    olaMask = 2 * N - 1;
    ola.assign(C, 2 * N);
    olaW.assign(2 * N, 0.f);
    sinc = &sincTable();
    int64_t F = nextPow2(2 * N + (int64_t)(kChunk * kMaxQ) + 4 * kZeros * (int)kMaxQ + 64 +
                         (int64_t)std::ceil(inR * kHistorySeconds));
    fifoMask = F - 1;
    fifo.assign(C, F);
    pullBuf.assign(C, N);
    pullPtr.assign(C, nullptr);
    chTmp.assign(C, 0.f);

    feM = N / 4;
    feH = feM / 2;
    feK = std::min(feM / 4, (int)std::floor(kLifter44k * inR / 44100.0));
    feK = std::max(feK, 2);
    feFft.init(feM);
    feFftS.init(feM / 2);
    feDSin.assign(feM / 2, 0.f);
    feDCos.assign(feM / 2, 0.f);
    for (int j = 0; j < feM / 2; j++) {
        feDSin[j] = (float)std::sin(kPi * j / (feM / 2));
        feDCos[j] = (float)std::cos(kPi * j / (feM / 2));
    }
    feDy.assign(feM / 2, 0.f);
    feDT.assign(feM / 2 + 1, 0.f);
    feWin.resize(feM);
    for (int i = 0; i < feM; i++) feWin[i] = (float)std::sin(kPi * i / feM);
    feLift.assign(feK, 0.f);
    setLifter(feK);
    fePk.assign(feM / 2 + 1, 0);
    feBuf.assign(C, feM);
    feAcc.assign(C, feH);
    feIn.assign(C, feH);
    int64_t F2 = nextPow2(4 * (int64_t)N);
    feMask = F2 - 1;
    feFifo.assign(C, F2);
    feT.assign(feM, 0.f);
    feT2.assign(feM, 0.f);
    feXr.assign(feM / 2 + 1, 0.f);
    feXi.assign(feM / 2 + 1, 0.f);
    feA.assign(feM / 2 + 1, 0.f);
    feS.assign(feM / 2 + 1, 0.f);
    feEnv.assign(feM / 2 + 1, 0.f);
    feCr.assign(feM / 4 + 1, 0.f);  // dct1's spectrum
    feCi.assign(feM / 4 + 1, 0.f);

    hpCut = (int)std::floor(feM * kGrainFromHz / inR);
    hpRamp = std::min(hpCut, 8);  // bins of the short FFT, about 340 Hz
    hpAcc.assign(C, feH);
    hpFifo.assign(C, feMask + 1);
    hpMono.assign(feMask + 1, 0.f);
    gL = N / 8;
    marks.assign(kMarks, 0.0);
    gFft.init(2 * gL);
    gA.assign(2 * gL, 0.f);
    gB.assign(2 * gL, 0.f);
    gXs.assign(kGrainTile + kTaps, 0.f);
    grains.assign(kMaxGrains);
    for (auto *vec : {&gAr, &gAi, &gBr, &gBi}) vec->assign(gL + 1, 0.f);
    gFade.resize(kFade + 1);
    for (int i = 0; i <= kFade; i++) gFade[i] = (float)std::pow(std::sin(kPi / 2 * i / kFade), 3);
    gOut.assign(C, 2 * N);
    hbOla.assign(C, 2 * N);
    hbW.assign(2 * N, 0.f);
    rCen.assign(NB + 1, 0.0);
    hbMask.assign(NB, 0);
    lowInit();
    for (int p = 3; p <= 4; p++)
        for (int comp = 0; comp < 2; comp++) buildWindows(winSets[p - 3][comp], p, comp != 0);
    tailCap = 2 * N + 4 * kZeros * (int)kMaxQ;
    tail.assign(C, tailCap);
    tail2.assign(C, tailCap);
    yBufR.assign(NB, 0.f);
    yBufI.assign(NB, 0.f);
    tOut.assign(N, 0.f);
    tmp.assign(N + 2, 0.f);
    tmp2.assign(N + 2, 0.f);

    setRatios(1.0, 1.0);
    seek(0.0);
    return true;
}

void Source::setRatios(double tr, double p, double formant)
{
    formantF = (std::isfinite(formant) && formant > 0) ? std::clamp(formant, 1.0 / 16, 16.0) : 1.0;
    if (!(p > 0) || !std::isfinite(p)) p = 1;
    if (!std::isfinite(tr)) tr = 1;
    tr = std::clamp(tr, -kMaxSpeed, kMaxSpeed);
    double qq = p * rateRatio;
    if (qq > kMaxQ) p = kMaxQ / rateRatio;
    if (qq < 1.0 / kMaxQ) p = 1.0 / (kMaxQ * rateRatio);
    int newDir = tr < 0 ? -1 : 1;
    bool newFreeze = tr == 0.0;
    // A turn reads back over the output already made, the way a record turns back: no restart, so no crossfade
    // between two streams of unrelated phase. Only with too little kept behind the read point does the stream
    // restart where the output is, the other way.
    // Follow mode turns in the stream itself, once the path it follows turns (followBegin)
    const bool fol = follow();
    const bool turned = !fol && primed && !newFreeze && newDir != dir * rdir;
    if (turned && rdir < 0) rdir = 1;
    else if (turned && canReadBack(kChunk)) rdir = -1;
    else if (turned) resyncPending = true;
    if (primed || oNow) {
        eBase = E;
        oBase = oNow;
    }
    const double svOld = signedSpeed();
    // Vocoder output already queued ahead of the play point now plays at the new pitch,
    // so it takes a different time to drain. Move the expected position with it, so a
    // pitch jump is not mistaken for drift (which would bend the tempo or resync).
    // Tempo changes are left to the drift controller, by design.
    // The queue was made at the stretch q / v, and what it is off by once drained depends
    // only on how that stretch changes. Speed and pitch moving together (pitch lock off: a
    // record) keep it: the queue just plays slower or faster and nothing is off. So a change
    // is taken as that coupled part plus the rest, and only a rest that is pitch moves E.
    // Follow mode puts every frame on the position's path and needs no such correction.
    if (!fol && primed && !resyncPending && !turned && rdir > 0 && !freeze && !newFreeze) {
        double queued = (double)(sCur - resPos);
        double qNew = p * rateRatio;
        double vNew = std::fabs(tr) * rateRatio;
        if (queued > 0 && qNew != q) {
            double dq = std::log(qNew / q);
            double dv = std::log(vNew / v);
            double shift = queued * std::min(v, vNew) * (1.0 / q - 1.0 / qNew);
            if (dq * dv > 0)  // partly coupled: the rest is pitch if the pitch moved further
                shift = std::fabs(dq) > std::fabs(dv) ? queued * (v / q - vNew / qNew) : 0.0;
            eBase += dir * shift;
        }
    }
    timeRatio = tr;
    pitch = p;
    if (!newFreeze) eDir = newDir;
    // Follow mode holds once the stream is where the position stopped (followBegin), not at once
    if (!fol || !primed) freeze = newFreeze;
    // The stream's own direction changes only with a restart: prime starts it the way that is heard
    if (!newFreeze && !primed) {
        dir = newDir;
        rdir = 1;
    } else if (!newFreeze && resyncPending && dir * rdir != newDir) {
        dir = newDir * rdir;
    }
    v = std::fabs(tr) * rateRatio;
    q = p * rateRatio;
    if (signedSpeed() != svOld && pathCount > 0) pathPush(oBase, eBase, signedSpeed());
    // pitch-up drops everything that would land above Nyquist, a brick wall
    // Crossover of the grain path, from the tempo alone
    const double st = 1.0 / std::max(std::fabs(tr), 1e-12);
    double fx = st <= 2.0 ? kGrainFromHz : kGrainFromHz * std::pow(std::min(st, 100.0) - 1.0, 3);
    bandBinRatio = (int)std::min<double>(bandTop(), std::ceil(N * fx / inRate));
    cutBin = q > 1.0 ? (int)std::floor((NB - 1) / q) : NB - 1;
}

void Source::seek(double pos, bool crossfade)
{
    if (!std::isfinite(pos)) return;
    pos = std::clamp(pos, -kMaxPos, kMaxPos);
    // Keep the old stream's unread output for the crossfade, or drop any crossfade still pending.
    captureTail(crossfade ? xfade : 0);
    E = eBase = pos;
    oNow = oBase = 0;
    primed = false;
    resyncPending = false;
    pathCount = 0;  // the position was here before the seek
}

int Source::hopIndex(double r)
{
    if (r <= 2.2) return 0;
    if (r <= 3.2) return 1;
    if (r <= 5.2) return 2;
    if (r <= 6.0) return 3;
    return 4;  // multi-pass
}

// The bounds of chooseGeometry: the factor at which each single-pass hop gives way to the next, the last to multi-pass
static const double kGeoBounds[4] = {2.2, 3.2, 5.2, 6.0};

double Source::geometryMaxFactor(int ha, int k) const
{
    const double bound = k > 1 ? 4.0 * k : kGeoBounds[ha == N / 8 ? 0 : ha == N / 16 ? 1 : ha == N / 32 ? 2 : 3];
    return 1.01 * bound;  // and its hysteresis
}

Source::Geometry Source::geometryFor(double rNew, Geometry prev) const
{
    const double *bounds = kGeoBounds;
    const int prevIdx = prev.ha == 0 ? -1
                                     : (prev.passes > 1 ? 4
                                                        : (prev.ha == N / 8    ? 0
                                                           : prev.ha == N / 16 ? 1
                                                           : prev.ha == N / 32 ? 2
                                                                               : 3));
    int idx = hopIndex(rNew);
    if (prevIdx >= 0 && idx != prevIdx && std::abs(idx - prevIdx) == 1) {
        double b = bounds[std::min(idx, prevIdx)];
        if (std::fabs(rNew - b) <= 0.01 * b) idx = prevIdx;  // hysteresis
    }
    int k = 1;
    if (idx == 4) {
        k = std::max(2, (int)std::ceil(rNew / 4.0 - 1e-12));
        if (prev.passes > 1 && k != prev.passes && std::abs(k - prev.passes) == 1) {
            double b = 4.0 * std::min(k, prev.passes);
            if (std::fabs(rNew - b) <= 0.01 * b) k = prev.passes;
        }
    }
    static const int div[5] = {8, 16, 32, 64, 32};
    return {N / div[idx], k};
}

void Source::chooseGeometry(double rNew)
{
    const Geometry g = geometryFor(rNew, {Ha, passes});
    Ha = g.ha;
    passes = g.passes;
    bypassPeaks = passes >= 7;
}

void Source::updateWindows(double rw, bool frozen)
{
    // analysis power: 3 if r >= 1.5, else 4 (small hysteresis); freeze uses 3
    int p = winPow;
    if (frozen) p = 3;
    else if (!winValid) p = rw >= 1.5 ? 3 : 4;
    else if (winPow == 4 && rw >= 1.5) p = 3;
    else if (winPow == 3 && rw < 1.5 * 0.995) p = 4;
    // compression window below 0.75, with hysteresis so the drift nudge cannot
    // flip it back and forth at exactly 0.75
    bool comp = false;
    if (frozen) comp = false;
    else if (!winValid) comp = rw < 0.75;
    else comp = winCompress ? rw < 0.75 : rw < 0.75 * 0.995;
    if (winValid && p == winPow && comp == winCompress) return;
    winPow = p;
    winCompress = comp;
    winValid = true;
    const WinSet &w = winSets[p - 3][comp];  // NOLINT(clang-analyzer-security.ArrayBound): p is 3 or 4
    auto view = [](const Vec<float> &t) { return Row<const float>{t.data(), t.size()}; };
    wa = view(w.wa);
    ws = view(w.ws);
    prod = view(w.prod);
    cumWa = view(w.cumWa);
    sumProd = w.sumProd;
    winSum2 = w.winSum2;
    lWa = view(w.lWa);
    lWa2 = view(w.lWa2);
    lWsT = view(w.lWsT);
    lWsLT = view(w.lWsLT);
    lWpT = view(w.lWpT);
}

void Source::buildWindows(WinSet &w, int p, bool comp)
{
    w.wa.assign(N);
    w.ws.assign(N);
    w.prod.assign(N);
    w.cumWa.assign(H2 + 1);
    for (int i = 0; i < N; i++) {
        double h = 0.53836 - 0.46164 * std::cos(kTwoPi * i / (N - 1));
        w.wa[i] = (float)std::pow(h, p);
    }
    if (!comp) {
        std::copy(w.wa.begin(), w.wa.end(), w.ws.begin());
    } else {
        for (int i = 0; i < N; i++) {
            double u = 0.5 - 0.5 * std::cos(kTwoPi * i / N);
            double v2 = i < H2 ? std::pow(u, 10) : std::pow(u, 3);
            w.ws[i] = (float)(v2 < 1e-20 ? 0.0 : v2);
        }
    }
    double sum = 0;
    for (int i = 0; i < N; i++) {
        w.prod[i] = w.wa[i] * w.ws[i];
        sum += w.prod[i];
    }
    w.sumProd = sum;
    double c = 0;
    for (int j = 0; j < H2; j++) {
        w.cumWa[j] = (float)c;
        c += w.wa[H2 + j];
    }
    w.cumWa[H2] = (float)c;
    w.winSum2 = c;
    buildLowWindows(w, p, comp);
}

void Source::rotate(int n, const float *__restrict base, float *__restrict phsOut, float *__restrict rc,
                    float *__restrict rs, float *__restrict thOut)
{
    const double *__restrict th = rotTh.data();
    const float *__restrict g = rotG.data();
    // The angle is wrapped in double (it grows large), its sin and cos taken in float
    for (int k = 0; k < n; k++) {
        float sn = 0, cs = 0;
        sinCosF((float)wrapPhase(th[k]), sn, cs);
        phsOut[k] = (float)wrapPhase(base[k] + th[k]);
        rc[k] = cs * g[k];
        rs[k] = sn * g[k];
    }
    if (thOut)
        for (int k = 0; k < n; k++) thOut[k] = (float)th[k];
}

void Source::transientParams(double &gain2, double &rampK) const
{
    const double S1 = cumWa[std::min(H2, lastHs)];
    // With no stretch there is no pre-echo to suppress and nothing to make up for: an onset
    // keeps its place in every frame. At 1x the input is returned unchanged, and
    // silencing or boosting bins here would dent every drum hit.
    gain2 = noStretch() ? 1.0 : S1 > 0 ? std::min(4.0, winSum2 / S1) : 1.0;
    // The window fades an onset that falls off the frame centre. The gain makes up for it, up to
    // 1.5 times. Attacks between 1 and 5 kHz came out 0.3 to 0.6 dB short without it, and kicks sounded softer.
    if (!noStretch())
        gain2 *= std::min(1.5, (double)prod[H2] / std::max(1e-12f, prod[std::clamp(H2 + onsetD, 0, N - 1)]));
    rampK = kTwoPi * onsetD * (1.0 - rPrev) / N;
}

void Source::prime()
{
    BIBBY_PROF(P_PRIME);
    // A stream that was being read back starts over the way it was heard
    dir *= rdir;
    rdir = 1;
    resetAnalysis();
    // Fresh stream at E: frame 0 is centred on round(E), first half zeros. A seek is heard at once, where it went. In
    // follow mode the sound is the position one latency ago, so a position that moves starts that far on: the path
    // runs back through E one latency ago, and the stream reads the way it moves.
    const double p0At = E;
    if (pathCount == 0) {
        if (follow()) {
            E = eBase = E + signedSpeed() * (H2 + followGuard()) / q;
            oBase = oNow;
        }
        pathPush(oNow, E, signedSpeed());
    }
    if (follow() && !freeze) dir = eDir;
    int64_t p0 = (int64_t)std::llround(follow() ? pathAt((double)oNow - (H2 + followGuard()) / q) : p0At);
    warmPending = freeze;
    for (int c = 0; c < C; c++) {
        std::fill(frame[c].begin(), frame[c].end(), 0.f);
        std::fill(ola[c].begin(), ola[c].end(), 0.f);
        std::fill(hbOla[c].begin(), hbOla[c].end(), 0.f);
        std::fill(gOut[c].begin(), gOut[c].end(), 0.f);
    }
    std::fill(olaW.begin(), olaW.end(), 0.f);
    std::fill(hbW.begin(), hbW.end(), 0.f);
    for (int c = 0; c < C; c++) {
        std::fill(lOla[c].begin(), lOla[c].end(), 0.f);
        std::fill(lFin[c].begin(), lFin[c].end(), 0.f);
    }
    std::fill(lOlaW.begin(), lOlaW.end(), 0.f);
    lFinNext = -64;
    gW = 0.0;
    gFadeIn = 0.0;
    if (freeze) {
        // A frozen start holds the sound around E, so it needs real input on both sides
        // of the frame centre, not the usual silent first half. Frame 0 is centred one
        // hop (N/8, the freeze hop) before E. The warm-up hop in unitBegin then centres
        // frame 1 on E and gives every bin a frequency estimate.
        const int64_t c0 = p0 - dir * (int64_t)(N / 8);
        pullEngine(c0 - dir * (int64_t)H2, N);
        for (int c = 0; c < C; c++) std::memcpy(frame[c].data(), pullBuf[c].data(), sizeof(float) * N);
        readPos = c0 + dir * (int64_t)H2;
        aCur = (double)c0;
    } else {
        pullEngine(p0, H2);
        for (int c = 0; c < C; c++) std::memcpy(frame[c].data() + H2, pullBuf[c].data(), sizeof(float) * H2);
        readPos = p0 + dir * (int64_t)H2;
        aCur = (double)p0;
    }
    sCur = H2;
    mapCount = 0;
    mapPush();
    hsAcc = 0;
    emitted = 0;
    resPos = H2;  // output starts exactly at frame 0's centre, no discard needed
    histStart = H2;
    credit = creditStart * unitsPerHop();
    Ha = 0;
    passes = 1;
    winValid = false;
    double r0 = freeze ? 1.0 : q / std::max(v, 1e-9);
    r0 = clampFactor(r0);
    r = rPrev = rFrame = r0;
    chooseGeometry(r);
    // Follow mode goes on from the prime frame's geometry: at a slow speed its later passes come first
    geoHa = Ha;
    geoPasses = passes;
    followHa = Ha;
    followW = freeze ? 0.0 : passes / r0;
    updateWindows(r, freeze);
    hsNom = Ha * r / passes;
    lastHs = 0;
    primed = true;
    // the prime frame is analysed now; BEGIN for frame 0 is already done
    unit = U_ANA;
    unitCh = 0;
    rotStep = 0;
    olaGain = hsNom / sumProd;
}

void Source::resetAnalysis()
{
    // Everything measured from earlier frames: the next one starts the analysis over, as the first of a stream
    feValid = false;
    for (size_t i = 0; i < hist.size(); i++) std::fill(hist[i].begin(), hist[i].end(), 0.f);
    histCount = histHead = 0;
    onsetD = 0;
    std::fill(prevState.begin(), prevState.end(), 0);
    for (size_t c = 0; c < held.size(); c++) std::fill(held[c].begin(), held[c].end(), 0.f);
    for (size_t c = 0; c < lHeld.size(); c++) std::fill(lHeld[c].begin(), lHeld[c].end(), 0.f);
    std::fill(phs.begin(), phs.end(), 0.f);
    std::fill(phPrev.begin(), phPrev.end(), 0.f);
    phSpan = 0;
    keepOmega = false;
    std::fill(lPhs.begin(), lPhs.end(), 0.f);
    std::fill(lPhPrev.begin(), lPhPrev.end(), 0.f);
    lMcPrev = kNoFrame;
    bandOn = bandWas = false;
    frameCount = 0;
    frameAnalysed = false;
    pass = 0;
}

double Source::clampFactor(double rr) const { return std::clamp(rr, minStretch(), kMaxFactor); }

void Source::unitBegin()
{
    BIBBY_PROF(P_BEGIN);
    double rNew = r;
    frameAnalysed = false;
    if (follow() && !(freeze && frameCount < 2 && warmPending)) {
        followBegin();
        return;
    }
    if (freeze && frameCount < 2) {
        // Freeze needs a frequency estimate per bin, which takes two analysed frames.
        // Right after a prime there is only one, so read one more hop first. Without
        // this every bin sits at its centre frequency and the frozen sound pulses.
        if (pass != 0) aCur += dir * (Ha / (double)passes) * (passes - pass);
        pass = 0;
        passes = 1;
        updateWindows(r, true);
        pullEngine(readPos, Ha);
        readPos += dir * (int64_t)Ha;
        for (int c = 0; c < C; c++) {
            float *fr = frame[c].data();
            std::memmove(fr, fr + Ha, sizeof(float) * (N - Ha));
            std::memcpy(fr + N - Ha, pullBuf[c].data(), sizeof(float) * Ha);
        }
        aCur += dir * (double)Ha;
        hsNom = N / 8.0;
        olaGain = hsNom / sumProd;
        advance(N / 8);
        lastHs = N / 8;
        unit = U_ANA;
        unitCh = 0;
        rotStep = 0;
        return;
    }
    if (freeze) {
        // Skipped multi-pass frames still count as consumed input.
        if (pass != 0) aCur += dir * (Ha / (double)passes) * (passes - pass);
        pass = 0;
        passes = 1;
        updateWindows(r, true);
        hsNom = N / 8.0;
        olaGain = hsNom / sumProd;
        int Hs = N / 8;
        advance(Hs);
        lastHs = Hs;
        unit = U_PHASE;
        return;
    }
    if (pass == 0) {
        // ---- position control, once per hop ----
        double eFrame = eBase + dir * v * ((double)(oNow - oBase) + (sCur - resPos) / q);
        double drift = dir * (aCur - eFrame);
        double r0 = q / std::max(v, 1e-12);
        double rMin = minStretch();
        bool clamped = r0 < rMin || r0 > kMaxFactor;
        if (clamped) {
            rNew = r0 < rMin ? rMin : kMaxFactor;
            if (std::fabs(drift) > driftTol / 4.0) {
                E += dir * drift;  // follow the core instead of carrying the error
                eBase = E;
                oBase = oNow;
                drift = 0;
            }
        } else {
            double ad = std::fabs(drift);
            if (ad > driftTol && resyncsThisCall < 2) {
                resyncPending = true;
                return;
            }
            if (ad > driftTol) {
                // Resyncing again in the same call would not help (positions out of
                // range for the input, for example). Follow the core instead.
                E += dir * drift;
                eBase = E;
                oBase = oNow;
                ad = 0;
                drift = 0;
            }
            // The next frame lands Ha * r vocoder samples on and Ha input samples on, so its drift is
            // drift + Ha - v * Ha * r / q. Choose r so that it closes the share f of the drift: the error then
            // falls off exponentially in output time, kTau, at every speed, and never overshoots at a steady
            // speed. A core that is ahead gets a larger factor and waits, one behind a smaller one and runs.
            const double hop = std::max(Ha, 1);
            const double f = std::min(kGlideMax, hop / std::max(v, 1e-12) / (kGlideTau * N));
            rNew = clampFactor(q * (hop + f * drift) / (hop * std::max(v, 1e-12)));
        }
        rPrev = rFrame;
        r = rNew;
        rFrame = rNew;
        chooseGeometry(r);
        updateWindows(r, false);
        // ---- input: pulled by the units that follow (U_PULL), which then finish this one ----
        pullPos = readPos;
        pullCount = Ha;
        pullStage = 0;
        unit = U_PULL;
        return;
    }
    beginFinish(Ha / (double)passes);
}

// The rest of unitBegin, once the hop's input is in pullBuf
void Source::unitBeginPulled()
{
    BIBBY_PROF(P_BEGIN);
    readPos += dir * (int64_t)Ha;
    for (int c = 0; c < C; c++) {
        float *fr = frame[c].data();
        std::memmove(fr, fr + Ha, sizeof(float) * (N - Ha));
        std::memcpy(fr + N - Ha, pullBuf[c].data(), sizeof(float) * Ha);
    }
    if (placing) {
        placeFinish();
        return;
    }
    beginFinish(Ha / (double)passes);
}

void Source::beginFinish(double dist)
{
    keepOmega = false;
    aCur += dir * dist;
    hsNom = dist * r;
    hsAcc += hsNom;
    int Hs = (int)std::floor(hsAcc);
    if (Hs < 1) Hs = 1;
    hsAcc -= Hs;
    olaGain = hsNom / sumProd;
    advance(Hs);
    lastHs = Hs;
    unit = pass == 0 ? U_ANA : U_PHASE;
    unitCh = 0;
    rotStep = 0;
}

double Source::inputAt(double s) const
{
    if (mapCount == 0) return E;
    // Newest first: the read point is a few frames behind the newest one
    int i = mapHead;
    for (int k = 1; k < mapCount; k++) {
        const int j = (i - 1) & (kMap - 1);
        if ((double)mapS[j] <= s) {
            const double span = (double)(mapS[i] - mapS[j]);
            const double t = span > 0 ? std::clamp((s - (double)mapS[j]) / span, 0.0, 1.0) : 1.0;
            return mapA[j] + t * (mapA[i] - mapA[j]);
        }
        i = j;
    }
    return mapA[i];
}

void Source::setFollow(bool on, bool locked)
{
    const bool was = follow();
    followOn = on;
    followLocked = locked;
    if (follow() == was) return;
    // The sound goes on where it is, and the position moves to where the new mode puts it against the sound: a
    // latency's movement ahead of it in follow mode (as after a seek), on it otherwise. Kept as it was, the position
    // would be a latency's movement away from where the new mode wants the sound, which then jumps or stalls to meet it.
    // A held position stays: it is where the sound is to stop, which a follow stream may still be on its way to.
    if (primed && !resyncPending && timeRatio != 0.0) {
        const double heard = inputAt((double)resPos);
        E = follow() ? heard + signedSpeed() * (H2 + followGuard()) / q : heard;
    }
    eBase = E;
    oBase = oNow;
    pathCount = 0;
    pathPush(oNow, E, signedSpeed());
    if (follow()) {
        // Reading back is not how follow mode turns: read on, and followBegin turns the stream if it has to
        rdir = 1;
    } else {
        // A frame that follow mode has made room for but not yet placed reads a hop on from the last, as the frames
        // without follow mode do: from the path, which now starts here, it would read a latency short
        if (unit == U_PLACE) placeAt(timeRatio == 0.0 ? 0 : std::max(1, (int)std::lround(followHa)));
        // A held or turning follow stream: the usual freeze. A stream reading against the position turns by reading
        // back over what it played, as a turn does (setRatios), or restarts with too little kept.
        freeze = timeRatio == 0.0;
        if (primed && timeRatio != 0.0 && dir != eDir) {
            if (!resyncPending && canReadBack(kChunk)) {
                rdir = -1;
            } else {
                resyncPending = true;
                dir = eDir;
            }
        }
    }
}

void Source::shiftPath(double by)
{
    E += by;
    eBase += by;
    for (int k = 0, i = pathHead; k < pathCount; k++, i = (i - 1) & (kPath - 1)) path[i].e += by;
}

int Source::pathSegment(double t) const
{
    // The path is straight between its points: each holds from its frame on at its speed, and the oldest also before
    int i = pathHead;
    for (int k = 0; k + 1 < pathCount && (double)path[i].o > t; k++) i = (i - 1) & (kPath - 1);
    return i;
}

double Source::pathAt(double t) const
{
    if (pathCount == 0) return E;
    const PathPoint &a = path[pathSegment(t)];
    return a.e + a.sv * (t - (double)a.o);
}

void Source::spliceTurn(double aNew)
{
    BIBBY_PROF(P_PRIME);
    turns++;
    // What prime does for the analysis, but the output time line, the overlap-add and the FIFO go on: the old
    // stream's last frames fade out under their windows as the new ones fade in under theirs.
    dir = -dir;
    freeze = false;
    warmPending = false;
    resetAnalysis();
    const int64_t p0 = (int64_t)std::llround(aNew);
    pullEngine(p0 - dir * (int64_t)H2, N);
    for (int c = 0; c < C; c++) std::memcpy(frame[c].data(), pullBuf[c].data(), sizeof(float) * N);
    readPos = p0 + dir * (int64_t)H2;
    aCur = (double)p0;
    passes = 1;
    hsAcc = 0;
    placing = false;
    updateWindows(r, false);
    mapA[mapHead] = aCur;
    olaGain = hsNom / sumProd;
    unit = U_ANA;
    unitCh = 0;
    rotStep = 0;
}

void Source::followBegin()
{
    warmPending = false;
    // Only when the next frame is heard is fixed here, from how fast the path moves. Where it reads is fixed as late as
    // possible, in followPlace: the later, the less of the path it has to guess. On a steady path the hops are the
    // ones the usual geometry gives for that speed (chooseGeometry), passes included: a frame of Ha input is placed,
    // and sounded in `passes` output hops that each cover Ha / passes of the path.
    const double s0 = (double)sCur, h = N / 8.0;
    // Input per vocoder sample, the way the stream reads: the path's own speed where it is straight over the hop, so
    // that the hops are exact (a difference of two positions carries rounding, which adds up to a hop a sample off
    // every few dozen hops)
    const int seg0 = pathSegment(followTime(s0)), seg1 = pathSegment(followTime(s0 + h));
    const double w = seg0 == seg1 ? dir * path[seg0].sv / q : dir * (followTarget(s0 + h) - followTarget(s0)) / h;
    // A later pass of a frame goes on while the path still moves the way the stream reads, no faster than the passes
    // cover, and no slower than their geometry stretches to. A stop, a turn, a path that ran more than a pass ahead
    // (it sped up from slow, where frames have many passes) or one that slowed past the geometry places a new frame at
    // once instead, which holds, turns, catches up there, or gets more passes.
    const bool moving = w > kFollowStill;
    const double passIn = geoHa / (double)geoPasses;
    if (pass != 0 && !freeze &&
        (!moving || dir * (followTarget(s0) - aCur) - (pass - 1) * passIn > passIn + 1.0 ||
         1.0 / w > geometryMaxFactor(geoHa, geoPasses)))
        pass = 0;
    const bool later = pass != 0 && !freeze;
    if (pass == 0 && moving) {
        const Geometry g = geometryFor(clampFactor(1.0 / w), {geoHa, geoPasses});
        Ha = geoHa = g.ha;
        passes = geoPasses = g.passes;
        bypassPeaks = passes >= 7;
    }
    if (pass == 0 && !moving) passes = 1;
    double hs = h;  // held: the freeze hop
    if (moving) {
        // An output hop that covers the input of a pass at the path's speed, shorter behind the path: on top of the
        // path's speed, kFollowShare of the lag per pass. The passes done so far of this frame are not a lag, nor is a
        // gap within a sample, which is the rounding of where frames read: a steady path gets steady hops.
        const double ha = std::max(geoHa, 1) / (double)geoPasses;
        double lag = dir * (followTarget(s0) - aCur) - (later ? pass - 1 : geoPasses - 1) * ha;
        if (lag > driftTol / 4.0) {
            // Faster than min_factor lets the vocoder run: the position follows what is played instead, as it does
            // without follow mode (unitBegin)
            shiftPath(-dir * lag);
            lag = 0;
        }
        hs = std::max({N / 64.0, ha * minStretch(), ha / (w + kFollowShare * std::max(0.0, lag - 1.0) / ha)});
        // No longer than the geometry's own hop at the slowest speed it is chosen for: a path that slowed within a
        // frame of many passes would ask for longer ones, which leave gaps in the overlap-add. Capped, the stream gets
        // ahead of the path and holds until it catches up.
        hs = std::min(hs, ha * geometryMaxFactor(geoHa, geoPasses));
        followHa = geoHa;
        followW = w * geoPasses;
    }
    hsAcc += hs;
    const int Hs = std::max(1, (int)std::floor(hsAcc));
    hsAcc -= Hs;
    lastHs = Hs;
    hsNom = hs;
    advance(Hs);
    if (pass != 0) {
        // The same frame again, its phases one hop on (as the usual engine's later passes)
        olaGain = hsNom / sumProd;
        unit = U_PHASE;
        unitCh = 0;
        rotStep = 0;
        return;
    }
    unit = U_PLACE;
}

void Source::followPlace()
{
    BIBBY_PROF(P_BEGIN);
    const double aT = followTarget((double)sCur);
    const double e = dir * (aT - aCur);
    // Turn round once the position goes the other way and the path has gone back past the last frame
    if (e < -N / 64.0 && (eDir != dir || dir * (followTarget((double)sCur + N / 8.0) - aT) < 0)) {
        spliceTurn(aT);
        return;
    }
    // Read to the path, at most N/8 (a faster path is caught up by shorter hops, see followBegin). Close to the
    // geometry's hop, take that hop, as the usual engine does: the gap moves by up to a sample of the output hops'
    // rounding (followW) and a sample of where frames read, which rounding alone would turn into hops of one sample
    // more or less, and a factor that never settles at 1 at 1.0x, where the vocoder returns its input.
    const long nominal = std::lround(followHa);
    const bool onPath = std::fabs(e - (double)nominal) <= 1.0 + followW;
    placeAt((int)std::min<double>(onPath ? (double)nominal : std::floor(e + 0.5), N / 8));
}

void Source::placeAt(int ha)
{
    if (ha < 1) {
        // Where the path is, or past it: hold, as a freeze does
        freeze = true;
        passes = 1;
        updateWindows(r, true);
        olaGain = hsNom / sumProd;
        unit = U_PHASE;
        unitCh = 0;
        rotStep = 0;
        return;
    }
    freeze = false;
    Ha = ha;
    placing = true;
    pullPos = readPos;
    pullCount = Ha;
    pullStage = 0;
    unit = U_PULL;
}

void Source::placeFinish()
{
    placing = false;
    aCur += dir * (double)Ha;
    mapA[mapHead] = aCur;  // advance() noted the frame before its input was known
    // Too little input since the last frame that measured frequencies to measure them again: keep its (see unitPolar)
    phSpan += Ha;
    keepOmega = phSpan < N / 64.0 && frameCount >= 2;
    // The factor from the output hop before its rounding, as the usual engine's (beginFinish)
    rPrev = rFrame;
    r = clampFactor(hsNom * passes / (double)Ha);
    rFrame = r;
    updateWindows(r, false);
    olaGain = hsNom / sumProd;
    unit = U_ANA;
    unitCh = 0;
    rotStep = 0;
}

void Source::advance(int Hs)
{
    sCur += Hs;
    mapPush();
    emitUpTo(sCur - H2);
}

void Source::emitUpTo(int64_t upto)
{
    BIBBY_PROF(P_EMIT);
    lowFinalize(floorDiv(sCur, lD) - lS);
    // In spans that wrap neither the OLA ring nor the FIFO, a channel at a time, so the loops vectorise.
    // Per sample the arithmetic is the same as one sample at a time.
    for (int64_t idx = emitted; idx < upto;) {
        const int o0 = (int)(idx & olaMask);
        const int64_t f0 = idx & fifoMask;
        const int n =
            (int)std::min<int64_t>({(int64_t)kLowBlk, upto - idx, (int64_t)olaMask + 1 - o0, fifoMask + 1 - f0});
        lowInterpBlock(lFin, kLowRing - 1, idx, n);
        float *norm = eNorm.data(), *hbNorm = eHbNorm.data();
        for (int i = 0; i < n; i++) {
            norm[i] = 1.0f / std::max(olaW[o0 + i], kMinWeight);
            hbNorm[i] = 1.0f / std::max(hbW[o0 + i], kMinWeight);
            olaW[o0 + i] = hbW[o0 + i] = 0.f;
        }
        for (int c = 0; c < C; c++) {
            float *y = lBlk[c].data(), *w = ola[c].data() + o0, *h = hbOla[c].data() + o0;
            for (int i = 0; i < n; i++) {
                y[i] = (w[i] * norm[i] + h[i] * hbNorm[i]) + 1.f * y[i];
                w[i] = h[i] = 0.f;
            }
        }
        if (C == 2) {
            float *m = lBlk[0].data(), *sd = lBlk[1].data();
            for (int i = 0; i < n; i++) {
                const float M = m[i], S = sd[i];
                m[i] = (M + S) / 1.2f;
                sd[i] = (M - S) / 0.8f;
            }
        } else {
            for (int c = 0; c + 1 < C; c++) {
                float *y = lBlk[c].data();
                const float *y1 = lBlk[c + 1].data();
                for (int i = 0; i < n; i++) y[i] = y[i] - y1[i];
            }
        }
        for (int c = 0; c < C; c++) std::memcpy(fifo[c].data() + f0, lBlk[c].data(), sizeof(float) * (size_t)n);
        idx += n;
    }
    if (upto > emitted) emitted = upto;
}

void Source::unitAna(int c)
{
    BIBBY_PROF(P_ANA);
    const float *fr = frame[c].data();
    for (int i = 0; i < N; i++) tmp[(i + H2) & (N - 1)] = fr[i] * wa[i];
    fft.forward(tmp.data(), Xr[c].data(), Xi[c].data());
    if (c == 0) lowAnalyse();
    if (c == 0) {
        for (int i = 0; i < N; i++) tmp[(i + H2) & (N - 1)] = fr[i] * wa[i] * ramp[i];
        fft.forward(tmp.data(), Rr.data(), Ri.data());
    }
}

void Source::unitPolar()
{
    BIBBY_PROF(P_POLAR);
    frameAnalysed = true;
    const float *xr = Xr[0].data(), *xi = Xi[0].data();
    // Frequencies come from how far the phases moved since the frame phPrev is from: one hop, or in follow mode
    // several short ones (phSpan)
    const double span = phSpan > 0 ? phSpan : Ha;
    const double expect = kTwoPi * span / N;
    const double toBin = N / (kTwoPi * span);
    // Stored phases are zero after a reset, so the first frame is not special.
    float *__restrict fb = fbin.data(), *__restrict om = omega.data();
    if (keepOmega) std::memcpy(omegaKeep.data(), om, sizeof(float) * NB);
    polar(NB, xr, xi, phPrev.data(), expect, mag.data(), ph.data(), om);
    const double toOmega = kTwoPi / N;
    if (keepOmega) {
        // A few samples since phPrev move the phases by too little to tell frequencies apart: keep the last ones
        std::memcpy(om, omegaKeep.data(), sizeof(float) * NB);
        for (int k = 0; k < NB; k++) fb[k] = (float)(om[k] / toOmega);
    } else {
        for (int k = 0; k < NB; k++) {
            const float f = (float)(k + om[k] * toBin);
            fb[k] = f;
            om[k] = (float)(toOmega * f);
        }
    }
    mag[0] *= 0.5f;
    mag[NB - 1] *= 0.5f;
    fbin[0] = omega[0] = 0.f;
}

void Source::unitPeaks()
{
    BIBBY_PROF(P_PEAKS);
    nPeaks = 0;
    if (bypassPeaks) {
        for (int k = 0; k < NB; k++) {
            peaks[nPeaks++] = k;
            region[k] = k;
        }
        return;
    }
    // Below B every bin is a candidate, below n64 every candidate a peak, below n8 a candidate
    // must top the bins it is nearest to. Bins of the reference frame (172 Hz, 690 Hz, 5.5 kHz).
    const int B = kRefN / 256, n64 = kRefN / 64, n8 = kRefN / 8, top = NB - 1;
    // F_k: the bin that bin k's frequency estimate points to
    for (int k = 0; k < NB; k++) {
        int F = (int)std::floor(fbin[k] + 0.5);
        if (F < 1) F = k;
        fIdx[k] = std::min(F, N / 2 - 1);
    }
    // d_k = F_k - k. Index 0 is 1 and bins 1..B-1 are never written, so they read 0.
    auto dk = [&](int k) -> int { return k == 0 ? 1 : k < B ? 0 : fIdx[k] - k; };
    int nc = 0;
    for (int k = 1; k < top; k++) {
        bool c = false;
        if (k < B) c = true;
        else if (k < 2 * B) c = dk(k) < 1 && dk(k - 1) >= 0;
        else c = dk(k) < 1 && dk(k - 1) > 0;
        if (!c && k >= B && (prevState[k] == 2 || prevState[k] == 3)) c = true;
        if (c) cand[nc++] = k;
    }
    for (int i = 0; i < nc; i++) {
        const int k = cand[i];
        bool acc = false;
        if (k < n64) {
            acc = true;
        } else if (k < n8) {
            // span of bins closer to this candidate than to its neighbours
            int lo = i > 0 ? (cand[i - 1] + k + 1) / 2 : 1;
            int hi = i + 1 < nc ? (k + cand[i + 1]) / 2 : top;
            acc = mag[k] >= mag[lo] && mag[k] >= mag[hi];
        } else {
            acc = (i == 0 || mag[k] >= mag[cand[i - 1]]) && (i + 1 == nc || mag[k] >= mag[cand[i + 1]]);
            if (!acc && (prevState[k] == 2 || prevState[k] == 3)) acc = true;
        }
        if (acc) peaks[nPeaks++] = k;
    }
    // Nyquist is always a peak, so that the top bins have one. It is added, not put in place of the last accepted
    // peak: a lone tone is the last peak, and moved to the top bin its own bins would turn with the top bin's phase.
    if (nPeaks == 0 || peaks[nPeaks - 1] != top) peaks[nPeaks++] = top;
    // each bin takes the peak nearest to F_k (ties to the lower one). One sweep finds the
    // nearest peak for every possible F_k.
    for (int t = 0, i = 0; t < N / 2; t++) {
        while (i < nPeaks - 1 && peaks[i] < t) i++;
        nearPeak[t] = i > 0 && t - peaks[i - 1] <= peaks[i] - t ? i - 1 : i;
    }
    for (int k = 0; k < NB; k++) region[k] = nearPeak[fIdx[k]];
}

void Source::unitTrans()
{
    BIBBY_PROF(P_TRANS);
    const int B = kRefN / 256;  // bins under 172 Hz form one region
    const bool first = frameCount == 0;
    // Transient regions: one per peak, plus one shared by the bins below B.
    const int extra = nPeaks;
    for (int i = 0; i < nPeaks; i++) peakRid[i] = peaks[i] < B ? extra : i;
    for (int k = 0; k < NB; k++) rid[k] = k < B ? extra : peakRid[region[k]];
    const int nR = nPeaks + 1;
    for (int i = 0; i < nR; i++) rEnew[i] = rEold[i] = rFlux[i] = rCnum[i] = 0;

    const int L = std::min({N / (4 * Ha) + 1, histCap - 1, std::max(2, (int)std::min<int64_t>(frameCount, 1 << 20))});
    const float *old = hist[((histHead - L) % histCap + histCap) % histCap].data();
    const double invN2 = 1.0 / ((double)N * N);
    double Etot = 0, EfcAll = 0, CfcAll = 0;
    const float *xr = Xr[0].data(), *xi = Xi[0].data();
    // Neighbouring bins mostly share a region, so sums run in registers until it changes.
    int cur = rid[0];
    double sNew = 0, sNum = 0, sOld = 0, sFlux = 0;
    for (int k = 0; k < NB; k++) {
        if (rid[k] != cur) {
            rEnew[cur] += sNew;
            rCnum[cur] += sNum;
            rEold[cur] += sOld;
            rFlux[cur] += sFlux;
            sNew = sNum = sOld = sFlux = 0;
            cur = rid[k];
        }
        const double m = mag[k], mo = old[k];
        double cn = Rr[k] * xr[k] + Ri[k] * xi[k];  // Re(R conj X)
        if (k == 0 || k == NB - 1) cn *= 0.25;
        sNew += m * m;
        sNum += cn;
        sOld += mo * mo;
        const double d = m - mo;
        if (d * d * invN2 > 1e-14) sFlux += d * d;
        Etot += m * m;
        if (k >= B / 2) {
            EfcAll += m * m;
            CfcAll += cn;
        }
    }
    rEnew[cur] += sNew;
    rCnum[cur] += sNum;
    rEold[cur] += sOld;
    rFlux[cur] += sFlux;
    const double s = std::min(1.0, Ha / (N / 8.0));
    const bool wide = bypassPeaks || freeze;
    const double lo = (wide ? -0.5 : -0.2) * s, hi = (wide ? 0.5 : 0.1) * s;
    const double gl = wide ? -0.5 : (r >= 1.5 ? -0.25 : -0.225);
    // The code negates the time moment: negative means the energy sits in the newer half.
    const double fc = EfcAll > 0 ? -CfcAll / EfcAll : 0.0;
    const bool changed = r != rPrev;
    double E1 = 0, E2 = 0, E3 = 0;
    bool pending = false;
    for (int g = 0; g < nR; g++) {
        const int P = g == extra ? 0 : peaks[g];
        const int prev = prevState[P];
        const double flux = rFlux[g] * invN2 / (rEold[g] * invN2 + 1e-24);
        const double cen = rEnew[g] > 0 ? -rCnum[g] / rEnew[g] : 0.0;
        const double Eg = rEnew[g];
        rCen[g] = cen;
        int st = 0;
        if (flux <= 0.75) {
            st = 0;
        } else if (cen <= lo || fc <= gl) {
            st = first ? 2 : 1;
            E1 += Eg;
        } else if (cen < hi || prev == 1) {
            st = (flux <= 5 ? prev == 1 : prev != 2) ? 2 : 0;
            if (st == 2) {
                pending = true;
                E2 += Eg;
            }
        } else {
            if (!changed || prev != 2) {
                st = rPrev < 0.5 ? 3 : (first ? 2 : 0);
                if (st == 3) E3 += Eg;
            } else {
                st = 1;
                E1 += Eg;
            }
        }
        rState[g] = (uint8_t)st;
    }
    // onset position: the largest absolute sample of the windowed, rotated frame
    onsetD = 0;
    if (pending) {
        const float *fr = frame[0].data();
        float best = -1;
        int bj = 0;
        for (int j = 0; j < N; j++) {
            int i = (j + H2) & (N - 1);
            float a = std::fabs(fr[i] * wa[i]);
            if (a > best) {
                best = a;
                bj = j;
            }
        }
        int d = bj;
        if (d > Ha) d = d <= N - Ha ? 0 : d - N;
        onsetD = d;
    }
    // frame overrides (a tracked-edge override is left out)
    if (Etot > 0) {
        if (E2 / Etot > 0.2)
            for (int g = 0; g < nR; g++)
                if (rState[g] == 1) rState[g] = 2;
        if (E1 / Etot > 0.2 && fc < lo && E2 < E1)
            for (int g = 0; g < nR; g++)
                if (rState[g] == 2) rState[g] = 1;
        if (E3 / Etot > 0.4)
            for (int g = 0; g < nR; g++)
                if (rState[g] == 0) rState[g] = 3;
    }
    for (int k = 0; k < NB; k++) state[k] = rState[rid[k]];
#ifdef BIBBY_TRACE
    {
        double en[4] = {0, 0, 0, 0};
        for (int g = 0; g < nR; g++) en[rState[g]] += rEnew[g];
        double lo4[4] = {0, 0, 0, 0};
        for (int k = 0; k < NB && k * inRate / N < 1100; k++) lo4[state[k]] += mag[k] * mag[k];
        TRACE("frame %lld a=%.0f Ha=%d r=%.4f fc=%.3f pend=%d d=%d peaks=%d E=%.3g e0..3=%.2g/%.2g/%.2g/%.2g "
              "low0..3=%.2g/%.2g/%.2g/%.2g\n",
              (long long)frameCount, aCur, Ha, r, fc, (int)pending, onsetD, nPeaks, Etot, en[0], en[1], en[2], en[3],
              lo4[0], lo4[1], lo4[2], lo4[3]);
    }
#endif
    // push history
    std::memcpy(hist[histHead].data(), mag.data(), sizeof(float) * NB);
    histHead = (histHead + 1) % histCap;
}

void Source::unitPhase()
{
    BIBBY_PROF(P_PHASE);
    const int Hs = lastHs;
    if (freeze) {
        for (int k = 0; k < NB; k++) {
            double s = phs[k] + omega[k] * Hs;
            rotTh[k] = k < lFollow && lowLeads(k) ? lTh[2 * k] : s - ph[k];
            rotG[k] = 1.f;
        }
        rotate(NB, ph.data(), phs.data(), rotc.data(), rots.data(), mTh.data());
        return;
    }
    // Peaks advance by their measured frequency. Every other bin takes its peak's rotation,
    // which is identity phase locking, and the accumulators follow in every pass.
    float *peakTh = peakTheta.data();
    for (int i = 0; i < nPeaks; i++) {
        int P = peaks[i];
        peakTh[i] = (float)wrapPhase(phs[P] + omega[P] * Hs - ph[P]);
    }
    // State 2 re-anchors an onset found onsetD samples from the frame centre: the bin takes
    // its analysis phase plus a linear ramp that moves the onset to rprev * onsetD, and is
    // scaled by G and the window make-up (see transientParams). Resetting the phase,
    // not accumulating it, gives the right click timing and level.
    double gain2 = 1.0, rampK = 0.0;
    transientParams(gain2, rampK);
    // An onset is re-anchored only in the first pass of a frame. In the later passes of a
    // multi-pass frame the region advances like state 0, and the next frame sees prev = 0.
    if (pass > 0)
        for (int k = 0; k < NB; k++)
            if (state[k] == 2) state[k] = 0;
    for (int k = 0; k < NB; k++) {
        double th = 0.0, gain = 1.0;
        if (k < lFollow && state[k] != 2 && lowLeads(k)) {
            th = lTh[2 * k];  // state 1 here is held in unitRotOla too
        } else if (state[k] == 2) {
            th = rampK * k;
            gain = gain2;
        } else {
            // State 1 (an onset still in the newer half of the frame) keeps the locked phase
            // here. Its magnitude is replaced by the held one in unitRotOla.
            th = peakTh[region[k]];
        }
        rotTh[k] = th;
        rotG[k] = (float)gain;
    }
    rotate(NB, ph.data(), phs.data(), rotc.data(), rots.data(), mTh.data());
}

void Source::unitRot(int c)
{
    BIBBY_PROF(P_ROT);
    const float *xr = Xr[c].data(), *xi = Xi[c].data();
    float *yr = yBufR.data(), *yi = yBufI.data();
    // A state 1 bin plays the magnitude it had before the onset (held from its last state 0
    // or 3 frame, not refreshed right after state 2). After silence that is 0, so a click
    // gets no pre-echo, while a note that was already sounding carries on.
    const bool hold = !noStretch() && !freeze;
    float *hm = held[c].data();
    for (int k = 1; k < NB - 1; k++) {
        float a = xr[k], b = xi[k];
        yr[k] = a * rotc[k] - b * rots[k];
        yi[k] = a * rots[k] + b * rotc[k];
        if (!hold) continue;
        float m = std::sqrt(a * a + b * b);
        if (state[k] == 1) {
            float f = m > 1e-30f ? hm[k] / m : 0.f;
            yr[k] *= f;
            yi[k] *= f;
        } else if (state[k] != 2 && prevState[k] != 2) {
            hm[k] = m;
        }
    }
    // DC and Nyquist are rebuilt as real values
    yr[0] = xr[0];
    yi[0] = 0;
    yr[NB - 1] = xr[NB - 1];
    yi[NB - 1] = 0;
    for (int k = cutBin + 1; k < NB; k++) yr[k] = yi[k] = 0.f;
    if (bandOn)
        for (int k = bandBin; k < NB; k++)
            if (hbMask[k]) yr[k] = yi[k] = 0.f;
    {
        BIBBY_PROF(P_ROTFFT);
        fft.inverse(yr, yi, tOut.data());
    }
    float *o = ola[c].data();
    int64_t start = sCur - H2;
    for (int i = 0; i < N; i++) {
        float x = tOut[(i + H2) & (N - 1)] * ws[i];
        o[(start + i) & olaMask] += x;
    }
    if (c == 0) {
        for (int i = 0; i < N; i++) olaW[(start + i) & olaMask] += prod[i];
    }
}

void Source::unitRotOla(int c)
{
    if (bandOn) grainsChannel(c);
    unitRot(c);
    bandOla(c);
    lowSynth(c);
}

void Source::runUnit()
{
#ifdef BIBBY_PROFILE
    const int idx = unitIndex();
    const int64_t t0 = Profile::now();
    runUnitBody();
    const double ns = (double)(Profile::now() - t0);
    prof.unitCount[idx]++;
    prof.unitNs[idx] += ns;
    prof.unitMax[idx] = std::max(prof.unitMax[idx], ns);
#else
    runUnitBody();
#endif
}

void Source::runUnitBody()
{
    if (resyncPending) {
        doResync();
        return;
    }
    if (!primed) {
        prime();
        return;
    }
    switch (unit) {
    // Units that would cost next to nothing run on in the same unit, so the credit, which counts units, stays a
    // fair measure of the work: begin with the first slice of its pull, phase with the band setup when crisp
    // highs are off, a rotation with its grain band when the frame has no grains. The order is unchanged.
    case U_BEGIN:
        unitBegin();
        if (unit == U_PULL && pullStep()) unitBeginPulled();
        break;
    case U_PULL:
        if (pullStep()) unitBeginPulled();
        break;
    case U_PLACE:
        followPlace();
        if (unit == U_PULL && pullStep()) unitBeginPulled();
        break;
    case U_ANA:
        unitAna(unitCh);
        if (++unitCh >= C) {
            unitCh = 0;
            unit = U_POLAR;
        }
        break;
    case U_POLAR:
        unitPolar();
        lowPolar();
        unit = U_PEAKS;
        break;
    case U_PEAKS:
        unitPeaks();
        unit = U_TRANS;
        break;
    case U_TRANS:
        unitTrans();
        lowPeaks();
        kickFrame();
        unit = U_PHASE;
        break;
    case U_PHASE:
        lowPhase();
        unitPhase();
        lowRotations();
        unit = U_BAND;
        if (crisp <= 0) {
            bandPrepare();
            bandMask();
            unit = U_ROT;
            unitCh = 0;
        }
        break;
    case U_BAND:
        bandPrepare();
        bandMask();
        unit = U_ROT;
        unitCh = 0;
        break;
    case U_ROT:
        rotStep = rotStepNow();
        if (rotStep == 0) {
            grainsChannel(unitCh);
            rotStep = 1;
        } else if (rotStep == 1) {
            unitRot(unitCh);
            rotStep = 2;
            if (!bandOn) {
                bandOla(unitCh);
                rotStep = 3;
            }
        } else if (rotStep == 2) {
            bandOla(unitCh);
            rotStep = 3;
        } else {
            lowSynth(unitCh);
            rotStep = 0;
            if (++unitCh >= C) finishPass();
        }
        break;
    default: unit = U_BEGIN;
    }
}

void Source::finishPass()
{
    unitCh = 0;
    rotStep = 0;
    unit = U_BEGIN;
    if (frameAnalysed) {
        // end of analysis for this frame (also when freeze arrived mid-hop). A frame that kept the frequencies keeps
        // phPrev too, so that the next one measures over both hops.
        if (!keepOmega) {
            std::memcpy(phPrev.data(), ph.data(), sizeof(float) * NB);
            std::memcpy(lPhPrev.data(), lPh.data(), sizeof(float) * lNB);
            lMcPrev = lMc;
            phSpan = 0;
        }
        std::memcpy(prevState.data(), state.data(), NB);
        frameCount++;
        frameAnalysed = false;
    }
    if (freeze) {
        pass = 0;
        return;
    }
    pass++;
    if (pass >= passes) pass = 0;
}

void Source::doResync()
{
    BIBBY_PROF(P_PRIME);
    resyncPending = false;
    resyncs++;
    resyncsThisCall++;
    // A restart the engine chose (direction change, drift) always fades, at least N/16:
    // the old and new streams agree on position but not on phase.
    captureTail(std::max(xfade, N / 16));
    // keep E and oNow: the stream continues from where the output should be
    primed = false;
    prime();
}

double Source::process(float **out, int n)
{
    BIBBY_PROF(P_CALL);
    int done = 0;
    if (n <= 0) return E;
    resyncsThisCall = 0;
    while (done < n) {
        // Follow mode places frames for the chunk ahead, so a short chunk keeps the delay it adds short
        int m = std::min(follow() ? kFollowChunk : kChunk, n - done);
        // Read back as far as the FIFO keeps: past that, the stream restarts the way it is heard
        if (primed && rdir < 0 && !resyncPending && !canReadBack(m)) resyncPending = true;
        if (!primed || resyncPending) runUnit();
        // vocoder samples needed for m outputs. Reading back needs none ahead of the read point.
        auto needEnd = [&]() {
            double last = resPos + (rdir > 0 ? (m - 1) * q : 0.0);
            return (int64_t)std::floor(last) + resHalf + 2;
        };
        int guard = 0;
        bool stalled = false;
        while (emitted < needEnd() || resyncPending || !primed) {
            runUnit();
            if (++guard > 1000000) {  // cannot happen, keeps a bug from hanging audio
                stalled = true;
                stalls++;
                break;
            }
        }
        // spread the remaining work: spend credit earned by consumed output,
        // staying at most two hops ahead.
        credit += m * q * unitsPerHop() / std::max(1.0, hsNom);
        if (credit > 3.0 * unitsPerHop()) credit = 3.0 * unitsPerHop();
        const int64_t room = fifoMask + 1 - N - kChunk * (int64_t)kMaxQ;
        // Follow mode places a frame, which fixes where it reads, only a share of a hop before its output is needed
        while (rdir > 0 && credit >= 1 && emitted < needEnd() + (int64_t)(2 * hsNom) + resHalf && !resyncPending &&
               emitted - (int64_t)std::floor(resPos) < room &&
               !(unit == U_PLACE && emitted - needEnd() > (int64_t)(kFollowEarly * N / 8))) {
            runUnit();
            credit -= 1;
        }
        render(out, done, m);
        if (stalled)  // the FIFO was not filled: silence instead of stale samples
            for (int c = 0; c < C; c++) std::fill(out[c] + done, out[c] + done + m, 0.f);
        done += m;
        oNow += m;
        if (!freeze || follow()) E = eBase + (follow() ? eDir : dir * rdir) * v * (double)(oNow - oBase);
    }
    return E;
}

}  // namespace bibby
