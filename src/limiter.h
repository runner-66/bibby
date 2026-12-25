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

// Limiter: keeps the peaks a stretch creates under a ceiling, and keeps clipping the input had.

#pragma once

#include <cstdint>

#include "arena.h"

namespace bibby {

// A phase vocoder keeps the level of every component but not how their peaks line up, so a loud
// master can come out several dB over full scale. The limiter has three parts that follow the
// signal through the engine:
//
//   1. scan / scanCommit   the front end shows it the raw input, one half frame at a time. Hard
//                          clipping (runs of equal samples near full scale that repeat at the
//                          same level) is marked there,
//                          because the vocoder frame is a mid/side mix and no longer shows it.
//   2. beginFrame / addFrame   an analysed frame that contains clipping adds its synthesis window
//                          to a weight buffer next to the engine's own, so the flag spreads the
//                          way the audio does.
//   3. takeMask / step     samples leave the overlap-add. Those that come mostly from clipped
//                          frames are masked. The others get a lookahead gain.
//
// The FIFO keeps the raw samples. The reader (render) asks for gainAt and applies it, and for
// clipped samples applies the soft knee.
//
// Gain: each sample wants ceiling / peak. The gain at a point is the minimum of that over +-w
// frames, smoothed by the mean over the same span. Every value in the mean is at or below the
// sample's own want, so the sample ends at or under the ceiling, and the gain moves slowly enough
// to leave the bass alone. The result for a frame is final 2w frames after it left the OLA, which
// is the lookahead.
class Limiter {
  public:
    // Sizes the buffers (arena). rawFifo and outFifo are powers of two: the front end FIFO the
    // scan indexes into, and the vocoder FIFO the gains are indexed like. olaSize is a power of two.
    void init(int channels, int halfFrame, int64_t rawFifo, int64_t outFifo, int olaSize, double rate);

    // Ceiling, linear. 0 is off. Switching on or off takes effect at the next beginStream.
    void setCeiling(double c) { ceiling = c; }
    // The front end should scan its input.
    bool wanted() const { return ceiling > 0; }
    // The running stream is limited.
    bool on() const { return active; }
    // Frames the final output must trail the vocoder output by.
    int lookahead() const { return look; }

    // ---- stream ----
    // A new stream starts at output index 0 (prime).
    void beginStream();
    // The raw input restarts (feStart).
    void scanReset();

    // ---- raw input ----
    // One half frame of raw input, one row per channel.
    void scan(const Vec2<float> &in);
    // Place the marks of the previous half frame at fifo index `at`. They trail the front end
    // FIFO by a half frame, as that FIFO's own samples do. Nothing to place before its first frame.
    void scanCommit(int64_t at, bool haveFrame);

    // ---- vocoder frames ----
    // The frame about to be synthesised ends at raw index `end` and is `len` long. With no stretch
    // asked for the vocoder passes the input on, so nothing is marked.
    void beginFrame(int64_t end, int len, bool passThrough);
    // Add the synthesis window of that frame, which starts at OLA index `start`.
    void addFrame(int64_t start, const float *window, int len);

    // ---- output ----
    // Is OLA slot `slot` mostly clipped? `norm` is 1 over the slot's window weight. Clears it.
    bool takeMask(int64_t slot, float norm);
    // Sample `n` left the OLA with linked peak `peak`.
    void step(int64_t n, float peak, bool masked);

    // ---- reading ----
    // Indices below this have a final gain.
    int64_t done() const { return doneUpTo; }
    // Gain at fifo index i, 1 while it is not final.
    float gain(int64_t i) const { return on() && i < doneUpTo ? gains[i & outMask] : 1.f; }
    // Gain at fractional index xi + frac. Needs xi + 1 to be final.
    float gainAt(int64_t xi, double frac) const;
    bool clippedAt(int64_t xi) const { return clipped[xi & outMask] != 0; }
    // Soft knee for clipped material.
    float knee(float x) const;

  private:
    double ceiling = 0.0;  // off by default, see bibby_set_limiter
    bool active = false;
    int half = 1;  // w: half width of the minimum and the smoothing, frames
    int look = 0;
    int64_t rawMask = 0, outMask = 0, olaMask = 0, queueMask = 0;
    int halfFrame = 0, channels = 0;

    // scan
    Vec<unsigned char> rawMark;            // [rawFifo] part of a clipped run in the raw input
    Vec<unsigned char> curMark, prevMark;  // [halfFrame] the same for the half frames in flight
    Vec<int> run;                          // [channels] equal samples in a row at the end of the last half frame
    Vec<unsigned char> confirmed;          // [channels] the run in progress repeats an earlier one
    Vec<float> last;                       // [channels] and their value
    int64_t scanned = 0;                   // samples per channel scanned since the last reset
    int64_t seenPos = -1;                  // where the latest run of equal samples began, -1 for none
    float seenLevel = 0.f;                 // and its level
    int64_t repeatWindow = 0;              // frames in which a second run confirms the first
    float level = 1.f;                     // plateau level of the latest clipped run

    // frames
    bool frameClipped = false;
    Vec<float> clipWeight;  // [olaSize] window weight of clipped frames

    // gain
    Vec<float> wanted0, mins, gains;  // [outFifo] wanted gain, its sliding minimum, the smoothed gain
    Vec<unsigned char> clipped;       // [outFifo] sample comes from clipped input
    Vec<int64_t> queue;               // indices of the sliding minimum
    int64_t queueHead = 0, queueTail = 0;
    int64_t doneUpTo = 0;
    double sum = 0;  // running sum of the smoothing window
};

}  // namespace bibby
