# The model params file

The boundary between the gas forecast and ladder-mm. The forecast writes
one file per event; ladder-mm reads it and never forecasts anything itself.

```json
{
  "event": "KXAAAGASD-26DEC05",
  "as_of": "2026-12-04T12:30:00Z",
  "mean": 3.4812,
  "sigma": 0.0031,
  "df": 5,
  "mean_se": 0.0012
}
```

| Field | Required | Meaning |
|---|---|---|
| `event` | yes | The Kalshi event ticker the forecast is for. ladder-mm refuses a file for a different event. |
| `as_of` | yes | When the forecast was made (RFC 3339, UTC). Every input must have been public by then (no lookahead). |
| `mean` | yes | Location of the forecast distribution of V, AAA's national average for the event's date, in **dollars**. |
| `sigma` | yes | Scale, in dollars, > 0. For a normal, the standard deviation. For a Student-t, the scale: the standard deviation is `sigma * sqrt(df / (df - 2))` when df > 2. |
| `df` | no | Degrees of freedom, >= 1. Present: a Student-t (location `mean`, scale `sigma`). Absent: a normal. |
| `mean_se` | no | The standard error of `mean`, in dollars (default 0). The quoter widens quotes where the ladder's price is most sensitive to an error in the mean (`core/quoter.h`). |

`core/ladder_model` maps this to a probability per strike:
`P(V > K) = 1 - F((K + 0.00005 - mean) / sigma)`. The half-step shift
puts the mass of a value landing exactly on a strike on No, as the rule
says (docs/contract.md). The probabilities never rise with the strike.

## Freshness

`mm_live` compares `as_of` with the session's open (the earliest
`open_time` of the event's rungs). A file is fresh if it was made on or
after 00:00 UTC of the opening day, and not after now. A forecast from
the day before belongs to the previous session. `--live` refuses a stale
file, and a missing file fails before anything else. A dry run prints
the staleness and runs anyway. The run line logs `as_of` and `stale`.

The gas model cannot write this file yet (open-questions Q1 lists what is
missing). Until it can, `analysis/baseline_params.py` writes a naive one
from settled history.
