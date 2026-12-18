// Real FFT for power-of-two sizes. Plain C++, no dependencies, so it builds the same way
// for Android, iOS and wasm. All memory is allocated in init().
//
// forward: X[k] = sum x[n] e^{-2 pi i k n / N}, k = 0..N/2
// inverse: exact inverse of forward (includes the 1/N scale)
//
// A complex FFT of half the size on split real and imaginary arrays does the work. The first
// two stages run together as one radix-4 pass without multiplies. Every later stage reads its
// twiddles from its own contiguous table, so the compiler can vectorise the inner loop.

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
        // stage tables: for len = 8, 16, ..., h, entries e^{-2 pi i j / len}, j < len / 2,
        // stored one after another
        const int nTw = std::max(0, h_ - 4);  // 4 + 8 + ... + h/2 entries for len = 8 .. h
        twr_.assign(nTw);
        twi_.assign(nTw);
        int t = 0;
        for (int len = 8; len <= h_; len <<= 1)
            for (int j = 0; j < len / 2; j++, t++) {
                const double a = -2.0 * kPi * j / len;
                twr_[t] = (float)std::cos(a);
                twi_[t] = (float)std::sin(a);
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
    }

    int size() const { return n_; }

    void forward(const float *x, float *Xr, float *Xi)
    {
        float *zr = zr_.data(), *zi = zi_.data();
        const int *rev = rev_.data();
        for (int j = 0; j < h_; j++) {
            const int r = rev[j];
            zr[r] = x[2 * j];
            zi[r] = x[2 * j + 1];
        }
        butterflies(-1.f);
        // k = 0 and k = h/2 by hand, the rest in pairs (k, h - k)
        Xr[0] = zr[0] + zi[0];
        Xi[0] = 0.f;
        Xr[h_] = zr[0] - zi[0];
        Xi[h_] = 0.f;
        const float *wrp = rr_.data(), *wip = ri_.data();
        for (int k = 1; k < h_ / 2; k++) {
            const int b = h_ - k;
            const float zkr = zr[k], zki = zi[k], zcr = zr[b], zci = -zi[b];
            const float er = 0.5f * (zkr + zcr), ei = 0.5f * (zki + zci);
            const float or_ = 0.5f * (zki - zci), oi = -0.5f * (zkr - zcr);
            const float wr = wrp[k], wi = wip[k];
            const float tr = wr * or_ - wi * oi, ti = wr * oi + wi * or_;
            Xr[k] = er + tr;
            Xi[k] = ei + ti;
            // X[h-k] = conj(E) - conj(w) conj(O)
            Xr[b] = er - (wr * or_ - wi * oi);
            Xi[b] = -ei + (wr * oi + wi * or_);
        }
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
        const int *rev = rev_.data();
        const float *wrp = rr_.data(), *wip = ri_.data();
        for (int k = 0; k < h_; k++) {
            const float ar = Xr[k], ai = Xi[k];
            const float br = Xr[h_ - k], bi = -Xi[h_ - k];
            const float er = 0.5f * (ar + br), ei = 0.5f * (ai + bi);
            const float dr = 0.5f * (ar - br), di = 0.5f * (ai - bi);
            const float wr = wrp[k], wi = -wip[k];
            const float or_ = dr * wr - di * wi, oi = dr * wi + di * wr;
            const int r = rev[k];
            zr[r] = er - oi;
            zi[r] = ei + or_;
        }
        butterflies(1.f);
        const float s = 1.0f / h_;
        for (int j = 0; j < h_; j++) {
            x[2 * j] = zr[j] * s;
            x[2 * j + 1] = zi[j] * s;
        }
    }

  private:
    // sg = -1 forward, +1 inverse (sign of the exponent)
    void butterflies(float sg)
    {
        float *__restrict re = zr_.data(), *__restrict im = zi_.data();
        if (h_ < 4) {
            if (h_ == 2) {
                const float r0 = re[0], i0 = im[0];
                re[0] = r0 + re[1];
                im[0] = i0 + im[1];
                re[1] = r0 - re[1];
                im[1] = i0 - im[1];
            }
            return;
        }
        // stages len 2 and 4 together: a radix-4 butterfly on each group of 4 (bit-reversed input)
        for (int i = 0; i < h_; i += 4) {
            const float a0r = re[i] + re[i + 1], a0i = im[i] + im[i + 1];
            const float a1r = re[i] - re[i + 1], a1i = im[i] - im[i + 1];
            const float b0r = re[i + 2] + re[i + 3], b0i = im[i + 2] + im[i + 3];
            const float b1r = re[i + 2] - re[i + 3], b1i = im[i + 2] - im[i + 3];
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
        const float *twr = twr_.data(), *twi = twi_.data();
        for (int len = 8; len <= h_; len <<= 1) {
            const int half = len >> 1;
            for (int i = 0; i < h_; i += len) {
                float *__restrict ar = re + i, *__restrict ai = im + i;
                float *__restrict br = re + i + half, *__restrict bi = im + i + half;
                for (int j = 0; j < half; j++) {
                    const float wr = twr[j], wi = sg < 0 ? twi[j] : -twi[j];
                    const float tr = br[j] * wr - bi[j] * wi, ti = br[j] * wi + bi[j] * wr;
                    br[j] = ar[j] - tr;
                    bi[j] = ai[j] - ti;
                    ar[j] += tr;
                    ai[j] += ti;
                }
            }
            twr += half;
            twi += half;
        }
    }

    int n_ = 0, h_ = 0;
    Vec<int> rev_;
    Vec<float> twr_, twi_, rr_, ri_, zr_, zi_;
};

}  // namespace bibby
