package opens

import (
	"cmp"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"time"

	"github.com/lucasjohn05/pmde/internal/storage"
)

// pairWindowMs is how close in time a bid and an ask added to one
// market's book must be to count as one two-sided placement. In the
// captures of 2026-11-13/14 most such pairs were under 50ms apart; past
// 250ms they thin out into unrelated orders.
const pairWindowMs = 250

// Quoter is one cluster of two-sided placements: every placement with
// the same bid size, ask size and width, which repeats across markets or
// days. Kalshi gives no account IDs, so this is a guess at one quoter:
// see docs/open-scanner.md, "Quoters".
type Quoter struct {
	BidSz, AskSz int64 // hundredths of a contract, as placed
	SpreadBps    int

	Placements int
	Markets    int
	Days       int // UTC days of the markets' opens

	// Volume is the size placed, bid plus ask, over all its placements
	// (hundredths of a contract); Share its share of the series' total.
	Volume int64
	Share  float64

	// DelayMs is the median time from open_time to the placement.
	DelayMs float64
}

// Quoters is one series' quoter estimate from its captured books.
type Quoters struct {
	Markets    int   // markets with captured book events read
	Placements int   // two-sided placements meeting the quote rule
	Volume     int64 // their size, bid plus ask, hundredths of a contract

	// Quoters are the clusters that repeat (across at least two
	// markets or two days), largest volume first. OneOffs are the
	// placements whose size and width never repeat, with their share of
	// Volume: unattributed.
	Quoters     []Quoter
	OneOffs     int
	OneOffShare float64
}

// Count is the number of quoters, the repeating clusters.
func (q Quoters) Count() int { return len(q.Quoters) }

// TopShare is the largest quoter's share of the series' quoted volume,
// one-offs included in the total; 0 with none.
func (q Quoters) TopShare() float64 {
	if len(q.Quoters) == 0 {
		return 0
	}
	return q.Quoters[0].Share
}

// placement is one two-sided placement.
type placement struct {
	bidSz, askSz int64
	spread       int
	market       string
	day          int64
	delayMs      int64
}

// quoteEvent is the part of an EventRecord that placements reads. The
// weekly report loads a week of every captured series (millions of
// records for the busiest), so it keeps only this, and only for the
// records that matter: a size added, or a hole.
type quoteEvent struct {
	market string
	seq    int64
	openMs int64
	ms     int64 // the venue's time, or the receive time without one
	price  int   // the yes price the size was added at, bps
	size   int64
	no     bool // added on the no side
	hole   bool // a stale marker other than the pre-open "unsynced"
}

// quoteEventOf reduces r to what placements reads; ok is false for a
// record placements would skip.
func quoteEventOf(r EventRecord) (e quoteEvent, ok bool) {
	e = quoteEvent{market: r.Market, seq: r.Seq, openMs: r.OpenMs}
	if r.Stale != "" && r.Stale != "unsynced" {
		e.hole = true
		return e, true
	}
	if r.Type != "delta" || r.Price == nil || r.Delta == nil || *r.Delta <= 0 {
		return e, false
	}
	e.ms = r.TsMs
	if e.ms == 0 {
		e.ms = r.RecvMs
	}
	e.price, e.size, e.no = *r.Price, *r.Delta, r.Side == "no"
	if e.no {
		e.price = 10000 - *r.Price
	}
	return e, true
}

func quoteEvents(recs []EventRecord) []quoteEvent {
	var out []quoteEvent
	for _, r := range recs {
		if e, ok := quoteEventOf(r); ok {
			out = append(out, e)
		}
	}
	return out
}

// placements finds a market's two-sided placements in its book events
// (seq order): a size added at a yes price and one added at a no price
// within pairWindowMs, the bid below the ask. A record with a hole (a
// stale marker other than the pre-open "unsynced") ends the market: a
// book with a missing delta is not read past it.
func placements(events []quoteEvent, rule QuoteRule) []placement {
	type add struct {
		ms    int64
		price int // the yes bid or the yes ask, bps
		size  int64
	}
	var out []placement
	pending := map[bool][]add{} // no side? -> unpaired adds, oldest first
	for _, r := range events {
		if r.hole {
			break
		}
		ms := r.ms
		a := add{ms: ms, price: r.price, size: r.size}
		other := !r.no
		// Drop what has aged out, then pair with the newest opposite add.
		for _, s := range []bool{false, true} {
			pending[s] = slices.DeleteFunc(pending[s], func(p add) bool { return ms-p.ms > pairWindowMs })
		}
		paired := false
		if opp := pending[other]; len(opp) > 0 {
			p := opp[len(opp)-1]
			bid, ask := a, p
			if r.no {
				bid, ask = p, a
			}
			if bid.price < ask.price {
				pending[other] = opp[:len(opp)-1]
				paired = true
				pl := placement{bidSz: bid.size, askSz: ask.size, spread: ask.price - bid.price,
					market: r.market, day: utcDay(r.openMs), delayMs: max(bid.ms, ask.ms) - r.openMs}
				if rule.MeetsSpread(bid.price, ask.price) && bid.size >= rule.MinSizeCenti && ask.size >= rule.MinSizeCenti {
					out = append(out, pl)
				}
			}
		}
		if !paired {
			pending[r.no] = append(pending[r.no], a)
		}
	}
	return out
}

