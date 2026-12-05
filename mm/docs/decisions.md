# Design decisions

One entry per decision: what, why, what was rejected. Newest last.

## D1. Lives in the PMDE repo, under `mm/`, with its own CI workflow

**What.** `pmde/mm/` is a self-contained CMake project. `.github/workflows/mm.yml`
runs only when `mm/**` changes.
**Why.** It reuses PMDE's recordings (`opens/sessions/`, Step 0) and its
record format, and the plan places it at `pmde/mm`.
**Rejected.** A separate repo: two places to keep the record format in step,
for no gain yet. It can be split out with `git subtree split` later.

## D2. Build and CI: one script, run the same way in CI and in Docker

**What.** `scripts/ci.sh` is the whole of CI: clang-format check, a Debug build
with clang, ASan and UBSan (`-fno-sanitize-recover=all`, so any UB report
fails), the tests, then the Python analysis tests. GitHub Actions runs it on
ubuntu-24.04; `scripts/docker-ci.sh` runs it in an ubuntu:24.04 container.
**Why.** "CI green" should be checkable before pushing, and the development
machine is Windows (MinGW g++ 7.3: no C++20, no ASan).
**Rejected.** Separate sanitizer and release jobs: no release build exists yet
to protect.

## D3. Dependencies: system libcurl/OpenSSL, pinned fetches for the rest

**What.** libcurl and OpenSSL come from the OS (security updates arrive with
it). nlohmann/json (3.11.3, SHA-256 pinned), IXWebSocket (v11.4.5) and
GoogleTest (1.15.2) come in through FetchContent. IXWebSocket is built with
OpenSSL for TLS and with zlib off, so it adds no fifth dependency.
**Why.** Reproducible versions with no package manager to install.
**Rejected.** vcpkg/Conan: a second build system to learn and keep working.

## D4. Warnings are errors on our code only

**What.** `mm_strict(target)` adds `-Wall -Wextra -Wpedantic -Werror
-Wconversion -Wsign-conversion -Wshadow` to our targets.
`-Wconversion` is there because prices are `int32_t` and sizes `int64_t`:
a silent narrowing is exactly the bug it catches.
**Rejected.** Global `-Werror`: a new compiler warning in a dependency would
break the build for nothing we control.
