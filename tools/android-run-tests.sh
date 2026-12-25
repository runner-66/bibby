#!/bin/sh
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
