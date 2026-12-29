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

// The C side of the AudioWorklet host (web/bibby-processor.js), built into bibby_worklet.wasm. It owns the output
// buffers and hands the input callback to JavaScript.

#include <cstdint>

#include "bibby.h"

// Implemented in bibby-processor.js. The track stays in JavaScript memory, so its length is not limited by the wasm
// heap. The position is a double because that crosses into JavaScript as a plain number.
extern "C" __attribute__((import_module("env"), import_name("fill"))) void js_fill(double pos, int frames,
                                                                                   float **chans);

namespace {

constexpr int kMaxChannels = 8;
constexpr int kBlock = 1024;
float buffers[kMaxChannels][kBlock];
float *outputs[kMaxChannels] = {buffers[0], buffers[1], buffers[2], buffers[3],
                                buffers[4], buffers[5], buffers[6], buffers[7]};

void fill(void *, int64_t pos, int frames, float **chans) { js_fill((double)pos, frames, chans); }

}  // namespace

extern "C" {

// NULL when channels is outside 1..web_max_channels() or the heap has no room for the source. fft_size 0 is the
// default frame, see bibby_create_frame.
bibby_source *web_create(int channels, double in_rate, double out_rate, int xfade, int fft_size)
{
    if (channels < 1 || channels > kMaxChannels) return nullptr;
    return bibby_create_frame(fill, nullptr, channels, in_rate, out_rate, 0.1f, 0, xfade, fft_size);
}

int web_max_channels() { return kMaxChannels; }

// The most frames one web_process call renders
int web_block_size() { return kBlock; }

float *web_output(int channel) { return outputs[channel]; }

double web_process(bibby_source *s, int frames) { return bibby_process(s, outputs, frames < kBlock ? frames : kBlock); }

// 0: resyncs, 1: stalls, 2: fill calls, 3: analysis frames since the last seek, 4: where the sound is, minus the
// position (bibby_stats.heard), 5: turns (bibby_stats.turns)
double web_stat(const bibby_source *s, int which)
{
    bibby_stats stats;
    stats.struct_size = (int)sizeof stats;
    bibby_get_stats(s, &stats);
    switch (which) {
    case 0: return (double)stats.resyncs;
    case 1: return (double)stats.stalls;
    case 2: return (double)stats.pulls;
    case 3: return (double)stats.frames;
    case 4: return stats.heard;
    case 5: return (double)stats.turns;
    default: return 0;
    }
}

}  // extern "C"
