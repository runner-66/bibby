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
Measure time-stretch renders, alone or against a reference.

  analyze.py metrics <source.wav> <render.wav> --stretch S [--pitch ST]
  analyze.py compare <reference.wav> <candidate.wav>
  analyze.py report  <out_dir>        (table over every render in a run)

Metrics (source vs render):
  len_ratio      render length / source length (should be ~= stretch, plus latency)
  latency_ms     lag that best aligns render envelope with the time-scaled source envelope
  rms_ratio_db   overall level change
  pitch_err_ct   dominant-partial pitch error in cents vs expected (tonal signals)
  env_corr       correlation of time-scaled source envelope with render envelope
  onset_smear_ms mean 10%->90% rise time of the render's onsets (transient sharpness)
  phasiness      mean inter-frame magnitude flutter of stable partials (lower is better)
  lsd_db         log-spectral distance between time-scaled source spectrogram and render

Comparison (reference vs candidate, both renders of the same job):
  lsd_db, env_corr, len_diff, latency_diff_ms, spectral centroid difference.
"""
import argparse
import glob
import json
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import wavio  # noqa: E402

N_FFT = 2048
HOP = 256


def mono(x):
    return x.mean(1) if x.ndim == 2 else x


def stft_mag(x, n=N_FFT, hop=HOP):
    if len(x) < n:
        x = np.pad(x, (0, n - len(x)))
    w = np.hanning(n).astype(np.float32)
    frames = 1 + (len(x) - n) // hop
    idx = np.arange(n)[None, :] + hop * np.arange(frames)[:, None]
    return np.abs(np.fft.rfft(x[idx] * w, axis=1))


def envelope(x, sr, ms=5):
    hop = max(1, int(sr * ms / 1000))
    n = len(x) // hop
    return np.sqrt((x[: n * hop].reshape(n, hop) ** 2).mean(1) + 1e-12), hop


def resample_linear(y, n):
    if len(y) == 0:
        return np.zeros(n)
    return np.interp(np.linspace(0, len(y) - 1, n), np.arange(len(y)), y)


def best_lag(a, b, max_lag):
    """Lag (in samples of a/b) maximising correlation of b shifted against a."""
    best, best_c = 0, -np.inf
    for lag in range(-max_lag, max_lag + 1):
        if lag >= 0:
            aa, bb = a[: len(a) - lag], b[lag:]
        else:
            aa, bb = a[-lag:], b[: len(b) + lag]
        m = min(len(aa), len(bb))
        if m < 8:
            continue
        aa, bb = aa[:m] - aa[:m].mean(), bb[:m] - bb[:m].mean()
        c = (aa * bb).sum() / (np.sqrt((aa * aa).sum() * (bb * bb).sum()) + 1e-12)
        if c > best_c:
            best, best_c = lag, c
    return best, best_c


def dominant_freq(x, sr):
    if len(x) < 2:
        return 0.0
    seg = x[len(x) // 4: 3 * len(x) // 4]
    if len(seg) < 4096:
        seg = x
    n = 1 << int(np.ceil(np.log2(max(len(seg), 2))))
    s = np.abs(np.fft.rfft(seg * np.hanning(len(seg)), n))
    k = int(np.argmax(s[1:])) + 1
    if 1 <= k < len(s) - 1:  # parabolic interpolation on log magnitude
        a, b, c = np.log(s[k - 1:k + 2] + 1e-12)
        k = k + 0.5 * (a - c) / (a - 2 * b + c + 1e-12)
    return k * sr / n


def onset_rise_ms(x, sr):
    env, hop = envelope(x, sr, ms=0.5)
    d = np.diff(env)
    thr = d.mean() + 4 * d.std()
    onsets = np.nonzero((d[1:-1] > thr) & (d[1:-1] >= d[:-2]) & (d[1:-1] >= d[2:]))[0] + 1
    rises, last = [], -10**9
    for o in onsets:
        if o - last < int(50 / 0.5):
            continue
        last = o
        lo, hi = max(0, o - 40), min(len(env), o + 120)
        seg = env[lo:hi]
        peak = seg.max()
        base = seg[: max(1, o - lo - 10)].min() if o - lo > 10 else seg.min()
        if peak <= base * 2:
            continue
        r10 = np.argmax(seg >= base + 0.1 * (peak - base))
        r90 = np.argmax(seg >= base + 0.9 * (peak - base))
        rises.append((r90 - r10) * hop / sr * 1000)
    return float(np.mean(rises)) if rises else float("nan"), len(rises)


def phasiness(x):
    m = stft_mag(x)
    if len(m) < 4:
        return float("nan")
    peak_bins = np.argsort(m.mean(0))[-5:]
    tr = m[:, peak_bins]
    trim = len(tr) // 8
    tr = tr[trim: len(tr) - trim]
    return float(np.mean(np.std(tr, 0) / (np.mean(tr, 0) + 1e-9)))


def lsd(a_mag, b_mag):
    n = min(len(a_mag), len(b_mag))
    if n == 0:
        return float("nan")
    a, b = np.log10(a_mag[:n] ** 2 + 1e-10), np.log10(b_mag[:n] ** 2 + 1e-10)
    return float(np.mean(np.sqrt(np.mean((10 * (a - b)) ** 2, 1))))


def metrics(src_path, out_path, stretch, pitch_st=0.0):
    src, sr = wavio.read(src_path)
    out, sr_o = wavio.read(out_path)
    if sr != sr_o:
        raise SystemExit("sample rate mismatch; resample first")
    s, o = mono(src), mono(out)
    res = {"len_ratio": len(o) / len(s)}
    es, hop = envelope(s, sr)
    eo, _ = envelope(o, sr)
    target = resample_linear(es, int(len(es) * stretch))
    lag, corr = best_lag(target, eo, max_lag=int(0.3 * sr / hop))
    res["latency_ms"] = lag * hop / sr * 1000
    res["env_corr"] = float(corr)
    # A render that lands early (negative lag) is padded, as compare() does
    aligned = o[lag * hop:] if lag >= 0 else np.pad(o, (-lag * hop, 0))
    aligned = aligned[: int(len(s) * stretch)]  # drop the harness's silent tail
    res["rms_ratio_db"] = float(20 * np.log10((np.sqrt(np.mean(aligned ** 2)) + 1e-12) / (np.sqrt(np.mean(s ** 2)) + 1e-12)))
    f_src, f_out = dominant_freq(s, sr), dominant_freq(aligned, sr)
    expected = f_src * 2 ** (pitch_st / 12)
    res["pitch_err_ct"] = float(1200 * np.log2(f_out / expected)) if f_out > 0 and expected > 0 else float("nan")
    res["onset_smear_ms"], res["onsets"] = onset_rise_ms(aligned, sr)
    res["src_onset_smear_ms"], _ = onset_rise_ms(s, sr)
    res["phasiness"] = phasiness(aligned)
    ms_ = stft_mag(s)
    mo = stft_mag(aligned)
    idx = np.clip((np.arange(int(len(ms_) * stretch)) / stretch).astype(int), 0, len(ms_) - 1)
    if pitch_st:  # shift source spectrogram bins to the expected pitch
        f = 2 ** (pitch_st / 12)
        bins = np.arange(ms_.shape[1])
        ms_ = np.stack([np.interp(bins / f, bins, row, right=0) for row in ms_])
    res["lsd_db"] = lsd(ms_[idx], mo)
    return res


def compare(ref_path, cand_path):
    r, sr = wavio.read(ref_path)
    c, _ = wavio.read(cand_path)
    r, c = mono(r), mono(c)
    er, hop = envelope(r, sr)
    ec, _ = envelope(c, sr)
    lag, corr = best_lag(er, ec, max_lag=int(0.3 * sr / hop))
    c_al = c[max(0, lag * hop):] if lag >= 0 else np.pad(c, (-lag * hop, 0))
    mr, mc = stft_mag(r), stft_mag(c_al)

    def centroid(m):
        f = np.arange(m.shape[1])
        return float(np.mean((m * f).sum(1) / (m.sum(1) + 1e-9))) * sr / N_FFT

    return {
        "len_diff": len(c) - len(r),
        "latency_diff_ms": lag * hop / sr * 1000,
        "env_corr": float(corr),
        "lsd_db": lsd(mr, mc),
        "centroid_diff_hz": centroid(mc) - centroid(mr),
    }


def report(out_dir):
    rows = []
    for meta in sorted(glob.glob(os.path.join(out_dir, "*.json"))):
        with open(meta) as f:
            rows.append(json.load(f))
    if not rows:
        raise SystemExit("no *.json results in " + out_dir)
    cols = ["signal", "mode", "stretch", "pitch", "len_ratio", "latency_ms", "env_corr", "rms_ratio_db",
            "pitch_err_ct", "onset_smear_ms", "src_onset_smear_ms", "phasiness", "lsd_db"]
    print(" ".join(f"{c[:12]:>12s}" for c in cols))
    for r in rows:
        cells = []
        for c in cols:
            v = r.get(c, "")
            v = float("nan") if v is None else v
            cells.append(f"{v:12.3f}" if isinstance(v, float) else f"{str(v)[:12]:>12s}")
        print(" ".join(cells))


def clean(res):
    """NaN and Inf are not valid JSON: write them as null."""
    return {k: (None if isinstance(v, float) and not np.isfinite(v) else v) for k, v in res.items()}


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    m = sub.add_parser("metrics")
    m.add_argument("source")
    m.add_argument("render")
    m.add_argument("--stretch", type=float, required=True)
    m.add_argument("--pitch", type=float, default=0.0)
    m.add_argument("--json", help="also write results here, merged with --tag key=value pairs")
    m.add_argument("--tag", action="append", default=[])
    c = sub.add_parser("compare")
    c.add_argument("reference")
    c.add_argument("candidate")
    r = sub.add_parser("report")
    r.add_argument("out_dir")
    a = ap.parse_args()
    if a.cmd == "metrics":
        res = metrics(a.source, a.render, a.stretch, a.pitch)
        for kv in a.tag:
            k, v = kv.split("=", 1)
            res[k] = v
        if a.json:
            with open(a.json, "w") as f:
                json.dump(clean(res), f, indent=1)
        print(json.dumps(clean(res), indent=1))
    elif a.cmd == "compare":
        print(json.dumps(compare(a.reference, a.candidate), indent=1))
    else:
        report(a.out_dir)


if __name__ == "__main__":
    main()
