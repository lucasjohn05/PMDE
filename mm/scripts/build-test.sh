#!/bin/sh
# Format, build and test (no format check): the inner loop. Run from mm/.
set -eu
BUILD=${1:-build-ci}
sh scripts/format.sh
cmake -S . -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=clang++ -DMM_SANITIZE=ON >/dev/null
cmake --build "$BUILD" 2>&1 | grep -v '^\[' || true
ctest --test-dir "$BUILD" --output-on-failure 2>&1 | tail -n 25