// clusterQuoters groups placements into quoters.
func clusterQuoters(ps []placement, markets int) Quoters {
	q := Quoters{Markets: markets, Placements: len(ps)}
	type key struct {
		bid, ask int64
		spread   int
	}
	groups := map[key][]placement{}
	for _, p := range ps {
		k := key{p.bidSz, p.askSz, p.spread}
		groups[k] = append(groups[k], p)
		q.Volume += p.bidSz + p.askSz
	}
	var oneOff int64
	for k, g := range groups {
		ms, days := map[string]bool{}, map[int64]bool{}
		var vol int64
		var delays []float64
		for _, p := range g {
			ms[p.market], days[p.day] = true, true
			vol += p.bidSz + p.askSz
			delays = append(delays, float64(p.delayMs))
		}
		if len(ms) < 2 && len(days) < 2 {
			q.OneOffs += len(g)
			oneOff += vol
			continue
		}
		q.Quoters = append(q.Quoters, Quoter{BidSz: k.bid, AskSz: k.ask, SpreadBps: k.spread,
			Placements: len(g), Markets: len(ms), Days: len(days), Volume: vol, DelayMs: median(delays)})
	}
	if q.Volume > 0 {
		q.OneOffShare = float64(oneOff) / float64(q.Volume)
		for i := range q.Quoters {
			q.Quoters[i].Share = float64(q.Quoters[i].Volume) / float64(q.Volume)
		}
	}
	slices.SortFunc(q.Quoters, func(a, b Quoter) int {
		return cmp.Or(cmp.Compare(b.Volume, a.Volume), cmp.Compare(a.BidSz, b.BidSz), cmp.Compare(a.AskSz, b.AskSz), cmp.Compare(a.SpreadBps, b.SpreadBps))
	})
	return q
}

// LoadQuoters estimates every captured series' quoters from the book
// events of the markets that opened in [from, to], under the quote rule.
func LoadQuoters(dir string, from, to time.Time, rule QuoteRule) (map[string]Quoters, error) {
	if rule == (QuoteRule{}) {
		rule = DefaultQuoteRule()
	}
	seriesDirs, err := os.ReadDir(filepath.Join(dir, eventsDir))
	if os.IsNotExist(err) {
		return map[string]Quoters{}, nil
	}
	if err != nil {
		return nil, err
	}
	// Event files are by the UTC day a record was received: from the day
	// before from (subscriptions start before the open) to the day after
	// to (a long capture window can run past midnight).
	lo := from.UTC().Add(-24 * time.Hour).Format("2006-01-02")
	hi := to.UTC().Add(24 * time.Hour).Format("2006-01-02")
	out := map[string]Quoters{}
	for _, sd := range seriesDirs {
		if !sd.IsDir() {
			continue
		}
		files, err := storage.ListSegments(filepath.Join(dir, eventsDir, sd.Name()), ".jsonl")
		if err != nil {
			return nil, err
		}
		byMarket := map[string][]quoteEvent{} // every market in the period, even with no events kept
		for _, name := range files {
			day := strings.TrimSuffix(name, ".jsonl")
			if day < lo || day > hi {
				continue
			}
			err := storage.ScanJSONL(filepath.Join(dir, eventsDir, sd.Name(), name), func(r EventRecord) error {
				if r.OpenMs < from.UnixMilli() || r.OpenMs > to.UnixMilli() {
					return nil
				}
				evs, seen := byMarket[r.Market]
				if !seen {
					byMarket[r.Market] = nil
				}
				if e, ok := quoteEventOf(r); ok {
					if seen && len(evs) > 0 {
						e.market = evs[0].market // one copy of the name per market
					}
					byMarket[r.Market] = append(evs, e)
				}
				return nil
			})
			if err != nil {
				return nil, err
			}
		}
		if len(byMarket) == 0 {
			continue
		}
		var ps []placement
		for _, recs := range byMarket {
			slices.SortStableFunc(recs, func(a, b quoteEvent) int { return cmp.Compare(a.seq, b.seq) })
			ps = append(ps, placements(recs, rule)...)
		}
		out[sd.Name()] = clusterQuoters(ps, len(byMarket))
	}
	return out, nil
}
