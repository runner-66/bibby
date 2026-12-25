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
