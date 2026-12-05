import gzip
import json
import os
import tempfile
import unittest

from analysis import edge_check as e


def rec(seq, bid=None, ask=None, bid_sz=0, ask_sz=0, **kw):
    r = {"market": "M", "event": "E", "seq": seq, "recv_ms": seq, **kw}
    if bid is not None:
        r.update(bid=bid, bid_sz=bid_sz * 100)
    if ask is not None:
        r.update(ask=ask, ask_sz=ask_sz * 100)
    return r


class OpeningQuoteTest(unittest.TestCase):
    def test_capture_rule(self):
        rs = [rec(1), rec(2, bid=4000, ask=5200, bid_sz=50, ask_sz=50),  # 12c wide
              rec(3, bid=4400, ask=4800, bid_sz=5, ask_sz=50),  # too small
              rec(4, bid=4400, ask=4800, bid_sz=10, ask_sz=10)]
        self.assertEqual(e.capture_quote(rs), (4400, 4800))
        self.assertIsNone(e.capture_quote(rs + [rec(5, stale=True)]), "a hole voids the capture")
        self.assertIsNone(e.capture_quote(rs[:3]))

    def test_candle_rule(self):
        rows = [(60, None, 300), (120, 100, 1200), (180, 100, 1000), (240, 4400, 4800)]
        self.assertEqual(e.candle_quote(rows, 0), (100, 1000))
        self.assertIsNone(e.candle_quote([(3700, 4400, 4800)], 0), "after the first hour")


class ScoresTest(unittest.TestCase):
    def rows(self):
        # Day A: model right, market unsure. Day B: both right.
        return [
            {"day": "A", "p_model": 0.9, "p_mkt": 0.5, "y": 1.0},
            {"day": "A", "p_model": 0.1, "p_mkt": 0.5, "y": 0.0},
            {"day": "B", "p_model": 0.8, "p_mkt": 0.8, "y": 1.0},
        ]

    def test_compare(self):
        s = e.compare(self.rows(), n=200)
        self.assertEqual((s["rungs"], s["days"]), (3, 2))
        self.assertAlmostEqual(s["model"], (0.01 + 0.01 + 0.04) / 3)
        self.assertAlmostEqual(s["market"], (0.25 + 0.25 + 0.04) / 3)
        self.assertLessEqual(s["lo"], s["diff"])
        self.assertLessEqual(s["diff"], s["hi"])
        self.assertLess(s["hi"], 0.0 + 1e-12)
        self.assertEqual(e.compare(self.rows(), n=200), s, "seeded: the same every run")

    def test_best_weight(self):
        # day A: the outcome is a third of the way from the mid to the model
        # on both rungs, so w = 1/3; day B adds a rung where model = mid
        rows = [{"day": "A", "p_model": 0.8, "p_mkt": 0.5, "y": 0.6},
                {"day": "A", "p_model": 0.2, "p_mkt": 0.5, "y": 0.4},
                {"day": "B", "p_model": 0.5, "p_mkt": 0.5, "y": 1.0}]
        s = e.best_weight(rows, n=200)
        self.assertAlmostEqual(s["w"], 1 / 3)
        self.assertLessEqual(s["lo"], s["w"])
        self.assertLessEqual(s["w"], s["hi"])
        self.assertLess(s["brier_best"], min(s["brier"].values()))
        self.assertAlmostEqual(s["brier"][0.0], e.brier(rows, "p_mkt"))
        self.assertAlmostEqual(s["brier"][1.0], e.brier(rows, "p_model"))

    def test_verdict_says_when_the_market_is_as_good(self):
        self.assertIn("no difference", e.verdict({"lo": -0.01, "hi": 0.02}))
        self.assertIn("market beat", e.verdict({"lo": 0.001, "hi": 0.02}))
        self.assertIn("model beat", e.verdict({"lo": -0.02, "hi": -0.001}))

    def test_monotonicity(self):
        preds = [{"event_date": "A", "rungs": [{"p": 0.9}, {"p": 0.92}, {"p": 0.5}]},
                 {"event_date": "B", "rungs": [{"p": 0.9}, {"p": 0.9}]}]
        self.assertEqual(e.monotonicity(preds), {"pairs": 3, "rises": 1, "days": 1,
                                                 "worst": 0.92 - 0.9})


