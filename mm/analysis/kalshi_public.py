"""Kalshi's public (unauthenticated) market-data endpoints, standard library only.

Used to fetch what PMDE does not record: trades, and how markets settled.
Requests are spaced and retried with backoff on 429/5xx, as PMDE's REST
client does.
"""

import json
import time
import urllib.error
import urllib.parse
import urllib.request

BASE = "https://api.elections.kalshi.com/trade-api/v2"
_SPACING_S = 0.5
_RETRIES = 5


def _get(path, params, base=BASE, opener=urllib.request.urlopen):
    url = f"{base}{path}?{urllib.parse.urlencode(params)}"
    req = urllib.request.Request(url, headers={"User-Agent": "ladder-mm-analysis"})
    delay = 1.0
    for attempt in range(_RETRIES + 1):
        try:
            with opener(req, timeout=30) as resp:
                return json.load(resp)
        except urllib.error.HTTPError as e:
            if attempt == _RETRIES or (e.code != 429 and e.code < 500):
                raise
        except urllib.error.URLError:
            if attempt == _RETRIES:
                raise
        time.sleep(delay)
        delay *= 2
    raise AssertionError("unreachable")


def paginate(fetch, key):
    """Yield every item of a cursor-paginated endpoint.

    fetch(cursor) returns one page (a dict with `key` and `cursor`).
    """
    cursor = ""
    for _ in range(10_000):
        page = fetch(cursor)
        yield from page.get(key) or []
        cursor = page.get("cursor") or ""
        if not cursor:
            return
    raise RuntimeError("pagination did not end")


def event_markets(event_ticker, get=_get):
    """Every market of an event (with result and expiration_value once settled)."""
    page = get(f"/events/{event_ticker}", {"with_nested_markets": "true"})
    markets = page.get("markets") or page.get("event", {}).get("markets") or []
    return sorted(markets, key=lambda m: m["ticker"])


def event_series(event_ticker, get=_get):
    """The event's series and its GET /series/{ticker} response, whole.

    mm_replay reads the series' fees from it (fee_type, fee_multiplier).
    """
    event = get(f"/events/{event_ticker}", {}).get("event") or {}
    series = event.get("series_ticker")
    if not series:
        raise ValueError(f"{event_ticker}: no series_ticker in GET /events")
    return series, get(f"/series/{series}", {})


def _bps(side):
    v = (side or {}).get("close_dollars")
    return None if v is None else round(float(v) * 10000)


def candles(tickers, start_ts, end_ts, get=_get):
    """1-minute candles of up to 100 markets: {ticker: [(end_ts, bid, ask)]}.

    bid and ask are the Yes bid and ask at the close of the minute, in bps;
    None for an empty side (Kalshi reports a missing bid as 0 and a missing
    ask as 1.00). Kalshi sends a candle only for some minutes.
    """
    out = {t: [] for t in tickers}
    for i in range(0, len(tickers), 100):
        part = tickers[i : i + 100]
        page = get(
            "/markets/candlesticks",
            {"market_tickers": ",".join(part), "start_ts": start_ts, "end_ts": end_ts,
             "period_interval": 1},
        )
        for m in page.get("markets") or []:
            rows = []
            for c in m.get("candlesticks") or []:
                bid, ask = _bps(c.get("yes_bid")), _bps(c.get("yes_ask"))
                rows.append((c["end_period_ts"], bid if bid else None,
                             ask if ask is not None and ask < 10000 else None))
            out[m["market_ticker"]] = sorted(rows)
    return out


def market_trades(ticker, get=_get, spacing_s=_SPACING_S):
    """Every trade of one market, oldest first.

    The endpoint pages newest first; trades with the same created_time (the
    fills of one taker order) keep the endpoint's relative order, reversed.
    """
    def fetch(cursor):
        params = {"ticker": ticker, "limit": 1000}
        if cursor:
            params["cursor"] = cursor
        if spacing_s:
            time.sleep(spacing_s)
        return get("/markets/trades", params)

    trades = list(paginate(fetch, "trades"))
    trades.reverse()
    return trades
