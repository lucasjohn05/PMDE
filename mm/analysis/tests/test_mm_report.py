"""mm_report on a hand-built log whose every number is worked out below,
and on the C++ backtest's real log (tests/CMakeLists.txt, mm_replay.backtest)."""

import json
import os
import tempfile
import unittest

from analysis import mm_report as r

FIXTURES = os.path.join(os.path.dirname(__file__), "fixtures")


def top(t, m, bid, ask, trusted=True):
    return {"t": t, "kind": "top", "market": m, "bid": bid, "ask": ask, "trusted": trusted}


def place(t, cid, m, side, price, size=5):
    return {"t": t, "kind": "place", "client_id": cid, "market": m, "side": side,
            "price": price, "size": size}


def fill(t, cid, m, side, price, contracts, fee):
    return {"t": t, "kind": "fill", "client_id": cid, "market": m, "side": side,
            "price": price, "size_centi": contracts * 100, "fee_e4": fee, "maker": True}


# Two rungs. We buy 5 A at 58c (fair 60c) at 2s and sell 2 B at 33c (fair
# 30c) at 40s. A settles Yes, B No.
LOG = [
    {"t": 0, "kind": "run", "mode": "replay", "event": "E", "queue": "through_only"},
    {"t": 1000, "kind": "fair", "event": "E", "rungs": [
        {"market": "A", "p_above": 0.6, "fair": 6000},
        {"market": "B", "p_above": 0.3, "fair": 3000}]},
    top(1000, "A", 5800, 6200),                    # mid 60c
    top(1000, "B", 2800, 3200),                    # mid 30c
    {"t": 1000, "kind": "quote", "market": "A", "fair": 6000},
    place(1000, "a1", "A", "buy", 5800),           # 2c behind fair
    place(1000, "a2", "A", "sell", 6200),          # 2c
    {"t": 1000, "kind": "quote", "market": "B", "fair": 3000},
    place(1000, "b1", "B", "buy", 2700),           # 3c
    place(1000, "b2", "B", "sell", 3300),          # 3c
    fill(2000, "a1", "A", "buy", 5800, 5, 200),
    top(30000, "A", 5400, 5600),                   # mid 55c
    fill(40000, "b2", "B", "sell", 3300, 2, 100),
    top(62000, "A", 6000, 6400),                   # mid 62c
    top(100000, "B", 3000, 3400, trusted=False),   # no mid
    {"t": 150000, "kind": "violation", "max_top_size_centi": 500, "max_crossable_net_e4": -10},
    {"t": 200000, "kind": "settle", "market": "A", "result": "yes", "position_centi": 500},
    {"t": 200000, "kind": "settle", "market": "B", "result": "no", "position_centi": -200},
]


