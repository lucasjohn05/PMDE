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

## D8. Units: four integer types, named for what they hold

**What.** `Price` (int32 bps), `SizeCenti` (int64 hundredths of a contract:
the market's sizes, which Kalshi reports with two decimals), `Contracts`
(int32 whole contracts: ours), `Money` (int64 ten-thousandths of a dollar,
so Price x Contracts is Money with no conversion), `StrikeE4` (int32 strike
in ten-thousandths of a dollar). Decimal strings from Kalshi ("0.4100",
"1013.00", "3.485") are parsed exactly by `core/strike.h`: no `stod`.
**Why.** Kalshi's sizes became fractional (`count_fp`), and the rule says
our quantities are whole contracts. Two types keep "theirs" and "ours"
apart. A strike as a float would make `3.485` a value that never compares
equal to itself after arithmetic.
**Rejected.** `double` anywhere outside the model. One `Size` type for both.
**Since revised.** Kalshi fills our orders fractionally too, so our fills
and positions are now `SizeCenti` as well, and `Contracts` is for order
sizes and limits only (D30).

## D9. The book keeps Kalshi's two bid books as published

**What.** `OrderBook` stores YES bids and NO bids in `std::map`s, as Kalshi
sends them, and converts NO bids to YES asks (10000 - p) only when asked.
Snapshot -> trusted. A stale event, or a delta that cannot apply (size
below zero, price out of range), -> untrusted, and later deltas are
ignored until the next snapshot.
**Why.** A delta names a side and a price on that side; converting at the
door would mean converting twice and invites an off-by-complement bug. A
book that has missed a delta must never be read (CLAUDE.md).
**Rejected.** A flat array of 101 levels: faster, but it hardcodes the
1-cent grid, and a 17-rung ladder updating a few times a second does not
need it.

## D10. P(V > K) shifts the strike by half a grid step

**What.** `P(V > K) = 1 - F(K + 0.00005)`, not `1 - F(K)`.
**Why.** V is AAA's value rounded to $0.0001, and a value exactly on a
strike settles No. With strikes $0.005 apart, landing on one is not rare.
The shift gives that mass to No, as the rule does.
**Rejected.** Ignoring the grid. With a small sigma it misprices the rung
nearest the mean by up to the probability of a tie.

## D11. Monotone by construction: one CDF, then a running minimum

**Superseded by D42**: the engine no longer has a CDF; monotonicity comes from an isotonic fit.

**What.** Every strike's probability comes from the same distribution,
evaluated at ascending strikes. A running minimum then guards against
the CDF's last-bit noise, and the rounding to bps is monotone too.
**Why.** "Quotes never contradict each other" starts with fair values
that cannot. A test checks this on 200 random distributions and 241
strikes each.
**Rejected.** Fitting each strike separately and repairing afterwards.
That is where the gas model's grid of logistic fits needs a `monotone()`
pass.

## D12. Student-t CDF written here, via the incomplete beta

**Superseded by D42**: the t CDF left the engine with the parametric params.

**What.** `student_t_cdf` uses the regularized incomplete beta function
(Lentz continued fraction, Numerical Recipes 6.4), about 60 lines. It is
tested against the closed forms at df = 1 and 2, a table value, and the
normal limit.
**Why.** No math library is allowed beyond the four dependencies, and the
standard library has `erfc` and `lgamma` but no t distribution.
**Rejected.** Approximating the t by a normal with a fatter sigma: fat
tails are the point of the t.

## D13. Consistency: every pair of rungs, walked through depth, with fees

**What.** `find_violations` checks every pair (i < j), not just neighbours,
for a bid on the harder rung above the ask on the easier one. It reports
the edge, the size at the best prices, and the size, gross and net of
taker fees from walking both books while the cross lasts.
**Why.** For digital "above" rungs, any non-increasing sequence of
probabilities is a valid distribution. So this breach is the *only* static
arbitrage, and a breach between rungs 1 and 3 can exist while 1-2 and 2-3
are fine (when rung 2's book is empty or stale). A cross is only worth
reporting with its size and its cost after fees.
**Rejected.** Neighbours only: misses exactly the case above. Checking
butterfly or convexity conditions: those are no-arbitrage conditions for
call prices, not for digitals.

## D14. Replay order: the file's order for books, time order for trades

**What.** `ReplaySource` emits book lines in file order (each connection's
seq order) and slots each trade in before the first book line with a
later Kalshi time. Lines without `ts_ms` are timed at `recv_ms` plus the
last seen `ts_ms - recv_ms`.
**Why.** Sorting book lines by time would reorder deltas from different
connections or with equal timestamps, and a book applied out of order is
wrong. Trades come from REST with Kalshi's clock, so they must be placed by
Kalshi's clock, and PMDE's host clock was 2.7 s off in the smoke test.
**Rejected.** Sorting everything by `recv_ms`: puts a different clock on
the two streams.

## D15. A line PMDE marked stale is a stale event, whatever its type

**What.** Any session line with a `stale` reason becomes `BookStale`. A
delta PMDE could not apply is not applied in the replay either.
**Why.** PMDE has already decided the book is broken there. The replay
must not trust a book PMDE did not.

## D16. Violations are tracked as episodes

**What.** `ViolationTracker` turns the after-every-event list of
violations into episodes: a rung pair from first seen to gone, with its
first and worst edge, sizes, and gross and net crossable value.
**Why.** "How often, how long, how big, and worth taking after fees?" is
the question. A list of every event that saw a violation answers none of
it directly.

## D17. One `Strategy` object, driven by replay and live alike

**What.** `core/strategy.h` takes events (books, params, execution reports,
time) and returns an `Output`: actions (place, cancel) and log records. It
never reads a clock, sends anything or writes a file. `mm_replay` feeds it a
recording and a simulated exchange; `mm_live` feeds it the websocket and the
REST client.
**Why.** The backtest is only evidence if it runs the code that trades.
Returning actions instead of calling an exchange also makes every decision
testable as a value (`strategy_test.cpp`).
**Rejected.** Callbacks into an exchange object: harder to test and to
replay, and the CLAUDE.md rules out an exchange interface anyway.

## D18. Quote width: base plus the fair value's sensitivity to the mean error

**Superseded by D42**: width now comes from the model's calibration error.

**What.** half-spread = base (2c) + k x |P(K; mean + se) - P(K; mean - se)| / 2,
capped (20c). `mean_se` comes from the params file.
**Why.** "Width scales with model uncertainty" has to mean something per
strike. A 1c error in the mean moves the at-the-money rung's fair value by
tens of cents, and a deep wing's by nothing. This puts the width where the
risk is.
**Rejected.** Width proportional to sigma: the same on every rung. Width
proportional to p(1-p): ignores how wrong the model might be.

## D19. Inventory skew on two levels: the rung and the ladder

**What.** reservation = fair - a x (position on this rung) - b x (net YES
across the ladder).
**Why.** Every rung is a bet that V is high, so a long on one rung is partly
hedged by a short on another, and the ladder's net YES is the directional
risk. The per-rung term still pushes each rung's own inventory back toward
zero.
**Rejected.** A delta-weighted net (each rung's dP/dmean). It is better in
theory, but adds model dependence to the risk number and is harder to
check by hand. Noted as a possible upgrade.

## D20. Our quotes are made consistent by moving them away from the market

**What.** After per-rung quoting: cap bids so they never rise with the
strike (lower the harder rung's bid), floor asks so they never rise with the
strike (raise the easier rung's ask), and keep every bid under every easier
rung's ask. Never cross the visible book.
**Why.** Any repair that moves a quote *toward* the market is a trade we
did not decide to make. A randomized test (2,000 ladders with random fairs,
inventories, stale rungs and books) checks that the result never shows a
violation under `find_violations`.

## D21. One order per side per rung; a replacement waits for the cancel ack

**What.** The order manager keeps at most one active order per market and
side. When a target moves at least `replace_threshold` (one tick), it
cancels, and places the new order only after the cancel is acknowledged.
Every order counts toward exposure until the exchange confirms it gone.
**Why.** Placing before the cancel lands doubles our size at the exchange
for a round trip, and makes the risk check count stale room. The cost is
one round trip without a quote on that side.
**Rejected.** Amend (Kalshi's V2 API has it). It can come later, since it is
an I/O-layer optimisation. Cancel/replace is the simplest correct behaviour
to verify first.

## D22. Risk checks: worst case, every open order filled

**What.** Per strike: |position + open same-side orders + this order| <= max.
Ladder: |net YES + all open same-side orders + this order| <= max. Plus
price range and tick, order size, stale book, kill flag, and the daily
loss cap. P&L for the cap marks positions to liquidation value (a long at
the bid, a short at the ask, or at 0/100c with no trusted book). Hitting
the cap kills the strategy.
**Why.** Limits that assume resting orders won't fill fail exactly when the
market runs through them.

## D23. Paper fills: at-or-through, with the queue model a switch

See README, "Paper fills". Two bounds, both reported, instead of one
number that hides the assumption.

## D24. Money is integer ten-thousandths of a dollar; fees round up per fill

**What.** P&L and fees are `Money` (int64, 1e-4 dollars). A paper fill pays
`maker_fee(size, price)`, rounded up to the cent per fill.
**Why.** Price x contracts is then Money with no conversion and no rounding.
Rounding the fee per fill, not per day, matches the fee schedule's "per
order" and errs high.

## D25. Analysis recomputes everything from the event log, in stdlib Python

**What.** `analysis/mm_report.py` reads only the event log (and, optionally,
the event's results). It rebuilds positions, cash, fees, marks and orders
from the records and never reads `mm_replay`'s printed numbers. One test
runs it on the log of the C++ end-to-end backtest and requires the same
$3.02.
**Why.** Two independent computations of P&L that must agree catch
accounting bugs in either. Reading only the log means a live day and a
replayed day are analysed by the same code. The stdlib keeps the
dependency list at the four libraries CLAUDE.md allows.
**Rejected.** pandas/numpy: convenient, but a new dependency for a few
hundred lines of arithmetic.

## D26. How the results are measured

- **Markout** of a fill at horizon h: (mid at t + h) - our price for a buy,
  the reverse for a sell, weighted by contracts. "Mid at t + h" is the mid
  of the last book record at or before t + h. If that book was untrusted
  or one-sided, the markout is unknown and left out (counted, not zeroed).
  The settlement markout uses the payout, 0 or 100c.
- **Fill rate** is per order placed, as contracts filled / placed. It is
  grouped by strike and by distance behind fair at placement (fair - bid,
  ask - fair, from the quote record just before). A replacement counts as
  a new order. This measures which prices trade, not time at the front.
- **Brier score**: every 5 minutes, on every settled rung with both a
  fair value and a trusted mid: (p - outcome)^2 for our p_above and for
  mid / 100c. Samples within a day are highly correlated, since one
  settlement value decides every rung. A day is one observation, and the
  report says so.
- **Drawdown**: equity = cash - fees + positions marked to the last
  trusted mid (or the payout once settled), after every fill, book change
  and settlement. Max drawdown is the largest fall from a running peak.
- **Unsettled positions** at the end are marked to the last trusted mid.
  With no mid they are marked at the worst case, as `core/inventory` does,
  and the report labels which was used.

## D27. Order permission is part of the REST client's type, not a flag

**What.** `KalshiRest` is constructed with `OrderPermission::kReadOnly` or
`kAllowOrders`. On a read-only client, `create_order` and `cancel_order`
throw before building a request, and a test checks that the mock server
sees nothing. `kalshi_check` is always read-only. Only `mm_live`, with
`--dry-run` off, builds a client that can send orders.
**Why.** "Never place a live order" should hold even if a caller forgets a
dry-run check. A read-only client cannot send an order by mistake.
**Rejected.** A global dry-run flag checked inside the send path: it is
easy to bypass, and harder to test.

## D28. REST: blocking libcurl, one handle per thread, tested against a local server

**What.** `io/http` wraps one libcurl easy handle, which reuses the
connection. `KalshiRest` is synchronous. Tests run it against a mock
Kalshi (`tests/mock_kalshi.h`, IXWebSocket's HTTP server: no new
dependency). The mock checks paths, query strings, bodies and, with the
test key's public half, every signature. The signature is verified with an
independent code path that requires a 32-byte salt.
**Why.** The live trader sends at most a few dozen requests a minute, so
an async client would add complexity for nothing. The mock tests exactly
what Kalshi would check, without keys or network.
**Rejected.** Recorded HTTP fixtures (they cannot check a randomized
signature) and Kalshi's demo (no keys, Q6).

## D29. Strikes from the API are parsed from JSON text, not as doubles

**What.** `floor_strike` is a JSON number. ladder-mm takes nlohmann's
shortest round-trip text for it ("3.455") and parses that exactly into
`StrikeE4`.
**Why.** It is the same exact decimal path the recordings use, so a
strike can never be off by one in the last place.

## D30. Fills and positions are hundredths of a contract (departs from "integer contracts")

**What.** Orders are whole contracts, as CLAUDE.md says. Fills, positions,
open order sizes, the risk view and the fee function work in
`SizeCenti`, integer hundredths of a contract. Risk limits are still set
in contracts and compared ×100.
**Why.** Kalshi fills fractions: 39% of the trades on 2026-12-04's ladder
were for a fractional count (`count_fp` "104.17"), so a whole-contract
order resting at the touch will be filled in pieces like 0.37. With
positions in whole contracts, ladder-mm and the exchange would disagree
about what we hold, and the risk limits and P&L would be wrong. Hundredths
are still integers. On the 1c tick, price × hundredths is always a whole
number of `Money` units (1e-4 dollars), so accounting stays exact. A fill
off the tick throws instead of rounding. Fees take hundredths and use a
128-bit intermediate.
**Rejected.** Rounding fills to whole contracts: the error accumulates
across orders and is unaccounted. Halting on a fractional fill: it would
halt on four fills in ten.
**Approved (you, 2026-12-05).** This bends the letter of the "integer
contracts" rule to keep its point, exact integer accounting. Orders stay
whole contracts. Fills, positions, open sizes and P&L are hundredths.

## D31. Live: one queue, data bounded, control never dropped

**What.** Every I/O thread feeds the strategy thread through one
`BoundedQueue<LiveEvent>`. Market data goes in with `try_push`: when the
queue is full, the I/O thread drops the message, counts it, and marks
every book on that connection stale (`BookStale` per market). It then
ignores the rest of the session and reconnects, and the new session starts
with a snapshot per market. Stale markers, feed status, our fills and
order updates, and sender reports go in with `push_control`, which never
fails. All items share one FIFO, so a stale marker lands after the data it
invalidates and before the snapshot that repairs it.
**Why.** This is CLAUDE.md's rule: the reader never blocks, and a book is
never used with a missing delta. Kalshi's book seq is per subscription,
shared by every market on it, so losing one message breaks them all. A
lost fill would make the inventory wrong, which is worse than a stale
book, so fills are never dropped. They are bounded by our own trading.
**Rejected.** Per-market resync (seq is shared, so a gap cannot be
attributed to a market). Separate queues for data and control (the
strategy would have to merge them, and could apply a snapshot before the
stale marker meant for the data before it).

## D32. The websocket session is owned by a supervisor thread, not IXWebSocket's reconnect

**What.** `io/kalshi_ws` disables IXWebSocket's automatic reconnection. A
supervisor thread dials with freshly signed headers, sends the subscribe
on every open, and ends a session on a close, an error, a `resync()`
request from the feed (seq gap, drop, bad message, snapshot timeout) or
30 s without receiving anything (Kalshi pings after 10 s of silence).
Then it reports `on_lost` and dials again after a jittered backoff from
1 s to 30 s. The backoff resets after a session that lasted a minute.
`stop()` joins IXWebSocket's thread before returning, so no callback
outlives it.
**Why.** Kalshi's handshake signature covers a timestamp, and IXWebSocket
reuses the first headers on every reconnect. Making the session explicit
also gives the feed one place to learn that a session ended.
**Rejected.** IXWebSocket's reconnect with a long-lived signature (it
would fail once the timestamp is stale).

## D33. The order sender is its own thread, and an unknown outcome kills

**What.** Live orders go through `io/order_sender`, a thread with its own
REST client that sends in order, waits for Kalshi's write rate limit
(token bucket: 100 tokens/s, 10 per create, 2 per cancel, Kalshi's Basic
tier), and reports each outcome to the strategy thread. A refused create
(4xx) is a reject. A timeout, transport error or 5xx on a create means the
order may or may not rest. The sender then reports `SenderFatal`, and the
strategy kills, cancelling everything it knows. A resting order of ours
the strategy does not know (seen on `user_orders`) is cancelled as an
orphan. A failed cancel leaves the order counted, and the strategy sends
the cancel again. On stop, queued cancels are sent and queued creates are
dropped.
**Why.** REST calls take tens of milliseconds and must not block the
strategy thread or the market data. An order the strategy does not know
about is outside the risk limits, so it gets the strongest response.
**Rejected.** Retrying a failed create (it could double the order).
Querying the order by client id after a timeout: it would be the more
graceful path, but it is not built or tested yet (Q13).

## D34. Live trading starts halted and requires positions to reconcile

**What.** `Strategy::halt`/`resume` stop and restart quoting without
killing. Live, `mm_live` refuses to start unless the event has no
positions and no resting orders of ours. It starts halted, and resumes
only once the fill feed is up and REST positions equal the inventory
(zero). Whenever the fill feed goes down it halts, cancelling everything,
and on reconnect it compares positions again: equal resumes, different
kills. In a dry run there is no fill feed and no halt.
**Why.** While the fill feed is down we cannot see fills, so risk limits
computed from the inventory are wrong. Quoting must stop until the
inventory is known to be right. Comparing positions, and not replaying
missed fills, is a check that needs no fill history.
**Rejected.** Starting from existing positions (the P&L basis and fees
would be unknown). Resuming without a check.

## D35. The dry run paper-trades on live data with the backtest's fill model

**What.** `mm_live --dry-run`, the default, builds a read-only REST client
and no order sender. Orders go to `core/fill_sim`, as in `mm_replay`, and
live trades fill them. Its event log has the same format, and
`analysis/mm_report.py` reads it unchanged. The websocket still needs
credentials: Kalshi's websocket requires a signed connection.
**Why.** "Logs what it would send" is more useful when it also says what
would have filled. A dry-run day then tests the same core, the same feed
handling and the same report as a live day.
**Rejected.** A dry run that only logs orders: it says nothing about
fills, P&L or the risk limits being reached.

## D36. The kill switch is checked on the strategy thread every 100 ms

**What.** The kill file (default `./KILL`) is checked on every tick, as is
a flag set by SIGINT/SIGTERM. So are the market's close and the daily loss
cap, which core/risk checks on every order. A kill cancels everything and
stops quoting for good. `mm_live` then waits up to 10 s for the cancels to
be confirmed, and exits 3 if any is not.
**Why.** A file works from any shell or cron without signals. Both paths
end in the same `Strategy::kill`, so they cannot differ.

## D37. The websocket handshake sends Origin: https://host

**What.** `KalshiWs` always sends an `Origin` header derived from the URL
(`wss://h/p` becomes `https://h`, see `origin_of`).
**Why.** IXWebSocket otherwise sends `Origin: wss://h:443`, and Kalshi
answers that handshake with 403. Found on the first live dry run,
2026-12-05: every dial failed. Reproduced with curl and the same signature:
101 with no Origin or with `https://h`, 403 with `wss://h:443`. Signed
REST with the same key worked throughout. Go's websocket client, which
PMDE uses, sends no Origin, which is why PMDE never hit it.
**Rejected.** Patching IXWebSocket (a fork to maintain for one header).

## D38. Fees come from Kalshi's series API, never from config

**What.** At startup, `mm_live` takes the event's `series_ticker` (GET
/events), reads `fee_type` and `fee_multiplier` (GET /series), and checks
GET /series/fee_changes and /events/fee_changes. It refuses to run if a
field is missing, the type is not `quadratic`, a series fee change takes
effect before the close, or the event has a fee override. The schedule is
logged (stderr and the `run` line). `quadratic` means taker 0.07 x
multiplier x C x P x (1-P) and no maker fee. `mm_replay` reads the same
response from a file (`--series`, saved by `analysis/fetch_trades.py`) and
has no default either. `FeeSchedule` starts unset, and an unset schedule
throws when used, so nothing can quote on a fee nobody read. Live, the
inventory books Kalshi's `fee_cost`, and each fill logs a `fee_check`
against our model.
**Why.** You asked for the fees Kalshi says, not ours. A config value
goes stale silently. The API has no maker multiplier: whether makers pay
is part of `fee_type`, and the docs define it for each type.
**Rejected.** Charging 0.0175 on maker fills "to be safe" (the old Q2
assumption): it understated backtest P&L for a fee that does not exist.
Supporting `quadratic_with_maker_fees` by guessing whether the multiplier
applies to the maker rate: no gas series uses it.

## D39. Do not quote a strike whose fair is far from its market

**What.** `max_fair_market_gap` (config, 1500 bps by default). On every
requote, each trusted rung's gap to its market is measured
(`market_gap`, core/quoter.h). While the gap exceeds the threshold, the
rung gets no quote, and its resting orders are cancelled. A `skip` line
logs the start (market, strike, fair, mid, bid, ask, gap, threshold), and
`skip_end` logs the end. `mm_report` counts skips and time skipped by
strike.
- Two-sided book: the gap is |fair - mid|.
- Bid only: the mid can be no lower than the bid, so the gap is how far
  the bid is above fair.
- Ask only: how far the ask is below fair.
- Empty book: 0.

**Why.** You decided it (Q14). On 26DEC05 every fill came from the one
strike where the model and the market disagreed by 50c or more. The
sellers were right for the next 15 minutes.
**The one-sided rule is ours.** On 26DEC05, 15 of 17 strikes were
one-sided nearly all session (deep in or out of the money), so "mid" alone
would have left the guard off on almost every strike. Using the side that
exists as a bound skips only on evidence of disagreement: a lone 1c ask
against a 69c fair skips, and a lone 97c bid against a 99c fair does not.
An empty book proves nothing and is quoted as before.
**Rejected.** Logging every requote of a skipped strike (thousands of
lines that say the same thing; the state change carries the information).
Skipping every one-sided book (it would stop quoting the wings).
Halting the whole ladder on one disagreement (the other strikes may be
fine; the limits already bound the ladder).

## D40. Limits profiles, and a collateral check before going live

**What.** Risk limits live only in named profiles in
`config/ladder-mm.json` ("risk": {"profile", "profiles"}), with every limit
spelled out. The checked-in default is `small`: 2 per order, 5 per
strike, 10 net, 20 gross, $8 daily loss cap, quotes of 2. `full` is the
old limits: 5, 25, 50, no gross limit, $25, quotes of 5. `--limits`
switches profile for one run. `mm_live` now requires `--config`. At
startup it computes `worst_case_collateral` (core/risk.h) and compares it
with the balance. With `--live` it refuses to start if the worst case is
larger. The figures are logged either way.
**The bound.** Per strike, position plus open buys is at most S, and
position minus open sells at least -S. So no strike holds more than S
contracts, and the ladder holds at most n x S. Each side's open orders
count toward the net limit N, so open orders total at most 2N. With every
contract held and every order fully funded at up to 99c (no netting,
Q15), the worst case is 0.99 x (n x S + 2N), capped at 0.99 x the gross
limit if there is one.
**The gross limit is new, and your call.** Your small profile without it
is 0.99 x (17 x 5 + 2 x 10) = $103.95 on a 17-strike ladder. The net
limit does not bound gross: long 5 on nine strikes and short 5 on eight
is net +5 and holds 85 contracts. So the check would refuse `--live` on
$25. `max_gross_contracts` (contracts held, plus every open order on both
sides, ladder-wide) is a fifth pre-send check. At 20 it puts the worst
case at $19.80, leaving $5.20 of the $25. Remove it from `small` and
`--live` refuses until the balance covers $103.95.
**Why the quote size moved into the profile.** A 5-contract quote under a
2-contract order limit would be refused every time. The config refuses a
quote size over the profile's order limit.
**Rejected.** Fewer strikes to fit the balance (which strikes would
change with the market; the gross limit adapts). Checking the
collateral in dry run too (a dry run commits nothing; it prints the
figures, so you see whether --live would start).

## D41. --live refuses a params file older than the session's day

**What.** `ModelParams` now carries `as_of` (until now it was required in
the file but never read). `params_stale` (core/ladder_model.h) checks it
against the session's open and the time now. `mm_live --live` refuses a
stale file; a dry run prints the staleness and runs anyway.
**Why that cutoff.** The session for event D opens at D-1 13:00Z. A
forecast for it needs AAA's value for D-1, which is published the morning
of D-1. "Made on or after 00:00 UTC of the opening day" is the plainest
rule that rejects the previous day's file and accepts a forecast written
in the hours before the open.
**Rejected.** Requiring `as_of` before the open: a forecast refreshed
during the session is fine. Using the file's modification time: copying
the file changes it, and `as_of` is what the forecast claims for itself.
**Not done: wiring the gas model.** It cannot produce (mean, sigma, df);
open-questions Q1 lists what is missing and the two ways forward.

## D42. The engine quotes the gas model's own per-strike probabilities

**What.** The params file now carries the gas model's P(above strike) for
each strike, its fitted range and its calibration error per threshold
(docs/model-params.md), written by `gas.mm_params` from the paper trader's
day file. Three rules: (1) the probabilities are made non-increasing in
the strike by isotonic regression (pool adjacent violators, over every
strike the model priced), and each rung logs how far it moved; (2) a rung
is quoted only if the model priced its strike and its c is inside the
fitted range, and every other rung is logged with the reason; (3)
half-spread = max(min_half_spread, k x calibration error at c), defaults
1c and 1.0. The engine no longer has a distribution: the normal and t
CDFs, `mean_se` and the sensitivity-based width are gone.
**Why.** The model is 33 logistic regressions on a grid of thresholds. Its
scores are for those probabilities, so quoting them directly is the
version of the model that was validated; fitting a distribution to them
would be a new model (open-questions Q1 (b) keeps that as future work).
Outside the fitted range each threshold is a base rate that knows nothing
about the day, and the edge check shows the model is worst there.
**Calibration error as width.** It is the binned expected calibration
error of the walk-forward predictions at each threshold: 0.06c to 3.2c,
largest just below yesterday's price. It measures how far the model's
probabilities have been from frequencies, not how much better they are
than the market's; docs/edge-check.md answers that, and on the live days
they were not better.
**Isotonic and not a running minimum.** A running minimum lets one high
value drag every later strike down to it; pooling moves the violating
values toward each other, the least-squares answer. Equal weights: the
model gives no per-strike confidence.
**Rejected.** Reading the day file in C++: it holds 51 areas and paper
trading state, and the fitted range and calibration error are not in it.
Changing the paper trader to write them: that means a deploy to the
droplet, which is read-only from here. Interpolating the model's grid for
strikes it did not price (Kalshi adds rungs during the day): the rung
is not quoted instead, and the log says so.

## D43. The baseline writes the same format, with a flat calibration error

**What.** `analysis/baseline_params.py` keeps its drift forecast (t with 4
degrees of freedom) and now writes P(above) for each of the event's
strikes, the half-step shift for V > K included, a fitted range covering
every strike, and a flat calibration error `--error` (default 0.02, the
old 2c default half-spread). Its source says the error is not measured.
**Why.** One format, one code path in the engine. Replays of days the gas
model did not predict (26DEC05) still run, and gave the same result as
before: 0 fills, the same seven strikes skipped by the gap guard.
**Rejected.** Measuring the baseline's own calibration error: the baseline
exists to make replays run, not to be quoted on.


## D44. Compressed PMDE files: Python reads them, mm_replay takes stdin

**What.** Since 2026-12-05 PMDE gzips its daily segments in place once
their day ended more than a day ago (`x.jsonl` → `x.jsonl.gz`). The edge
check reads a capture day from either name. `mm_replay --session -`
reads the session from stdin, and a `.gz` path is refused with the
command to use instead: `zcat x.jsonl.gz | mm_replay --session - ...`.
**Why.** The droplet's disk filled with uncompressed segments and every
recorder stopped for 2.5 days. PMDE's session recordings (what mm_replay
reads) are per-event files and are never compressed, so the pipe is only
for a copy someone compressed by hand.
**Rejected.** Linking zlib to read gzip directly: it is not one of the
four approved dependencies (it is only there indirectly, through
libcurl). Ask before adding it if replays of compressed files become
routine.

## D45. Mid-anchored fair value: the market leads, the model leans

**What.** A fair-value mode (`fair.mode` in the config, default
`mid_anchored`): fair = market mid + w x (model - mid), w = `mid_weight`
(default 0.2). The mid is the rung's trusted book's, without our own
resting orders (open-questions Q16); a rung with no one else's order on
one side is not quoted. `model` mode quotes the model's probability as
before. `mm_replay --fair-mode`/`--mid-weight` override the config. Every
`quote` record carries `fair_mode`, `w`, `model_fair` and `market_mid`.
The width (D42) and the skew are unchanged.
**Why.** The edge check (docs/edge-check.md) found the market's opening
mid as good as or better than the model on the 18 live days. Quoting
around the market and leaning toward the model keeps some of whatever
edge the model has while trusting the better-calibrated input more.
**The Q14 gap guard** still compares the model's own fair with the
market, as in `model` mode, so it skips the same rungs in both modes.
Measured on the anchored fair it would be 1/w = 5 times looser: a rung
would be skipped only where the model is 75c from the market.
**Rejected.** Anchoring to the mid at the open, fixed for the day: the
market moves through the session and the anchor should too. A mid that
includes our own orders: it is self-referential (Q16). Narrowing the
width by w: the calibration error is the model's, not the anchored
fair's, and is a floor of 1c almost everywhere anyway.
**26DEC02** (docs/findings-26dec02-fair-modes.md): one fill in each mode
in the first minute, on the same rung; too little to choose w.

## D46. Default w = 0: quote the mid until the model earns a weight

**What.** `fair.mid_weight` defaults to 0 (config and `StrategyConfig`):
the mid-anchored fair is the market's mid. The model still decides which
rungs are quoted (the fitted range, the D39/Q14 gap guard), and each
quote record still logs `model_fair` next to `market_mid`, so a later w
can be scored on the quotes as they happened.
**Why.** The edge check now finds the w that minimises the Brier score
of mid + w x (model - mid), with a bootstrap over days
(analysis/edge_check.py `best_weight`). On the 18 live days it is +0.25
[-0.08, +0.64] on all rungs and +0.29 [-0.18, +0.91] on the fitted range.
The rule set before looking: if the interval includes 0, the default is 0.
**Rejected.** Keeping 0.2: its live Brier (0.0785) is no better than the
mid's (0.0809) by more than the noise. Using the walk-forward history's w
(about 0.75, interval clear of 0): the model's features were chosen on
that period, so it overstates the model, and the live days already
disagree with it.
**Revisit** at 30 live days: the weekly report reruns the edge check.

## D47. mm_alert: the alert strategy's live side, here, through core/risk

**What.** The user (2026-12-12) asked for the De Haan alert rule live:
10 contracts an alert, same 80c limit and 60-minute window, real orders
through the existing risk checks, dry run by default, a $25 daily loss
cap, fees logged per fill. It is `core/alert_taker` (no I/O: alerts,
books, order outcomes and the time in; orders and notes out) and
`app/mm_alert` (follows the gas listener's posts.jsonl, one book
connection per market in its window, the fill feed live). Orders are
immediate-or-cancel at the limit, one in flight per alert; an order's
fill is the larger of its create response and the fills seen. Limits
are the config's `alert` profile; `check_order` runs before every send.
A dry run fills each order from the live book as IOC would.
**Why here.** gas may not contain order code (its CLAUDE.md); mm already
has the risk checks, the order sender and the dry-run default, and its
rules allow live orders that only the user turns on.
**Rejected.** A resting 80c order for the hour: it would be a maker bid,
filled when someone sells into it, which is not the pre-registered
taker rule. Reusing Strategy/LiveLoop: they are the ladder market
maker, with quoting, inventory skew and cancels this rule has none of.
Taking only asks that rested 1 s (the paper rule's fill model): that is
the simulation's caution about stale books, not part of the rule.
**Registered** as its own strategy, `alert-live` (docs/alert-live.md):
the paper rule (100 contracts, simulated) keeps running as written.

## D48. Every order sends `self_trade_prevention_type: taker_at_cross`

**What.** `KalshiRest::order_body` adds `self_trade_prevention_type` =
`taker_at_cross` to every create (mm_live's post-only quotes and
mm_alert's IOC takes).
**Why.** POST /portfolio/events/orders requires it: the first Q17 probe
was refused with HTTP 400 without it, and the Create Order (V2) docs
list it as required. `taker_at_cross` cancels the incoming order if it
would trade against one of ours, so an order of ours that rests is
never cancelled by a new one. mm_live's post-only quotes never cross
anyway, and mm_alert holds no resting orders.
**Rejected.** `maker`, which cancels our resting order and keeps
matching: a new order would silently remove a quote mm_live still
thinks it has.
