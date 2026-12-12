package wx

import (
	"math"
	"strconv"
	"testing"
	"time"
)

func mustMarket(t *testing.T, ticker string) Market {
	t.Helper()
	m, err := ParseTicker(ticker)
	if err != nil {
		t.Fatal(err)
	}
	return m
}

func TestOutcomeRounding(t *testing.T) {
	g0 := mustMarket(t, "KXRFQRAIN-41034N111422W-26DEC1407Z-3H-G0")
	// 0.1 mm = 0.0039 in -> 0.00: no. 0.2 mm = 0.0079 in -> 0.01: yes.
	if o := outcome(g0, []int{0, 1, 0}); o.Value != 0 || o.Yes {
		t.Errorf("0.1 mm: %+v", o)
	}
	if o := outcome(g0, []int{1, 0, 1}); o.Value != 1 || !o.Yes {
		t.Errorf("0.2 mm: %+v", o)
	}
	// 12.7 mm is exactly 0.50 in; 6.35 mm would be 0.25 in exactly, but
	// MRMS tenths can't hit a half; 1.27 mm (0.05 in) can't either. Check
	// halves round up with 0.0127 in * 100 = 1.27 -> 1.
	g50 := mustMarket(t, "KXRFQRAIN-41034N111422W-26DEC1407Z-3H-G50")
	if o := outcome(g50, []int{127, 0, 0}); o.Value != 50 || o.Yes {
		t.Errorf("12.7 mm vs > 0.50: %+v", o)
	}
	if o := outcome(g50, []int{128, 0, 0}); o.Value != 50 || o.Yes {
		t.Errorf("12.8 mm = 0.5039 in rounds to 0.50: %+v", o)
	}
	if o := outcome(g50, []int{130, 0, 0}); o.Value != 51 || !o.Yes {
		t.Errorf("13.0 mm = 0.5118 in rounds to 0.51: %+v", o)
	}
	l1 := mustMarket(t, "KXRFQRAIN-41034N111422W-26DEC1407Z-3H-L1")
	if o := outcome(l1, []int{1, 0, 0}); !o.Yes {
		t.Errorf("0.1 mm is below 0.01: %+v", o)
	}
	// Rain hours count an hour at >= 0.254 mm, unrounded: 0.2 mm doesn't.
	h := mustMarket(t, "KXRFQRAINHOURS-41034N111422W-26DEC1407Z-4H-G1")
	if o := outcome(h, []int{2, 3, 30, 0}); o.Value != 2 || !o.Yes {
		t.Errorf("rain hours: %+v", o)
	}
}

func TestMRMSCell(t *testing.T) {
	// 41.034N 111.422W: row covering (41.030, 41.040], col covering
	// [248.570, 248.580).
	c, ok := mrmsCell(41034, -111422)
	if !ok || c/7000 != 1396 || c%7000 != 1857 {
		t.Errorf("interior: row %d col %d ok %v", c/7000, c%7000, ok)
	}
	// On a boundary: 41.040N goes north (row 1395); 111.420W = 248.580E
	// goes east (col 1858).
	c, _ = mrmsCell(41040, -111420)
	if c/7000 != 1395 || c%7000 != 1858 {
		t.Errorf("boundary: row %d col %d", c/7000, c%7000)
	}
	if _, ok := mrmsCell(56000, -100000); ok {
		t.Error("north of the grid should be outside")
	}
}

func TestWindowPeriods(t *testing.T) {
	s := time.Date(2026, 12, 14, 7, 0, 0, 0, time.UTC)
	ps := windowPeriods(s, s.Add(24*time.Hour))
	want := []struct {
		end int // hour of Dec 14 (or 24+ for Dec 15)
		w   float64
	}{{12, 5.0 / 6}, {18, 1}, {24, 1}, {30, 1}, {36, 1.0 / 6}}
	if len(ps) != len(want) {
		t.Fatalf("periods %v", ps)
	}
	for i, w := range want {
		if !ps[i].end.Equal(time.Date(2026, 12, 14, 0, 0, 0, 0, time.UTC).Add(time.Duration(w.end)*time.Hour)) ||
			math.Abs(ps[i].weight-w.w) > 1e-9 {
			t.Errorf("period %d = %v %v, want end %d weight %v", i, ps[i].end, ps[i].weight, w.end, w.w)
		}
	}
	// An aligned 6-hour window is one whole period.
	a := time.Date(2026, 12, 14, 6, 0, 0, 0, time.UTC)
	if ps := windowPeriods(a, a.Add(6*time.Hour)); len(ps) != 1 || ps[0].weight != 1 {
		t.Errorf("aligned: %v", ps)
	}
}

