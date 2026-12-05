"""Results of one ladder-mm run, recomputed from its event log.

    python -m analysis.mm_report events.jsonl [--markets EVENT.markets.json] --out report/

Reads the JSONL event log that mm_replay and mm_live write
(docs/event-log.md) and writes report.md, fills.csv and inventory.csv to
--out. Every number is recomputed from the log's fills and books, not
taken from mm_replay's printout, so the two check each other.

Units: prices and markouts are bps (100 = 1c); our fills and positions
are hundredths of a contract (Kalshi fills fractions), orders whole
contracts; money is integer 1e-4 dollars until it is printed. Mids, averages and probabilities are floats:
this is reporting, not trading.

Results (Yes/No per market) come from --markets if given, else from the
log's settle records. A market with no result is marked to its last
trusted mid, or, with no mid, at its worst case (longs at 0, shorts at
$1), as core/inventory does.
"""

import argparse
import bisect
import csv
import json
import os
import sys
from collections import defaultdict

PAYOUT = 10000  # bps: a Yes contract pays $1
MARKOUT_HORIZONS_MS = (("1m", 60_000), ("15m", 900_000))
# Distance from fair at placement, in bps; lower edges of each bucket.
# Negative means more aggressive than fair (inventory skew can do that).
DISTANCE_EDGES = (0, 100, 200, 300, 500, 1000)
BRIER_SAMPLE_MS = 300_000


def read_log(path):
    with open(path, encoding="utf-8") as f:
        return [json.loads(line) for line in f if line.strip()]


def read_results(path):
    """{market: "yes"|"no"} from an <event>.markets.json (analysis/fetch_trades.py)."""
    with open(path, encoding="utf-8") as f:
        return {m["ticker"]: m["result"] for m in json.load(f) if m.get("result") in ("yes", "no")}


def signed(side):
    return 1 if side == "buy" else -1


def value_e4(price, centi):
    """price (bps) x size (hundredths) in 1e-4 dollars; exact on the 1c tick."""
    v = price * centi
    if v % 100:
        raise ValueError(f"{centi} hundredths at {price} bps is not a whole 1e-4 dollar")
    return v // 100


def contracts(centi):
    return f"{centi / 100:g}"


def dollars(e4):
    sign = "-" if e4 < 0 else ""
    return f"{sign}${abs(e4) / 10000:,.2f}"


class Run:
    """One event log, indexed for lookups by market and time."""

    def __init__(self, records, results=None):
        self.records = records
        self.header = next((r for r in records if r["kind"] == "run"), {})
        self.fills = [r for r in records if r["kind"] == "fill"]
        self.results = dict(results or {})
        for r in records:
            if r["kind"] == "settle":
                self.results.setdefault(r["market"], r["result"])
        times = [r["t"] for r in records if r["kind"] not in ("run", "exit")]
        self.start_ms = min(times, default=0)
        self.end_ms = max(times, default=0)
        # market -> ([t], [mid or None]); None while the book is untrusted
        # or one side is empty.
        self._mids = defaultdict(lambda: ([], []))
        for r in records:
            if r["kind"] == "top":
                ts, mids = self._mids[r["market"]]
                ts.append(r["t"])
                mids.append(mid_of(r))
        # market -> ([t], [p_above]) from the fair records. A rung the model
        # gave no probability for has no p_above.
        self._probs = defaultdict(lambda: ([], []))
        for r in records:
            if r["kind"] == "fair":
                for rung in r["rungs"]:
                    if rung.get("p_above") is None:
                        continue
                    ts, ps = self._probs[rung["market"]]
                    ts.append(r["t"])
                    ps.append(rung["p_above"])

    def markets(self):
        return sorted(set(self._mids) | {f["market"] for f in self.fills})

    def mid_at(self, market, t):
        """The mid prevailing at t: the last top record at or before t."""
        return _last_at(self._mids.get(market), t)

    def prob_at(self, market, t):
        return _last_at(self._probs.get(market), t)

    def last_mid(self, market):
        """The last trusted mid seen on a market, or None."""
        _, mids = self._mids.get(market, ([], []))
        return next((m for m in reversed(mids) if m is not None), None)


