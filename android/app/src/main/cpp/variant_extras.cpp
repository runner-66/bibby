/*
 * Copyright 2026 runner-66.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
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
