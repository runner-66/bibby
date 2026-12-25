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
Kicks and 808 bass through Bibby, against the original and an ideal render.

  python3 -I tools/low_check.py [ENGINE ...]

ENGINE is bibby, or bibby@KEY=V,KEY=V: crisp=A sets the crisp amount, exe=PATH uses another
build of bibby_run (to compare a variant), anything else is set as an environment variable.
Renders go to out/low and are made again on every run.

kick   synthetic kicks (pitch drop 160 to 48 Hz, beater click), one every 0.75 s
  punch  low band (below 200 Hz) peak level at each kick against the original kick, dB
  pre    low band energy 60 to 5 ms before each kick against the 60 ms after it, dB
  shape  correlation of the first 50 ms of each kick with the original kick (1 is identical)
b808   saturated 808 notes with glides, against an ideal stretched rendering of the same notes
  herr   mean level error of harmonics 1 to 6 against the ideal, dB
  wob    how much those levels move around over time (beating, phasiness), dB
  coh    harmonic shape: how steady the phases of harmonics 2 and 3 stay against the
         fundamental (1 keeps the waveform shape, 0 is random)
k808   kicks on the 808 note starts: punch, pre, and coh of the 808 between the kicks
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import common  # noqa: E402
import wavio  # noqa: E402

ROOT = common.ROOT
SR = common.SR
OUT = common.out_dir("low")

# ---- signals ---------------------------------------------------------------------------
KICKS = [0.25 + 0.75 * i for i in range(10)]
# 808 notes: start, length, frequency, glide from the previous note (seconds, 0 = new note)
NOTES = [(0.10, 1.25, 43.65, 0.0), (1.35, 0.70, 55.00, 0.05), (2.10, 0.95, 65.41, 0.0),
         (3.10, 1.45, 48.99, 0.12), (4.60, 1.05, 41.20, 0.0), (5.70, 1.40, 51.91, 0.0)]
LEN808 = 7.3


def kick_at(t):
    """One kick, t in seconds from its start (array)."""
    f = 48 + 112 * np.exp(-t / 0.028)
    ph = 2 * np.pi * np.cumsum(f) / SR
    a = np.minimum(1, t / 0.0008) * np.exp(-t / 0.13)
    rng = np.random.default_rng(7)
    click = rng.standard_normal(len(t)) * np.exp(-t / 0.0015) * 0.25
    click = np.diff(click, prepend=0)
    return 0.8 * a * np.sin(ph) + click


def kicks(n):
    y = np.zeros(n)
    k = kick_at(np.arange(int(0.6 * SR)) / SR)
    for o in KICKS:
        i = int(round(o * SR))
        m = min(len(k), n - i)
        if m > 0:
            y[i: i + m] += k[:m]
    return y


def b808(n, s=1.0, pf=1.0, heavy=False):
    """The 808 line rendered at stretch s and pitch factor pf: the ideal when s, pf != 1.
    heavy: harder drive and a pitch punch at each note start."""
    t = np.arange(n) / SR / s  # source time of each output sample
    f = np.zeros(n)
    a = np.zeros(n)
    start = np.zeros(n, bool)
    for j, (t0, ln, f0, gl) in enumerate(NOTES):
        m = (t >= t0) & (t < t0 + ln)
        u = t[m] - t0
        fr = np.full(len(u), f0)
        if gl > 0:
            fp = NOTES[j - 1][2]
            g = np.clip(u / gl, 0, 1)
            fr = fp * (f0 / fp) ** (0.5 - 0.5 * np.cos(np.pi * g))
        else:
            idx = np.flatnonzero(m)
            if len(idx):
                start[idx[0]] = True
        if heavy:
            fr = fr * (1 + 1.0 * np.exp(-u / 0.025))
        f[m] = fr
        a[m] = (np.minimum(1, u / 0.004) * np.exp(-u / 2.0) * np.minimum(1, (ln - u) / 0.02))
    ph = np.zeros(n)
    acc = 0.0
    inc = 2 * np.pi * f * pf / SR
    for i in range(n):  # phase restarts at a new note, carries over a glide
        if start[i]:
            acc = 0.0
        ph[i] = acc
        acc += inc[i]
    x = a * np.sin(ph)
    d, b = 3.0, 0.15
    if heavy:
        d = 9.0
    y = (np.tanh(d * (x + b)) - np.tanh(d * b)) / np.tanh(d)
    return 0.55 * y, f * pf, a


