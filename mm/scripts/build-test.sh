#!/bin/sh
# Format, build and test (no format check): the inner loop. Run from mm/.
set -eu
BUILD=${1:-build-ci}
sh scripts/format.sh
cmake -S . -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=clang++ -DMM_SANITIZE=ON >/dev/null
if ! cmake --build "$BUILD" >"$BUILD/build.log" 2>&1; then
    grep -v '^\[' "$BUILD/build.log"
    exit 1
fi
ctest --test-dir "$BUILD" --output-on-failure 2>&1 | grep -v '^ *Start\|Passed' | tail -n 40
