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