class PredictionsTest(unittest.TestCase):
    def test_only_national_written_before_the_open(self):
        def day(date, written, open_ts, us=True):
            rungs = {"KXAAAGASD-X-3.5050": {"strike": 3.505, "c": 0.4, "p": 0.4, "fitted": True},
                     "KXAAAGASD-X-3.5000": {"strike": 3.5, "c": -0.1, "p": 0.6, "fitted": True}}
            pred = {"written_ts": written, "open_ts": open_ts, "p_prev": 350.1, "rungs": rungs}
            return {"event_date": date, "preds": {"US": pred} if us else {"TX": pred}}

        with tempfile.TemporaryDirectory() as d:
            for name, body in [("a.json", day("2026-11-15", 10, 20)),
                               ("b.json", day("2026-11-16", 30, 20)),
                               ("c.json", day("2026-11-17", 10, 20, us=False))]:
                with open(os.path.join(d, name), "w", encoding="utf-8") as f:
                    json.dump(body, f)
            preds, notes = e.load_predictions(d)
        self.assertEqual([p["event_date"] for p in preds], ["2026-11-15"])
        self.assertEqual(preds[0]["event"], "KXAAAGASD-X")
        self.assertEqual([r["strike"] for r in preds[0]["rungs"]], [3.5, 3.505])
        self.assertEqual(len(notes), 2)


class CacheTest(unittest.TestCase):
    def test_unsettled_results_are_not_kept(self):
        calls = []  # the result Kalshi reports, call by call
        with tempfile.TemporaryDirectory() as d:
            orig = e.kalshi_public.event_markets
            try:
                e.kalshi_public.event_markets = lambda ev: [{"ticker": "T", "result": calls[-1] if calls else ""}]
                calls.append("")
                self.assertEqual(e.fetch_results(d, "E"), {}, "not settled yet")
                calls.append("yes")
                self.assertEqual(e.fetch_results(d, "E"), {"T": "yes"}, "fetched again, now settled")
                calls.append("no")
                self.assertEqual(e.fetch_results(d, "E"), {"T": "yes"}, "kept once settled")
            finally:
                e.kalshi_public.event_markets = orig


class ProgressTest(unittest.TestCase):
    def test_target_days(self):
        rows = [{"day": "A", "p_model": 0.5, "p_mkt": 0.5, "y": 1.0, "source": "capture",
                 "fitted": True, "c": 0.0}]
        mono = {"pairs": 0, "rises": 0, "days": 0, "worst": 0}
        self.assertIn("Trial: 1 of 30 live days, 29 to go.", e.report(rows, [], mono, target_days=30))
        self.assertNotIn("Trial:", e.report(rows, [], mono))


class CaptureFileTest(unittest.TestCase):
    def test_reads_a_compressed_day(self):
        # PMDE gzips days before yesterday in place; the plain file wins while both exist
        open_ts = 1796216400  # 2026-12-02 13:00 UTC
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "2026-12-02.jsonl")
            self.assertEqual(e.read_capture(d, open_ts, "E"), {})
            with gzip.open(path + ".gz", "wt", encoding="utf-8") as f:
                f.write("".join(json.dumps(r) + "\n" for r in [rec(2), rec(1), dict(rec(3), event="X")]))
            self.assertEqual([r["seq"] for r in e.read_capture(d, open_ts, "E")["M"]], [1, 2])
            with open(path, "w", encoding="utf-8") as f:
                f.write(json.dumps(rec(7)) + "\n")
            self.assertEqual([r["seq"] for r in e.read_capture(d, open_ts, "E")["M"]], [7])


if __name__ == "__main__":
    unittest.main()
