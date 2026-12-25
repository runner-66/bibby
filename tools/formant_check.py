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
Where does the formant stage put a vocal-like resonance?

  python3 -I tools/formant_check.py

A 110 Hz pulse train through a 1 kHz resonator is rendered through Bibby with the formant hold
on, at several pitch and formant settings. The resonance is located as the peak
of the harmonic envelope, and its ratio to 1 kHz is compared with the expected pitch / formant.

Two more tables: the level of pure tones pitched with the hold on (a lone tone has no envelope
to keep, so ideally it keeps its level), and the level of white noise in the top octave when the
formants are moved down (the envelope must not end in a hard cut at the shifted Nyquist).
"""
import argparse
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import common  # noqa: E402
import wavio  # noqa: E402

SR = common.SR
OUT = common.out_dir("formant")

# (pitch semitones, --formant semitones against the source)
CASES = [(0, 0), (0, 6), (0, -6), (7, 0), (7, 3), (7, -3), (-5, 0), (3, 5), (0, 12), (0, -12)]


def make_source(path):
    n = SR * 6
    x = np.zeros(n)
    x[::int(round(SR / 110.0))] = 1.0
    # two-pole resonator at 1 kHz
    r, w = 0.95, 2 * np.pi * 1000 / SR
    a1, a2 = -2 * r * np.cos(w), r * r
    y = np.zeros(n)
    for i in range(n):
        y[i] = x[i] - a1 * (y[i - 1] if i > 0 else 0) - a2 * (y[i - 2] if i > 1 else 0)
    y /= np.abs(y).max() * 1.5
    wavio.write(path, y.astype(np.float32), SR)


def render(engine, src, dst, pitch, formant):
    return common.render(src, dst, ["--stretch", "1", "--pitch", str(pitch), "--formant", str(formant)])


def resonator_db(f):
    r, w0 = 0.95, 2 * np.pi * 1000 / SR
    w = 2 * np.pi * np.asarray(f) / SR
    z = np.exp(-1j * w)
    return -20 * np.log10(np.abs(1 - 2 * r * np.cos(w0) * z + r * r * z * z) + 1e-12)


def resonance(y, f0):
    """Fit the scale s that best maps the source resonance onto the output's harmonics: the
    harmonic at f has the level of the source resonator at f / s. Returns s and the level."""
    y = y[SR : SR * 5]
    spec = np.abs(np.fft.rfft(y * np.hanning(len(y))))
    freqs = np.fft.rfftfreq(len(y), 1.0 / SR)
    h = np.arange(1, int(6000 / f0))
    fk = h * f0
    obs = np.array([20 * np.log10(spec[np.argmin(np.abs(freqs - f))] + 1e-12) for f in fk])
    best, bs = 1e30, 1.0
    sel = obs > obs.max() - 30  # the strong harmonics only, fixed for every candidate scale
    for sc in np.exp(np.linspace(np.log(0.3), np.log(3.5), 700)):
        m = resonator_db(fk / sc)
        e = np.var((obs - m)[sel])
        if e < best:
            best, bs = e, sc
    return bs, obs.max()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--engines", nargs="+", default=["bibby"])
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    src = os.path.join(OUT, "buzz.wav")
    make_source(src)
    print("pitch formant | expected |" + "".join(" %-18s|" % e for e in a.engines))
    for p, fst in CASES:
        # the resonance at 1 kHz ends up scaled by pitch / f = 2^(formant shift / 12)
        exp = 2 ** (fst / 12)
        row = "%+5d %+7d  | %7.3f |" % (p, fst, exp)
        for e in a.engines:
            y = render(e, src, os.path.join(OUT, f"{e}_p{p}_f{fst}.wav"), p, fst)
            f, lvl = resonance(y, SR / round(SR / 110.0) * 2 ** (p / 12))
            row += " %5.3f  (%+6.1f dB) |" % (f, lvl)
        print(row)

    print("\npure tone, hold on | level change dB")
    for f in (300.0, 1000.0, 3000.0):
        t = np.arange(SR * 4) / SR
        p_ = os.path.join(OUT, f"tone{int(f)}.wav")
        wavio.write(p_, (0.3 * np.sin(2 * np.pi * f * t)).astype(np.float32), SR)
        row = "%5d Hz" % f
        for p in (-5, 5, 12):
            y = render("bibby", p_, os.path.join(OUT, f"tone{int(f)}_p{p}.wav"), p, 0)
            seg = y[SR: 3 * SR]
            row += "   %+3d st %+6.1f" % (p, 20 * np.log10(np.sqrt(np.mean(seg ** 2)) / (0.3 / np.sqrt(2))))
        print(row)

    print("\nwhite noise, formants moved | level 16-20 kHz against the source, dB")
    rng = np.random.default_rng(1)
    nz = (0.2 * rng.standard_normal(SR * 4)).astype(np.float32)
    p_ = os.path.join(OUT, "noise.wav")
    wavio.write(p_, nz, SR)

    def top(x):
        X = np.abs(np.fft.rfft(x[SR: 3 * SR])) ** 2
        fr = np.fft.rfftfreq(2 * SR, 1 / SR)
        return X[(fr > 16000) & (fr < 20000)].sum()
    row = ""
    for fst in (-3, -6, -12):
        y = render("bibby", p_, os.path.join(OUT, f"noise_f{fst}.wav"), 0, fst)
        row += "   %+3d st %+6.1f" % (fst, 10 * np.log10(top(y) / top(nz) + 1e-30))
    print(row)


if __name__ == "__main__":
    main()
