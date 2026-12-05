"""A naive params file for a KXAAAGASD event, until the gas model writes one.

    python -m analysis.baseline_params KXAAAGASD-26DEC05 --out params/

The forecast for date D is a random walk with drift: mean = AAA's value for
D-1 (the previous event's expiration_value, settled about 12:06Z on D-1,
before D's ladder opens at 13:00Z, so no lookahead) plus the mean of the
last 3 daily changes. sigma is the scale of a Student-t (df 4) fitted to
the same forecast's errors over the last `--days` days, by matching the
median absolute error; mean_se is `--mean-se-frac` of sigma. It is a
baseline to make the replay run, not a model: docs/open-questions.md Q1.
"""

import argparse
import datetime as dt
import json
import os
import statistics
import sys

from analysis import kalshi_public

# Median of |T| for a Student-t with 4 degrees of freedom: the scale is
# median(|change|) / this.
T4_MEDIAN_ABS = 0.7406971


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


def params_for(event, history, df=4.0, mean_se_frac=0.5):
    """The params dict for `event` from [(date, value, settled_ts)], oldest first.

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
    sigma = max(mad / T4_MEDIAN_ABS, 0.0005)
    return {
        "event": event,
        "as_of": last_settled or f"{last_date.isoformat()}T13:00:00Z",
        "mean": round(last_value + drift, 4),
        "sigma": round(sigma, 6),
        "df": df,
        "mean_se": round(sigma * mean_se_frac, 6),
        "source": (f"baseline: last value + mean of last {DRIFT_DAYS} changes; "
                   f"t(df={df}) scale from {len(errors)} forecast errors"),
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
    p.add_argument("--mean-se-frac", type=float, default=0.5)
    p.add_argument("--out", default=".")
    args = p.parse_args(argv)
    series = args.event.rsplit("-", 1)[0]
    history = settled_values(series, event_date(args.event), args.days)
    params = params_for(args.event, consecutive_tail(history), mean_se_frac=args.mean_se_frac)
    os.makedirs(args.out, exist_ok=True)
    path = os.path.join(args.out, f"{args.event}.params.json")
    with open(path, "w", newline="\n") as f:
        json.dump(params, f, indent=1)
        f.write("\n")
    print(json.dumps(params), file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
