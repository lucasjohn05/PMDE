import unittest

from analysis import one_sided as o


def rec(ms, bid=None, ask=None, **kw):
    return {"recv_ms": ms, "bid": bid, "ask": ask, **kw}


class BookTest(unittest.TestCase):
    def test_book_at(self):
        rs = [rec(0), rec(30_000, ask=200), rec(45_000, bid=100, ask=200), rec(70_000, bid=150, ask=200)]
        self.assertEqual(o.book_at(rs, 60_000), (100, 200), "the last record at or before the time")
        self.assertEqual(o.book_at(rs, 40_000), (None, 200))
        self.assertIsNone(o.book_at(rs, -1))
        self.assertEqual(o.book_at(rs[:2] + [rec(50_000, stale=True)], 60_000), "stale")

    def test_state(self):
        self.assertEqual(o.state(100, 200), "two-sided")
        self.assertEqual(o.state(None, 200), "ask only")
        self.assertEqual(o.state(100, None), "bid only")
        self.assertEqual(o.state(None, None), "empty")
        self.assertEqual(o.state(200, 200), "crossed")

    def test_first_two_sided(self):
        rows = [(60, 100, 300), (120, None, 300), (180, 100, 300), (240, 200, 400)]
        self.assertEqual(o.first_two_sided(rows, 60), (180, 200.0), "after the capture only")
        self.assertIsNone(o.first_two_sided(rows[:2], 60))


if __name__ == "__main__":
    unittest.main()
