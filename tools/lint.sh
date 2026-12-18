#!/usr/bin/env bash
# Formatting and static checks, the same ones CI runs.
#
#   tools/lint.sh            check only, non-zero exit if anything is off
#   tools/lint.sh --fix      reformat the files in place, then check
#
# Needs clang-format and clang-tidy. clang-tidy reads a build directory's compile_commands.json
# (BUILD=build by default, configured with -DCMAKE_EXPORT_COMPILE_COMMANDS=ON if it is missing).

set -euo pipefail
cd "$(dirname "$0")/.."

BUILD=${BUILD:-build}
FILES=$(git ls-files 'src/*.cpp' 'src/*.h' 'include/*.h' 'cli/*.cpp' 'bench/*.cpp' 'tests/*.cpp'; ls src/limiter.* 2>/dev/null)
FILES=$(echo "$FILES" | sort -u)

if [ "${1:-}" = "--fix" ]; then
  # shellcheck disable=SC2086
  clang-format -i $FILES
fi

echo "clang-format"
# shellcheck disable=SC2086
clang-format --dry-run -Werror $FILES

[ -f "$BUILD/compile_commands.json" ] || cmake -S . -B "$BUILD" -DCMAKE_EXPORT_COMPILE_COMMANDS=ON >/dev/null
echo "clang-tidy"
# shellcheck disable=SC2086
clang-tidy -p "$BUILD" --quiet $(echo "$FILES" | grep '\.cpp$')
