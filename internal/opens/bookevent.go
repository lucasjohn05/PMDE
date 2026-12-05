package opens

// bookEvent is the part of a captured EventRecord that the opening-quote
// rules read: when it happened, what kind it was, and its change to the
// book. The backfill holds a whole series-day of them at once, and a busy
// one is over a million records (KXTEMPLAXHS on 2026-11-25: 1.2 million,
// 410 MB of JSON). As EventRecords, with seven strings and six pointers
// each, that day took more than the backfill's 550 MB and it was
// OOM-killed (2026-12-05). A bookEvent is about 64 bytes.
type bookEvent struct {
	ms           int64         // eventMs: the venue's time, else ours
	delta        int64         // a delta's signed change, hundredths of a contract
	bidSz, askSz int64         // best bid and ask sizes after the event
	snap         *bookSnapshot // a snapshot's whole book; nil for any other kind
	price        int32         // a delta's price, bps
	bid, ask     int32         // best bid and ask after the event; noSide if that side is empty
	kind         eventKind
	stale        staleness
	onNo         bool // a delta on the no side
	hasDelta     bool // a delta with both price and size
}

type bookSnapshot struct{ yes, no [][2]int64 }

type eventKind uint8

const (
	kindOther eventKind = iota // "stale", or anything unknown
	kindSnapshot
	kindDelta
)

type staleness uint8

const (
	fresh    staleness = iota
	unsynced           // Stale "unsynced": before the first snapshot
	broken             // any other Stale: a hole in the capture
)

// noSide marks an empty side in bookEvent.bid and .ask.
const noSide = -1

func toBookEvent(r EventRecord) bookEvent {
	e := bookEvent{ms: eventMs(r), bid: noSide, ask: noSide, onNo: r.Side == "no"}
	switch r.Type {
	case "snapshot":
		e.kind = kindSnapshot
		e.snap = &bookSnapshot{yes: r.Yes, no: r.No}
	case "delta":
		e.kind = kindDelta
	}
	switch r.Stale {
	case "":
	case "unsynced":
		e.stale = unsynced
	default:
		e.stale = broken
	}
	if r.Price != nil && r.Delta != nil {
		e.price, e.delta, e.hasDelta = int32(*r.Price), *r.Delta, true
	}
	if r.Bid != nil {
		e.bid = int32(*r.Bid)
	}
	if r.Ask != nil {
		e.ask = int32(*r.Ask)
	}
	if r.BidSz != nil {
		e.bidSz = *r.BidSz
	}
	if r.AskSz != nil {
		e.askSz = *r.AskSz
	}
	return e
}

// bookEvents converts records, in order.
func bookEvents(rs []EventRecord) []bookEvent {
	out := make([]bookEvent, len(rs))
	for i, r := range rs {
		out[i] = toBookEvent(r)
	}
	return out
}
