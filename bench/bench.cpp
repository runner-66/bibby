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

// Benchmarking

#include "bibby.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>
struct In {
    std::vector<float> x;
};

// Worst block while the controls move: tempo across the window boundaries (stretch 1.5 and 0.75),
// with crisp highs (the grain taper follows the hop), and with formant hold (the envelope).
static int spikes(void (*fill)(void *, int64_t, int, float **))
{
    struct Case {
        const char *name;
        double crisp;
        int hold;
        double st;
    };
    const Case cases[] = {{"tempo moves", 0, 0, 0}, {"tempo moves, crisp", 1, 0, 0}, {"formant hold +3 st", 0, 1, 3}};
    printf("%-20s %8s %12s %12s %10s\n", "case", "rate", "worst us", "budget us", "share");
    for (double sr : {44100.0, 96000.0, 384000.0})
        for (const Case &c : cases) {
            In in;
            in.x.resize((size_t)(sr * 20));
            unsigned r = 1;
            for (auto &v : in.x) {
                r = r * 1664525 + 1013904223;
                v = ((r >> 9) / 4194304.0f - 1) * 0.3f;
            }
            bibby_source *s = bibby_create(fill, &in, 2, sr, sr, 0.1f, 0, 0);  // default drift_tol, scaled to the rate
            if (!s) {
                std::fprintf(stderr, "bibby_create failed\n");
                return 1;
            }
            bibby_set_crisp(s, c.crisp);
            bibby_seek(s, 0);
            std::vector<float> a(256), b(256);
            float *o[2] = {a.data(), b.data()};
            const double speeds[] = {0.6, 0.7, 1.2, 1.45};  // stretch 1.67, 1.43, 0.83, 0.69
            const int blocks = (int)(8.0 * sr / 256);
            double worst = 0;
            for (int i = 0; i < blocks; i++) {
                bibby_set_deck(s, c.hold ? 0.9 : speeds[(i / 40) % 4], 1, c.st, c.hold, 0);
                auto b0 = std::chrono::steady_clock::now();
                bibby_process(s, o, 256);
                double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - b0).count();
                if (i > 50 && us > worst) worst = us;
            }
            printf("%-20s %8.0f %12.0f %12.0f %9.0f%%\n", c.name, sr, worst, 256e6 / sr, 100 * worst / (256e6 / sr));
            bibby_destroy(s);
        }
    return 0;
}
static void fill(void *u, int64_t pos, int frames, float **ch)
{
    auto *in = (In *)u;
    int n = frames < 0 ? -frames : frames, d = frames < 0 ? -1 : 1;
    for (int c = 0; c < 2; c++)
        for (int i = 0; i < n; i++) {
            int64_t s = pos + (int64_t)i * d;
            ch[c][i] = (s >= 0 && s < (int64_t)in->x.size()) ? in->x[s] : 0.f;
        }
}
int main(int argc, char **argv)
{
    if (argc > 1 && !std::strcmp(argv[1], "spikes")) return spikes(fill);
    const int crisp = argc > 1;  // any other argument: crisp highs on
    In in;
    int sr = 44100;
    in.x.resize(sr * 30);
    unsigned r = 1;
    for (auto &v : in.x) {
        r = r * 1664525 + 1013904223;
        v = ((r >> 9) / 4194304.0f - 1) * 0.3f;
    }
    for (double st : {0.5, 1.0, 1.5, 2.0, 4.0, 8.0})
        for (double pst : {0.0, 7.0}) {
            bibby_source *s = bibby_create(fill, &in, 2, sr, sr, 0.1f, 11050, 0);
            if (!s) {
                std::fprintf(stderr, "bibby_create failed\n");
                return 1;
            }
            double p = std::pow(2, pst / 12);
            bibby_set_ratios(s, 1 / st, p, p);
            bibby_set_crisp(s, crisp);
            bibby_seek(s, 0);
            std::vector<float> a(256), b(256);
            float *o[2] = {a.data(), b.data()};
            int blocks = (int)(10.0 * sr / 256);
            double worst = 0;
            auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < blocks; i++) {
                auto b0 = std::chrono::steady_clock::now();
                bibby_process(s, o, 256);
                double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - b0).count();
                if (i > 50 && us > worst) worst = us;
            }
            double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            printf("stretch %-4g pitch %+3.0f st: %6.1fx real time (%.2f%% of a core), worst 256-frame block %6.0f us "
                   "of %4.0f us\n",
                   st, pst, 10.0 / sec, 100 * sec / 10.0, worst, 256e6 / sr);
            bibby_destroy(s);
        }
}
