"""Edge check: does the gas model forecast KXAAAGASD better than the market?

For every national event with a gas-model prediction written before the
open (the paper trader's days/<event date>.json) and an opening quote, this
scores the model's P(above strike) and the market's opening mid on the same
rungs, by Brier score: the mean of (probability - outcome)^2, lower is
better. Writes docs/edge-check.md.

The opening quote is PMDE's rule (gas paper/book.py, opening_quote): the
first moment the book is two-sided, at most 10c wide, with at least 10
contracts on each side, read from PMDE's capture of the open
(opens/events/KXAAAGASD/<open day>.jsonl, which ends 60 s after the open).
Where the capture has none, the same rule runs on Kalshi's 1-minute candles
over the first hour, without the size condition (candles carry no sizes),
as gas/score.py does.

The difference model - market is averaged over rungs. Its interval comes
from a paired bootstrap over days: the rungs of one day share one forecast
and one market, so they are not independent.

    python -m analysis.edge_check --days DIR --opens DIR --cache DIR \\
        [--history scored_rungs.csv --model model.json] --out docs/edge-check.md
"""
import argparse
import csv
import datetime as dt
import gzip
import json
import os
import random
import sys

from analysis import kalshi_public

SERIES = "KXAAAGASD"
OPEN_MAX_SPREAD = 1000  # bps
OPEN_MIN_SIZE = 10  # contracts
CANDLE_HORIZON_S = 3600
NEAR = (0.10, 0.90)  # "near the money": market mid in this range
BOOTSTRAP = 10_000
SEED = 20261205


# ------------------------------------------------------------------ inputs

def load_predictions(days_dir):
    """The national predictions, one per event, written before the open.

    Returns (predictions, notes). Each prediction: event, event_date,
    open_ts, written_ts, p_prev (cents) and rungs, a list of
    {ticker, strike, c, p, fitted} in ascending strike order.
    """
    preds, notes = [], []
    for name in sorted(os.listdir(days_dir)):
        if not name.endswith(".json"):
            continue
        with open(os.path.join(days_dir, name), encoding="utf-8") as f:
            day = json.load(f)
        us = (day.get("preds") or {}).get("US") or {}
        if "rungs" not in us:
            notes.append(f"{day.get('event_date', name)}: no national prediction "
                         f"({us.get('skipped', 'none written')})")
            continue
        if us["written_ts"] >= us["open_ts"]:
            notes.append(f"{day['event_date']}: prediction written after the open, not used")
            continue
        rungs = sorted(
            ({"ticker": t, "strike": r["strike"], "c": r["c"], "p": r["p"],
              "fitted": bool(r["fitted"])} for t, r in us["rungs"].items()),
            key=lambda r: r["strike"],
        )
        preds.append({
            "event": rungs[0]["ticker"].rsplit("-", 1)[0],
            "event_date": day["event_date"],
            "open_ts": us["open_ts"],
            "written_ts": us["written_ts"],
            "p_prev": us["p_prev"],
            "rungs": rungs,
        })
    return preds, notes


def capture_quote(records):
    """PMDE's opening quote from one rung's captured book records (seq
    order): (bid, ask) in bps, or None. A record marked stale means a
    missing delta: the capture is not used at all."""
    for r in records:
        if r.get("stale"):
            return None
    for r in records:
        bid, ask = r.get("bid"), r.get("ask")
        if bid is None or ask is None or not 0 < bid < ask < 10000:
            continue
        if ask - bid > OPEN_MAX_SPREAD:
            continue
        if (r.get("bid_sz") or 0) / 100 < OPEN_MIN_SIZE or (r.get("ask_sz") or 0) / 100 < OPEN_MIN_SIZE:
            continue
        return bid, ask
    return None


def candle_quote(rows, open_ts):
    """The same rule on 1-minute candles [(end_ts, bid, ask)], without sizes."""
    for end_ts, bid, ask in rows:
        if end_ts > open_ts + CANDLE_HORIZON_S:
            break
        if bid is None or ask is None or not 0 < bid < ask < 10000:
            continue
        if ask - bid <= OPEN_MAX_SPREAD:
            return bid, ask
    return None


