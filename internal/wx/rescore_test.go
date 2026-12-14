package wx

import (
	"math"
	"testing"
)

func TestSettleBand(t *testing.T) {
	mk := func(tk string) Market {
		m, err := ParseTicker(tk)
		if err != nil {
			t.Fatal(err)
		}
		return m
	}
	// "> 0.00 in": MRMS total 0.1 mm rounds to 0.00 in, 0.2 mm to 0.01 in.
	lo, hi := settleBand(mk("KXRFQRAIN-41034N111422W-26DEC1407Z-24H-G0"))
	if math.Abs(lo-0.15) > 1e-9 || !math.IsInf(hi, 1) {
		t.Errorf("G0: [%v, %v), want [0.15, +Inf)", lo, hi)
	}
	// "< 0.01 in" is the complement.
	lo, hi = settleBand(mk("KXRFQRAIN-41034N111422W-26DEC1407Z-24H-L1"))
	if !math.IsInf(lo, -1) || math.Abs(hi-0.15) > 1e-9 {
		t.Errorf("L1: [%v, %v), want (-Inf, 0.15)", lo, hi)
	}
	// "> 0.01 in": 0.4 mm = 0.0157 in -> 0.02; 0.3 mm = 0.0118 -> 0.01.
	lo, _ = settleBand(mk("KXRFQRAIN-41034N111422W-26DEC1407Z-24H-G1"))
	if math.Abs(lo-0.35) > 1e-9 {
		t.Errorf("G1 lo %v, want 0.35", lo)
	}
	if ok, rain := anyRain(mk("KXRFQRAINHOURS-41034N111422W-26DEC1407Z-24H-L1")); !ok || rain {
		t.Errorf("hours L1: ok %v rain %v", ok, rain)
	}
	if ok, _ := anyRain(mk("KXRFQRAIN-41034N111422W-26DEC1407Z-24H-G2")); ok {
		t.Error("G2 is not an any-rain market")
	}
}

func TestNeighbourhood(t *testing.T) {
	n, ok := neighbourhood(NBMConusGrid, 40.133, -88.245, 10)
	if !ok {
		t.Fatal("outside")
	}
	c, _ := NBMConusGrid.index(40.133, -88.245)
	// 2.54 km spacing: radius 10 km holds about pi*(10/2.54)^2 ~ 49 points.
	if len(n.cells) < 40 || len(n.cells) > 60 {
		t.Errorf("%d cells within 10 km", len(n.cells))
	}
	found := false
	for i, x := range n.cells {
		if x == c && n.dist[i] == 0 {
			found = true
		}
	}
	if !found {
		t.Error("centre missing")
	}
}

func TestUnscan(t *testing.T) {
	g := lambert{nx: 3, ny: 3, scanMode: 0x50}
	v := []float32{1, 2, 3, 6, 5, 4, 7, 8, 9}
	g.unscan(v)
	for i, x := range v {
		if x != float32(i+1) || g.scanMode != 0x40 {
			t.Fatalf("unscan: %v mode %#x", v, g.scanMode)
		}
	}
}
