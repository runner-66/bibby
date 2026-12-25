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

// Real FFT for power-of-two sizes. Plain C++, no dependencies, so it builds the same way
// for Android, iOS and wasm. All memory is allocated in init().
//
// forward: X[k] = sum x[n] e^{-2 pi i k n / N}, k = 0..N/2
// inverse: exact inverse of forward (includes the 1/N scale)
//
// A complex FFT of half the size on split real and imaginary arrays does the work. The first
// two stages run together as one radix-4 pass without multiplies, which also reads the input in
// bit-reversed order, so there is no separate reordering pass. The later stages also run two at a
// time, as radix-4 passes (3 complex multiplies per 4 points instead of 4, and half the passes over
// the data), with a radix-2 stage at the end when their number is odd. 1.15x on a Pixel 9a and 1.27x
// on x86 against radix-2 stages, at the same accuracy. Every pass reads its twiddles from its own
// contiguous table, so the compiler can vectorise the inner loop.
//
// The loops that should vectorise live in static functions with restrict parameters. Clang, which
// builds for wasm, Android and iOS, ignores restrict on local pointers and would otherwise check
// for overlap at run time or not vectorise at all.

#pragma once
#include "arena.h"
#include <cmath>

namespace bibby {

// M_PI is not standard C++ and MSVC does not define it without _USE_MATH_DEFINES.
constexpr double kPi = 3.14159265358979323846264338327950288;

class RealFFT {
  public:
    void init(int n)
    {
        n_ = n;
        h_ = n / 2;
        rev_.assign(h_, 0);
        int bits = 0;
        while ((1 << bits) < h_) bits++;
        for (int i = 0; i < h_; i++) {
            int r = 0;
            for (int b = 0; b < bits; b++)
                if (i & (1 << b)) r |= 1 << (bits - 1 - b);
            rev_[i] = r;
        }
        rev2_.assign(h_, 0);
        for (int i = 0; i < h_; i++) rev2_[i] = 2 * rev_[i];
        // stage tables: for len = 8, 16, ..., h, entries e^{-2 pi i j / len}, j < len / 2,
        // stored one after another
        const int nTw = std::max(0, h_ - 4);  // 4 + 8 + ... + h/2 entries for len = 8 .. h
        twr_.assign(nTw);
        twi_.assign(nTw);
        twiNeg_.assign(nTw);
        int t = 0;
        for (int len = 8; len <= h_; len <<= 1)
            for (int j = 0; j < len / 2; j++, t++) {
                const double a = -2.0 * kPi * j / len;
                twr_[t] = (float)std::cos(a);
                twi_[t] = (float)std::sin(a);
                twiNeg_[t] = -twi_[t];
            }
        // radix-4 passes: for m = 4, 16, 64, ... while 4m <= h, w^1, w^2 and w^3 with w = e^{-2 pi i j / (4m)},
        // j < m, one table after another. Each power from its own angle, not as a product.
        int n4 = 0;
        for (int m = 4; 4 * m <= h_; m *= 4) n4 += m;
        for (int p = 0; p < 3; p++) {
            q4r_[p].assign(std::max(n4, 1));
            q4i_[p].assign(std::max(n4, 1));
            q4iNeg_[p].assign(std::max(n4, 1));
        }
        t = 0;
        for (int m = 4; 4 * m <= h_; m *= 4)
            for (int j = 0; j < m; j++, t++)
                for (int p = 0; p < 3; p++) {
                    const double a = -2.0 * kPi * (p + 1) * j / (4.0 * m);
                    q4r_[p][t] = (float)std::cos(a);
                    q4i_[p][t] = (float)std::sin(a);
                    q4iNeg_[p][t] = -q4i_[p][t];
                }
        rr_.resize(h_ + 1);
        ri_.resize(h_ + 1);
        for (int k = 0; k <= h_; k++) {
            const double a = -2.0 * kPi * k / n;
            rr_[k] = (float)std::cos(a);
            ri_[k] = (float)std::sin(a);
        }
        zr_.assign(h_, 0.f);
        zi_.assign(h_, 0.f);
        ur_.assign(h_, 0.f);
        ui_.assign(h_, 0.f);
    }

