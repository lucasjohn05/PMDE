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

## D5. Scope: the national ladder only

**What.** ladder-mm trades `KXAAAGASD` and nothing else.
**Why.** It is the only gas *ladder* Kalshi lists (docs/contract.md): the
state ladders stopped after 2026-11-14. The state change-bucket markets are
a different contract with different rules.
**Rejected.** Quoting the state buckets as well: a second contract
mapping, for markets that mostly trade in the minutes after the open.

## D6. Paper fills come from REST trades, not a recorded trade stream

**What.** PMDE records books only. Paper fills use trades fetched from
`GET /markets/trades` after the session (`created_time` in microseconds,
`taker_book_side` for direction).
**Why.** Step 0 had to start recording the same day. Trades are a public,
permanent record, and fetching them later loses nothing. Book deltas are
not kept anywhere.
**Rejected.** Adding the `trade` channel to PMDE's capture: more Go
changes, for data that REST already keeps.

## D7. Fees: charge the maker fee and round up to the cent until confirmed

**What.** P&L charges makers 0.0175 x C x P x (1-P), rounded up to the
cent per order (open-questions Q2, Q3).
**Why.** Either error should make results look worse, not better.
