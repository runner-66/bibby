# SPDX-License-Identifier: MIT
#
# Copyright (c) 2026 runner-66
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

"""
Generate the stretch test corpus into signals/.

Each signal targets one behaviour of a time-stretcher:
  sine_440        steady partial: pitch accuracy, phasiness, amplitude stability
  chord           several partials close together: peak picking and phase locking
  chirp           sweeping partial: frequency tracking across frames
  clicks          isolated impulses: transient preservation and smearing
  drums           synthetic kick/snare/hat loop at 120 BPM: realistic transients
  am_tone         amplitude-modulated tone: envelope preservation
  noise_bursts    gated noise: noise texture and onset handling
  stereo_pan      different content per channel: channel coherence
  vibrato         sine with 6 Hz vibrato: fast frequency modulation
"""
import os
import sys
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import wavio  # noqa: E402

SR = 44100


def t(sec):
    return np.arange(int(sec * SR)) / SR


def fade(x, ms=5):
    n = int(SR * ms / 1000)
    w = np.ones(len(x))
    w[:n] = np.linspace(0, 1, n)
    w[-n:] = np.linspace(1, 0, n)
    return x * w


def stereo(x):
    return np.stack([x, x], 1)


def kick(n):
    tt = np.arange(n) / SR
    f = 50 + 100 * np.exp(-tt * 30)
    return np.sin(2 * np.pi * np.cumsum(f) / SR) * np.exp(-tt * 8)


def snare(n, rng):
    tt = np.arange(n) / SR
    return (0.6 * rng.standard_normal(n) * np.exp(-tt * 20) + 0.4 * np.sin(2 * np.pi * 190 * tt) * np.exp(-tt * 15))


def hat(n, rng):
    tt = np.arange(n) / SR
    x = rng.standard_normal(n)
    x = np.diff(x, prepend=0)  # crude high-pass
    return 0.3 * x * np.exp(-tt * 60)


def main(outdir):
    os.makedirs(outdir, exist_ok=True)
    rng = np.random.default_rng(1)
    sig = {}
    sig["sine_440"] = stereo(fade(0.5 * np.sin(2 * np.pi * 440 * t(3))))
    sig["chord"] = stereo(fade(sum(0.15 * np.sin(2 * np.pi * f * t(3)) for f in (261.63, 329.63, 392.0, 523.25, 659.25))))
    tt = t(4)
    f0, f1 = 100, 4000
    phase = 2 * np.pi * f0 * 4 / np.log(f1 / f0) * ((f1 / f0) ** (tt / 4) - 1)
    sig["chirp"] = stereo(fade(0.4 * np.sin(phase)))
    x = np.zeros(int(3 * SR))
    for k in range(1, 12):
        x[int(k * 0.25 * SR)] = 0.9
    sig["clicks"] = stereo(x)
    beat = int(0.5 * SR)
    x = np.zeros(beat * 8 + SR)
    for b in range(8):
        s = b * beat
        if b % 2 == 0:
            x[s:s + SR // 2] += 0.8 * kick(SR // 2)
        else:
            x[s:s + SR // 4] += 0.6 * snare(SR // 4, rng)
        for h in (0, beat // 2):
            x[s + h:s + h + SR // 10] += hat(SR // 10, rng)
    sig["drums"] = stereo(x / np.max(np.abs(x)) * 0.8)
    tt = t(3)
    sig["am_tone"] = stereo(fade(0.5 * np.sin(2 * np.pi * 330 * tt) * (0.5 + 0.5 * np.sin(2 * np.pi * 4 * tt))))
    x = rng.standard_normal(int(3 * SR)) * 0.3
    gate = (np.floor(t(3) * 4) % 2 == 0).astype(float)
    sig["noise_bursts"] = stereo(x * gate)
    tt = t(3)
    sig["stereo_pan"] = np.stack([fade(0.4 * np.sin(2 * np.pi * 220 * tt)), fade(0.4 * np.sin(2 * np.pi * 330 * tt + 1.0))], 1)
    phase = 2 * np.pi * np.cumsum(440 + 15 * np.sin(2 * np.pi * 6 * tt)) / SR
    sig["vibrato"] = stereo(fade(0.5 * np.sin(phase)))
    for name, x in sig.items():
        wavio.write(os.path.join(outdir, name + ".wav"), x, SR)
        print(f"{name:14s} {x.shape[0] / SR:5.2f}s {x.shape[1]}ch")


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "signals"))