def segment(path):
    """A PMDE segment: path, or path.gz once PMDE has compressed it (days
    before yesterday). The plain file wins while both exist. None if
    neither does."""
    if os.path.exists(path):
        return path
    return path + ".gz" if os.path.exists(path + ".gz") else None


def read_capture(opens_dir, open_ts, event):
    """{ticker: [record]} of one event from the capture of its open day."""
    day = dt.datetime.fromtimestamp(open_ts, dt.timezone.utc).date().isoformat()
    path = segment(os.path.join(opens_dir, f"{day}.jsonl"))
    out = {}
    if path is None:
        return out
    opener = gzip.open if path.endswith(".gz") else open
    with opener(path, "rt", encoding="utf-8") as f:
        for line in f:
            if not line.strip():
                continue
            r = json.loads(line)
            if r.get("event") == event:
                out.setdefault(r["market"], []).append(r)
    for rs in out.values():
        rs.sort(key=lambda r: r["seq"])
    return out


def cached(path, fetch, final=lambda data: True):
    """fetch()'s data, kept at path once final(data) says it will not
    change (an event's results once every market has settled)."""
    if os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            return json.load(f)
    data = fetch()
    if final(data):
        with open(path, "w", encoding="utf-8") as f:
            json.dump(data, f)
    return data


def fetch_results(cache_dir, event):
    """{ticker: "yes" | "no"} for the settled markets of an event."""
    markets = cached(
        os.path.join(cache_dir, f"{event}.markets.json"),
        lambda: [{"ticker": m["ticker"], "result": m.get("result", ""),
                  "status": m.get("status", "")} for m in kalshi_public.event_markets(event)],
        final=lambda ms: bool(ms) and all(m["result"] in ("yes", "no") for m in ms),
    )
    return {m["ticker"]: m["result"] for m in markets if m["result"] in ("yes", "no")}


def fetch_candles(cache_dir, event, tickers, open_ts):
    start = int(open_ts)
    data = cached(
        os.path.join(cache_dir, f"{event}.candles.json"),
        lambda: kalshi_public.candles(tickers, start, start + CANDLE_HORIZON_S),
    )
    return {t: [tuple(r) for r in rows] for t, rows in data.items()}


def live_rows(preds, opens_dir, cache_dir, results=fetch_results, candles=fetch_candles):
    """One row per scored rung, and notes on what was dropped."""
    rows, notes = [], []
    for pr in preds:
        event = pr["event"]
        res = results(cache_dir, event)
        capture = read_capture(opens_dir, pr["open_ts"], event)
        tickers = [r["ticker"] for r in pr["rungs"]]
        need_candles = [t for t in tickers if capture_quote(capture.get(t, [])) is None]
        cs = candles(cache_dir, event, tickers, pr["open_ts"]) if need_candles else {}
        dropped = {"unsettled": 0, "no quote": 0}
        for r in pr["rungs"]:
            t = r["ticker"]
            if t not in res:
                dropped["unsettled"] += 1
                continue
            q, source = capture_quote(capture.get(t, [])), "capture"
            if q is None:
                q, source = candle_quote(cs.get(t, []), pr["open_ts"]), "candles"
            if q is None:
                dropped["no quote"] += 1
                continue
            rows.append({
                "day": pr["event_date"], "ticker": t, "c": r["c"], "fitted": r["fitted"],
                "p_model": r["p"], "p_mkt": (q[0] + q[1]) / 20000, "spread": q[1] - q[0],
                "y": 1.0 if res[t] == "yes" else 0.0, "source": source,
            })
        for why, n in dropped.items():
            if n:
                notes.append(f"{event}: {n} rung(s) dropped, {why}")
    return rows, notes