def lowpass(y, fc):
    Y = np.fft.rfft(y)
    Y[int(fc * len(y) / SR):] = 0
    return np.fft.irfft(Y, len(y))


def make_signals():
    os.makedirs(OUT, exist_ok=True)
    n = int(LEN808 * SR)
    sig = {"kick": kicks(int(8 * SR)), "b808": b808(n)[0]}
    sig["k808"] = b808(n)[0] + kicks(n)
    sig["h808"] = b808(n, heavy=True)[0]
    for name, x in sig.items():
        p = os.path.join(OUT, name + ".wav")
        if not os.path.exists(p):
            wavio.write(p, np.stack([x, 0.9 * x], 1).astype(np.float32), SR)
    return sig


# ---- rendering -------------------------------------------------------------------------
def render(engine, sig, s, p=0):
    src = os.path.join(OUT, sig + ".wav")
    dst = os.path.join(OUT, "%s_%s_%g_%g.wav" % (common.file_tag(engine), sig, s, p))
    _, crisp, exe, env = common.engine_options(engine)
    args = ["--stretch", str(s), "--pitch", str(p)] + (["--crisp", crisp] if crisp is not None else [])
    return common.render(src, dst, args, exe, env)


# ---- metrics ---------------------------------------------------------------------------
def env5(y):
    h = int(0.005 * SR)
    n = len(y) // h
    return np.sqrt((y[: n * h].reshape(n, h) ** 2).mean(1)), h


