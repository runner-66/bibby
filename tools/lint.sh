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
