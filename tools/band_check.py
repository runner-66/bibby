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
High band: Bibby with crisp highs against Bibby without.

  python3 -I tools/band_check.py            make the signals, render, print the tables
  ENGINES="bibby bibby-plain"               which columns to show (bibby-plain = --crisp 0)

Also makes the signals in out/band that grain_check.py uses.

tone   off-band energy of a pure tone, dB against the tone (more negative is cleaner)
click  ms between the 5% and 95% energy points, full band and above 7 kHz, and the time of
       the energy centre of each against the ideal position
hats   envelope correlation above 5 kHz against the source (time-scaled), how much of the
       band's energy lies in the 10 ms after each onset (attack share), and level against the
       source
noise  level above 5 kHz against the source
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import common  # noqa: E402
import wavio  # noqa: E402

ROOT = common.ROOT
SR = common.SR
OUT = common.out_dir("band")
ENGINES = os.environ.get("ENGINES", "bibby bibby-plain").split()


def render(engine, sig, stretch, pitch=0):
    src = os.path.join(OUT, sig + ".wav")
    dst = os.path.join(OUT, "%s_%s_%g_%g.wav" % (engine, sig, stretch, pitch))
    args = ["--stretch", str(stretch), "--pitch", str(pitch)]
    return common.render(src, dst, ["--formant", "0", "--crisp", "0" if "plain" in engine else "1"] + args)


def highpass(y, f):
    Y = np.fft.rfft(y)
    Y[: int(f * len(y) / SR)] = 0
    return np.fft.irfft(Y, len(y))


def offband(y, f):
    n = len(y)
    s = y[n // 4: n // 4 + 2 ** 16] * np.blackman(2 ** 16)
    S = np.abs(np.fft.rfft(s)) ** 2
    k = int(round(f * 2 ** 16 / SR))
    on = S[k - 12: k + 13].sum()
    return 10 * np.log10((S.sum() - on) / on + 1e-20)


def spread(y, c):
    w = int(0.2 * SR)
    e = y[c - w: c + w] ** 2
    cum = np.cumsum(e) / e.sum()
    mid = (np.arange(len(e)) * e).sum() / e.sum() - w
    return (np.searchsorted(cum, 0.95) - np.searchsorted(cum, 0.05)) / SR * 1000, mid / SR * 1000


def envelope(y, hop=110):
    n = len(y) // hop
    return np.sqrt((y[: n * hop].reshape(n, hop) ** 2).mean(1))


def main():
    os.makedirs(OUT, exist_ok=True)
    t = np.arange(3 * SR) / SR

    def put(name, x):
        p = os.path.join(OUT, name + ".wav")
        if not os.path.exists(p):
            wavio.write(p, np.stack([x, x], 1).astype(np.float32), SR)

    tones = (1200, 2000, 4000, 6000)
    for f in tones:
        put("tone%d" % f, 0.5 * np.sin(2 * np.pi * f * t))
    click = np.zeros(3 * SR)
    click[SR + 137] = 0.9
    put("click", click)
    rng = np.random.default_rng(1)
    hats = np.zeros(4 * SR)
    ons = np.arange(8, 30) * SR // 8 + rng.integers(-900, 900, 22)
    for o in ons:
        n = 4000
        hats[o: o + n] += rng.standard_normal(n) * np.exp(-np.arange(n) / 500.0) * 0.2
    put("hats", highpass(hats, 4000))
    put("noise", 0.1 * rng.standard_normal(3 * SR))

    head = "".join("%22s" % e for e in ENGINES)
    print("tone off-band dB\n%-18s%s" % ("", head))
    for f, s in [(1200, 1.5), (2000, 1.5), (6000, 1.08), (6000, 1.5), (6000, 0.75), (4000, 2.2), (4000, 2.4), (6000, 2.5), (6000, 3)]:
        print("%5d Hz %4gx      " % (f, s) + "".join("%22.1f" % offband(render(e, "tone%d" % f, s), f) for e in ENGINES))
    print("\nclick: spread full / above 7k, centre full / above 7k (ms)\n%-18s%s" % ("", head))
    for s in (0.75, 1.08, 1.5, 2, 2.5, 3):
        row = ""
        for e in ENGINES:
            y = render(e, "click", s)
            c = int(round((SR + 137) * s))
            a, b = spread(y, c), spread(highpass(y, 7000), c)
            row += "  %4.1f %4.1f %+5.1f %+5.1f" % (a[0], b[0], a[1], b[1])
        print("%-18s" % ("%gx" % s) + row)
    src_hats = highpass(wavio.read(os.path.join(OUT, "hats.wav"))[0][:, 0].astype(np.float64), 5000)
    print("\nhats above 5 kHz: env corr against the source / attack share / level dB\n%-18s%s" % ("", head))
    for s, p in [(0.75, 0), (1, 0), (1.08, 0), (1.5, 0), (2, 0), (2.5, 0), (1, 5), (1, -5), (1.5, 5)]:
        # the source played back s times longer: its envelope at output time t is the one at t / s
        es = envelope(src_hats)
        er = np.interp(np.arange(int(len(es) * s)) / s, np.arange(len(es)), es)
        ref = src_hats
        row = ""
        for e in ENGINES:
            y = highpass(render(e, "hats", s, p), 5000)
            ev = envelope(y)
            n = min(len(ev), len(er))
            share = sum((y[int(o * s) - 110: int(o * s) + 441] ** 2).sum() for o in ons) / (y ** 2).sum()
            row += "   %6.3f %5.3f %+6.2f" % (np.corrcoef(ev[:n], er[:n])[0, 1], share,
                                             10 * np.log10((y[: int(len(ref) * s)] ** 2).mean() / (ref ** 2).mean()))
        print("%-18s" % ("%gx %+d st" % (s, p)) + row)
    print("\nnoise level above 5 kHz against the source, dB\n%-18s%s" % ("", head))
    ref = highpass(wavio.read(os.path.join(OUT, "noise.wav"))[0][:, 0].astype(np.float64), 5000)[SR // 2: 2 * SR]
    for s in (1.08, 1.5, 2):
        print("%-18s" % ("%gx" % s) + "".join("%22.2f" % (10 * np.log10(
            (highpass(render(e, "noise", s), 5000)[SR // 2: 2 * SR] ** 2).mean() / (ref ** 2).mean())) for e in ENGINES))


if __name__ == "__main__":
    main()
