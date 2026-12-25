#!/bin/sh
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

# Pushes the given bibby_tests binaries to a running emulator or phone and runs each one. Stops at the first
# failure. For CI (see .github/workflows/ci.yml) and for trying a build by hand:
#
#   tools/android-run-tests.sh build-android-arm64-v8a/bibby_tests
#
# The binaries come from a build with -DBIBBY_TOOLS=ON (see docs/testing.md).

set -eu
n=0
for binary in "$@"; do
  n=$((n + 1))
  target=/data/local/tmp/bibby_tests_$n
  adb push "$binary" "$target" > /dev/null
  adb shell chmod +x "$target"
  echo "== $binary"
  adb shell "$target"
done
