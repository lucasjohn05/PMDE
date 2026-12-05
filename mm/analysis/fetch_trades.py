"""Fetch an event's trades and markets for mm_replay and the analysis.

    python -m analysis.fetch_trades KXAAAGASD-26DEC05 --out data/

writes data/KXAAAGASD-26DEC05.trades.jsonl (every trade of every rung, one
per line, oldest first, as GET /markets/trades returns them) and
data/KXAAAGASD-26DEC05.markets.json (the event's markets, with results once
settled) and data/KXAAAGASD-26DEC05.series.json (its series, as GET
/series/{ticker} returns it: mm_replay's --series, for the fees).
"""

import argparse
import json
import os
import sys

from analysis import kalshi_public


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("event")
    p.add_argument("--out", default=".")
    args = p.parse_args(argv)

    markets = kalshi_public.event_markets(args.event)
    if not markets:
        print(f"no markets for {args.event}", file=sys.stderr)
        return 1
    trades = []
    for m in markets:
        ts = kalshi_public.market_trades(m["ticker"])
        print(f"{m['ticker']}: {len(ts)} trades", file=sys.stderr)
        trades.extend(ts)
    # Oldest first across markets; each market's own order is kept for ties.
    trades.sort(key=lambda t: t["created_time"])
    _, series = kalshi_public.event_series(args.event)
    os.makedirs(args.out, exist_ok=True)
    with open(os.path.join(args.out, f"{args.event}.series.json"), "w", newline="\n") as f:
        json.dump(series, f, indent=1, sort_keys=True)
    with open(os.path.join(args.out, f"{args.event}.trades.jsonl"), "w", newline="\n") as f:
        for t in trades:
            f.write(json.dumps(t, sort_keys=True) + "\n")
    with open(os.path.join(args.out, f"{args.event}.markets.json"), "w", newline="\n") as f:
        json.dump(markets, f, indent=1, sort_keys=True)
    print(f"{len(trades)} trades, {len(markets)} markets", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
