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
The engine does not forecast gas prices. My gas model (pmde/gas) gives P(above strike)
for every strike of the ladder: the paper trader writes it before the open to
/opt/gas/state/days/<date>.json, and `gas.mm_params` turns a copy into the daily params
file (docs/model-params.md). The file carries the per-strike probabilities, the range
of thresholds c (strike minus yesterday's value) where the model's regressions are
fitted to the day's inputs (nationally -2.5c to +6.0c), and the model's walk-forward
mean absolute calibration error at each threshold. `ladder_model` turns that into a
fair value per strike, with three rules:
1. Monotone: before quoting, P(above) is made non-increasing across strikes by
   isotonic regression (pool adjacent violators). Log how much each strike moved.
2. Fitted range only: never quote a strike whose threshold is outside the fitted
   range, or that the model gave no probability for. Log the skips.
3. Width: half-spread per strike = max(min_half_spread, k x the calibration error at
   its threshold); k and min_half_spread are configurable (defaults 1.0 and 1c).
By default the quoted fair is the market's mid moved toward the model by w
(docs/decisions.md D45), and w = 0 (D46): the mid itself, with the model deciding
only which rungs are quoted. `"fair": {"mode": "model"}` quotes the model alone.
The engine never fits a distribution. A parametric forecast (mean, sigma, df) from the
gas model is future work (docs/open-questions.md, Q1). Before anything goes live, the
model's probabilities must beat the market's opening mid (docs/edge-check.md).
