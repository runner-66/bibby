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

// Built into every engine variant of the test app, next to the engine itself, so each variant's FFT can be timed
// with the flags and the FFT backend that variant was built with.

#include <chrono>
#include <vector>

#include "bibby.h"
#include "fft.h"

extern "C" {

// Nanoseconds for one forward and one inverse real FFT of n points, the fastest of `rounds` rounds of `iters`
BIBBY_API double bibby_x_fft_ns(int n, int iters, int rounds)
{
    bibby::RealFFT f;
    f.init(n);
    std::vector<float> x((size_t)n), re((size_t)n / 2 + 1), im((size_t)n / 2 + 1);
    for (int i = 0; i < n; i++) x[(size_t)i] = (float)((i * 7919) % 1000) * 1e-3f - 0.5f;
    double best = 1e300;
    for (int r = 0; r < rounds; r++) {
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < iters; i++) {
            f.forward(x.data(), re.data(), im.data());
            f.inverse(re.data(), im.data(), x.data());
            x[0] *= 1.f / (float)n;  // keeps the data from growing
        }
        const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
        best = std::min(best, ns / iters);
    }
    return best;
}

}  // extern "C"
