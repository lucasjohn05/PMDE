"""One-sided opens: rungs with no two-sided book when the market opens.

For every rung of the edge check's live days (a national prediction
written before the open, a settled result, PMDE's capture of the open):

- **The book at the open** is the rung's top of book at the end of PMDE's
  capture, 60 s after the open. Every book is empty at the open itself
  (the snapshot); makers post in the first 30 s or so. Two-sided: a bid
  and an ask, bid < ask, any size and width. One-sided: one of them.
  Empty: neither. A capture with a stale record is not used (a missing
  delta, as in the edge check).
- **The first two-sided mid afterwards** comes from Kalshi's 1-minute
  candles from the open to 24 h after it: the first minute whose closing
  Yes bid and ask are both present, bid < ask, after the capture ends.
  Kalshi sends a candle only for some minutes, so the time is an upper
  bound, to the minute.
- For the rungs that were one-sided or empty, the model's P(above) and
  that later mid are both scored against the settlement, by Brier score,
  with a paired bootstrap over days (edge_check.compare). If the model
  scores better than the mid that formed later, it knew something in the
  window before the market did.

    python -m analysis.one_sided --days DIR --opens DIR --cache DIR --out docs/one-sided-opens.md

Analysis only: ladder-mm's quoting is unchanged by it.
"""
import argparse
import os
import statistics

from analysis import edge_check as ec
from analysis import kalshi_public

CAPTURE_S = 60
HORIZON_S = 24 * 3600
CHUNK_S = 6 * 3600


def book_at(records, t_ms):
    """(bid, ask) of the last record at or before t_ms, None for an empty
    side; "stale" if any record so far is stale; None if no record."""
    out = None
    for r in records:
        if r["recv_ms"] > t_ms:
            break
        if r.get("stale"):
            return "stale"
        out = (r.get("bid"), r.get("ask"))
    return out


def state(bid, ask):
    if bid is not None and ask is not None and 0 < bid < ask < 10000:
        return "two-sided"
    if bid is not None and ask is not None:
        return "crossed"
    if bid is not None:
        return "bid only"
    if ask is not None:
        return "ask only"
    return "empty"


def first_two_sided(rows, after_ts):
    """(end_ts, mid in bps) of the first candle after after_ts with both
    sides, or None."""
    for end_ts, bid, ask in rows:
        if end_ts <= after_ts:
            continue
        if bid is not None and ask is not None and 0 < bid < ask < 10000:
            return end_ts, (bid + ask) / 2
    return None


def fetch_session_candles(cache_dir, event, tickers, open_ts):
    start = int(open_ts)

    def fetch():
        out = {t: [] for t in tickers}
        for a in range(start, start + HORIZON_S, CHUNK_S):
            for t, rows in kalshi_public.candles(tickers, a, a + CHUNK_S).items():
                out[t].extend(rows)
        return {t: sorted(set(map(tuple, rows))) for t, rows in out.items()}

    data = ec.cached(os.path.join(cache_dir, f"{event}.session-candles.json"), fetch)
    return {t: [tuple(r) for r in rows] for t, rows in data.items()}


def rows_for(preds, opens_dir, cache_dir, results=ec.fetch_results, candles=fetch_session_candles):
    """One row per settled rung with a usable capture, and notes."""
    rows, notes = [], []
    for pr in preds:
        event, open_ts = pr["event"], pr["open_ts"]
        res = results(cache_dir, event)
        capture = ec.read_capture(opens_dir, open_ts, event)
        if not capture:
            notes.append(f"{event}: no capture of the open")
            continue
        tickers = [r["ticker"] for r in pr["rungs"]]
        cs = None
        for r in pr["rungs"]:
            t = r["ticker"]
            if t not in res:
                continue
            b = book_at(capture.get(t, []), int(open_ts * 1000) + CAPTURE_S * 1000)
            if b is None or b == "stale":
                notes.append(f"{t}: {'stale capture' if b else 'not in the capture'}")
                continue
            st = state(*b)
            row = {"day": pr["event_date"], "ticker": t, "c": r["c"], "fitted": r["fitted"],
                   "p_model": r["p"], "y": 1.0 if res[t] == "yes" else 0.0, "state": st,
                   "bid": b[0], "ask": b[1], "later": None, "delay_s": None}
            if st != "two-sided":
                if cs is None:
                    cs = candles(cache_dir, event, tickers, open_ts)
                f = first_two_sided(cs.get(t, []), open_ts + CAPTURE_S)
                if f:
                    row["later"], row["delay_s"] = f[1], f[0] - open_ts
            rows.append(row)
    return rows, notes


def fmt_delay(s):
    if s is None:
        return "-"
    return f"{s / 60:.0f} min" if s < 3600 else f"{s / 3600:.1f} h"


def delay_line(ds):
    if not ds:
        return "none"
    q = statistics.quantiles(ds, n=4) if len(ds) > 1 else [ds[0]] * 3
    return (f"median {fmt_delay(statistics.median(ds))}, quartiles {fmt_delay(q[0])} to "
            f"{fmt_delay(q[2])}, longest {fmt_delay(max(ds))}")


SEGMENTS = [
    ("all one-sided or empty", lambda r: True),
    ("fitted range (what ladder-mm would quote)", lambda r: r["fitted"]),
    ("later mid 10-90c", lambda r: 1000 <= r["later"] <= 9000),
    ("fitted, later mid 10-90c", lambda r: r["fitted"] and 1000 <= r["later"] <= 9000),
]


