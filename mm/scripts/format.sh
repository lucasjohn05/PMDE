#!/bin/sh
# Rewrite every C++ file in place with clang-format. Run from mm/.
set -eu
find core io app log tests -name '*.h' -o -name '*.cpp' | xargs -r clang-format -i
