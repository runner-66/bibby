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

// Bibby: phase-vocoder time stretcher.
//
// Layout of one stream:
//
//   fill() -> channel transform -> analysis frame buffer
//          -> FFT, polar, peaks, transient states, phase synthesis
//          -> IFFT, overlap-add -> inverse channel transform -> vocoder FIFO
//          -> resampler by pitch * inRate/outRate -> host output
//
// Design points:
//   * Position control runs once per frame, from where its output lands, so output does not
//     depend on host block size. By default (follow mode) a frame reads where the position
//     was one latency before it is heard, from the position's recorded path, as late as it
//     can, so nothing is guessed: stops and turns land exactly, a latency late. Without
//     it (bibby_set_follow 0, and always with the pitch lock off) a frame aims where the
//     position will be when it is heard, and the factor glides out the error.
//     Errors exclude the N/2 pre-roll, so any driftTol works at every rate.
//   * The synthesis hop is floor(Ha*r) with the fraction carried forward, and phases advance
//     by the real hop, so there is no flat pitch error.
//   * Hysteresis on every geometry boundary, including the 6.0 multi-pass switch.
//   * Extra multi-pass rounds do not repeat onset resets, so there is no pre-echo.
//   * Output timing is exact from the first sample.
//
// Source files (one Source class, its methods grouped by stage):
//   source.h     the class: state and declarations, per-sample helpers
//   engine.cpp   configuration, geometry and windows, analysis and synthesis units, scheduler
//   frontend.cpp formant warp and the high-passed copy, ahead of the engine
//   grains.cpp   crisp highs
//   lowband.cpp  the low band's vocoder and the kick lock
//   resampler.cpp sinc resampler and the crossfade tail
//   api.cpp      the C API
//   dsp.h        per-bin math, the sinc table, dot products
//   arena.h      the one-block memory and the buffers carved from it
//
// Nothing allocates after init().

#pragma once

#include "bibby.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>

#include "arena.h"
#include "dsp.h"
#include "fft.h"

#ifdef BIBBY_PROFILE
#include <chrono>
#endif

#ifdef BIBBY_TRACE
#include <cstdio>
#define TRACE(...) std::fprintf(stderr, __VA_ARGS__)
#else
#define TRACE(...) ((void)0)
#endif

