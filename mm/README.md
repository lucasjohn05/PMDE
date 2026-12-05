# ladder-mm

A market maker for Kalshi's daily AAA national gas price ladder
(`KXAAAGASD`), in C++20. It prices every strike of the ladder from one
probability distribution of the settlement value, so its quotes can never
contradict each other, and it logs every place the live ladder contradicts
itself.

Status: under construction. Not trading.

## How it works

```
gas model's P(above) per strike --> ladder_model --> fair value per strike
  + fitted range, calibration error   (isotonic, fitted range only, width per strike)
                                                          |
Kalshi books --> book --> ladder --> consistency --> violation log
                            |                             |
                            +------> quoter <-------------+  fair, width, inventory
                                       |  target bid/ask per strike
                                       v
                   order manager (replace on >= 1 tick) --> risk check --> orders
                                                                             |
          fills (live: Kalshi; replay: fill_sim on recorded trades) --> inventory
```

A strike is not quoted while its fair value is more than 15c
(`max_fair_market_gap`) from its market: there the model and the market
disagree, and the fills would come from whoever is right (decisions D39).

Everything in that picture is `core/`: deterministic, with no I/O, no clock
and no threads. `mm_replay` drives it from a PMDE recording and `mm_live`
from Kalshi's websocket. Both call the same `Strategy` object.

## Paper fills: the queue assumption

`mm_replay` simulates our orders against the trades Kalshi actually printed
(`core/fill_sim.h`). An order rests `latency_ms` (250 ms) after it is sent,
and a cancel takes as long to land, so an order can still fill while its
cancel is in flight. A resting order fills only when a recorded trade prints
**at or through** its price, on the side that would hit it. It fills at our
limit price, as a maker, paying the series' maker fee: none on KXAAAGASD,
whose `fee_type` is `quadratic`. Fees are never configured. `mm_live`
reads them from Kalshi's series API at startup, and `mm_replay` from the
series file `analysis/fetch_trades.py` saves (decisions D38).

**The recording cannot tell us our place in the queue.** The default,
`front_of_queue`, assumes we are first at our price, so a print *at* our
price fills us up to its size. That is optimistic: in reality everyone who
was there before us fills first, and some prints at our price would not have
reached us. `"queue": "through_only"` in the config takes the pessimistic
bound, where only prints strictly *through* our price fill us. Report both.
The truth is in between, and the gap between them is the honest error bar
on any paper P&L.

One other simplification is also optimistic: our orders are not in the
recorded book, so they change nobody's behaviour, and a print that filled
us also filled whoever really traded.

Fills are in hundredths of a contract, as Kalshi's are, so a fractional
print fills us fractionally.

## Fractional fills

Kalshi fills fractions of a contract: 39% of the trades on KXAAAGASD-26DEC04
(1,382 of 3,514) were for a fractional count such as 104.17, so a 5-contract
order resting at the touch can fill 0.37 at a time. ladder-mm sends whole
contracts but counts everything that comes back in hundredths of a
contract (`SizeCenti`): fills, positions, open order sizes, risk checks,
fees and P&L. Hundredths are still integers, and on the 1c tick price x
hundredths is a whole number of 1e-4 dollars, so the accounting stays
exact. The event log marks these fields `_centi` (decisions D30).

## Running a backtest

```
python -m analysis.fetch_trades KXAAAGASD-26DEC05 --out data/     # trades, markets, series
python -m analysis.baseline_params KXAAAGASD-26DEC05 --out data/  # until the gas model writes params
for q in front_of_queue through_only; do
  build/app/mm_replay --session KXAAAGASD-26DEC05.jsonl \
      --params data/KXAAAGASD-26DEC05.params.json \
      --series data/KXAAAGASD-26DEC05.series.json \
      --trades data/KXAAAGASD-26DEC05.trades.jsonl \
      --markets data/KXAAAGASD-26DEC05.markets.json \
      --config config/ladder-mm.json --queue $q --log data/events.$q.jsonl
  python -m analysis.mm_report data/events.$q.jsonl \
      --markets data/KXAAAGASD-26DEC05.markets.json --out data/report.$q
done
```

`analysis/mm_report.py` recomputes everything from the event log: P&L
after fees, markouts at 1 and 15 minutes and at settlement, fill rate by
strike and by distance from fair, Brier score against the market mid, max
drawdown, and inventory over time. Without `--params`, `mm_replay` prints
the ladder inconsistency report only. The event log format is in
`docs/event-log.md`.

## Checking Kalshi access (read-only)

```
export KALSHI_KEY_ID=...            # never committed, never logged
export KALSHI_KEY_PATH=/path/to/kalshi.pem
build/app/kalshi_check --event KXAAAGASD-26DEC05
```

This prints the event's markets, its series' fees as `mm_live` reads them,
your balance and your open positions. Its
REST client is read-only by construction and cannot send an order.

## Running live (dry run by default)

```
export KALSHI_KEY_ID=... KALSHI_KEY_PATH=/path/to/kalshi.pem
build/app/mm_live --params data/KXAAAGASD-26DEC06.params.json \
      --config config/ladder-mm.json --log data/live.26DEC06.jsonl
```

This is a dry run: nothing is sent. Orders go to the paper-fill model,
filled by live trades, and the log reads with `analysis/mm_report.py`
like a backtest's. `--live` sends real orders. It refuses to start if the
event has open positions or resting orders, if the limits' worst-case
collateral is over the balance, or if the params file was made before the
session's day (docs/model-params.md). The gas model cannot write that
file yet (docs/open-questions.md, Q1). It quotes only once our fill
feed is connected and positions reconcile with Kalshi's, and halts
whenever that feed drops (decisions D31 to D36).

Stopping: `touch KILL` (or `--kill-file PATH`), Ctrl-C, or SIGTERM. Each
cancels every order and exits after the cancels are confirmed (exit 3 if
some were not within 10 s: check the website). It also stops by itself at
the daily loss cap, at the market's close, and if it ever loses track of
an order. Risk limits are checked before every order (`core/risk.h`).

### Limits profiles

`config/ladder-mm.json` holds named limits profiles, and `"profile"` picks
the active one. `--limits NAME` overrides it for one run.

| profile | per order | per strike | net | gross | daily loss cap | worst-case collateral, 17 strikes |
|---|---:|---:|---:|---:|---:|---:|
| `small` (default) | 2 | 5 | 10 | 20 | $8 | $19.80 |
| `full` | 5 | 25 | 50 | none | $25 | $519.75 |

At startup `mm_live` reads the balance and computes the most cash the
active limits could commit on this ladder: every contract held and every
open order fully funded at up to 99c, with no netting. `--live` refuses
to start if that is more than the balance. Switch to `full` only after
depositing enough to cover it.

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
- `docs/contract.md`: what a rung pays on, settlement, ticks, fees, and
  the format of PMDE's recordings.
- `docs/event-log.md`: the JSONL event log.
- `docs/model-params.md`: the params file the gas model writes.
- `docs/findings-26dec05.md`: the first ladder run end to end: no
  inconsistencies, and what a backtest on baseline params shows.