def history_rows(path, model_path):
    """The walk-forward national rows of gas/score.py (data/scored_rungs.csv),
    with `fitted` set from the model's current fitted range."""
    lo, hi = fitted_range(model_path)
    rows = []
    with open(path, encoding="utf-8") as f:
        for r in csv.DictReader(f):
            if r["area"] != "US" or r["settled"] != "True" or not r["p_model"] or not r["p_mkt"]:
                continue
            c = float(r["c"])
            rows.append({
                "day": r["event_date"], "ticker": r["ticker"], "c": c, "fitted": lo <= c <= hi,
                "p_model": float(r["p_model"]), "p_mkt": float(r["p_mkt"]),
                "spread": int(float(r["ask"]) - float(r["bid"])), "y": float(r["yes"]),
                "source": r["source"],
            })
    return rows, (lo, hi)


def fitted_range(model_path):
    """The national thresholds (cents) fitted to the day's inputs, as gas
    paper/predict.py fitted_range computes it."""
    with open(model_path, encoding="utf-8") as f:
        m = json.load(f)
    cs = [t["c"] for t in m["national"]["thresholds"] if "coef" in t]
    return min(cs), max(cs)


# ------------------------------------------------------------------ scores

def brier(rows, key):
    return sum((r[key] - r["y"]) ** 2 for r in rows) / len(rows)


def compare(rows, n=BOOTSTRAP, seed=SEED):
    """Brier of model and market, model - market, and its 95% interval
    from a paired bootstrap over days."""
    by_day = {}
    for r in rows:
        d = (r["p_model"] - r["y"]) ** 2 - (r["p_mkt"] - r["y"]) ** 2
        s = by_day.setdefault(r["day"], [0.0, 0])
        s[0] += d
        s[1] += 1
    days = list(by_day.values())
    rng = random.Random(seed)
    stats = []
    for _ in range(n):
        tot = cnt = 0
        for _ in days:
            s = days[rng.randrange(len(days))]
            tot += s[0]
            cnt += s[1]
        stats.append(tot / cnt)
    stats.sort()
    model, market = brier(rows, "p_model"), brier(rows, "p_mkt")
    return {
        "rungs": len(rows), "days": len(days), "model": model, "market": market,
        "diff": model - market, "lo": stats[int(0.025 * n)], "hi": stats[int(0.975 * n) - 1],
    }


def best_weight(rows, n=BOOTSTRAP, seed=SEED):
    """The w minimising the Brier score of mid + w x (model - mid), the
    mid-anchored fair (mm decisions D45), and its 95% interval from a
    bootstrap over days.

    The Brier score is quadratic in w, so the best w is a ratio of sums:
    w = sum((y - mid)(model - mid)) / sum((model - mid)^2). It is not
    clipped to [0, 1]: below 0 means leaning away from the model helped,
    above 1 that the model should have been followed past itself."""
    by_day = {}
    for r in rows:
        e, d = r["y"] - r["p_mkt"], r["p_model"] - r["p_mkt"]
        s = by_day.setdefault(r["day"], [0.0, 0.0])
        s[0] += e * d
        s[1] += d * d
    days = list(by_day.values())

    def solve(ed, dd):
        return ed / dd if dd > 0 else 0.0

    w = solve(sum(s[0] for s in days), sum(s[1] for s in days))
    rng = random.Random(seed)
    stats = []
    for _ in range(n):
        ed = dd = 0.0
        for _ in days:
            s = days[rng.randrange(len(days))]
            ed += s[0]
            dd += s[1]
        stats.append(solve(ed, dd))
    stats.sort()

    def at(x):
        return sum((r["p_mkt"] + x * (r["p_model"] - r["p_mkt"]) - r["y"]) ** 2 for r in rows) / len(rows)

    return {"rungs": len(rows), "days": len(days), "w": w,
            "lo": stats[int(0.025 * n)], "hi": stats[int(0.975 * n) - 1],
            "brier": {x: at(x) for x in (0.0, 0.2, 1.0)}, "brier_best": at(w)}


def verdict(s):
    if s["hi"] < 0:
        return "the model beat the market (interval below zero)"
    if s["lo"] > 0:
        return "**the market beat the model** (interval above zero)"
    return "**no difference shown**: the model is not better than the market here"


