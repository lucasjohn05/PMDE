# ladder-mm

A C++ market maker for Kalshi's daily AAA gas price ladders. It prices the whole
ladder from ONE probability distribution and quotes every strike from it, so quotes
never contradict each other. It also logs every place the live ladder contradicts itself.

Goal: 4 weeks of small live trading (Jan 5 to Feb 1, 2027) with honest results:
P&L after fees, markouts, calibration vs market mid, ladder inconsistencies found.
This repo will be public and read by trading firm engineers. Code quality and
clarity matter more than features.

## How we work
- Build straight through the steps without stopping for review. Commit after each step with a clear message.
- Keep docs/decisions.md: one short entry per design decision (what, why, what was rejected). I'll read it later to learn the code for interviews.
- Every step ends with tests passing and CI green before starting the next. Don't skip or weaken tests to go faster.
- Never invent Kalshi API behavior. If a field, endpoint, fee, or contract rule can't be confirmed from the docs or a live response, write it in docs/open-questions.md, pick the safest assumption, and keep going.
- Never place a live order. mm_live defaults to --dry-run. Only I turn it off.

## Stack
- C++20, CMake, GoogleTest.
- Dependencies, and only these unless I approve another: libcurl, OpenSSL, nlohmann/json, IXWebSocket.
- clang-format, -Wall -Wextra -Werror. CI (GitHub Actions) builds and runs tests with ASan and UBSan.

## Hard rules
- Prices are integers: `int32_t` basis points of a dollar (0 to 10000), same as PMDE. No floating-point prices anywhere outside the probability model. Convert at the edge.
- Quantities are integer contracts.
- `core/` has NO I/O, NO clocks, NO threads. Everything in core is a deterministic function of events. Replay and live run the same core code.
- No Exchange interface or virtual dispatch for venues. Kalshi only. Concrete types.
- Threads: one I/O thread per connection pushes events into a bounded queue; one strategy thread consumes. If the queue is full, the I/O thread drops the event, counts the drop, and marks the book stale until a fresh snapshot (same rule as PMDE). Never quote off a stale book.
- Risk checks run before every order send and cannot be bypassed by a flag except `--dry-run`, which sends nothing.
- Secrets: API key ID and private key path come from env vars. Never log them, never commit them. `.gitignore` covers `*.pem`, `.env`.

## Layout
core/      book, ladder_model, consistency, quoter, risk, inventory, fill_sim, events
io/        kalshi_rest (auth + orders), kalshi_ws (book + fills), replay_reader (PMDE JSONL)
app/       mm_replay (backtest on recorded data), mm_live (--dry-run by default)
log/       event log writer: JSONL of every quote, cancel, fill, fair value, risk reject
analysis/  Python: markouts, calibration, P&L, inconsistency report (Python is fine here)
config/    YAML or JSON: series, strikes, limits, fees, model params path

## The model boundary
The engine does not forecast gas prices. My existing gas model (pmde/gas) writes a
daily params file: the forecast distribution of the settlement value (mean, sigma,
optionally degrees of freedom for a Student-t). `ladder_model` turns that into a
probability for every strike. Read the contract terms to confirm what each strike
pays on (above, below, or a range) and what the settlement source and time are
before writing this mapping.
