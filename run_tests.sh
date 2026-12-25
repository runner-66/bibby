#!/usr/bin/env bash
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

# Render the test corpus through Bibby and measure every render.
#
#   ./run_tests.sh                     full matrix, plain and full (formant hold and crisp highs)
#   MODES=bibby ./run_tests.sh         only plain
#   STRETCHES="0.5 2" PITCHES=0 SIGNALS="drums clicks" ./run_tests.sh
#
# Modes: bibby is the plain engine. bibbyfull adds formant hold (--formant 0, source formants kept)
# and crisp highs (--crisp 1).
#
# Results: out/<mode>/<signal>_s<stretch>_p<pitch>.{wav,json,positions.txt}, and a table in
# out/<mode>/REPORT.txt. To compare two builds, run once, move out/<mode> aside, rebuild, run
# again, and use tools/analyze.py compare on pairs of renders.

set -euo pipefail
cd "$(dirname "$0")"

MODES=${MODES:-"bibby bibbyfull"}
STRETCHES=${STRETCHES:-"0.5 0.75 1 1.5 2 3 4 8"}
PITCHES=${PITCHES:-"0 -12 7"}
SIGNALS=${SIGNALS:-""}

BIBBY=build/bibby_run
# Show build output only when the build fails
if ! log=$(cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release 2>&1 && ninja -C build 2>&1); then
  echo "$log" >&2
  echo "build failed" >&2
  exit 1
fi
[ -n "$(ls signals/*.wav 2>/dev/null)" ] || python3 -I tools/gen_signals.py signals

if [ -z "$SIGNALS" ]; then
  SIGNALS=$(for f in signals/*.wav; do basename "$f" .wav; done)
fi

for mode in $MODES; do
  mkdir -p "out/$mode"
  for sig in $SIGNALS; do
    for s in $STRETCHES; do
      for p in $PITCHES; do
        # pitch tests only at a few stretch factors to keep the matrix small
        if [ "$p" != 0 ] && [ "$s" != 1 ] && [ "$s" != 2 ]; then continue; fi
        base="out/$mode/${sig}_s${s}_p${p}"
        "$BIBBY" "signals/$sig.wav" "$base.wav" $([ "$mode" = bibbyfull ] && echo "--formant 0 --crisp 1") \
          --stretch "$s" --pitch "$p" --positions "$base.positions.txt" 2>"$base.log" \
          || { echo "FAILED: $base (see $base.log)"; continue; }
        python3 -I tools/analyze.py metrics "signals/$sig.wav" "$base.wav" --stretch "$s" --pitch "$p" \
          --json "$base.json" --tag signal="$sig" --tag mode="$mode" --tag stretch="$s" --tag pitch="$p" >/dev/null
        echo "ok $base"
      done
    done
  done
  python3 -I tools/analyze.py report "out/$mode" | tee "out/$mode/REPORT.txt"
done