namespace bibby {

// Time per stage, for measuring on devices. Builds with BIBBY_PROFILE count the time between a scope's start and
// end into its slot, minus the scopes nested inside it. Other builds compile the scopes out.
enum ProfSlot {
    P_CALL,    // the rest of bibby_process: scheduling, position control
    P_BEGIN,   // unitBegin without what follows
    P_FRONT,   // front end: formant stage and the high-passed copy
    P_EMIT,    // overlap-add to FIFO, channel transform back
    P_ANA,     // analysis FFTs
    P_POLAR,   // magnitudes, phases, frequencies
    P_PEAKS,   // peak picking
    P_TRANS,   // transient states
    P_PHASE,   // phase synthesis and rotation
    P_BAND,    // crisp highs
    P_ROT,     // rotation of every channel, inverse FFT, overlap-add
    P_LOW,     // low band and kick lock
    P_RENDER,  // resampler and crossfade
    P_PRIME,   // prime and resync
    // Parts of crisp highs and of the rotation, timed apart (each is nested in P_BAND or P_ROT, which keep the rest)
    P_MARKS,    // pitch mark placement
    P_GRAINS,   // grain FIR
    P_BANDOLA,  // masked grain band: forward FFT, mask, inverse FFT, overlap-add
    P_ROTFFT,   // the inverse FFT of the rotation
    P_FEFFT,    // the front end's FFTs (formant stage and high-passed copy)
    P_FEENV,    // the formant envelope and warp
    P_SLOTS
};

#ifdef BIBBY_PROFILE
struct Profile {
    double ns[P_SLOTS] = {};
    // Time per scheduler unit (see Source::unitIndex): count, total and slowest, in ns
    static constexpr int kUnits = 14;
    int64_t unitCount[kUnits] = {};
    double unitNs[kUnits] = {}, unitMax[kUnits] = {};
    int cur = P_CALL, depth = 0;
    int64_t t = 0;
    static int64_t now()
    {
        return (int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
};
struct ProfScope {
    Profile &p;
    int prev;
    ProfScope(Profile &pr, int slot) : p(pr), prev(pr.cur)
    {
        const int64_t t = Profile::now();
        if (p.depth++ > 0) p.ns[p.cur] += (double)(t - p.t);
        p.cur = slot;
        p.t = t;
    }
    ~ProfScope()
    {
        const int64_t t = Profile::now();
        p.ns[p.cur] += (double)(t - p.t);
        p.cur = prev;
        p.t = t;
        p.depth--;
    }
    ProfScope(const ProfScope &) = delete;
    ProfScope &operator=(const ProfScope &) = delete;
};
#define BIBBY_PROF_NAME2(a, b) a##b
#define BIBBY_PROF_NAME(a, b) BIBBY_PROF_NAME2(a, b)
#define BIBBY_PROF(slot) ProfScope BIBBY_PROF_NAME(profScope_, __LINE__)(prof, slot)
#else
#define BIBBY_PROF(slot) ((void)0)
#endif

struct Source {
#ifdef BIBBY_PROFILE
    Profile prof;
#endif
    // ---- tuning constants ----
    // Frequencies are in Hz and hold at every rate. The low band's are fractions of its own rate
    // (in_rate / lD) or FFT (lM bins), which is the same band at every rate up to the steps of
    // fftSizeFor. The Hz in the comments are for 44.1 kHz.
    // Spectral limits of the main path are counts of bins of the frame the engine was tuned on,
    // 4096 points at 44.1 and 48 kHz. N grows with the rate, so a bin is about 11 Hz at every
    // common rate and a fixed count is the same band at 22.05 kHz as at 384 kHz. As fractions
    // of N they grew with the rate: the low rule of unitPeaks reached 1.5 kHz at 384 kHz.
    static constexpr int kRefN = 4096;
    static constexpr int kRefTop = kRefN / 2;       // the reference Nyquist bin, 22.05 or 24 kHz
    static constexpr double kGrainFromHz = 1500.0;  // grains start here at full crisp, up to 2x stretch
    static constexpr double kLifter44k = 128.0;  // front end: cepstral lifter length at 44.1 kHz, scaled with the rate
    static constexpr double kLowCut = 0.236;     // low band lowpass, fraction of the low rate (1.3 kHz)
    static constexpr double kLowBeta = 7.31;     // its Kaiser beta, 75 dB
    static constexpr double kLowMirror =
        0.145;  // onset decisions from the main path above this, fraction of lM (800 Hz)
    static constexpr double kLowFollow = 0.29;     // main bins below this * lM / 2 take the low path's phase (1.6 kHz)
    static constexpr double kKickBelowHz = 120.0;  // a kick has most of its onset energy below this
    static constexpr double kDenseHz = 100.0;      // low band: harmonics closer than this keep the long window
    // Position control: the drift falls off with this time constant, in frames of output (N samples), and a hop
    // closes at most this share of it
    static constexpr double kGlideTau = 0.5;
    static constexpr double kGlideMax = 0.5;
    static constexpr double kFollowShare = 0.5;   // follow mode: share of a frame's error the next frame closes
    static constexpr double kFollowStill = 1e-6;  // follow mode: input per vocoder sample under which the path is held
    static constexpr double kFollowEarly =
        0.25;                                // follow mode: a frame is placed up to this share of N/8 before it is due
    static constexpr int kFollowChunk = 64;  // follow mode: output frames per inner render step
    // ---- configuration ----
    bibby_fill_fn fill = nullptr;
    void *user = nullptr;
    int C = 0, N = 0, NB = 0, H2 = 0;
    double inRate = 0, outRate = 0, rateRatio = 1;
    float minFactor = 0.1f;
    int driftTol = 11050;
    int xfade = 0;

    // ---- parameters ----
    double timeRatio = 1, pitch = 1;
    double v = 1;  // input samples per output sample, magnitude
    double q = 1;  // vocoder samples per output sample
    int dir = 1;   // +1 forward, -1 reverse: the direction the stream reads the input
    // +1: the resampler reads the FIFO forward. -1: it reads back over output already made, which is the stream
    // turned round without a restart, as a record plays backwards. The direction heard is dir * rdir.
    int rdir = 1;
    bool freeze = false;

    // ---- stream state ----
    bool primed = false;
    bool resyncPending = false;
    double E = 0;      // expected input position (signed coordinate)
    double eBase = 0;  // E = eBase + dir * v * (oNow - oBase) while v is unchanged
    int64_t oBase = 0;
    int64_t oNow = 0;        // output frames since seek
    int64_t readPos = 0;     // next input sample to pull
    int64_t frameCount = 0;  // analysis frames since (re)prime
    double aCur = 0;         // input position of the current (virtual) frame centre
    int64_t sCur = 0;        // vocoder index of the current frame centre
    double hsAcc = 0;        // fractional synthesis hop accumulator
    int64_t emitted = 0;     // vocoder samples moved from OLA to FIFO
    double resPos = 0;       // resampler read position, vocoder index
    int64_t histStart = 0;   // vocoder index this stream's output starts at: reading back stops there
    double credit = 0;       // scheduler credit, in units
    // Where in its hop this engine's work starts after a prime, as a share of the hop. Engines with the same
    // settings (stems of one track) otherwise run their large units in the same call.
    double creditStart = 0;
    int resyncsThisCall = 0;

    // geometry
    int Ha = 0, passes = 1, pass = 0;
    double r = 1, rPrev = 1, rFrame = 1;
    int winPow = 0;
    bool winCompress = false;
    bool winValid = false;
    double hsNom = 1;
    double olaGain = 1;
    int lastHs = 0;
    // Where each recent frame sits: its vocoder index and input position. The output between two frames is the
    // input between them, so this maps the resampler's read point to the input position being heard.
    static constexpr int kMap = 1024;
    int64_t mapS[kMap] = {};
    double mapA[kMap] = {};
    int mapHead = 0, mapCount = 0;
    void mapPush()
    {
        mapHead = (mapHead + 1) & (kMap - 1);
        mapS[mapHead] = sCur;
        mapA[mapHead] = aCur;
        mapCount = std::min(mapCount + 1, kMap);
    }
    // Input position of the output at vocoder index s
    double inputAt(double s) const;

    // ---- follow mode (bibby_set_follow) ----
    // The output follows the position's path one latency (N/2 at the vocoder, latency() output samples) late,
    // instead of running ahead to meet it. Every frame is put where the position was one latency before the frame
    // is heard, which is read back from the path below, so a change of speed is never guessed at. The stream holds
    // only once it is where the position stopped, and turns by reading the input the other way, both in the frame
    // overlap, with no restart and no crossfade.
    bool followOn = true;      // asked for by the host (bibby_set_follow)
    bool followLocked = true;  // bibby_set_deck: pitch lock on. A record (lock off) already follows exactly.
    bool follow() const { return followOn && followLocked; }
    void setFollow(bool on, bool locked);
    void setFollowLocked(bool locked)
    {
        if (locked != followLocked) setFollow(followOn, locked);
    }
    int eDir = 1;              // the way the position moves, last set while not held
    bool warmPending = false;  // primed frozen: the warm-up hop of unitBegin has not run yet
    // The position's path: (output frame, position, signed speed from there on), a point at every change of speed
    static constexpr int kPath = 1024;
    struct PathPoint {
        int64_t o = 0;
        double e = 0, sv = 0;
    };
    PathPoint path[kPath];
    int pathHead = 0, pathCount = 0;
    void pathPush(int64_t o, double e, double sv)
    {
        if (pathCount > 0 && path[pathHead].o == o) {
            path[pathHead] = {o, e, sv};
            return;
        }
        pathHead = (pathHead + 1) & (kPath - 1);
        path[pathHead] = {o, e, sv};
        pathCount = std::min(pathCount + 1, kPath);
    }
    double signedSpeed() const { return timeRatio == 0.0 ? 0.0 : eDir * v; }
    // The position at output frame t (fractional, since the seek), from the path: before it, as if it had moved at
    // its first speed, after it at the speed now
    double pathAt(double t) const;
    int pathSegment(double t) const;  // the point whose straight piece holds output frame t (pathCount > 0)
    void shiftPath(double by);        // moves the position and its whole path along the track
    // Follow mode places a frame at most this many vocoder samples before its output is needed (see process): the
    // part of the delay beyond N/2 that keeps it from ever guessing where the path goes
    double followGuard() const { return kFollowEarly * N / 8 + (kFollowChunk - 1) * q + resHalf + 2; }
    // Where follow mode wants the input at vocoder index s: the position its delay before s is heard
    double followTime(double s) const { return (double)oNow + (s - resPos - H2 - followGuard()) / q; }
    double followTarget(double s) const { return pathAt(followTime(s)); }
    // Follow mode's unitBegin: when the next frame (or the next pass of this one) is heard
    void followBegin();
    // Unit U_PLACE, as late as kFollowEarly allows: where that frame reads (on, held, or turned), then its pull
    void followPlace();
    void placeAt(int ha);  // the frame reads `ha` on from the last one, or holds (ha < 1)
    void placeFinish();    // the rest of followPlace, once the hop's input is in pullBuf
    bool placing = false;  // the pull under way is followPlace's
    int geoHa = 0,
        geoPasses = 1;  // follow mode's geometry for the path's speed (chooseGeometry), kept for its hysteresis
    double geometryMaxFactor(int ha, int k) const;  // the largest factor chooseGeometry gives hop ha and k passes
    double followHa = 0;                            // the input that geometry takes per frame (all its passes)
    double followW = 0;      // the path's input per vocoder sample at the last hop that moved, times the passes
    bool keepOmega = false;  // too little input since phPrev's frame to measure frequencies by: keep the last ones
    double phSpan = 0;       // follow mode: input samples since the frame phPrev is from, this frame's hop included
    // Turn the stream round in place: the input is read the other way from aNew on, and the frame overlap-adds onto
    // the old stream's last ones
    void spliceTurn(double aNew);
    void resetAnalysis();  // forgets what earlier frames measured: for prime and spliceTurn

    bool frameAnalysed = false;  // the current (virtual) frame ran polar analysis
    bool bypassPeaks = false;

    // scheduler
    enum Unit { U_BEGIN, U_ANA, U_POLAR, U_PEAKS, U_TRANS, U_PHASE, U_BAND, U_ROT, U_PULL, U_PLACE };
    Unit unit = U_BEGIN;
    int unitCh = 0;
    int rotStep = 0;  // within U_ROT, for channel unitCh: 0 grains, 1 rotate and overlap-add, 2 grain band, 3 low band

    // ---- buffers ----
    RealFFT fft;
    Vec<float> ramp;
    // The analysis and synthesis windows come in four shapes: power 3 or 4, compression window off
    // or on. All four are built in init, so a change of shape on the audio thread only switches
    // views. wa, ws, prod and cumWa (main path) and lWa .. lWpT (low path) view the current set.
    struct WinSet {
        Vec<float> wa, ws, prod, cumWa;  // [N], [N], [N], [H2 + 1]
        double sumProd = 1, winSum2 = 1;
        Vec<float> lWa, lWa2;          // [lM]
        Vec<float> lWsT, lWsLT, lWpT;  // [lD][2*lS+1]
    };
    WinSet winSets[2][2];  // [power - 3][compression]
    Row<const float> wa{}, ws{}, prod{}, cumWa{};
    Vec2<float> frame;     // [C][N] sliding analysis input (transformed)
    Vec2<float> Xr, Xi;    // [C][NB] spectra
    Vec2<float> held;      // [C][NB] magnitude a state 1 bin plays (last state 0 or 3 |X|)
    Vec<float> Rr, Ri;     // ramp spectrum (channel 0)
    Vec<float> tmp, tmp2;  // [N]
    Vec<float> mag, ph, phPrev, fbin, omega, phs;
    Vec<float> omegaKeep;      // unitPolar: the frequencies kept over a hop too short to measure them (follow mode)
    Vec<float> rotc, rots;     // per-bin rotation (with gain)
    Vec<double> rotTh;         // per-bin rotation angle, before rotate()
    Vec<float> rotG, rotBase;  // its gain, and the phase it adds to
    Vec<float> peakTheta;      // per-peak phase rotation (indexed by peak number)
    Vec2<float> hist;          // magnitude history ring (channel 0)
    int histCap = 0, histHead = 0, histCount = 0;
    Vec<uint8_t> state, prevState;
    Vec<int> peaks, region;
    Vec<double> rEnew, rEold, rFlux, rCnum;
    Vec<uint8_t> rState;
    int nPeaks = 0;
    // ---- front end: short-FFT stage ahead of the engine ----
    // Corrects the formants and makes the high-passed copy for the grain path. With the formant
    // factor at 1 and the grain path off it only passes the input through.
    double formantF = 1.0;  // formant argument, the envelope moves by 1/f
    int feM = 0, feH = 0, feK = 0;
    RealFFT feFft;
    RealFFT feFftS;                         // feM / 2 points, for dct1
    Vec<float> feDSin, feDCos, feDy, feDT;  // dct1: tables, folded input, the cepstrum

    Vec<float> feWin, feLift;
    int feLiftK = 0;  // the lifter length feLift holds now
    Vec<int> fePk;    // scratch: spacings of the strong peaks of a frame
    Vec2<float> feBuf, feAcc, feFifo, feIn;
    Vec<float> feT, feT2, feXr, feXi, feA, feS, feEnv, feCr, feCi;
    int64_t feMask = 0, feWr = 0, feRd = 0, fePos = 0;
    int feFrames = 0;
    bool feValid = false;
    // The front end hop and the pull that wraps it run in slices (feIngestStep, pullStep). Where they are:
    int feStage = 0, feCh = 0;  // feIngestStep: 0 start, 1 channels, 2 end
    bool feWarpOn = false;      // formant stage on for this hop
    double feFormant = 1.0;     // formant argument for this hop
    int pullStage = 0, pullCount = 0;
    int64_t pullPos = 0, pullMEnd = 0;
    int64_t feIter = 0, feEnvCalls = 0;
    int64_t feOrigin = 0;  // input position of front-end sample 0

    // ---- grain path for the highs ----
    // All positions below are either front-end sample numbers (input time line) or vocoder
    // indices (output time line).
    static constexpr int kMarks = 1024;  // ring of grain marks, spans far more than the FIFO
    static constexpr int kFade = 4096;   // steps of the sin^3 fade table
    double crisp = 0;                    // host amount, 0 = off, 1 = the full crossover
    bool bandOn = false;                 // the current frame takes highs from the grains
    bool bandWas = false;                // the previous frame did
    bool hpOn = false;                   // the high-passed copy is being made
    int64_t hpFrom = 0;                  // first valid sample of the high-passed copy
    int hpCut = 0, hpRamp = 0;           // high-pass edge, bins of the short FFT
    int bandBin = 0;                     // crossover in use, bins of the vocoder FFT
    int bandBinRatio = 0;                // the crossover the tempo asks for
    int gL = 0;                          // mark analysis length, N/8
    double gLag = 0;                     // lag found for the last mark, to a fraction of a sample
    int64_t mCount = 0;                  // marks placed since the last restart
    Vec<double> marks;                   // front-end sample positions, fractional
    Vec2<float> hpAcc, hpFifo;           // hpFifo is channel-transformed
    Vec<float> hpMono;                   // plain channel sum, what the marks are placed on
    RealFFT gFft;
    Vec<float> gA, gB, gAr, gAi, gBr, gBi, gFade;
    static constexpr int kGrainTile = 64;  // grain outputs per tile in makeGrains
    Vec<float> gXs;                        // the source span of one tile
    // The grains of one frame, listed once and then filtered for each channel
    struct Grain {
        int64_t t0 = 0, t1 = 0, t2 = 0, di = 0;  // output range (fade-in to t1, body to t2) and whole-sample delay
        double S = 0, len = 0, a = 0;            // start, length, fade-in length
        float w[kTaps] = {};                     // the taps for the grain's fractional delay
    };
    static constexpr int kMaxGrains = 80;  // a hop of N/2 at the shortest grain, N/128, is 64
    Vec<Grain> grains;
    int nGrains = 0;
    Vec2<float> gOut;    // [C][2N] stretched highs on the vocoder time line
    double gW = 0;       // vocoder position of the next grain's mark, fractional
    double gFadeIn = 0;  // its fade-in length
    // G2: how far the read point is jittered between the marks either side of it. 0 always
    // takes the nearer mark, which repeats in a fixed pattern you can hear as a buzz on noise.
    static constexpr double gJit = 0.5;
    uint32_t gRng = 1;
    Vec2<float> hbOla;      // [C][2N] grain band after masking
    Vec<float> hbW;         // [2N] accumulated taper, for normalization
    Vec<float> bandWin[2];  // [N] sine taper over 2P samples, for two recent P
    int bandWinP[2] = {0, 0};
    int bandWinNext = 0;
    Vec<double> rCen;     // energy centroid per transient region
    Vec<uint8_t> hbMask;  // per bin: 1 takes the grains

    // ---- low band: the bass on a frame twice as long  ----
    // The input is split in the time domain: x = low + (x - low), low = I(Dec(x)). The main
    // vocoder takes x - low, this path takes Dec(x) at 1/lD of the rate with a frame of 2N input
    // samples, and the output adds I(this path's output) back. Both paths share the frame centres
    // and hops, so they stay together, and at 1.0x both return their input, so the sum is exact.
    static constexpr int kDecRing = 4096;       // decimated input, low-rate samples
    static constexpr int kLowRing = 2048;       // low-rate output
    static constexpr int kMaxLT = 20 * 64 + 1;  // the largest filter: N / 512 = 64 at 384 kHz
    int lD = 1, lT = 1, lHalf = 0, lP = 8;      // decimation, filter taps, (taps-1)/2, polyphase taps
    int lDSh = 0;                               // log2(lD): N is a power of two, so lD is too
    int lM = 0, lNB = 0, lS = 0;                // FFT size, bins, synthesis half length (low-rate samples)
    Vec<float> lH;                              // [lT] lowpass prototype, unit gain at DC
    Vec<float> lG;                              // [lD][lP] polyphase interpolation taps, reversed
    Vec2<float> lDec;                           // [C][kDecRing] Dec(x), untransformed channels
    int64_t lDecNext = 0;                       // next low-rate input sample to compute
    RealFFT lFft;
    Row<const float> lWa{};  // [lM] analysis window
    Vec2<float> lFrame, lXr, lXi;
    Vec<float> lMag, lPh, lPhPrev, lOmega, lOmegaKeep, lPhs, lRotc, lRots, lPeakTh, lOut;
    static constexpr int64_t kNoFrame = INT64_MIN;
    int64_t lMc = 0, lMcPrev = kNoFrame;  // low-rate centres of the frame analysed last and of lPhPrev's
    Vec<float> lYr, lYi;
    Vec<float> lTh;  // [lNB] this path's own rotation per bin
    // onset decisions below lMirror, the main path's rules on this path's frames
    Vec<float> mTh;  // [NB] the main path's rotation, for the low path above lMirror
    // Short window: bins whose harmonics are far apart (a voice) are analysed with a window as
    // short as the main path's. Only dense harmonics (a bass note's overtones) keep the long one.
    // Both parts are synthesised so that analysis times synthesis window is the same shape, the
    // short window's, so one normalisation serves both and a bin can change part at any frame.
    Vec<uint8_t> lSparse;  // [lNB] this frame, bin j takes the short window
    bool lAnySparse = false;
    Row<const float> lWa2{}, lWsLT{};  // short analysis window, and the long part's synthesis table
    Vec2<float> lFrame2, lXr2, lXi2;   // short frame and spectrum
    Vec2<float> lXmr, lXmi;            // per bin the chosen spectrum
    Vec<float> lYr2, lYi2;
    Row<const float> lWsT{}, lWpT{};  // [lD][2*lS+1] synthesis window and analysis * synthesis, per output fraction
    // Kick lock: around a low-band onset the bins that carry it (K2: they rise 6 dB) read the
    // input time-locked to the onset, so the attack plays exactly as recorded, with nothing
    // muted and nothing smeared ahead of it. Afterwards they glide back to the frame's position.
    static constexpr int kBlk = 16, kHistB = 12, kQ = 4;
    static constexpr double kLockS = 0.03;  // seconds held time-locked after the onset
    static constexpr double kGlide = 0.6;   // then the way back, in analysis hops per frame
    static constexpr double kThr =
        1.5;  // onset: block energy over the recent maximum. 2 missed 808 notes starting over the last one
    static constexpr float kGate = 2.f;  // K2: bins locked when they rise this much (6 dB)
    int kPhase = 0;                      // 0 off, 1 locked to the onset, 2 gliding back
    double kO = 0, kOO = 0;              // onset (front-end sample) and where it plays (vocoder index)
    double kDelta = 0, kDeltaPrev = 0;   // the locked bins read this far from the frame centre
    double kQueue[kQ] = {};              // onsets found, not locked yet (front-end samples)
    int kQn = 0, kChk = 0;               // queued, and how many of them passed kickMask
    int64_t kScan = 0;                   // next low-rate block to look at
    double kLast = -1e18, kPeakE = 0;
    float kE[kHistB] = {};
    int kEi = 0;
    Vec<uint8_t> kMask;
    Vec2<float> lHeld;       // [C][lNB] state 1 magnitude, as held (main path)
    Vec<uint8_t> lHoldMode;  // per low bin: 0 leave, 1 play held, 2 refresh held
    Vec2<float> kXr, kXi;
    Vec<float> kPh, kPhPrev, kOmega, kB, kA;
    int lMirror = 0;  // bins of this path from here take the main path's onset decisions
    int lFollow = 0;  // main bins below this take this path's rotation
    Vec<int> lPeaks, lRegion;
    int lNPeaks = 0;
    Vec2<float> lOla, lFin;  // [C][kLowRing] pending and finished low-rate output
    Vec<float> lOlaW;
    int64_t lFinNext = 0;  // low-rate output positions below this are finished

    int onsetD = 0;  // onset position of the frame, samples from the centre
    Vec<int> fIdx, cand, rid, peakRid;
    Vec<int> nearPeak;  // [N/2] index of the peak nearest to each bin
    double winSum2 = 1;
    int cutBin = 0;  // bins above this are dropped before pitch-up

    Vec<float> yBufR, yBufI, tOut;  // synthesis spectrum and IFFT output
    Vec2<float> ola;                // [C][2N]
    Vec<float> olaW;                // [2N] accumulated window product, for normalization
    int olaMask = 0;

    Vec2<float> fifo;  // [C][F]
    int64_t fifoMask = 0;
    Vec2<float> pullBuf;  // [C][N]
    Vec<float *> pullPtr;
    Vec<float> chTmp;  // [C]

    // resampler
    static constexpr int resHalf = kTaps / 2;  // samples read ahead of the play position
    // Output kept in the FIFO behind the read point, so a turn reads back over it (rdir)
    static constexpr double kHistorySeconds = 0.25;
    // The oldest vocoder sample still in the FIFO from this stream
    int64_t oldestKept() const { return std::max(histStart, emitted - fifoMask); }
    // Whether reading back can go on for `m` more output samples and still leave a crossfade's worth behind
    bool canReadBack(int m) const
    {
        const double need = (m + std::max(xfade, N / 16)) * q + resHalf + 8;
        return std::floor(resPos) - need >= (double)oldestKept();
    }
    const SincTable *sinc = nullptr;

    // crossfade tail
    Vec2<float> tail, tail2;
    int tailCap = 0;
    int tailLen = 0;
    double tailPos = 0, tailQ = 1;
    int tailLeft = 0, tailTotal = 0;

    // stats
    int64_t pulls = 0, resyncs = 0, stalls = 0, turns = 0;

    // ===================================================================================
    bool init(bibby_fill_fn f, void *u, int channels, double inR, double outR, float minF, int dTol, int xf,
              int fftN = 0);

    // ===================================================================================
    void setRatios(double tr, double p, double formant = 1.0);

    void seek(double pos, bool crossfade = true);

    // Copy what the old stream would have played next, for a crossfade into the new one.
    void captureTail(int fade);

    // ===================================================================================
    // Channel transform
    void forwardTransform(float *x) const;

    void inverseTransform(float *y) const;

    // ===================================================================================
    // Geometry
    static int hopIndex(double r);

    struct Geometry {
        int ha = 0, passes = 1;  // input hop per frame, and output hops (passes) per frame
    };
    // The geometry for factor rNew, with hysteresis around prev (prev.ha 0: none)
    Geometry geometryFor(double rNew, Geometry prev) const;
    void chooseGeometry(double rNew);  // geometryFor from Ha and passes, into them

    void updateWindows(double rw, bool frozen);

    // One set of windows, in init. Main path: analysis power p (Hamming-like), synthesis the same
    // or the compression window. Low path: the same shapes on its frame (see the low band below).
    void buildWindows(WinSet &w, int p, bool comp);
    double sumProd = 1;

    // ===================================================================================
    // ---- front end ----
    // One frame of M = N/4 samples every H = N/8 input samples, sine window on both sides. With
    // the formant factor at 1 the two windows multiply to sin^2, which overlap-adds back to the
    // input exactly. Otherwise each frame's spectrum goes through the envelope warp of 9.2.
    // Output sample j is input sample j, available once the input up to j + H has been read.
    void feStart(int64_t pos);

    // True envelope of the frame spectrum: iterate cepstral smoothing of the log
    // magnitude, keeping the larger of curve and smoothed curve, until the spectrum no longer
    // rises more than 1.0 (natural log) above the smoothed curve.
    // Cepstral lifter of length K, a cos^2 taper
    void setLifter(int K);

    // Lifter length for this frame. True-envelope estimation wants an order of about
    // fs / (2 F0) (Roebel and Rodet), M / (2 d) for peaks d bins apart. The fixed feK fits
    // harmonics up to about 170 Hz apart. A higher voice, and above all a lone tone, needs a
    // smoother envelope: with feK a 1 kHz tone pitched up 5 semitones under formant hold lost
    // 14 dB, because its envelope was a narrow bump and the warp read it 8 bins off its peak.
    // d is the smaller of the first strong peak's bin and the median spacing of strong peaks
    // (within 20 dB of the frame's largest). Dense spectra keep feK.
    int lifterLength(const float *A, int Hh);

    void dct1(const float *x, float *T, int nz);
    void trueEnvelope(const float *xr, const float *xi);

    void feWarp(float *xr, float *xi);

    void feIngest();
    bool feIngestStep();
    void feChannel(int c);

    // The next `count` samples for the engine, channel-transformed, into pullBuf.
    void pullEngine(int64_t pos, int count);
    bool pullStep();

    // ---- grain path ----
    // Marks: each new mark goes where the sound looks most like it did at the last
    // one, about every gL/2 samples. One set for all channels, so grains never pull them apart.
    void placeMarks();

    // Number of the mark nearest to p, ties to the earlier one. The last mark has no spacing
    // yet, so it is never returned. Needs at least two marks.
    int64_t nearestMark(double p) const;

    // Grains: extend the stretched highs until they cover vocoder index `upto`.
    void makeGrains(double upto);
    void grainsChannel(int c);

    // Highest bin the grain path's crossover is set within: the reference Nyquist or this
    // rate's own, whichever is lower.
    int bandTop() const { return std::min(NB - 1, kRefTop); }

    // Half length of the grain taper. Frame 0 has no hop behind it and takes the nominal one.
    int bandHop() const { return std::clamp(lastHs > 0 ? lastHs : (int)hsNom, 1, H2); }

    // Once per frame: is the grain path used, and is its output ready?
    void bandPrepare();

    // Which bins take the grains. Follows the transient decisions of this frame.
    void bandMask();

    // Overlap-add the masked grain spectrum of channel c under a sine taper two hops long.
    // The sine taper over 2P samples. The hop alternates between two lengths at most stretch
    // factors, so two of them are kept.
    const float *bandTaper(int P);

    void bandOla(int c);

    // ---- low band ----
    void lowInit();

    void buildLowWindows(WinSet &w, int p, bool comp);

    // Dec(x) at low-rate sample lDecNext, which is centred on front-end sample lD*lDecNext.
    void lowDecimateOne();

    // I(ring) at full-rate sample j, for every channel, added to acc with sign sg. Each ring
    // holds low-rate samples, and sample m sits at j = lD*m. The taps are shared, so pairs of
    // channels go through one loop.
    // The low band back at the input rate, through the polyphase filter lG: lBlk[c][i] for position j + i,
    // read from rings[c] (mask is its size - 1), for count positions up to kLowBlk
    void lowInterpBlock(const Vec2<float> &rings, int mask, int64_t j, int count);
    static constexpr int kLowBlk = 256;  // positions per lowInterpBlock call
    static constexpr int kLowTile = 64;  // outputs of one phase per tile in lowInterpBlock
    Vec2<float> lBlk;                    // [C][kLowBlk], also emitUpTo's output span
    Vec<float> eNorm, eHbNorm;           // [kLowBlk] emitUpTo: per sample OLA norms
    Vec<float> lBlkX;                    // one channel's span of the ring

    // Frame of the low band around the current frame centre, every channel .
    void lowAnalyse();

    // Windowed frame of the low band centred on low-rate position u, every channel, into X.
    // The fraction of u is applied in the spectrum, so the frame is centred on u exactly.
    void lowFrameAt(double u, Vec2<float> &Xr_, Vec2<float> &Xi_);
    void lowShift(float *xr, float *xi, double eps) const;  // turns a low-band spectrum's phases eps samples on

    // Low-band onsets (K1): the energy of a 2.9 ms block jumps 6 dB over the last 35 ms and is
    // within 40 dB of the recent peaks. The onset is the first sample near the jump that reaches
    // a fifth of its peak.
    void kickScan();

    // K2: lock the bins below lMirror that rise 6 dB at the onset (46 ms after against 46 ms
    // before), so a bass note already sounding keeps its own phase. False when the onset is
    // not a kick or bass note. With apply false it only tests that.
    bool kickMask(double o, bool apply);

    // Once per analysed frame, after the onset decisions: start, run and end the lock, and
    // analyse the locked bins where they read.
    void kickPop();

    void kickFrame();

    void lowPolar();

    // Identity phase locking on the low band: peaks are local maxima, every bin takes the
    // rotation of the peak whose valleys enclose it.
    void lowPhase();

    // Peaks and regions of an analysed frame
    void lowPeaks();

    // Does main bin k take this path's rotation? Below lMirror / 2 always (the main path holds
    // next to nothing there), in the rest of the overlap only for dense harmonics.
    bool lowLeads(int k) const { return k < lMirror / 2 || (k < lFollow && !lSparse[2 * k]); }

    // Which bins take the short window. A peak counts as dense when a strong neighbour (no more
    // than 20 dB down) sits closer than 100 Hz with a real valley between them (6 dB under the
    // smaller one). The short window resolves harmonics from about 100 Hz apart. A voice's harmonics are further apart, and a gliding one smears into a
    // plateau with shallow ripples, which is no valley. Bins take their peak's choice, split at
    // the quietest bin between peaks.
    void lowChoose();

    // Final rotation per bin: this path's own, with the main path's onset decisions above lMirror
    // (bin j of this path is bin j/2 of the main path).
    void lowRotations();

    // Second half of the phase step, for n bins whose angle and gain are in rotTh and rotG:
    // the new running phase from base, and the rotation with its gain. Free of branches and
    // library calls, so it vectorises. Records the angle in thOut if given.
    void rotate(int n, const float *__restrict base, float *__restrict phsOut, float *__restrict rc,
                float *__restrict rs, float *__restrict thOut);

    // Onset handling shared by both paths: the gain of re-anchored bins and the phase
    // ramp, per main bin, that puts the onset where it belongs.
    void transientParams(double &gain2, double &rampK) const;

    // Rotate, place at the frame's output centre (sCur / lD, a fraction of a low-rate sample
    // done in the spectrum), inverse FFT and overlap-add under a Hann window of 2*lS+1 samples.
    void lowSynth(int c);

    // Low-rate output below vEnd is complete: normalise it and move it to lFin.
    void lowFinalize(int64_t vEnd);

    // The low band at full-rate output index idx from whatever is there, finished or not
    // (for the crossfade tail).
    float lowSampleAny(int c, int64_t idx) const;

    void prime();

    // No stretch asked for. r may still carry a small drift correction after a tempo change.
    bool noStretch() const { return !freeze && std::fabs(q - v) < 1e-9 * q && std::fabs(r - 1.0) < 2e-3; }

    // Smallest vocoder factor allowed. Never above kMaxFactor, so clamp() keeps lo <= hi.
    double minStretch() const { return std::min(std::max((double)minFactor * pitch, 0.02), kMaxFactor); }

    double clampFactor(double rr) const;

    // ===================================================================================
    // Unit: start a new (virtual) frame. Decides geometry, pulls input, advances the
    // synthesis position and moves finished overlap-add output to the FIFO.
    void unitBegin();

    void advance(int Hs);

    void emitUpTo(int64_t upto);

    // ===================================================================================
    // Unit: window, zero-phase rotate, FFT
    void unitAna(int c);

    // Unit: polar conversion and frequency estimate
    void unitPolar();

    // Unit: peak picking and region assignment
    void unitPeaks();

    // Unit: transient decisions
    void unitTrans();

    // Unit: phase synthesis, channel 0 decides
    void unitPhase();

    // Unit: apply the shared rotation to channel c, IFFT, overlap-add. The grain band and the low band follow as
    // units of their own (bandOla, lowSynth), so no single unit is a rotation and two more FFTs.
    void unitRot(int c);
    // All four for channel c in one go, for finishing a half-done frame
    void unitRotOla(int c);
    // The step of U_ROT that runs next: 0 (the grains) is skipped when the frame has none
    int rotStepNow() const { return rotStep == 0 && !bandOn ? 1 : rotStep; }

    // ===================================================================================
    // Scheduler
    // Units the scheduler spends on one pass of the vocoder. Credit is earned at this rate, so it has to match what
    // runs: a count that is too high leaves every engine at its credit cap, working in one burst, and engines in
    // step with each other make the worst blocks. Every pass runs begin, phase, band (its own unit with crisp
    // highs on), and per channel the rotation and the low band, with the grains and the grain band as units of
    // their own when the frame has grains. Pass 0 also runs the C analyses, polar, peaks and transients, and the
    // pull of a hop: for each hop of input the front end takes, a slice per channel and two more, or one slice
    // without the formant stage and crisp highs (its first slice runs with begin).
    double unitsPerHop() const
    {
        const int perHop = formantF != 1.0 || crisp > 0 ? C + 2 : 1;
        const double pull = perHop * (Ha > 0 ? Ha / (double)feH : 1.0);
        return 2 + (crisp > 0 ? 1 : 0) + (bandOn ? 4 : 2) * C + (C + 3 + pull) / std::max(passes, 1);
    }

    void unitBeginPulled();
    void beginFinish(double dist);
    void runUnit();
    void runUnitBody();
#ifdef BIBBY_PROFILE
    // Which unit the next runUnit is: 0 begin, 1 ana, 2 polar, 3 peaks, 4 trans, 5 phase, 6 band, 7 rotate, 8 pull,
    // 9 prime, 10 resync, 11 grain band overlap-add, 12 low band synthesis,
    // 13 grains of a channel
    int unitIndex() const
    {
        if (resyncPending) return 10;
        if (!primed) return 9;
        if (unit == U_ROT) return rotStepNow() == 0 ? 13 : rotStepNow() == 1 ? 7 : rotStepNow() == 2 ? 11 : 12;
        if (unit == U_PLACE) return 0;
        return (int)unit;
    }
#endif

    void finishPass();

    void doResync();

    // ===================================================================================
    double process(float **out, int n);

    void render(float **out, int off, int m);

    int latency() const { return (int)std::lround(follow() ? (H2 + followGuard()) / q : H2 / q); }
};

// Called for every sample from more than one source file, so they are defined here to be inlined.

inline void Source::forwardTransform(float *x) const
{
    if (C == 2) {
        float L = x[0], R = x[1];
        x[0] = 0.6f * L + 0.4f * R;
        x[1] = 0.6f * L - 0.4f * R;
    } else if (C > 2) {
        float acc = 0;
        for (int c = C - 1; c >= 0; c--) {
            acc += x[c];
            x[c] = acc;
        }
    }
}

inline void Source::inverseTransform(float *y) const
{
    if (C == 2) {
        float M = y[0], S = y[1];
        y[0] = (M + S) / 1.2f;
        y[1] = (M - S) / 0.8f;
    } else if (C > 2) {
        for (int c = 0; c < C - 1; c++) y[c] = y[c] - y[c + 1];
    }
}

}  // namespace bibby
