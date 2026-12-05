# ladder-mm

A market maker for Kalshi's daily AAA national gas price ladder
(`KXAAAGASD`), in C++20. It prices every strike of the ladder from one
probability distribution of the settlement value, so its quotes can never
contradict each other, and it logs every place the live ladder contradicts
itself.

Status: under construction. Not trading.

## Build and test

Linux (Ubuntu 24.04, as CI):

```
sudo sh scripts/install-deps.sh
scripts/ci.sh            # clang-format check, ASan+UBSan build, tests
```

Anywhere with Docker (this is how it is developed on Windows):

```
scripts/docker-ci.sh
```

Dependencies: libcurl and OpenSSL from the system; nlohmann/json,
IXWebSocket and GoogleTest fetched by CMake at pinned versions.

## Docs

- `docs/decisions.md`: every design decision, what was rejected, and why.
- `docs/open-questions.md`: what could not be confirmed, and the
  assumption made instead.
