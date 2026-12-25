#!/usr/bin/env bash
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

# Formatting and static checks, the same ones CI runs.
#
#   tools/lint.sh            check only, non-zero exit if anything is off
#   tools/lint.sh --fix      reformat the files in place, then check
#
# The browser demo in web/ is also checked with ruff, ESLint, Stylelint and html-validate.
#
# Needs clang-format, clang-tidy, ruff and Node (run "npm ci --prefix web" once). clang-tidy reads a build directory's compile_commands.json
# (BUILD=build by default, configured with -DCMAKE_EXPORT_COMPILE_COMMANDS=ON if it is missing).

set -euo pipefail
cd "$(dirname "$0")/.."

BUILD=${BUILD:-build}

# clang-format output differs between releases, so say so when yours is not the one CI uses.
want=$(sed -n 's/^clang-format==\(.*\)$/\1/p' tools/lint-requirements.txt)
have=$(clang-format --version | sed -n 's/.*version \([0-9.]*\).*/\1/p')
if [ "${have%%.*}" != "${want%%.*}" ]; then
  echo "note: clang-format $have here, CI uses $want (tools/lint-requirements.txt). Differences may be the version." >&2
fi
FILES=$(git ls-files 'src/*.cpp' 'src/*.h' 'include/*.h' 'cli/*.cpp' 'bench/*.cpp' 'tests/*.cpp'; ls web/host.cpp; ls src/limiter.* 2>/dev/null)
FILES=$(echo "$FILES" | sort -u)
# The test app's JNI code needs the NDK's headers, so clang-tidy leaves it out and clang-format checks it
FORMAT_ONLY=$(ls android/app/src/main/cpp/*.cpp)

if [ "${1:-}" = "--fix" ]; then
  # shellcheck disable=SC2086
  clang-format -i $FILES $FORMAT_ONLY
  ruff format web
fi

echo "clang-format"
# shellcheck disable=SC2086
clang-format --dry-run -Werror $FILES $FORMAT_ONLY

[ -f "$BUILD/compile_commands.json" ] || cmake -S . -B "$BUILD" -DCMAKE_EXPORT_COMPILE_COMMANDS=ON >/dev/null
echo "clang-tidy"
# shellcheck disable=SC2086
clang-tidy -p "$BUILD" --quiet $(echo "$FILES" | grep '\.cpp$' | grep -v '^web/')
# host.cpp only builds with Emscripten, so it is not in the compile commands. Its wasm import attributes mean
# nothing to a native compiler.
clang-tidy --quiet web/host.cpp -- -std=c++17 -Iinclude -Wno-unknown-attributes

echo "ruff"
ruff check web
ruff format --check web

echo "eslint, stylelint, html-validate"
npm run --silent --prefix web lint
