import datetime as dt
import unittest

from analysis import baseline_params as bp


class BaselineParamsTest(unittest.TestCase):
    def test_event_dates(self):
        self.assertEqual(bp.event_date("KXAAAGASD-26DEC05"), dt.date(2026, 12, 5))
        self.assertEqual(bp.event_ticker("KXAAAGASD", dt.date(2026, 11, 30)), "KXAAAGASD-26NOV30")

    def test_drift_params(self):
        d0 = dt.date(2026, 12, 1)
        values = [3.5300, 3.5200, 3.5150, 3.5000, 3.4900, 3.4850, 3.4812]
        history = [(d0 + dt.timedelta(days=i), v, f"2026-12-0{i + 1}T12:06:00Z")
                   for i, v in enumerate(values)]
        p = bp.params_for("KXAAAGASD-26DEC08", history, [3.48, 3.47, 3.49])
        # Last 3 changes: -0.01, -0.005, -0.0038 -> drift -0.006267.
        loc = 3.4812 - 0.0188 / 3
        self.assertAlmostEqual(p["inputs"]["location"], loc, places=6)
        self.assertEqual(p["as_of"], "2026-12-07T12:06:00Z")
        errors = bp.drift_forecast_errors(values)
        self.assertEqual(len(errors), 3)
        scale = sorted(abs(e) for e in errors)[1] / bp.T4_MEDIAN_ABS
        self.assertAlmostEqual(p["inputs"]["scale"], scale, places=6)
        self.assertEqual([s["strike"] for s in p["strikes"]], [3.47, 3.48, 3.49])
        self.assertAlmostEqual(p["strikes"][1]["c"], -0.12)
        self.assertAlmostEqual(p["strikes"][1]["p_above"], bp.p_above(3.48, loc, scale))
        self.assertEqual(p["fitted_range"], {"lo_c": -1.12, "hi_c": 0.88})
        self.assertEqual(p["calibration_error"], [{"c": 0.0, "mae": 0.02}])
        self.assertIn("not measured", p["source"])

    def test_t4(self):
        self.assertAlmostEqual(bp.t4_cdf(0), 0.5)
        self.assertAlmostEqual(bp.t4_cdf(2.776445), 0.975, places=5)  # t(4) 97.5% point
        self.assertAlmostEqual(bp.t4_cdf(-2.776445), 0.025, places=5)
        self.assertAlmostEqual(bp.t4_cdf(bp.T4_MEDIAN_ABS), 0.75, places=6)
        # A value exactly on the strike settles No: P(above) is below a half.
        self.assertLess(bp.p_above(3.48, 3.48, 0.004), 0.5)

    def test_gaps_and_tail(self):
        d0 = dt.date(2026, 12, 1)
        h = [(d0 + dt.timedelta(days=i), 3.5, "") for i in (0, 2, 3, 4)]
        self.assertEqual([d.day for d, _, _ in bp.consecutive_tail(h)], [3, 4, 5])

    def test_needs_the_previous_day(self):
        d0 = dt.date(2026, 12, 1)
        history = [(d0 + dt.timedelta(days=i), 3.5, "") for i in range(8)]
        with self.assertRaises(ValueError):
            bp.params_for("KXAAAGASD-26DEC07", history, [3.5])

    def test_settled_values_skips_missing_days(self):
        def markets(event):
            if event.endswith("DEC03"):
                return []
            return [{"expiration_value": "3.5000", "settlement_ts": "t"}]
        got = bp.settled_values("KXAAAGASD", dt.date(2026, 12, 5), 3, get_markets=markets)
        self.assertEqual([d.day for d, _, _ in got], [1, 2, 4])


if __name__ == "__main__":
    unittest.main()