def monotonicity(preds):
    """How often the model's raw P(above) rose with the strike."""
    pairs = rises = 0
    worst = 0.0
    days = set()
    for pr in preds:
        ps = [r["p"] for r in pr["rungs"]]
        for a, b in zip(ps, ps[1:]):
            pairs += 1
            if b > a:
                rises += 1
                worst = max(worst, b - a)
                days.add(pr["event_date"])
    return {"pairs": pairs, "rises": rises, "days": len(days), "worst": worst}


SEGMENTS = [
    ("all rungs", lambda r: True),
    ("fitted range (what ladder-mm would quote)", lambda r: r["fitted"]),
    ("near the money (mid 10-90c)", lambda r: NEAR[0] <= r["p_mkt"] <= NEAR[1]),
    ("fitted and near the money", lambda r: r["fitted"] and NEAR[0] <= r["p_mkt"] <= NEAR[1]),
]
CAPTURE_ONLY = ("quote from PMDE's capture only (real book, with sizes)",
                lambda r: r["source"] == "capture")

C_BINS = [(-99, -3), (-3, -2), (-2, -1), (-1, 0), (0, 1), (1, 2), (2, 3), (3, 6), (6, 99)]


def c_label(lo, hi):
    if lo == -99:
        return f"below {hi:+d}c"
    if hi == 99:
        return f"{lo:+d}c and up"
    return f"{lo:+d}c to {hi:+d}c"


# ------------------------------------------------------------------ report

def fmt(x):
    return f"{x:+.4f}" if x < 0 or x > 0 else "0.0000"


def segment_table(rows, segments=SEGMENTS):
    out = ["| segment | days | rungs | model | market mid | model - market [95%] | verdict |",
           "|---|---:|---:|---:|---:|---|---|"]
    for name, keep in segments:
        sub = [r for r in rows if keep(r)]
        if not sub:
            out.append(f"| {name} | 0 | 0 | | | | |")
            continue
        s = compare(sub)
        out.append(f"| {name} | {s['days']} | {s['rungs']} | {s['model']:.4f} | {s['market']:.4f} | "
                   f"{fmt(s['diff'])} [{fmt(s['lo'])}, {fmt(s['hi'])}] | {verdict(s)} |")
    return out


def weight_table(rows, segments=SEGMENTS):
    out = ["| segment | days | rungs | best w [95%] | Brier: w = 0 (mid) | w = 0.2 | best w | w = 1 (model) |",
           "|---|---:|---:|---|---:|---:|---:|---:|"]
    for name, keep in segments:
        sub = [r for r in rows if keep(r)]
        if not sub:
            continue
        s = best_weight(sub)
        b = s["brier"]
        out.append(f"| {name} | {s['days']} | {s['rungs']} | {s['w']:+.2f} [{s['lo']:+.2f}, {s['hi']:+.2f}] | "
                   f"{b[0.0]:.4f} | {b[0.2]:.4f} | {s['brier_best']:.4f} | {b[1.0]:.4f} |")
    return out


def strike_table(rows):
    out = ["| strike - yesterday's price | rungs | model | market mid | model - market |",
           "|---|---:|---:|---:|---:|"]
    for lo, hi in C_BINS:
        sub = [r for r in rows if lo <= r["c"] < hi]
        if sub:
            m, k = brier(sub, "p_model"), brier(sub, "p_mkt")
            out.append(f"| {c_label(lo, hi)} | {len(sub)} | {m:.4f} | {k:.4f} | {fmt(m - k)} |")
    return out


WEIGHT_INTRO = [
    "Best weight: the w that minimises the Brier score of mid + w x (model - mid),",
    "ladder-mm's mid-anchored fair (decisions D45), with its 95% interval",
    "(bootstrap over days). 0 is the mid alone, 1 the model alone.",
    "",
]


