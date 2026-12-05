#!/bin/sh
# System packages for building and testing ladder-mm on Ubuntu 24.04: the
# compiler, CMake, clang-format, and the two dependencies taken from the
# system (libcurl, OpenSSL). nlohmann/json, IXWebSocket and GoogleTest are
# fetched by CMake at pinned versions. Used by CI and by the local Docker
# image (scripts/Dockerfile), so both build the same way.
set -eu
export DEBIAN_FRONTEND=noninteractive
apt-get update -q
apt-get install -y -q --no-install-recommends \
    build-essential clang libclang-rt-18-dev clang-format cmake ninja-build git ca-certificates \
    libcurl4-openssl-dev libssl-dev python3 g++-14
# g++-14: clang uses the newest libstdc++ it finds, and the GitHub runner
# has GCC 14. Without it here the local image builds against libstdc++ 13,
# whose headers include more of each other, so a missing #include passes
# locally and fails in CI.
