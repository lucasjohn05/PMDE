"""Q17's last part: does Kalshi's fill feed, subscribed with no
market_tickers, deliver our fills?

mm_alert logs Kalshi's create response for every live order
(`order_done`: `order_id`, `filled_centi` = the response's `fill_count`)
and every fill the feed delivers (`fill` with `source` `fill_feed`; a live
fill line comes from nowhere else). For each live order that filled, this
compares the two:

- **delivered**: the feed's fills for the order add up to what the create
  response said it took;
- **short**: fewer (none at all means the feed does not deliver);
- **over**: more.

    python -m analysis.fill_feed_check /opt/mm/state/alert/events.jsonl

Exit status: 0 every filled order delivered, 1 any short or over,
2 no live order has filled yet.
"""

from __future__ import annotations

import argparse
import json
import sys
from collections import defaultdict
from typing import Iterable


def check(lines: Iterable[str]) -> tuple[int, list[str]]:
    """(exit status, report lines) for an mm_alert event log."""
    done: dict[str, dict] = {}  # order_id -> its order_done line
    feed: dict[str, list[dict]] = defaultdict(list)
    for line in lines:
        line = line.strip()
        if not line:
            continue
        r = json.loads(line)
        kind = r.get("kind")
        if kind == "order_done" and r.get("order_id"):
            done[r["order_id"]] = r
        elif kind == "fill" and r.get("mode") == "live" and r.get("source", "fill_feed") == "fill_feed":
            feed[r.get("order_id", "")].append(r)

    out: list[str] = []
    filled = {oid: d for oid, d in done.items() if d.get("filled_centi", 0) > 0}
    if not filled:
        out.append(
            f"no live order has filled yet ({len(done)} live order(s), "
            f"{sum(map(len, feed.values()))} feed fill(s))"
        )
        return 2, out

    bad = 0
    for oid, d in sorted(filled.items(), key=lambda kv: kv[1]["t"]):
        fills = feed.get(oid, [])
        got = sum(f["size_centi"] for f in fills)
        want = d["filled_centi"]
        verdict = "delivered" if got == want else ("short" if got < want else "over")
        bad += verdict != "delivered"
        lag = (
            f", first feed fill {(min(f['t'] for f in fills) - d['t']) / 1000:+.1f}s after the response"
            if fills
            else ""
        )
        fees = sum(f.get("fee_e4", 0) for f in fills)
        out.append(
            f"{oid} ({d.get('client_id', '')}): response {want / 100:g}, feed {got / 100:g} "
            f"in {len(fills)} fill(s), fees ${fees / 1e4:.4f}{lag}: {verdict}"
        )
    stray = sorted(oid for oid in feed if oid not in done)
    if stray:
        out.append(f"feed fills for orders with no create response logged: {', '.join(stray)}")
    out.append(
        "Q17 fill feed: "
        + ("delivers our fills" if not bad else f"{bad} of {len(filled)} filled order(s) not matched")
    )
    return (1 if bad else 0), out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("log", help="mm_alert's events.jsonl")
    a = ap.parse_args(argv)
    with open(a.log, encoding="utf-8") as f:
        status, report = check(f)
    print("\n".join(report))
    return status


if __name__ == "__main__":
    sys.exit(main())
