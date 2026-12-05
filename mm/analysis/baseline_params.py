"""A naive params file for a KXAAAGASD event, for replays of days the gas
model did not predict.

    python -m analysis.baseline_params KXAAAGASD-26DEC05 --out params/

The forecast for date D is a random walk with drift: location = AAA's value
for D-1 (the previous event's expiration_value, settled about 12:06Z on D-1,
before D's ladder opens at 13:00Z, so no lookahead) plus the mean of the
last 3 daily changes. The scale is that of a Student-t (df 4) fitted to the
same forecast's errors over the last `--days` days, by matching the median
absolute error. From it, P(V > K) for every greater-than strike of the
event, in the per-strike format the gas model writes
(docs/model-params.md).

Its calibration error is not measured: every threshold gets a flat
`--error` (default 0.02, a 2c half-spread), and the file's source says so.
Its fitted range covers every strike. It is a baseline to make replays
run, not a model, and not something to quote live on
(docs/findings-26dec05.md).
"""

import argparse
import datetime as dt
import json
import math
import os
import statistics
import sys

from analysis import kalshi_public

# Median of |T| for a Student-t with 4 degrees of freedom: the scale is
# median(|change|) / this.
T4_MEDIAN_ABS = 0.7406971
DF = 4


def t4_cdf(t):
    """P(T <= t) for a Student-t with 4 degrees of freedom (closed form)."""
    u = t / math.sqrt(t * t + 4)
    return 0.5 + 0.75 * u * (1 - u * u / 3)


def p_above(strike, loc, scale):
    """P(V > strike) with V on AAA's 4-decimal grid: a value landing on the
    strike settles No, so the strike moves up half a grid step."""
    return min(max(1 - t4_cdf((strike + 0.00005 - loc) / scale), 0.0), 1.0)


def event_date(event):
    """KXAAAGASD-26DEC05 -> date(2026, 12, 5)."""
    code = event.rsplit("-", 1)[1]
    return dt.datetime.strptime(code, "%y%b%d").date()


def event_ticker(series, d):
    return f"{series}-{d.strftime('%y%b%d').upper()}"


def settled_values(series, before, days, get_markets=kalshi_public.event_markets):
    """AAA's value for each of the `days`+1 dates before `before`, oldest first."""
    out = []
    for back in range(days + 1, 0, -1):
        d = before - dt.timedelta(days=back)
        markets = get_markets(event_ticker(series, d))
        values = {m.get("expiration_value") for m in markets if m.get("expiration_value")}
        if len(values) == 1:
            out.append((d, float(values.pop()), max(m.get("settlement_ts") or "" for m in markets)))
    return out


DRIFT_DAYS = 3


def drift_forecast_errors(values):
    """Errors of 'next = last + mean of the last DRIFT_DAYS changes'."""
    changes = [b - a for a, b in zip(values, values[1:])]
    return [changes[i] - statistics.mean(changes[i - DRIFT_DAYS:i])
            for i in range(DRIFT_DAYS, len(changes))]


def params_for(event, history, strikes, error=0.02):
    """The params dict for `event` from [(date, value, settled_ts)], oldest
    first, for the event's strikes (dollars).

    `history` must be consecutive days ending the day before the event.
    """
    if len(history) < DRIFT_DAYS + 3:
        raise ValueError(f"need at least {DRIFT_DAYS + 3} settled days")
    last_date, last_value, last_settled = history[-1]
    if last_date != event_date(event) - dt.timedelta(days=1):
        raise ValueError(f"no settled value for the day before {event}")
    if any((b[0] - a[0]).days != 1 for a, b in zip(history, history[1:])):
        raise ValueError("history has gaps")
    values = [v for _, v, _ in history]
    drift = statistics.mean(b - a for a, b in zip(values[-DRIFT_DAYS - 1:], values[-DRIFT_DAYS:]))
    errors = drift_forecast_errors(values)
    mad = statistics.median(abs(e) for e in errors)
    scale = max(mad / T4_MEDIAN_ABS, 0.0005)
    loc = last_value + drift
    rows = [{"strike": k, "c": round((k - last_value) * 100, 4), "p_above": p_above(k, loc, scale)}
            for k in sorted(strikes)]
    if not rows:
        raise ValueError(f"{event}: no strikes")
    return {
        "event": event,
        "as_of": last_settled or f"{last_date.isoformat()}T13:00:00Z",
        "source": (f"baseline: last value + mean of last {DRIFT_DAYS} changes, t(df={DF}); "
                   f"calibration error not measured: a flat {error}"),
        "p_prev": last_value,
        "fitted_range": {"lo_c": rows[0]["c"], "hi_c": rows[-1]["c"]},
        "strikes": rows,
        "calibration_error": [{"c": 0.0, "mae": error}],
        "inputs": {"location": round(loc, 6), "scale": round(scale, 6), "df": DF,
                   "forecast_errors": len(errors), "days": len(history)},
    }


def consecutive_tail(history):
    """The longest run of consecutive days at the end of `history`."""
    out = history[-1:]
    for item in reversed(history[:-1]):
        if (out[0][0] - item[0]).days != 1:
            break
        out.insert(0, item)
    return out


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("event")
    p.add_argument("--days", type=int, default=30)
    p.add_argument("--error", type=float, default=0.02,
                   help="the flat calibration error to write (probability)")
    p.add_argument("--out", default=".")
    args = p.parse_args(argv)
    series = args.event.rsplit("-", 1)[0]
    history = settled_values(series, event_date(args.event), args.days)
    strikes = [float(m["floor_strike"]) for m in kalshi_public.event_markets(args.event)
               if m.get("strike_type") == "greater"]
    params = params_for(args.event, consecutive_tail(history), strikes, error=args.error)
    os.makedirs(args.out, exist_ok=True)
    path = os.path.join(args.out, f"{args.event}.params.json")
    with open(path, "w", newline="\n") as f:
        json.dump(params, f, indent=1)
        f.write("\n")
    print(json.dumps({k: params[k] for k in ("event", "as_of", "inputs")}), file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
