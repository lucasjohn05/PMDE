package opens

import (
	"testing"
	"unsafe"
)

func TestToBookEvent(t *testing.T) {
	snap := toBookEvent(EventRecord{Market: "M", Series: "S", Type: "snapshot", RecvMs: 5, Yes: [][2]int64{{4000, 100}},
		Bid: intp(4000), BidSz: int64p(100)})
	if snap.kind != kindSnapshot || snap.ms != 5 || snap.snap == nil || len(snap.snap.yes) != 1 ||
		snap.bid != 4000 || snap.bidSz != 100 || snap.ask != noSide || snap.stale != fresh {
		t.Errorf("snapshot: %+v", snap)
	}
	d := toBookEvent(EventRecord{Type: "delta", TsMs: 7, RecvMs: 9, Side: "no", Price: intp(5200), Delta: int64p(-300)})
	if d.kind != kindDelta || d.ms != 7 || !d.onNo || !d.hasDelta || d.price != 5200 || d.delta != -300 || d.snap != nil {
		t.Errorf("delta: %+v", d)
	}
	if e := toBookEvent(EventRecord{Type: "delta", Side: "yes", Price: intp(5200)}); e.hasDelta {
		t.Error("a delta without a size is not applied")
	}
	for stale, want := range map[string]staleness{"": fresh, "unsynced": unsynced, "seq_gap": broken, "reconnect": broken} {
		if got := toBookEvent(EventRecord{Type: "stale", Stale: stale}).stale; got != want {
			t.Errorf("Stale %q: %v, want %v", stale, got, want)
		}
	}
	// The point of the type: a busy series-day is a million of them.
	if n := unsafe.Sizeof(bookEvent{}); n > 64 {
		t.Errorf("bookEvent is %d bytes; keep it at 64 or less", n)
	}
}