def mid_of(top):
    if not top.get("trusted") or top.get("bid") is None or top.get("ask") is None:
        return None
    return (top["bid"] + top["ask"]) / 2


def _last_at(series, t):
    if not series:
        return None
    ts, values = series
    i = bisect.bisect_right(ts, t) - 1
    return values[i] if i >= 0 else None


def pnl(run):
    """P&L after fees per market: [{market, bought, sold, position (all in
    hundredths), cash, fees, value, pnl, status}], status settled | flat |
    marked | worst_case."""
    acc = defaultdict(lambda: {"bought": 0, "sold": 0, "position": 0, "cash": 0, "fees": 0})
    for f in run.fills:
        a = acc[f["market"]]
        s = signed(f["side"])
        a["bought" if s > 0 else "sold"] += f["size_centi"]
        a["position"] += s * f["size_centi"]
        a["cash"] -= s * value_e4(f["price"], f["size_centi"])
        a["fees"] += f["fee_e4"]
    rows = []
    for market in sorted(acc):
        a = acc[market]
        result = run.results.get(market)
        pos = a["position"]
        if result in ("yes", "no"):
            value, status = (pos * PAYOUT // 100 if result == "yes" else 0), "settled"
        elif pos == 0:
            value, status = 0, "flat"
        elif run.last_mid(market) is not None:
            value, status = round(pos * run.last_mid(market) / 100), "marked"
        else:
            value, status = (0 if pos > 0 else pos * PAYOUT // 100), "worst_case"
        rows.append(dict(a, market=market, value=value, status=status,
                         pnl=a["cash"] + value - a["fees"]))
    return rows


def markouts(run):
    """Each fill with its markout at each horizon and at settlement: the
    mid (or payout) minus our price, signed so positive is good for us.
    None where the mid is unknown or the horizon is past the log's end."""
    rows = []
    for f in run.fills:
        s = signed(f["side"])
        row = {k: f[k] for k in ("t", "market", "side", "price", "size_centi", "fee_e4")}
        for name, h in MARKOUT_HORIZONS_MS:
            t = f["t"] + h
            mid = run.mid_at(f["market"], t) if t <= run.end_ms else None
            row[name] = None if mid is None else s * (mid - f["price"])
        result = run.results.get(f["market"])
        row["settlement"] = (s * ((PAYOUT if result == "yes" else 0) - f["price"])
                             if result in ("yes", "no") else None)
        rows.append(row)
    return rows


def markout_summary(rows):
    """{horizon: (size-weighted mean bps or None, fills, hundredths)}."""
    out = {}
    for name in [h for h, _ in MARKOUT_HORIZONS_MS] + ["settlement"]:
        known = [r for r in rows if r[name] is not None]
        n = sum(r["size_centi"] for r in known)
        mean = sum(r[name] * r["size_centi"] for r in known) / n if n else None
        out[name] = (mean, len(known), n)
    return out


def distance_bucket(d):
    if d < DISTANCE_EDGES[0]:
        return "<0c"
    for lo, hi in zip(DISTANCE_EDGES, DISTANCE_EDGES[1:]):
        if d < hi:
            return f"{lo // 100}-{hi // 100}c"
    return f"{DISTANCE_EDGES[-1] // 100}c+"


def bucket_order():
    edges = DISTANCE_EDGES
    return (["<0c"] + [f"{lo // 100}-{hi // 100}c" for lo, hi in zip(edges, edges[1:])]
            + [f"{edges[-1] // 100}c+"])


def orders(run):
    """Every order we placed: {market, side, price, size (hundredths),
    fair, distance, filled (hundredths)}. distance = how far behind fair the price was when
    placed (fair - bid, ask - fair), from the latest quote record."""
    fair = {}
    out = {}
    for r in run.records:
        k = r["kind"]
        if k == "quote":
            fair[r["market"]] = r["fair"]
        elif k == "place":
            f = fair.get(r["market"])
            d = None if f is None else signed(r["side"]) * (f - r["price"])
            out[r["client_id"]] = dict(market=r["market"], side=r["side"], price=r["price"],
                                       size=r["size"] * 100, fair=f, distance=d, filled=0)
        elif k == "fill" and r["client_id"] in out:
            out[r["client_id"]]["filled"] += r["size_centi"]
    return out


def fill_rates(order_map, key):
    """{group: (orders, orders with any fill, hundredths placed, hundredths filled)}."""
    out = defaultdict(lambda: [0, 0, 0, 0])
    for o in order_map.values():
        g = key(o)
        if g is None:
            continue
        acc = out[g]
        acc[0] += 1
        acc[1] += 1 if o["filled"] else 0
        acc[2] += o["size"]
        acc[3] += o["filled"]
    return {g: tuple(v) for g, v in out.items()}


def brier(run, sample_ms=BRIER_SAMPLE_MS):
    """Brier scores of our probability and of the market mid, sampled
    every sample_ms on every settled rung where both are known.
    Returns (samples, ours, market) or (0, None, None)."""
    first_fair = next((r["t"] for r in run.records if r["kind"] == "fair"), None)
    if first_fair is None:
        return 0, None, None
    ours = market = 0.0
    n = 0
    for t in range(first_fair, run.end_ms + 1, sample_ms):
        for m, result in run.results.items():
            p = run.prob_at(m, t)
            mid = run.mid_at(m, t)
            if p is None or mid is None:
                continue
            y = 1.0 if result == "yes" else 0.0
            ours += (p - y) ** 2
            market += (mid / PAYOUT - y) ** 2
            n += 1
    return (n, ours / n, market / n) if n else (0, None, None)


def equity_curve(run):
    """[(t, equity e4)] after every fill, book change and settlement:
    cash - fees + positions marked to the last trusted mid (a settled
    market at its payout; before any mid, at the fill price)."""
    pos = defaultdict(int)
    mark = {}
    settled = set()
    cash = fees = 0
    held = 0.0  # sum over markets of position x mark
    curve = []
    for r in run.records:
        k, m = r["kind"], r.get("market")
        if k == "fill":
            s = signed(r["side"])
            cash -= s * value_e4(r["price"], r["size_centi"])
            fees += r["fee_e4"]
            mark.setdefault(m, r["price"])
            pos[m] += s * r["size_centi"]
            held += s * r["size_centi"] * mark[m] / 100
        elif k in ("top", "settle"):
            if k == "top":
                new = mid_of(r)
                if new is None or m in settled:
                    continue
            else:
                new = PAYOUT if r["result"] == "yes" else 0
                settled.add(m)
            held += pos[m] * (new - mark.get(m, new)) / 100
            mark[m] = new
        else:
            continue
        curve.append((r["t"], round(cash - fees + held)))
    return curve


def max_drawdown(curve):
    """(drawdown e4, peak t, trough t): the largest fall from a running peak."""
    peak = None
    best = (0, None, None)
    for t, e in curve:
        if peak is None or e > peak[1]:
            peak = (t, e)
        if peak[1] - e > best[0]:
            best = (peak[1] - e, peak[0], t)
    return best


def inventory(run):
    """[(t, market, position, ladder net)] in hundredths after every fill,
    and the time-weighted mean |ladder net| over the log, in contracts."""
    pos = defaultdict(int)
    rows = []
    for f in run.fills:
        pos[f["market"]] += signed(f["side"]) * f["size_centi"]
        rows.append((f["t"], f["market"], pos[f["market"]], sum(pos.values())))
    span = run.end_ms - run.start_ms
    if not span:
        return rows, 0.0
    area = 0
    prev_t, prev_net = run.start_ms, 0
    for t, _, _, net in rows:
        area += abs(prev_net) * (t - prev_t)
        prev_t, prev_net = t, net
    area += abs(prev_net) * (run.end_ms - prev_t)
    return rows, area / span / 100


def violations(run):
    return [r for r in run.records if r["kind"] == "violation"]


def gap_skips(run):
    """Rungs not quoted because fair and market were too far apart.

    One row per market: the number of skips (a `skip` line starts one, the
    next `skip_end` or the end of the log ends it), the seconds skipped,
    and the largest gap at a skip's start, in bps.
    """
    rows = {}
    open_since = {}
    for rec in run.records:
        k = rec["kind"]
        if k not in ("skip", "skip_end"):
            continue
        m = rec["market"]
        row = rows.setdefault(m, {"market": m, "skips": 0, "seconds": 0.0, "max_gap": 0,
                                  "fair": None, "mid": None})
        if k == "skip" and m not in open_since:
            open_since[m] = rec["t"]
            row["skips"] += 1
            if rec["gap"] >= row["max_gap"]:
                row.update(max_gap=rec["gap"], fair=rec["fair"], mid=rec["mid"])
        elif k == "skip_end" and m in open_since:
            row["seconds"] += (rec["t"] - open_since.pop(m)) / 1000
    for m, t in open_since.items():
        rows[m]["seconds"] += (run.end_ms - t) / 1000
    return [rows[m] for m in sorted(rows)]


def report(run):
    """The markdown report."""
    h = run.header
    out = [f"# ladder-mm run: {h.get('event', '?')}", ""]
    out.append(f"Mode `{h.get('mode', '?')}`, fill queue model `{h.get('queue', '?')}`, "
               f"latency {h.get('latency_ms', '?')} ms. Params: `{json.dumps(h.get('params'))}`.")
    if h.get("queue") == "front_of_queue":
        out.append("")
        out.append("**front_of_queue is the optimistic bound** (README, \"Paper fills\"): "
                   "compare with a through_only run before believing any of this.")

    rows = pnl(run)
    total = sum(r["pnl"] for r in rows)
    out += ["", "## P&L after fees", "",
            "| market | bought | sold | position | cash | fees | value | P&L | |",
            "|---|---:|---:|---:|---:|---:|---:|---:|---|"]
    for r in rows:
        out.append(f"| {r['market']} | {contracts(r['bought'])} | {contracts(r['sold'])} | "
                   f"{contracts(r['position'])} | "
                   f"{dollars(r['cash'])} | {dollars(r['fees'])} | {dollars(r['value'])} | "
                   f"{dollars(r['pnl'])} | {r['status']} |")
    out.append(f"| **total** | {contracts(sum(r['bought'] for r in rows))} | "
               f"{contracts(sum(r['sold'] for r in rows))} "
               f"| | | {dollars(sum(r['fees'] for r in rows))} | | **{dollars(total)}** | |")

    mk = markouts(run)
    out += ["", "## Markouts", "",
            "Mid (or payout) minus our price, signed so positive is good for us, "
            "contract-weighted, in cents.", "",
            "| horizon | mean | fills | contracts |", "|---|---:|---:|---:|"]
    for name, (mean, fills, n) in markout_summary(mk).items():
        out.append(f"| {name} | {'n/a' if mean is None else f'{mean / 100:+.2f}c'} | {fills} "
                   f"| {contracts(n)} |")

    om = orders(run)
    out += ["", "## Fill rate", "",
            "Per order placed (a replacement is a new order). Distance is how far behind "
            "fair the price was when placed.", ""]
    for title, key, order in (
            ("By strike", lambda o: o["market"], sorted),
            ("By distance from fair", lambda o: None if o["distance"] is None
             else distance_bucket(o["distance"]),
             lambda gs: [b for b in bucket_order() if b in gs])):
        rates = fill_rates(om, key)
        out += [f"**{title}**", "", "| | orders | with a fill | contracts | filled | rate |",
                "|---|---:|---:|---:|---:|---:|"]
        for g in order(rates):
            o, hit, c, f = rates[g]
            out.append(f"| {g} | {o} | {hit} | {contracts(c)} | {contracts(f)} | {f / c:.1%} |")
        out.append("")

    n, ours, market = brier(run)
    out += ["## Calibration", ""]
    if n:
        out += [f"Brier score over {n} samples (every {BRIER_SAMPLE_MS // 60000} min, every "
                f"settled rung with a trusted mid): **ours {ours:.4f}**, market mid "
                f"{market:.4f} (lower is better). Samples within a day are strongly "
                "correlated; one day is one draw of the settlement value.", ""]
    else:
        out += ["No samples: no settled rung had both a fair value and a trusted mid.", ""]

    curve = equity_curve(run)
    dd, peak_t, trough_t = max_drawdown(curve)
    inv, mean_net = inventory(run)
    out += ["## Risk", "",
            f"- Max drawdown, marked to mid: {dollars(dd)}"
            + (f" (peak at {peak_t}, trough at {trough_t}, Unix ms)" if dd else ""),
            f"- Ladder net YES: max |net| {contracts(max((abs(r[3]) for r in inv), default=0))}, "
            f"time-weighted mean |net| {mean_net:.1f} contracts",
            f"- Max |position| on one strike: "
            f"{contracts(max((abs(r[2]) for r in inv), default=0))} contracts"]
    kills = [r for r in run.records if r["kind"] == "kill"]
    rejects = defaultdict(int)
    for r in run.records:
        if r["kind"] == "risk_reject":
            rejects[r["reason"]] += 1
    out.append("- Kills: " + (", ".join(f"{k['reason']} at {k['t']}" for k in kills) or "none"))
    out.append("- Risk rejects (first of each run of one reason per market and side): "
               + (", ".join(f"{k} {v}" for k, v in sorted(rejects.items())) or "none"))

    skips = gap_skips(run)
    out += ["", "## Strikes skipped: fair too far from the market", ""]
    if skips:
        out += ["A strike is not quoted while |fair - mid| (or what a one-sided book proves "
                "of it) exceeds the threshold"
                + (f" ({run.header['max_fair_market_gap'] / 100:g}c)"
                   if "max_fair_market_gap" in run.header else "") + ".", "",
                "| market | skips | time skipped | largest gap | fair | mid |",
                "|---|---:|---:|---:|---:|---:|"]
        for s in skips:
            mid = f"{s['mid'] / 100:g}c" if s["mid"] is not None else "one-sided"
            out.append(f"| {s['market']} | {s['skips']} | {s['seconds']:.0f}s | "
                       f"{s['max_gap'] / 100:g}c | {s['fair'] / 100:g}c | {mid} |")
    else:
        out.append("None.")

    v = violations(run)
    out += ["", "## Ladder inconsistencies", "",
            f"{len(v)} episodes; {sum(1 for e in v if e['max_top_size_centi'] >= 100)} with at "
            f"least a contract at the top; {sum(1 for e in v if e['max_crossable_net_e4'] > 0)} "
            "profitable after taker fees at their best."]
    return "\n".join(out) + "\n"


def write_csv(path, header, rows):
    with open(path, "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f, lineterminator="\n")
        w.writerow(header)
        w.writerows(rows)


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("log")
    p.add_argument("--markets", help="<event>.markets.json, for the results")
    p.add_argument("--out", default=".")
    args = p.parse_args(argv)
    run = Run(read_log(args.log), read_results(args.markets) if args.markets else None)
    os.makedirs(args.out, exist_ok=True)
    text = report(run)
    with open(os.path.join(args.out, "report.md"), "w", newline="\n", encoding="utf-8") as f:
        f.write(text)
    cols = ["t", "market", "side", "price", "size_centi", "fee_e4"] + \
        [h for h, _ in MARKOUT_HORIZONS_MS] + ["settlement"]
    write_csv(os.path.join(args.out, "fills.csv"), cols,
              [[r[c] for c in cols] for r in markouts(run)])
    write_csv(os.path.join(args.out, "inventory.csv"), ["t", "market", "position_centi", "ladder_net_centi"],
              inventory(run)[0])
    sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