def report(rows, notes):
    days = sorted({r["day"] for r in rows})
    n = len(rows)
    states = ["two-sided", "bid only", "ask only", "empty", "crossed"]
    count = {s: sum(r["state"] == s for r in rows) for s in states}
    fitted = [r for r in rows if r["fitted"]]
    fcount = {s: sum(r["state"] == s for r in fitted) for s in states}
    open_ = [r for r in rows if r["state"] != "two-sided"]
    formed = [r for r in open_ if r["later"] is not None]
    L = [
        "# One-sided opens: the model before the market has two sides",
        "",
        "Generated by `python -m analysis.one_sided` (see its docstring for the rules).",
        "Brier score: mean of (probability - outcome)^2, lower is better; intervals 95%,",
        "paired bootstrap over days. `model - later mid` below zero means the model was",
        "better than the first two-sided mid that formed after the capture.",
        "",
        "## How often",
        "",
        f"{n} settled rungs on {len(days)} days ({days[0]} to {days[-1]}), the book read 60 s after the open:",
        "",
        "| book 60 s after the open | all rungs | fitted range |",
        "|---|---:|---:|",
    ]
    for s in states:
        if count[s]:
            L.append(f"| {s} | {count[s]} ({count[s] / n:.0%}) | {fcount[s]} ({fcount[s] / max(len(fitted), 1):.0%}) |")
    L += [
        "",
        "## How long until a two-sided market forms",
        "",
        f"Of the {len(open_)} one-sided or empty rungs, {len(formed)} had a two-sided candle within "
        f"24 h; {len(open_) - len(formed)} never did.",
        "",
        "| book 60 s after the open | rungs | two-sided later | time from the open |",
        "|---|---:|---:|---|",
    ]
    for s in states[1:]:
        sub = [r for r in open_ if r["state"] == s]
        if sub:
            ds = [r["delay_s"] for r in sub if r["delay_s"] is not None]
            L.append(f"| {s} | {len(sub)} | {len(ds)} | {delay_line(ds)} |")
    fds = [r["delay_s"] for r in open_ if r["fitted"] and r["delay_s"] is not None]
    L += [f"| fitted range, any | {sum(r['fitted'] for r in open_)} | {len(fds)} | {delay_line(fds)} |", ""]
    L += [
        "## Did the model know more in that window?",
        "",
        "The model's prediction (written before the open) against the first two-sided mid",
        "that formed later, both scored against the settlement, on the rungs where one formed:",
        "",
        "| segment | days | rungs | model | later mid | model - later mid [95%] | verdict |",
        "|---|---:|---:|---:|---:|---|---|",
    ]
    scored = [dict(r, p_mkt=r["later"] / 10000) for r in formed]
    for name, keep in SEGMENTS:
        sub = [r for r in scored if keep(r)]
        if not sub:
            L.append(f"| {name} | 0 | 0 | | | | |")
            continue
        s = ec.compare(sub)
        v = ec.verdict(s).replace("market", "later mid")
        L.append(f"| {name} | {s['days']} | {s['rungs']} | {s['model']:.4f} | {s['market']:.4f} | "
                 f"{ec.fmt(s['diff'])} [{ec.fmt(s['lo'])}, {ec.fmt(s['hi'])}] | {v} |")
    never = [r for r in open_ if r["later"] is None]
    L += ["", "Where no two-sided market formed in 24 h, against the settlement alone:", "",
          "| book 60 s after the open | rungs | settled Yes | model's mean P(above) | model's Brier |",
          "|---|---:|---:|---:|---:|"]
    for s in states[1:]:
        sub = [r for r in never if r["state"] == s]
        if sub:
            L.append(f"| {s} | {len(sub)} | {sum(r['y'] for r in sub):.0f} | "
                     f"{statistics.mean(r['p_model'] for r in sub) * 100:.1f}c | {ec.brier(sub, 'p_model'):.4f} |")
    L += ["", "The fitted-range rungs where a two-sided market formed later:", "",
          "| day | rung | c | book | model | later mid | after | result |",
          "|---|---|---:|---|---:|---:|---|---|"]
    for r in sorted((r for r in formed if r["fitted"]), key=lambda r: (r["day"], r["ticker"])):
        side = f"bid {r['bid'] / 100:g}c" if r["state"] == "bid only" else (
            f"ask {r['ask'] / 100:g}c" if r["state"] == "ask only" else r["state"])
        later = f"{r['later'] / 100:g}c" if r["later"] is not None else "-"
        L.append(f"| {r['day']} | {r['ticker'].rsplit('-', 1)[1]} | {r['c']:+.2f} | {side} | "
                 f"{r['p_model'] * 100:.1f}c | {later} | {fmt_delay(r['delay_s'])} | "
                 f"{'yes' if r['y'] else 'no'} |")
    L += ["", "Not scored:", ""] + [f"- {x}" for x in notes or ["nothing"]] + [""]
    return "\n".join(L)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--days", required=True, help="the paper trader's state/days directory")
    ap.add_argument("--opens", required=True, help="PMDE's opens/events/KXAAAGASD directory")
    ap.add_argument("--cache", required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args(argv)
    os.makedirs(a.cache, exist_ok=True)
    preds, notes = ec.load_predictions(a.days)
    rows, more = rows_for(preds, a.opens, a.cache)
    text = report(rows, notes + more)
    with open(a.out, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print(text.split("## Did")[0])


if __name__ == "__main__":
    main()
