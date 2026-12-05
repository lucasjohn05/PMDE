import unittest

from analysis import kalshi_public


class PaginateTest(unittest.TestCase):
    def test_follows_cursors(self):
        pages = {"": {"trades": [1, 2], "cursor": "a"}, "a": {"trades": [3], "cursor": ""}}
        self.assertEqual(list(kalshi_public.paginate(lambda c: pages[c], "trades")), [1, 2, 3])

    def test_market_trades_oldest_first(self):
        # The endpoint pages newest first.
        pages = {
            "": {"trades": [{"id": 4}, {"id": 3}], "cursor": "x"},
            "x": {"trades": [{"id": 2}, {"id": 1}], "cursor": ""},
        }
        calls = []

        def get(path, params):
            calls.append((path, params.get("cursor", "")))
            return pages[params.get("cursor", "")]

        got = kalshi_public.market_trades("T", get=get, spacing_s=0)
        self.assertEqual([t["id"] for t in got], [1, 2, 3, 4])
        self.assertEqual(calls, [("/markets/trades", ""), ("/markets/trades", "x")])

    def test_candles_empty_sides_are_none(self):
        def get(path, params):
            self.assertEqual(path, "/markets/candlesticks")
            self.assertEqual(params["market_tickers"], "A,B")
            side = lambda v: {"close_dollars": v}  # noqa: E731
            return {"markets": [{"market_ticker": "A", "candlesticks": [
                {"end_period_ts": 120, "yes_bid": side("0.4400"), "yes_ask": side("0.4800")},
                {"end_period_ts": 60, "yes_bid": side("0.0000"), "yes_ask": side("1.0000")},
            ]}]}

        got = kalshi_public.candles(["A", "B"], 0, 600, get=get)
        self.assertEqual(got["A"], [(60, None, None), (120, 4400, 4800)])
        self.assertEqual(got["B"], [])

    def test_event_series(self):
        responses = {
            "/events/E": {"event": {"event_ticker": "E", "series_ticker": "S"}},
            "/series/S": {"series": {"ticker": "S", "fee_type": "quadratic", "fee_multiplier": 1}},
        }
        series, body = kalshi_public.event_series("E", get=lambda path, params: responses[path])
        self.assertEqual(series, "S")
        self.assertEqual(body["series"]["fee_type"], "quadratic")
        with self.assertRaises(ValueError):
            kalshi_public.event_series("E", get=lambda path, params: {"event": {}})


if __name__ == "__main__":
    unittest.main()
