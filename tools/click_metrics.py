# Copyright 2026 runner-66.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""
Single-click transient metrics.

  python3 -I tools/click_metrics.py [r ...]        default: 1.5 2 2.5 3 4 5 6.5 8
  ENGINES="bibby crisp"                            crisp = with crisp highs at 1

For each factor, renders one 0.9 click at 1.0 s through Bibby and reports, around the ideal
output time 1.0 s * r:
  offset   sample offset of the 5% cumulative-energy point from the ideal time
  spread   ms between the 5% and 95% cumulative-energy points (90% energy spread)
  pre      % of the click's energy that arrives more than 2 ms before the ideal time
  tail     ms from the peak until the envelope stays below -40 dB of the peak
  peak     output peak (source 0.9)
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import common  # noqa: E402
import wavio  # noqa: E402

SR = common.SR
OUT = common.out_dir("clicks")
ENGINES = os.environ.get("ENGINES", "bibby").split()


def render(engine, src, dst, r):
    args = ["--stretch", str(r)] + (["--crisp", "1"] if engine == "crisp" else [])
    return common.render(src, dst, args)


def measure(y, r):
    c = int(round(SR * 1.0 * r))
    w = int(0.3 * SR * max(1, r / 2))
    seg = y[max(0, c - w): c + w]
    e = seg ** 2
    tot = e.sum()
    if tot == 0:
        return dict(offset=np.nan, spread=np.nan, pre=np.nan, tail=np.nan, peak=0)
    cum = np.cumsum(e) / tot
    i5, i95 = np.searchsorted(cum, 0.05), np.searchsorted(cum, 0.95)
    off = i5 - (c - max(0, c - w))
    pre = e[: max(0, (c - max(0, c - w)) - int(0.002 * SR))].sum() / tot
    env = np.abs(seg)
    pk = int(np.argmax(env))
    above = np.nonzero(env[pk:] > env[pk] * 0.01)[0]
    tail = (above[-1] if len(above) else 0) / SR * 1000
    return dict(offset=int(off), spread=(i95 - i5) / SR * 1000, pre=100 * pre, tail=tail, peak=float(env[pk]))


def main():
    rs = [float(a) for a in sys.argv[1:]] or [1.5, 2, 2.5, 3, 4, 5, 6.5, 8]
    os.makedirs(OUT, exist_ok=True)
    x = np.zeros((int(SR * 2.0), 2), np.float32)
    x[SR] = 0.9
    src = os.path.join(OUT, "click.wav")
    wavio.write(src, x, SR)
    print(f"{'r':>5s} {'engine':>9s} {'offset':>7s} {'spread':>8s} {'pre%':>6s} {'tail':>7s} {'peak':>6s}")
    for r in rs:
        for eng in ENGINES:
            y = render(eng, src, os.path.join(OUT, f"click_{eng}_{r}.wav"), r)
            m = measure(y, r)
            print(f"{r:5g} {eng:>9s} {m['offset']:7d} {m['spread']:6.1f}ms {m['pre']:6.1f} {m['tail']:5.0f}ms {m['peak']:6.3f}")


if __name__ == "__main__":
    main()
