#!/bin/sh
# What CI runs, in order. Run from mm/:  scripts/ci.sh [build-dir]
#   1. clang-format check (no diffs allowed)
#   2. Debug build with ASan + UBSan, clang, -Werror on our targets
#   3. the GoogleTest suite under the sanitizers
#   4. the Python analysis tests (stdlib unittest)
set -eu
BUILD=${1:-build-ci}

echo "== clang-format"
find core io app log tests -name '*.h' -o -name '*.cpp' | xargs -r clang-format --dry-run --Werror

echo "== build (ASan + UBSan)"
cmake -S . -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_CXX_COMPILER=clang++ -DMM_SANITIZE=ON
cmake --build "$BUILD"

echo "== tests"
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1 \
    ctest --test-dir "$BUILD" --output-on-failure

if [ -d analysis/tests ]; then
    echo "== python"
    python3 -m unittest discover -s analysis/tests -t . -v
fi
