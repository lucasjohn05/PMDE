import json
import unittest

from analysis.fill_feed_check import check


def lines(*records):
    return [json.dumps(r) for r in records]


DONE = {"t": 1000, "kind": "order_done", "client_id": "al1-1", "order_id": "o1", "filled_centi": 1000}


def fill(size, t=1500, oid="o1", mode="live", source="fill_feed"):
    return {"t": t, "kind": "fill", "mode": mode, "source": source, "alert": "IN-2026-12-11",
            "market": "M", "order_id": oid, "price": 7900, "size_centi": size, "fee_e4": 100}


class FillFeedCheck(unittest.TestCase):
    def test_no_live_fill_yet(self):
        status, out = check(lines({"kind": "run", "t": 1, "mode": "dry_run"},
                                  fill(1000, oid="", mode="dry_run", source="simulated")))
        self.assertEqual(status, 2)
        self.assertIn("no live order has filled yet", out[0])

    def test_delivered_when_the_feed_adds_up_to_the_response(self):
        status, out = check(lines(DONE, fill(700), fill(300, t=1600)))
        self.assertEqual(status, 0)
        self.assertIn("feed 10 in 2 fill(s)", out[0])
        self.assertIn("+0.5s after the response", out[0])
        self.assertTrue(out[-1].endswith("delivers our fills"))

    def test_feed_fill_may_arrive_before_the_response(self):
        status, out = check(lines(fill(1000, t=900), DONE))
        self.assertEqual(status, 0)
        self.assertIn("-0.1s", out[0])

    def test_short_when_the_feed_sends_nothing(self):
        status, out = check(lines(DONE))
        self.assertEqual(status, 1)
        self.assertIn("feed 0 in 0 fill(s)", out[0])
        self.assertIn(": short", out[0])

    def test_over_and_stray_fills_are_reported(self):
        status, out = check(lines(DONE, fill(1000), fill(100, t=1700), fill(500, oid="o9")))
        self.assertEqual(status, 1)
        self.assertIn(": over", out[0])
        self.assertIn("o9", out[1])

    def test_unfilled_orders_are_not_checked(self):
        status, _ = check(lines({**DONE, "filled_centi": 0}))
        self.assertEqual(status, 2)


if __name__ == "__main__":
    unittest.main()
