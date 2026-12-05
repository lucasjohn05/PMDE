# The model params file

The boundary between the gas forecast and ladder-mm. The gas model writes
one file per event; ladder-mm reads it and never forecasts anything itself.
It is written by `gas.mm_params` (pmde/gas) from the paper trader's day
file, `/opt/gas/state/days/<event date>.json` (or a copy synced locally):

```
scp 'root@<droplet>:/opt/gas/state/days/2026-12-02.json' days/
cd ../gas && .venv/Scripts/python -m gas.mm_params days/2026-12-02.json \
    --out ../data/mm/KXAAAGASD-26DEC02.params.json
```

```json
{
  "event": "KXAAAGASD-26DEC02",
  "as_of": "2026-12-01T12:03:45Z",
  "source": "gas: paper trader national prediction",
  "p_prev": 3.4889,
  "fitted_range": {"lo_c": -2.5, "hi_c": 6.0},
  "strikes": [
    {"strike": 3.46, "c": -2.89, "p_above": 0.93733},
    {"strike": 3.465, "c": -2.39, "p_above": 0.74465}
  ],
  "calibration_error": [{"c": -3.0, "mae": 0.0013}, {"c": -2.5, "mae": 0.0048}],
  "inputs": {"day_file": "2026-12-02.json", "model_exported": "2026-11-13T20:11:00Z"}
}
```

| Field | Required | Meaning |
|---|---|---|
| `event` | yes | The Kalshi event ticker. `mm_live` trades the event the file names. |
| `as_of` | yes | When the probabilities were written (RFC 3339, UTC). Every input was public by then. |
| `fitted_range` | yes | `lo_c`, `hi_c`: the thresholds c, in cents, where the model's regressions are fitted to the day's inputs (nationally -2.5c to +6.0c). Outside it, each threshold is a constant base rate. Inclusive. |
| `strikes` | yes | One per strike the model priced, ascending. `strike` in dollars; `c`, the strike minus yesterday's AAA value in cents (the threshold the model forecast); `p_above`, the model's P(V > strike), as written. |
| `calibration_error` | yes | `c`, `mae`: the model's walk-forward mean absolute calibration error at each threshold, in probability units (gas `data/calibration_error.json`: binned over 1,639 settled days, 2021-08 to 2026-11). |
| `source` | no | Who wrote the file, for the log. |
| `p_prev` | no | Yesterday's AAA value, dollars. Informational. |
| `inputs` | no | What the writer used. Logged, not read. |

V is AAA's national average for the event's date, reported to four
decimals; a rung pays Yes on V > K strictly (docs/contract.md). The writer
owns that rule: the gas model's c is K minus yesterday's value, and it
forecasts "change > c".

## What ladder-mm does with it (`core/ladder_model.h`)

1. **Monotone.** The probabilities, over every strike in the file, are made
   non-increasing in the strike by isotonic regression (pool adjacent
   violators, equal weights). Each rung's fair value is the fitted
   probability in bps. The fair record logs, per rung, `p_raw`, `p_above`
   and `moved` (fair minus the raw probability, bps). The model already
   forces its grid monotone, so on its 18 live days nothing moved
   (docs/edge-check.md); the fit is there so the engine never relies on it.
2. **Fitted range only.** A rung is quoted only if the file gives its
   strike and its c is inside `fitted_range`. The fair record logs each
   other rung with `quoted: false` and `why`: `outside_fitted_range` or
   `no_forecast` (a rung Kalshi added after the model ran).
3. **Width.** Half-spread per rung = max(`min_half_spread`,
   `calibration_error_mult` x the calibration error at its c), the error
   linear between the file's points and flat beyond them. Defaults 1c and
   1.0 (`config/ladder-mm.json`, `quoter`).

## The fair value quoted

By default the engine does not quote the model's probability itself. It
quotes the market's mid moved toward it: fair = mid + w x (model - mid),
w = 0 by default (decisions D46), the mid being the rung's book without our own orders (decisions
D45). `"fair": {"mode": "model"}` quotes the model alone. Rules 1 and 2
above decide which rungs can be quoted in either mode; a mid-anchored
rung also needs someone else's order on both sides of its book.

## Freshness

`mm_live` compares `as_of` with the session's open (the earliest
`open_time` of the event's rungs). A file is fresh if it was made on or
after 00:00 UTC of the opening day, and not after now. A forecast from
the day before belongs to the previous session. `--live` refuses a stale
file, and a missing file fails before anything else. A dry run prints
the staleness and runs anyway. The run line logs `as_of` and `stale`.

## Other writers

`analysis/baseline_params.py` writes the same format from a drift
baseline, for replays of days the gas model did not predict (such as
26DEC05). Its calibration error is a flat `--error` (default 0.02), not a
measurement, and its source says so. It is not a forecast to quote on.