def report(live, live_notes, mono, history=None, hist_range=None, target_days=None):
    days = sorted({r["day"] for r in live})
    src = {s: sum(1 for r in live if r["source"] == s) for s in ("capture", "candles")}
    head = compare(live) if live else None
    lines = [
        "# Edge check: the gas model against the market's opening mid",
        "",
        "Generated by `python -m analysis.edge_check` (see its docstring for the",
        "exact rules). Brier score: mean of (probability - outcome)^2 over rungs,",
        "lower is better. `model - market` below zero means the model was better.",
        "Intervals: 95%, paired bootstrap over days.",
        "",
        "## Answer",
        "",
    ]
    if head:
        lines += [
            f"On {head['days']} days of national ladders with a prediction written",
            f"before the open ({days[0]} to {days[-1]}), {head['rungs']} rungs:",
            f"model {head['model']:.4f}, market {head['market']:.4f}, difference",
            f"{fmt(head['diff'])} [{fmt(head['lo'])}, {fmt(head['hi'])}]: {verdict(head)}.",
            "",
        ]
    else:
        lines += ["No day had both a prediction before the open and an opening quote.", ""]
    if target_days:
        n = len(days)
        lines += [f"Trial: {n} of {target_days} live days"
                  + (" (target reached)." if n >= target_days else f", {target_days - n} to go."), ""]
    lines += [
        "## Live predictions (written before the open by the paper trader)",
        "",
        f"Opening quotes: {src['capture']} rungs from PMDE's capture of the open, "
        f"{src['candles']} from Kalshi's 1-minute candles.",
        "",
    ]
    if live:
        lines += segment_table(live, SEGMENTS + [CAPTURE_ONLY]) + ["", "By strike, all rungs:", ""] + strike_table(live) + [""]
        lines += WEIGHT_INTRO + weight_table(live, SEGMENTS + [CAPTURE_ONLY]) + [""]
    lines += ["Not scored:", ""] + [f"- {n}" for n in live_notes or ["nothing"]] + [""]
    lines += [
        "## Monotonicity of the raw probabilities",
        "",
        f"Over {mono['pairs']} adjacent strike pairs, P(above) rose with the strike "
        f"{mono['rises']} times, on {mono['days']} days"
        + (f", by at most {mono['worst']:.5f}." if mono["rises"] else "."),
        "",
    ]
    if history:
        hd = sorted({r["day"] for r in history})
        lines += [
            "## Walk-forward history (gas/score.py, before the paper trader)",
            "",
            f"The model's walk-forward predictions (refit monthly on earlier data only)",
            f"against the opening mid rebuilt from Kalshi's candles, {hd[0]} to {hd[-1]}.",
            f"`fitted` uses today's fitted range, {hist_range[0]:+.1f}c to {hist_range[1]:+.1f}c.",
            "The model's features were chosen on walk-forward scores over a period",
            "that includes these days, so this is weaker evidence than the live rows.",
            "",
        ] + segment_table(history) + ["", "By strike, all rungs:", ""] + strike_table(history) + [""]
        lines += WEIGHT_INTRO + weight_table(history) + [""]
    return "\n".join(lines)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--days", required=True, help="the paper trader's state/days directory")
    ap.add_argument("--opens", required=True, help="PMDE's opens/events/KXAAAGASD directory")
    ap.add_argument("--cache", required=True, help="where fetched results and candles are kept")
    ap.add_argument("--history", help="gas data/scored_rungs.csv")
    ap.add_argument("--model", help="gas paper/model.json (for the fitted range of --history)")
    ap.add_argument("--target-days", type=int, help="the trial's planned number of live days, to report progress")
    ap.add_argument("--out", required=True)
    a = ap.parse_args(argv)
    os.makedirs(a.cache, exist_ok=True)
    preds, notes = load_predictions(a.days)
    live, more = live_rows(preds, a.opens, a.cache)
    history = hist_range = None
    if a.history:
        if not a.model:
            ap.error("--history needs --model")
        history, hist_range = history_rows(a.history, a.model)
    text = report(live, notes + more, monotonicity(preds), history, hist_range, a.target_days)
    with open(a.out, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print(text.split("## Live")[0], file=sys.stderr)


if __name__ == "__main__":
    main()