def kick_metrics(y, x, s, onsets):
    yl, xl = lowpass(y, 200), lowpass(x, 200)
    ey, h = env5(yl)
    ex, _ = env5(xl)
    k0 = kick_at(np.arange(int(0.05 * SR)) / SR)
    punch, pre, shape = [], [], []
    for o in onsets:
        oi, oo = int(round(o * SR)), int(round(o * s * SR))
        if oo + int(0.1 * SR) >= len(y):
            continue
        py = ey[max(0, (oo - int(0.01 * SR)) // h): (oo + int(0.04 * SR)) // h].max()
        px = ex[max(0, (oi - int(0.01 * SR)) // h): (oi + int(0.04 * SR)) // h].max()
        punch.append(20 * np.log10(py / px))
        b = (yl[oo - int(0.06 * SR): oo - int(0.005 * SR)] ** 2).sum()
        a = (yl[oo: oo + int(0.06 * SR)] ** 2).sum()
        pre.append(10 * np.log10(b / a + 1e-12))
        best = 0
        for lag in range(-220, 221, 2):
            seg = y[oo + lag: oo + lag + len(k0)]
            c = (seg * k0).sum() / np.sqrt((seg ** 2).sum() * (k0 ** 2).sum() + 1e-20)
            best = max(best, c)
        shape.append(best)
    return np.mean(punch), np.mean(pre), np.mean(shape)


def tone_at(y, c, f, w):
    """Complex amplitude of frequency f around sample c, window w."""
    n = np.arange(len(w)) - len(w) // 2
    seg = y[c + n]
    return (seg * w * np.exp(-2j * np.pi * f * n / SR)).sum() / w.sum() * 2


def harm_metrics(y, ideal, f, a, s, skip, H=6):
    """Harmonic levels against the ideal, and harmonic shape coherence."""
    W = 4096
    w = np.hanning(W)
    errs, rel = [], []
    lv = []
    for c in range(W, len(ideal) - W, 512):
        if c + W >= len(y) or a[c] < 0.2 or skip(c):
            continue
        f0 = f[c]
        if f0 <= 0 or f0 * H > 0.45 * SR or np.std(f[c - W // 2: c + W // 2]) > 0.05:
            continue
        hy = np.array([tone_at(y, c, k * f0, w) for k in range(1, H + 1)])
        hi = np.array([tone_at(ideal, c, k * f0, w) for k in range(1, H + 1)])
        d = 20 * np.log10(np.abs(hy) + 1e-9) - 20 * np.log10(np.abs(hi) + 1e-9)
        lv.append(d)
        rel.append([np.angle(hy[1]) - 2 * np.angle(hy[0]), np.angle(hy[2]) - 3 * np.angle(hy[0])])
    lv = np.array(lv)
    rel = np.array(rel)
    herr = np.abs(lv).mean()
    wob = lv.std(0).mean()
    # mean resultant length of the relative phases, in runs of 8 frames (90 ms), averaged
    coh = []
    for i in range(0, len(rel) - 8, 4):
        coh.append(np.abs(np.exp(1j * rel[i: i + 8]).mean(0)).mean())
    return herr, wob, np.mean(coh)


def main():
    engines = sys.argv[1:] or ["bibby"]
    sig = make_signals()
    cases = [(1.08, 0), (0.92, 0), (1.25, 0), (0.8, 0), (1.5, 0), (2, 0), (1, 3), (1, -3)]
    w = 26
    head = "".join("%*s" % (w, e) for e in engines)

    print("kick: punch dB / pre dB / shape\n%-12s%s" % ("", head))
    for s, p in cases:
        if p:
            continue
        row = ""
        for e in engines:
            y = render(e, "kick", s, p)
            row += "%*s" % (w, "%+5.2f %6.1f %5.3f" % kick_metrics(y, sig["kick"], s, KICKS))
        print("%-12s%s" % ("%gx" % s, row))

    print("\nb808: herr dB / wob dB / coh\n%-12s%s" % ("", head))
    for s, p in cases:
        row = ""
        for e in engines:
            y = render(e, "b808", s, p)
            ideal, f, a = b808(int(LEN808 * s * SR), s, 2 ** (p / 12))
            row += "%*s" % (w, "%5.2f %5.2f %5.3f" % harm_metrics(y, ideal, f, a, s, lambda c: False))
        print("%-12s%s" % ("%gx %+d" % (s, p), row))

    print("\nh808 (heavy, 24 harmonics): herr dB / wob dB / coh\n%-12s%s" % ("", head))
    for s, p in cases:
        row = ""
        for e in engines:
            y = render(e, "h808", s, p)
            ideal, f, a = b808(int(LEN808 * s * SR), s, 2 ** (p / 12), heavy=True)
            row += "%*s" % (w, "%5.2f %5.2f %5.3f" % harm_metrics(y, ideal, f, a, s, lambda c: False, 24))
        print("%-12s%s" % ("%gx %+d" % (s, p), row))

    print("\nk808: punch dB / kick shape / coh\n%-12s%s" % ("", head))
    for s, p in cases:
        row = ""
        for e in engines:
            y = render(e, "k808", s, p)
            ideal, f, a = b808(int(LEN808 * s * SR), s, 2 ** (p / 12))
            ons = [o for o in KICKS if o < LEN808 - 0.3]
            pu, pr = np.nan, np.nan
            if p == 0:
                pu, _, pr = kick_metrics(y, sig["k808"], s, ons)
            near = lambda c: any(0 <= c / SR - o * s < 0.35 * s for o in ons)  # noqa: E731
            _, _, coh = harm_metrics(y, ideal, f, a, s, near)
            row += "%*s" % (w, "%+5.2f %6.3f %5.3f" % (pu, pr, coh))
        print("%-12s%s" % ("%gx %+d" % (s, p), row))


if __name__ == "__main__":
    main()
