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

// The web demo's side of the C API: it owns the output buffers and hands the input callback to JavaScript.

#include <cstdint>

#include "bibby.h"

// Implemented in worklet.js. The track stays in JavaScript memory, so its length is not limited by the wasm heap.
// The position is a double because that crosses into JavaScript as a plain number.
extern "C" __attribute__((import_module("env"), import_name("fill"))) void js_fill(double pos, int frames,
                                                                                   float **chans);

namespace {

constexpr int kChannels = 2;
constexpr int kBlock = 1024;
float buffers[kChannels][kBlock];
float *outputs[kChannels] = {buffers[0], buffers[1]};

void fill(void *, int64_t pos, int frames, float **chans) { js_fill((double)pos, frames, chans); }

}  // namespace

extern "C" {

bibby_source *web_create(int channels, double rate, int xfade)
{
    if (channels < 1 || channels > kChannels) return nullptr;
    return bibby_create(fill, nullptr, channels, rate, rate, 0.1f, 0, xfade);
}

float *web_output(int channel) { return outputs[channel]; }

double web_process(bibby_source *s, int frames) { return bibby_process(s, outputs, frames < kBlock ? frames : kBlock); }

// 0: resyncs, 1: stalls
double web_stat(const bibby_source *s, int which)
{
    bibby_stats stats;
    stats.struct_size = (int)sizeof stats;
    bibby_get_stats(s, &stats);
    return (double)(which == 0 ? stats.resyncs : stats.stalls);
}

}  // extern "C"