    int size() const { return n_; }

    void forward(const float *x, float *Xr, float *Xi)
    {
        float *zr = zr_.data(), *zi = zi_.data();
        if (h_ >= 4) {
            // Even samples are the real part, odd ones the imaginary part. The first pass reads them
            // in bit-reversed order itself.
            firstPass(x, x + 1, rev2_.data(), -1.f);
            stages(-1.f);
        } else {
            const int *rev = rev_.data();
            for (int j = 0; j < h_; j++) {
                zr[rev[j]] = x[2 * j];
                zi[rev[j]] = x[2 * j + 1];
            }
            tinyButterflies();
        }
        // k = 0 and k = h/2 by hand, the rest in pairs (k, h - k)
        Xr[0] = zr[0] + zi[0];
        Xi[0] = 0.f;
        Xr[h_] = zr[0] - zi[0];
        Xi[h_] = 0.f;
        if (h_ >= 4) splitForward(zr, zi, rr_.data(), ri_.data(), Xr, Xi, Xr + h_ / 2, Xi + h_ / 2, h_);
        if (h_ >= 2) {
            const int k = h_ / 2;
            // w = e^{-i pi / 2} = -i
            Xr[k] = zr[k];
            Xi[k] = -zi[k];
        }
    }

    void inverse(const float *Xr, const float *Xi, float *x)
    {
        float *zr = zr_.data(), *zi = zi_.data();
        if (h_ >= 4) {
            // Into natural order first, so the loop vectorises. The first pass reads it bit-reversed.
            float *ur = ur_.data(), *ui = ui_.data();
            mergeInverse(Xr, Xi, rr_.data(), ri_.data(), ur, ui, h_);
            firstPass(ur, ui, rev_.data(), 1.f);
            stages(1.f);
        } else {
            const int *rev = rev_.data();
            const float *wrp = rr_.data(), *wip = ri_.data();
            for (int k = 0; k < h_; k++) {
                const float ar = Xr[k], ai = Xi[k];
                const float br = Xr[h_ - k], bi = -Xi[h_ - k];
                const float er = 0.5f * (ar + br), ei = 0.5f * (ai + bi);
                const float dr = 0.5f * (ar - br), di = 0.5f * (ai - bi);
                const float wr = wrp[k], wi = -wip[k];
                const float or_ = dr * wr - di * wi, oi = dr * wi + di * wr;
                zr[rev[k]] = er - oi;
                zi[rev[k]] = ei + or_;
            }
            tinyButterflies();
        }
        interleave(zr, zi, 1.0f / h_, x, h_);
    }

  private:
    // Forward: X[k] and X[h - k] for k = 1 .. h/2 - 1 from the half-size complex result. lo and hi
    // point at the same arrays but are only written below and above h/2, so they never overlap.
    static void splitForward(const float *__restrict zr, const float *__restrict zi, const float *__restrict wrp,
                             const float *__restrict wip, float *__restrict loR, float *__restrict loI,
                             float *__restrict hiR, float *__restrict hiI, int h)
    {
        // hiR[m] is X[h/2 + m], so X[h - k] is hiR[h/2 - k]
        const int q = h / 2;
        for (int k = 1; k < q; k++) {
            const int b = h - k;
            const float zkr = zr[k], zki = zi[k], zcr = zr[b], zci = -zi[b];
            const float er = 0.5f * (zkr + zcr), ei = 0.5f * (zki + zci);
            const float or_ = 0.5f * (zki - zci), oi = -0.5f * (zkr - zcr);
            const float wr = wrp[k], wi = wip[k];
            const float tr = wr * or_ - wi * oi, ti = wr * oi + wi * or_;
            loR[k] = er + tr;
            loI[k] = ei + ti;
            // X[h-k] = conj(E) - conj(w) conj(O)
            hiR[q - k] = er - (wr * or_ - wi * oi);
            hiI[q - k] = -ei + (wr * oi + wi * or_);
        }
    }

