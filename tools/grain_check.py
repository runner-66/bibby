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
Grain highs (bibby_set_crisp): side bands, zipper and crispness.

  python3 -I tools/grain_check.py [ENGINE ...]

ENGINE is plain (Bibby without grains), bibby (crisp 1), or bibby@KEY=V,...: crisp=A sets the
amount, exe=PATH uses another build of bibby_run, anything else is set as an environment
variable. Signals come from tools/band_check.py (out/band), run that once first.

side   energy outside a steady tone, dB against the tone (more negative is cleaner)
zip    steady noise above 3 kHz: how much its 2 ms envelope moves (dB), and how periodic that
       movement is: the strongest line of the envelope's spectrum between 15 and 400 Hz
       against the median there (dB). A grain pattern that repeats shows up as a line.
hats   share of the energy above 5 kHz in the 10 ms after each hit (higher is crisper)
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import band_check as B  # noqa: E402
import common  # noqa: E402
import wavio  # noqa: E402

SR = common.SR
OUT = common.out_dir("grain")


def render(engine, sig, s):
    src = os.path.join(B.OUT, sig + ".wav")
    dst = os.path.join(OUT, "%s_%s_%g.wav" % (common.file_tag(engine), sig, s))
    name, crisp, exe, env = common.engine_options(engine)
    if crisp is None:
        crisp = "0" if name == "plain" else "1"
    return common.render(src, dst, ["--formant", "0", "--crisp", crisp, "--stretch", str(s)], exe, env)


def zipper(y):
    h = B.highpass(y, 3000)[SR // 2: SR // 2 + int(1.5 * SR)]
    w = int(0.002 * SR)
    n = len(h) // w
    env = np.sqrt((h[: n * w].reshape(n, w) ** 2).mean(1)) + 1e-12
    db = 20 * np.log10(env)
    flutter = db.std()
    e = env - env.mean()
    spec = np.abs(np.fft.rfft(e * np.hanning(len(e))))
    f = np.fft.rfftfreq(len(e), 0.002)
    band = (f >= 15) & (f <= 400)
    line = 20 * np.log10(spec[band].max() / np.median(spec[band]))
    return flutter, line, f[band][spec[band].argmax()]


def main():
    engines = sys.argv[1:] or ["plain", "bibby"]
    os.makedirs(OUT, exist_ok=True)
    w = 24
    head = "".join("%*s" % (w, e[:w - 2]) for e in engines)
    print("side bands, dB\n%-16s%s" % ("", head))
    for f, s in [(2000, 1.08), (2000, 1.5), (6000, 1.08), (6000, 1.25), (6000, 1.5), (6000, 2.0), (6000, 0.8)]:
        print("%5d Hz %4gx   " % (f, s) + "".join("%*.1f" % (w, B.offband(render(e, "tone%d" % f, s), f))
                                               for e in engines))
    print("\nnoise zipper: flutter dB / line dB (at Hz)\n%-16s%s" % ("", head))
    for s in (1.08, 1.25, 1.5, 2.0, 0.8):
        print("%-16s" % ("%gx" % s) + "".join("%*s" % (w, "%4.2f %5.1f (%3.0f)" % zipper(render(e, "noise", s)))
                                              for e in engines))
    print("\nhats attack share\n%-16s%s" % ("", head))
    rng = np.random.default_rng(1)
    ons = np.arange(8, 30) * SR // 8 + rng.integers(-900, 900, 22)
    for s in (1.08, 1.5, 2.0, 0.8):
        row = ""
        for e in engines:
            y = B.highpass(render(e, "hats", s), 5000)
            share = sum((y[int(o * s) - 110: int(o * s) + 441] ** 2).sum() for o in ons) / (y ** 2).sum()
            row += "%*.3f" % (w, share)
        print("%-16s%s" % ("%gx" % s, row))


if __name__ == "__main__":
    main()