func TestRainBand(t *testing.T) {
	lo, hi := rainBand(mustMarket(t, "KXRFQRAIN-41034N111422W-26DEC1407Z-3H-G0"))
	if math.Abs(lo-0.127) > 1e-9 || !math.IsInf(hi, 1) {
		t.Errorf("G0: [%v, %v)", lo, hi)
	}
	lo, hi = rainBand(mustMarket(t, "KXRFQRAIN-41034N111422W-26DEC1407Z-3H-B1_5"))
	if math.Abs(lo-0.127) > 1e-9 || math.Abs(hi-5.5*0.254) > 1e-9 {
		t.Errorf("B1_5: [%v, %v)", lo, hi)
	}
}

func TestQuantileCDF(t *testing.T) {
	q := make([]float64, 21)
	for k := range q {
		q[k] = math.Max(0, float64(k-10)) // 0 mm up to the 50th percentile
	}
	if p := quantileCDF(q, 0); p != 0.5 {
		t.Errorf("F(0) = %v, want 0.5 (the 0..50%% levels are all 0)", p)
	}
	if p := quantileCDF(q, 0.5); math.Abs(p-0.525) > 1e-9 {
		t.Errorf("F(0.5) = %v", p)
	}
	if p := quantileCDF(q, 10); p != 1 {
		t.Errorf("F(max) = %v", p)
	}
	if v := quantileAt(q, 0.525); math.Abs(v-0.5) > 1e-9 {
		t.Errorf("inverse: %v", v)
	}
}

func TestProbBounds(t *testing.T) {
	// Two periods, each dry with probability 0.5 and wet (1..10 mm)
	// otherwise. P(any rain) is 0.5 if they move together, 0.75 if
	// independent.
	q := make([]float64, 21)
	for k := range q {
		if k > 10 {
			q[k] = float64(k - 10)
		}
	}
	c, i := probBounds([][]float64{q, q}, []float64{1, 1}, 0.127, math.Inf(1))
	if math.Abs(c-0.5) > 0.01 {
		t.Errorf("comonotonic P(any) = %v, want ~0.49", c)
	}
	if math.Abs(i-0.75) > 0.015 {
		t.Errorf("independent P(any) = %v, want ~0.75", i)
	}
	// Bounds of a "less than" market add up with the "greater" one.
	c2, i2 := probBounds([][]float64{q, q}, []float64{1, 1}, math.Inf(-1), 0.127)
	if math.Abs(c+c2-1) > 1e-9 || math.Abs(i+i2-1) > 1e-9 {
		t.Errorf("complements: %v+%v, %v+%v", c, c2, i, i2)
	}
}

func TestPercentileRanges(t *testing.T) {
	idx := "1:0:d=2026121200:APCP:surface:24-30 hour acc fcst:prob >0.254:prob fcst 255/255\n"
	off := 100
	for _, p := range nbmLevels {
		idx += "x:" + itoa(off) + ":d=2026121200:APCP:surface:24-30 hour acc fcst:" + itoa(p) + "% level\n"
		off += 100
	}
	idx += "y:" + itoa(off) + ":d=2026121200:APCP:surface:24-30 hour acc fcst:\n"
	r, err := percentileRanges(idx, 30)
	if err != nil {
		t.Fatal(err)
	}
	if r[0] != [2]int64{100, 200} || r[20] != [2]int64{2100, 2200} {
		t.Errorf("ranges %v", r)
	}
	if _, err := percentileRanges(idx, 36); err == nil {
		t.Error("want an error for a period the file lacks")
	}
}

func itoa(i int) string { return strconv.Itoa(i) }