    // Inverse: the half-size complex input in natural order
    static void mergeInverse(const float *__restrict Xr, const float *__restrict Xi, const float *__restrict wrp,
                             const float *__restrict wip, float *__restrict ur, float *__restrict ui, int h)
    {
        for (int k = 0; k < h; k++) {
            const float ar = Xr[k], ai = Xi[k];
            const float br = Xr[h - k], bi = -Xi[h - k];
            const float er = 0.5f * (ar + br), ei = 0.5f * (ai + bi);
            const float dr = 0.5f * (ar - br), di = 0.5f * (ai - bi);
            const float wr = wrp[k], wi = -wip[k];
            const float or_ = dr * wr - di * wi, oi = dr * wi + di * wr;
            ur[k] = er - oi;
            ui[k] = ei + or_;
        }
    }

    static void interleave(const float *__restrict zr, const float *__restrict zi, float s, float *__restrict x, int h)
    {
        for (int j = 0; j < h; j++) {
            x[2 * j] = zr[j] * s;
            x[2 * j + 1] = zi[j] * s;
        }
    }

    // Stages len 2 and 4 together: a radix-4 butterfly on each group of 4, reading its input from
    // sr and si at the bit-reversed positions idx (no multiplies). Writes zr_ and zi_. sg as in stages.
    void firstPass(const float *__restrict sr, const float *__restrict si, const int *__restrict idx, float sg)
    {
        float *__restrict re = zr_.data(), *__restrict im = zi_.data();
        for (int i = 0; i < h_; i += 4) {
            const int p0 = idx[i], p1 = idx[i + 1], p2 = idx[i + 2], p3 = idx[i + 3];
            const float x0r = sr[p0], x0i = si[p0], x1r = sr[p1], x1i = si[p1];
            const float x2r = sr[p2], x2i = si[p2], x3r = sr[p3], x3i = si[p3];
            const float a0r = x0r + x1r, a0i = x0i + x1i;
            const float a1r = x0r - x1r, a1i = x0i - x1i;
            const float b0r = x2r + x3r, b0i = x2i + x3i;
            const float b1r = x2r - x3r, b1i = x2i - x3i;
            // twiddle for j = 1 of len 4 is e^{sg i pi / 2} = sg * i
            const float t1r = -sg * b1i, t1i = sg * b1r;
            re[i] = a0r + b0r;
            im[i] = a0i + b0i;
            re[i + 2] = a0r - b0r;
            im[i + 2] = a0i - b0i;
            re[i + 1] = a1r + t1r;
            im[i + 1] = a1i + t1i;
            re[i + 3] = a1r - t1r;
            im[i + 3] = a1i - t1i;
        }
    }

    // The whole complex FFT when h < 4: nothing for h = 1, one butterfly for h = 2
    void tinyButterflies()
    {
        float *re = zr_.data(), *im = zi_.data();
        if (h_ == 2) {
            const float r0 = re[0], i0 = im[0];
            re[0] = r0 + re[1];
            im[0] = i0 + im[1];
            re[1] = r0 - re[1];
            im[1] = i0 - im[1];
        }
    }

    // Every stage from len 8 on: two at a time as radix-4 passes, then one radix-2 stage of len h when their
    // number is odd. sg = -1 forward, +1 inverse (sign of the exponent). The inverse reads conjugated twiddles
    // from their own tables, so the butterflies have no sign select.
    void stages(float sg)
    {
        float *re = zr_.data(), *im = zi_.data();
        const bool fwd = sg < 0;
        int t = 0, m = 4;
        for (; 4 * m <= h_; m *= 4) {
            const float *w1r = q4r_[0].data() + t, *w2r = q4r_[1].data() + t, *w3r = q4r_[2].data() + t;
            const float *w1i = (fwd ? q4i_[0] : q4iNeg_[0]).data() + t;
            const float *w2i = (fwd ? q4i_[1] : q4iNeg_[1]).data() + t;
            const float *w3i = (fwd ? q4i_[2] : q4iNeg_[2]).data() + t;
            for (int i = 0; i < h_; i += 4 * m) {
                float *r = re + i, *q = im + i;
                if (fwd)
                    quad<-1>(r, q, r + m, q + m, r + 2 * m, q + 2 * m, r + 3 * m, q + 3 * m, m, w1r, w1i, w2r, w2i, w3r,
                             w3i);
                else
                    quad<1>(r, q, r + m, q + m, r + 2 * m, q + 2 * m, r + 3 * m, q + 3 * m, m, w1r, w1i, w2r, w2i, w3r,
                            w3i);
            }
            t += m;
        }
        if (m < h_) {
            // len h is left: its twiddles are the last h/2 entries of the radix-2 table
            const int half = h_ / 2, at = h_ - 4 - half;
            stage(re, im, re + half, im + half, twr_.data() + at, (fwd ? twi_ : twiNeg_).data() + at, half);
        }
    }

