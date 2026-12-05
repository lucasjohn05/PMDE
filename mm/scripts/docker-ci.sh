#!/bin/sh
# Run scripts/ci.sh (or another script given as $1) inside the local CI
# image, with the build directory in a named volume so FetchContent and
# object files are reused between runs. Run from mm/.
set -eu
docker image inspect ladder-mm-ci >/dev/null 2>&1 ||
    docker build -t ladder-mm-ci -f scripts/Dockerfile scripts
SRC=$(pwd -W 2>/dev/null || pwd)
MSYS_NO_PATHCONV=1 docker run --rm -v "$SRC":/src -v ladder-mm-build:/build -w /src \
    ladder-mm-ci sh "${1:-scripts/ci.sh}" /build