class ReportTest(unittest.TestCase):
    def setUp(self):
        self.run = r.Run(LOG)

    def test_pnl(self):
        rows = {x["market"]: x for x in r.pnl(self.run)}
        # A: paid 5 x 58c = $2.90, 2c fee, settles 5 x $1: +$2.08.
        self.assertEqual(rows["A"]["pnl"], -29000 - 200 + 50000)
        # B: received 2 x 33c, 1c fee, settles No: +$0.65.
        self.assertEqual(rows["B"]["pnl"], 6600 - 100)
        self.assertEqual({x["status"] for x in rows.values()}, {"settled"})

    def test_unsettled_markets_are_marked_or_worst_case(self):
        log = [x for x in LOG if x["kind"] != "settle"]
        rows = {x["market"]: x for x in r.pnl(r.Run(log))}
        self.assertEqual(rows["A"]["status"], "marked")
        self.assertEqual(rows["A"]["value"], 5 * 6200)  # hundredths x bps / 100
        # B's last book is untrusted; its last trusted mid was 30c.
        self.assertEqual(rows["B"]["value"], -2 * 3000)
        no_books = [x for x in log if x["kind"] != "top"]
        rows = {x["market"]: x for x in r.pnl(r.Run(no_books))}
        self.assertEqual(rows["A"]["value"], 0)            # a long at 0
        self.assertEqual(rows["B"]["value"], -2 * 10000)   # a short at $1
        self.assertEqual(rows["B"]["status"], "worst_case")

    def test_markouts(self):
        a, b = r.markouts(self.run)
        self.assertEqual(a["1m"], 6200 - 5800)       # mid at 62s
        self.assertIsNone(a["15m"])                  # past the log's end
        self.assertEqual(a["settlement"], 10000 - 5800)
        self.assertIsNone(b["1m"])                   # B untrusted at 100s
        self.assertEqual(b["settlement"], 3300 - 0)
        s = r.markout_summary([a, b])
        self.assertEqual(s["1m"], (400, 1, 500))
        self.assertEqual(s["settlement"], ((4200 * 5 + 3300 * 2) / 7, 2, 700))

    def test_fill_rates(self):
        om = r.orders(self.run)
        self.assertEqual(om["a1"]["distance"], 200)
        self.assertEqual(om["b2"]["distance"], 300)
        by_strike = r.fill_rates(om, lambda o: o["market"])
        self.assertEqual(by_strike, {"A": (2, 1, 1000, 500), "B": (2, 1, 1000, 200)})
        by_dist = r.fill_rates(om, lambda o: r.distance_bucket(o["distance"]))
        self.assertEqual(by_dist, {"2-3c": (2, 1, 1000, 500), "3-5c": (2, 1, 1000, 200)})
        self.assertEqual([r.distance_bucket(d) for d in (-1, 0, 99, 1000)],
                         ["<0c", "0-1c", "0-1c", "10c+"])

    def test_brier(self):
        n, ours, market = r.brier(self.run, sample_ms=50000)
        # Samples at 1s, 51s, 101s, 151s. A (Yes): ours 0.6 throughout;
        # mids 60, 55, 62, 62. B (No): ours 0.3; mids 30, 30, then none.
        self.assertEqual(n, 6)
        self.assertAlmostEqual(ours, (4 * 0.4 ** 2 + 2 * 0.3 ** 2) / 6)
        self.assertAlmostEqual(market, (0.4 ** 2 + 0.45 ** 2 + 2 * 0.38 ** 2 + 2 * 0.3 ** 2) / 6)

    def test_a_rung_without_a_forecast_has_no_probability(self):
        log = [{"t": 0, "kind": "fair", "event": "E", "rungs": [
            {"market": "A", "p_above": 0.6, "fair": 6000, "quoted": True},
            {"market": "C", "quoted": False, "why": "no_forecast"}]}]
        run = r.Run(log)
        self.assertEqual(run.prob_at("A", 5), 0.6)
        self.assertIsNone(run.prob_at("C", 5))

    def test_equity_and_drawdown(self):
        curve = r.equity_curve(self.run)
        self.assertEqual([e for _, e in curve], [
            0, 0,                                 # the two opening books
            -29200 + 30000,                       # long 5 A, marked at 60c
            -29200 + 27500,                       # A's mid falls to 55c
            -22700 + 27500 - 6000,                # short 2 B at 30c
            -22700 + 31000 - 6000,                # A at 62c
            -22700 + 50000 - 6000,                # A settles Yes
            -22700 + 50000,                       # B settles No
        ])
        self.assertEqual(r.max_drawdown(curve), (2500, 2000, 30000))

    def test_fractional_fills(self):
        log = [fill(1000, "x", "A", "buy", 4100, 0, 100), top(2000, "A", 4000, 4200)]
        log[0]["size_centi"] = 37
        run = r.Run(log)
        (row,) = r.pnl(run)
        self.assertEqual(row["cash"], -1517)  # 0.37 x 41c
        self.assertEqual(row["value"], round(37 * 4100 / 100))  # marked at the 41c mid
        log[0]["price"] = 4150
        with self.assertRaises(ValueError):
            r.pnl(r.Run(log))

    def test_gap_skips(self):
        def skip(t, m, kind, gap=0, fair=0, mid=None):
            return {"t": t, "kind": kind, "market": m, "gap": gap, "fair": fair, "mid": mid}
        run = r.Run(LOG + [
            skip(10000, "A", "skip", 2000, 8000, 6000),
            skip(20000, "A", "skip_end"),
            skip(50000, "A", "skip", 3000, 9000, 6000),   # open until the end, 200s
            skip(60000, "B", "skip", 1700, 1300, None),   # one-sided book
        ])
        rows = r.gap_skips(run)
        self.assertEqual([(x["market"], x["skips"], x["seconds"], x["max_gap"]) for x in rows],
                         [("A", 2, 10 + 150, 3000), ("B", 1, 140, 1700)])
        text = r.report(run)
        self.assertIn("| A | 2 | 160s | 30c | 90c | 60c |", text)
        self.assertIn("| B | 1 | 140s | 17c | 13c | one-sided |", text)
        self.assertIn("## Strikes skipped", r.report(self.run))

    def test_inventory(self):
        rows, mean_net = r.inventory(self.run)
        self.assertEqual(rows, [(2000, "A", 500, 500), (40000, "B", -200, 300)])
        self.assertAlmostEqual(mean_net, (5 * 38000 + 3 * 160000) / 199000)

    def test_report_and_files(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "events.jsonl")
            with open(path, "w", encoding="utf-8") as f:
                f.writelines(json.dumps(x) + "\n" for x in LOG)
            import contextlib
            import io
            with contextlib.redirect_stdout(io.StringIO()):
                r.main([path, "--out", d])
            with open(os.path.join(d, "report.md"), encoding="utf-8") as f:
                text = f.read()
            self.assertIn("**$2.73**", text)
            self.assertIn("1 episodes; 1 with at least a contract", text)
            with open(os.path.join(d, "fills.csv"), encoding="utf-8") as f:
                self.assertEqual(f.readline().strip(),
                                 "t,market,side,price,size_centi,fee_e4,1m,15m,settlement")


class BacktestFixtureTest(unittest.TestCase):
    """The log mm_replay wrote for its end-to-end test: one fill of 5 at
    39c, no fee (a quadratic series has no maker fee), settled Yes.
    mm_replay printed $3.05; so must we."""

    def test_matches_mm_replay(self):
        run = r.Run(r.read_log(os.path.join(FIXTURES, "backtest_events.jsonl")),
                    r.read_results(os.path.join(FIXTURES, "backtest_markets.json")))
        self.assertEqual(sum(x["pnl"] for x in r.pnl(run)), 30500)
        (f,) = r.markouts(run)
        self.assertEqual((f["price"], f["size_centi"], f["settlement"]), (3900, 500, 6100))
        self.assertEqual(r.equity_curve(run)[-1][1], 30500)
        self.assertEqual(len(r.violations(run)), 1)


if __name__ == "__main__":
    unittest.main()
