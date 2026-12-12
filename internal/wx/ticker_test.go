package wx

import (
	"testing"
	"time"
)

func TestParseTicker(t *testing.T) {
	cases := []struct {
		ticker       string
		lat, lon     int
		start        time.Time
		hours        int
		kind         byte
		lo, hi       int
		threshold    string
		yesAt, notAt int
	}{
		{"KXRFQRAIN-41034N111422W-26DEC1407Z-24H-G2", 41034, -111422, time.Date(2026, 12, 14, 7, 0, 0, 0, time.UTC), 24, 'G', 2, 0, "> 0.02 in", 3, 2},
		{"KXRFQRAIN-35028N87701W-26DEC1306Z-6H-L1", 35028, -87701, time.Date(2026, 12, 13, 6, 0, 0, 0, time.UTC), 6, 'L', 0, 1, "< 0.01 in", 0, 1},
		{"KXRFQRAIN-28755N97605W-26DEC1406Z-24H-B1_5", 28755, -97605, time.Date(2026, 12, 14, 6, 0, 0, 0, time.UTC), 24, 'B', 1, 5, "0.01 in to 0.05 in", 5, 6},
		{"KXRFQRAINHOURS-40785N73965W-26NOV2005Z-24H-G2", 40785, -73965, time.Date(2026, 11, 20, 5, 0, 0, 0, time.UTC), 24, 'G', 2, 0, "> 2 h", 3, 2},
		{"KXRFQRAIN-45518N111499W-26DEC1407Z-12H-G0", 45518, -111499, time.Date(2026, 12, 14, 7, 0, 0, 0, time.UTC), 12, 'G', 0, 0, "> 0.00 in", 1, 0},
	}
	for _, c := range cases {
		m, err := ParseTicker(c.ticker)
		if err != nil {
			t.Fatalf("%s: %v", c.ticker, err)
		}
		if m.LatMilli != c.lat || m.LonMilli != c.lon || !m.Start.Equal(c.start) || m.Hours != c.hours ||
			m.Kind != c.kind || m.Lo != c.lo || m.Hi != c.hi {
			t.Errorf("%s: got %+v", c.ticker, m)
		}
		if got := m.Threshold(); got != c.threshold {
			t.Errorf("%s: threshold %q, want %q", c.ticker, got, c.threshold)
		}
		if !m.Yes(c.yesAt) || m.Yes(c.notAt) {
			t.Errorf("%s: Yes(%d) should be true and Yes(%d) false", c.ticker, c.yesAt, c.notAt)
		}
	}
	if m, _ := ParseTicker(cases[0].ticker); !m.End().Equal(time.Date(2026, 12, 15, 7, 0, 0, 0, time.UTC)) {
		t.Errorf("End: %v", m.End())
	}
	for _, bad := range []string{
		"KXHIGHNY-26DEC14-T40",
		"KXRFQRAIN-41034N111422W-26DEC1407Z-24H",
		"KXRFQRAIN-41034X111422W-26DEC1407Z-24H-G2",
		"KXRFQRAIN-41034N111422W-26FEB3007Z-24H-G2",
		"KXRFQRAIN-41034N111422W-26DEC1407Z-26H-G2",
		"KXRFQRAIN-41034N111422W-26DEC1407Z-24H-B5_1",
		"KXRFQRAIN-41034N111422W-26DEC1407Z-24H-X2",
	} {
		if _, err := ParseTicker(bad); err == nil {
			t.Errorf("%s: parsed, want error", bad)
		}
	}
}

func TestDollarsToBps(t *testing.T) {
	for s, want := range map[string]int{"0.7400": 7400, "0.01": 100, "1.0000": 10000, "0": 0, "0.123400": 1234} {
		got, err := DollarsToBps(s)
		if err != nil || got != want {
			t.Errorf("%q: %d, %v; want %d", s, got, err, want)
		}
	}
	for _, s := range []string{"0.12345", "1.01", "-0.10", "x"} {
		if _, err := DollarsToBps(s); err == nil {
			t.Errorf("%q: want error", s)
		}
	}
}