    // Stages len 2m and 4m in one pass over a block of 4m with quarters a, b, c, d. With w = e^{S 2 pi i j / (4m)}:
    // the len 2m stage takes b and d times w^2, the len 4m one c' times w and d' times w (S i), so
    //   a + w^2 b + (w c + w^3 d),  a + w^2 b - (w c + w^3 d),  a - w^2 b + S i (w c - w^3 d),  a - w^2 b - S i (...)
    // The quarters are separate restrict pointers: derived from one, the loop did not vectorise.
    template <int S>
    static void quad(float *__restrict ar, float *__restrict ai, float *__restrict br, float *__restrict bi,
                     float *__restrict cr, float *__restrict ci, float *__restrict dr, float *__restrict di, int m,
                     const float *__restrict w1r, const float *__restrict w1i, const float *__restrict w2r,
                     const float *__restrict w2i, const float *__restrict w3r, const float *__restrict w3i)
    {
        for (int j = 0; j < m; j++) {
            const float xbr = br[j] * w2r[j] - bi[j] * w2i[j], xbi = br[j] * w2i[j] + bi[j] * w2r[j];
            const float xcr = cr[j] * w1r[j] - ci[j] * w1i[j], xci = cr[j] * w1i[j] + ci[j] * w1r[j];
            const float xdr = dr[j] * w3r[j] - di[j] * w3i[j], xdi = dr[j] * w3i[j] + di[j] * w3r[j];
            const float t0r = ar[j] + xbr, t0i = ai[j] + xbi, t1r = ar[j] - xbr, t1i = ai[j] - xbi;
            const float t2r = xcr + xdr, t2i = xci + xdi, t3r = xcr - xdr, t3i = xci - xdi;
            // S i (t3r + i t3i) = -S t3i + S i t3r
            const float ur = S < 0 ? t3i : -t3i, ui = S < 0 ? -t3r : t3r;
            ar[j] = t0r + t2r;
            ai[j] = t0i + t2i;
            cr[j] = t0r - t2r;
            ci[j] = t0i - t2i;
            br[j] = t1r + ur;
            bi[j] = t1i + ui;
            dr[j] = t1r - ur;
            di[j] = t1i - ui;
        }
    }

    // One radix-2 butterfly group
    static void stage(float *__restrict ar, float *__restrict ai, float *__restrict br, float *__restrict bi,
                      const float *__restrict wrp, const float *__restrict wip, int half)
    {
        for (int j = 0; j < half; j++) {
            const float wr = wrp[j], wi = wip[j];
            const float tr = br[j] * wr - bi[j] * wi, ti = br[j] * wi + bi[j] * wr;
            br[j] = ar[j] - tr;
            bi[j] = ai[j] - ti;
            ar[j] += tr;
            ai[j] += ti;
        }
    }

    int n_ = 0, h_ = 0;
    Vec<int> rev_, rev2_;
    Vec<float> twr_, twi_, twiNeg_, rr_, ri_, zr_, zi_, ur_, ui_;
    Vec<float> q4r_[3], q4i_[3], q4iNeg_[3];  // radix-4 twiddles: w, w^2, w^3
};

}  // namespace bibby
