package opens

import (
	"cmp"
	"context"
	"net/http"
	"path/filepath"
	"sync"
	"time"

	"github.com/lucasjohn05/pmde/internal/kalshi"
	"github.com/lucasjohn05/pmde/internal/metrics"
	"github.com/lucasjohn05/pmde/internal/storage"
)

// EventRecord is one line of events/<series>/<day>.jsonl: one book
// event of one market's open. Every line carries the market's identity,
// so a line stands on its own under grep or jq.
//
// Prices are basis points, sizes hundredths of a contract.
type EventRecord struct {
	Market string `json:"market"`
	Series string `json:"series"`
	Event  string `json:"event"`

	// The market's rung within its event: Kalshi's yes_sub_title and
	// strike fields, as given.
	Rung       string `json:"rung,omitempty"`
	StrikeType string `json:"strike_type,omitempty"`
	Floor      string `json:"floor,omitempty"`
	Cap        string `json:"cap,omitempty"`

	OpenMs int64 `json:"open_ms"` // the market's open_time, Unix ms

	Type   string `json:"type"`            // snapshot, delta or stale (kalshi.BookEvent)
	Seq    int64  `json:"seq,omitempty"`   // the message's seq
	TsMs   int64  `json:"ts_ms,omitempty"` // the venue's timestamp; snapshots have none
	RecvMs int64  `json:"recv_ms"`         // when this host read the message, Unix ms

	// A delta's level and signed change.
	Side  string `json:"side,omitempty"`
	Price *int   `json:"price,omitempty"`
	Delta *int64 `json:"delta,omitempty"`

	// A snapshot's whole book: [price, size] pairs, by price.
	Yes [][2]int64 `json:"yes,omitempty"`
	No  [][2]int64 `json:"no,omitempty"`

	// The best yes bid and ask after the event, each present only if
	// that side has resting size.
	Bid   *int   `json:"bid,omitempty"`
	BidSz *int64 `json:"bid_sz,omitempty"`
	Ask   *int   `json:"ask,omitempty"`
	AskSz *int64 `json:"ask_sz,omitempty"`

	// Stale is set when the book is untrusted after the event: what
	// broke it (seq_gap, dropped, invalid_update, reconnect), or
	// "unsynced" before the first snapshot. The capture has a hole from
	// here to the next snapshot.
	Stale string `json:"stale,omitempty"`
}

// CaptureRecord is one line of captures.jsonl, written when a capture
// ends.
type CaptureRecord struct {
	Market  string `json:"market"`
	Series  string `json:"series"`
	Event   string `json:"event"`
	OpenMs  int64  `json:"open_ms"`
	StartMs int64  `json:"start_ms"` // when the capture began connecting
	EndMs   int64  `json:"end_ms"`
	Events  int    `json:"events"`  // EventRecords written
	Resyncs int    `json:"resyncs"` // times a trusted book was lost

	// Rungs is how many markets shared the connection: the rungs of
	// the event that opened together.
	Rungs int `json:"rungs,omitempty"`

	// Complete is true if the book was synced before open_time and
	// never lost: the record holds every book event from the open on.
	Complete bool `json:"complete"`
}

func eventRecord(o Opening, ev kalshi.BookEvent) EventRecord {
	m := o.Market
	r := EventRecord{
		Market: m.Ticker, Series: o.Series, Event: m.Event,
		Rung: m.Rung, StrikeType: m.StrikeType, Floor: m.FloorStrike, Cap: m.CapStrike,
		OpenMs: m.Open.UnixMilli(),
		Type:   ev.Type, Seq: ev.Seq, TsMs: ev.VenueMs, RecvMs: ev.Recv.UnixMilli(),
	}
	switch ev.Type {
	case kalshi.EventDelta:
		r.Side, r.Price, r.Delta = ev.Side, &ev.PriceBps, &ev.DeltaCenti
	case kalshi.EventSnapshot:
		r.Yes, r.No = levelPairs(ev.Yes), levelPairs(ev.No)
	}
	if ev.HasBid {
		r.Bid, r.BidSz = &ev.BidBps, &ev.BidSize
	}
	if ev.HasAsk {
		r.Ask, r.AskSz = &ev.AskBps, &ev.AskSize
	}
	if ev.Stale {
		r.Stale = ev.StaleReason
		if r.Stale == "" {
			r.Stale = "unsynced"
		}
	}
	return r
}

func levelPairs(levels []kalshi.Level) [][2]int64 {
	if len(levels) == 0 {
		return nil
	}
	out := make([][2]int64, len(levels))
	for i, l := range levels {
		out[i] = [2]int64{int64(l.PriceBps), l.SizeCenti}
	}
	return out
}

const (
	// RecorderQueueSize is the capacity of the channel from the capture
	// book goroutines to the Recorder. As with the tick writer, the send
	// blocks when it's full.
	RecorderQueueSize = 4096

	recorderFlush = time.Second

	// recorderIdle is how long a file goes unwritten before it's closed.
	// Captures last about a minute, so files don't stay open all day.
	recorderIdle = 2 * time.Minute
)

// Recorder is the opens writer: capture book goroutines hand it
// EventRecords with Send, and Run, its one goroutine, appends them to
// events/<series>/<day>.jsonl, where day is the UTC day of the market's
// open_time (so one capture never spans two files), and, for session
// recordings handed over with SendSession, to sessions/<series>/<event>.jsonl.
// Files are flushed and fsynced every second, like the tick segments.
type Recorder struct {
	dir     string // <data-dir>/opens
	in      chan recorderItem
	metrics *metrics.Opens
	logf    func(format string, args ...any)

	files map[string]*recorderFile // by path
	bad   map[string]bool          // paths whose error has been logged
}

// recorderItem is a record and the file it goes to, relative to dir:
// the opens capture's events/<series>/<day>.jsonl, or a session's
// sessions/<series>/<event>.jsonl.
type recorderItem struct {
	sub, name string // the subdirectory (eventsDir, sessionsDir) and the file's base name
	rec       EventRecord
}

type recorderFile struct {
	a    *storage.Appender
	used time.Time
}

// NewRecorder returns a Recorder writing under dir. m and logf may be
// nil.
func NewRecorder(dir string, m *metrics.Opens, logf func(format string, args ...any)) *Recorder {
	return &Recorder{
		dir: dir, in: make(chan recorderItem, RecorderQueueSize), metrics: m, logf: logf,
		files: map[string]*recorderFile{}, bad: map[string]bool{},
	}
}

// Send hands rec to the Recorder, blocking while its queue is full
// (CLAUDE.md: stages downstream of the book block); it gives up only
// when ctx is cancelled. A blocked send holds up that capture's book
// goroutine, and if it lasts, the capture's reader drops and the
// capture records a resync. Time spent blocked is counted.
func (r *Recorder) Send(ctx context.Context, rec EventRecord) {
	day := time.UnixMilli(rec.OpenMs).UTC().Format("2006-01-02")
	r.send(ctx, recorderItem{sub: eventsDir, name: day, rec: rec})
}

// SendSession is Send for a session recording (Sessions): rec goes to
// sessions/<series>/<event>.jsonl, one file per event, so an event's
// whole trading day is in one file whatever the UTC day of each rung's
// open.
func (r *Recorder) SendSession(ctx context.Context, rec EventRecord) {
	name := rec.Event
	if name == "" {
		name = rec.Market
	}
	r.send(ctx, recorderItem{sub: sessionsDir, name: name, rec: rec})
}

func (r *Recorder) send(ctx context.Context, it recorderItem) {
	select {
	case r.in <- it:
		return
	default:
	}
	start := time.Now()
	select {
	case r.in <- it:
	case <-ctx.Done():
	}
	r.metrics.WriterBlocked(time.Since(start))
}

// Run writes records until ctx is cancelled, then writes what's still
// queued and closes every file.
func (r *Recorder) Run(ctx context.Context) {
	ticker := time.NewTicker(recorderFlush)
	defer ticker.Stop()
	for {
		select {
		case it := <-r.in:
			r.write(it)
		case now := <-ticker.C:
			r.flush(now)
		case <-ctx.Done():
			for drained := false; !drained; {
				select {
				case it := <-r.in:
					r.write(it)
				default:
					drained = true
				}
			}
			for path, f := range r.files {
				r.check(path, f.a.Close())
			}
			r.files = map[string]*recorderFile{}
			return
		}
	}
}

func (r *Recorder) write(it recorderItem) {
	rec := it.rec
	if !storage.SafeComponent(rec.Series) {
		r.check(rec.Series, errUnsafeSeries)
		return
	}
	if !storage.SafeComponent(it.name) {
		r.check(it.name, errUnsafeName)
		return
	}
	path := filepath.Join(r.dir, it.sub, rec.Series, it.name+".jsonl")
	f := r.files[path]
	if f == nil {
		a, cut, err := storage.OpenAppender(path)
		if !r.check(path, err) {
			return
		}
		if cut > 0 && r.logf != nil {
			r.logf("opens: %s ended in a partial line (%d bytes, from a crash); cut it off", path, cut)
		}
		f = &recorderFile{a: a}
		r.files[path] = f
	}
	f.used = time.Now()
	if r.check(path, f.a.Append(rec)) {
		r.metrics.Event()
	}
}

func (r *Recorder) flush(now time.Time) {
	for path, f := range r.files {
		r.check(path, f.a.Flush())
		if now.Sub(f.used) > recorderIdle {
			r.check(path, f.a.Close())
			delete(r.files, path)
		}
	}
}

// check logs err once per path until that path works again, and
// reports whether there was none.
func (r *Recorder) check(path string, err error) bool {
	if err == nil {
		delete(r.bad, path)
		return true
	}
	if !r.bad[path] && r.logf != nil {
		r.logf("opens: %s: %v", path, err)
	}
	r.bad[path] = true
	return false
}

type constError string

func (e constError) Error() string { return string(e) }

const (
	errUnsafeSeries = constError("not recording: the series ticker is not a safe directory name")
	errUnsafeName   = constError("not recording: the event ticker is not a safe file name")
)

// SkipRecord is one line of skips.jsonl: market opens scheduled but not
// captured, as opens_skipped_total counts them, kept so a summary can
// count them over a period across restarts.
type SkipRecord struct {
	T       int64  `json:"t"` // Unix ms
	Series  string `json:"series"`
	Event   string `json:"event,omitempty"` // "" for vanished markets, counted per series
	Markets int    `json:"markets"`
	Reason  string `json:"reason"` // a metrics.Skip constant
}

const skipsFile = "skips.jsonl"

// recordSkip appends a SkipRecord; an error is logged, not returned:
// the record is for summaries, and the counter has the skip already.
func recordSkip(dir string, now time.Time, series, event string, markets int, reason string, logf func(string, ...any)) {
	if dir == "" || markets <= 0 {
		return
	}
	rec := SkipRecord{T: now.UnixMilli(), Series: series, Event: event, Markets: markets, Reason: reason}
	if err := storage.AppendLine(filepath.Join(dir, skipsFile), rec); err != nil && logf != nil {
		logf("opens: %v", err)
	}
}

// captureTick is how often the Capturer checks the Schedule. It bounds
// how much of Lead can be lost before a capture starts connecting.
const captureTick = 250 * time.Millisecond

// Capturer records market opens, an event at a time. The rungs of an
// event that open together share one connection and one orderbook_delta
// subscription (kalshi.EventClient): it subscribes Lead before the
// first open_time, records every book event of every rung until the
// series' window (Cfg.WindowFor) after the last, and then closes the
// connection, which ends the subscription.
//
// Subscribing before the open works: Kalshi answers with an empty
// snapshot per market, and the first deltas are the opening orders.
// Reconnects and resyncs are the EventClient's. One seq runs across the
// rungs, so whatever breaks one book breaks them all: every rung gets a
// stale record marking the hole, and every rung is flagged incomplete.
//
// At most Cfg.MaxConcurrent captures, which is to say connections, run
// at once. An event past the cap is skipped whole and counted in
// opens_skipped_total (once per rung), never queued and never captured
// in part: a capture that starts late has missed what it was for, and
// half a ladder cannot be fitted.
type Capturer struct {
	URL    string                      // the websocket endpoint
	Header func() (http.Header, error) // auth headers for each dial

	Cfg      Config
	Schedule *Schedule
	Recorder *Recorder
	Dir      string // <data-dir>/opens
	Metrics  *metrics.Opens
	Logf     func(format string, args ...any)
	Now      func() time.Time // nil: time.Now

	// NewSeries says whether a series was detected as new, and NewQuotes
	// raises the alert for a new series' first qualifying quote. Either
	// nil turns the alert off.
	NewSeries func(series string) (NewSeriesRecord, bool)
	NewQuotes *NewSeriesQuotes

	// LateQuotes is handed each new-series event whose capture ended
	// without the series' first quote, for the Tracker's REST checks
	// after the window (Tracker.WatchLate). Nil: none.
	LateQuotes func(s NewSeriesRecord, event string, open time.Time)

	// tick is a test hook overriding captureTick. A capture starts at the
	// first tick within Lead of its open, so the time it has to sync
	// before the open is between Lead - tick and Lead: tests with a
	// Lead of a few hundred ms need a much shorter tick than 250 ms.
	tick time.Duration

	mu sync.Mutex // serializes appends to captures.jsonl
}

func (c *Capturer) now() time.Time {
	if c.Now != nil {
		return c.Now()
	}
	return time.Now()
}

func (c *Capturer) logf(format string, args ...any) {
	if c.Logf != nil {
		c.Logf(format, args...)
	}
}

// Run starts a capture for each event as it comes due, until ctx is
// cancelled; it returns once the captures in flight have ended.
func (c *Capturer) Run(ctx context.Context) {
	slots := make(chan struct{}, c.Cfg.MaxConcurrent)
	var wg sync.WaitGroup
	defer wg.Wait()
	ticker := time.NewTicker(cmp.Or(c.tick, captureTick))
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
		}
		due, late := c.Schedule.Due(c.now(), c.Cfg.Lead, c.Cfg.Window)
		for _, e := range late {
			c.Metrics.Skipped(metrics.SkipLate, len(e.Rungs))
			recordSkip(c.Dir, c.now(), e.Series, e.Event, len(e.Rungs), metrics.SkipLate, c.Logf)
			c.logf("opens: skipped %s (%d rung(s)): already past its open_time", e.Event, len(e.Rungs))
		}
		for _, e := range due {
			select {
			case slots <- struct{}{}:
				wg.Go(func() {
					defer func() { <-slots }()
					c.capture(ctx, e)
				})
			default:
				c.Metrics.Skipped(metrics.SkipConcurrency, len(e.Rungs))
				recordSkip(c.Dir, c.now(), e.Series, e.Event, len(e.Rungs), metrics.SkipConcurrency, c.Logf)
				c.logf("opens: skipped %s (%d rung(s)): %d captures already running (max_concurrent)",
					e.Event, len(e.Rungs), c.Cfg.MaxConcurrent)
			}
		}
	}
}

// rungState is the bookkeeping for one rung during a capture. Touched
// only from OnEvent, which the EventClient never calls concurrently,
// and read after Run returns.
type rungState struct {
	o                Opening
	rec              CaptureRecord
	trusted          bool
	syncedBeforeOpen bool
	book             *quoteBook // the full book, kept only while a new-series quote is watched for
	first            *RungQuote // a watched new series: this rung's first qualifying quote
}

// watchNewSeries applies rec to the rung's full book and, the first time
// the book is trusted and meets the quote rule, records the rung's first
// quote and offers it as the series' first (NewQuotes.Quoted, which
// takes only the first). It reports whether this call recorded the
// series' first quote.
func (c *Capturer) watchNewSeries(r *rungState, rec EventRecord, s NewSeriesRecord) (raised bool) {
	if r.book == nil {
		r.book = newQuoteBook()
	}
	r.book.apply(toBookEvent(rec))
	if rec.Stale != "" {
		return false
	}
	bid, ask, bidSz, askSz, ok := r.book.best(c.Cfg.Quote.MinSizeCenti)
	if !ok || !c.Cfg.Quote.Meets(bid, ask, bidSz, askSz) {
		return false
	}
	r.first = &RungQuote{Market: rec.Market, T: eventMs(rec), Bid: bid, Ask: ask, BidSz: bidSz, AskSz: askSz}
	r.book = nil // done with this rung
	return c.NewQuotes.Quoted(NewSeriesQuote{
		T: eventMs(rec), Series: s.Ticker, Title: s.Title, DetectedMs: s.T,
		Market: rec.Market, Event: rec.Event, OpenMs: rec.OpenMs, Bid: bid, Ask: ask, BidSz: bidSz, AskSz: askSz,
	}, c.now())
}

// capture records the open of one event on one connection.
func (c *Capturer) capture(ctx context.Context, e EventOpening) {
	c.Metrics.CaptureStarted(len(e.Rungs))
	defer c.Metrics.CaptureDone()

	start := c.now()
	rungs := make(map[string]*rungState, len(e.Rungs))
	tickers := make([]string, 0, len(e.Rungs))
	for _, o := range e.Rungs {
		tickers = append(tickers, o.Market.Ticker)
		rungs[o.Market.Ticker] = &rungState{o: o, rec: CaptureRecord{
			Market: o.Market.Ticker, Series: o.Series, Event: o.Market.Event,
			OpenMs: o.Market.Open.UnixMilli(), StartMs: start.UnixMilli(), Rungs: len(e.Rungs),
		}}
	}

	// A new series still waiting for its first quote is watched: each
	// rung's full book is kept and checked against the quote rule.
	var newSeries *NewSeriesRecord
	raised := false // this capture recorded the series' first quote
	if c.NewSeries != nil && c.NewQuotes != nil {
		if rec, ok := c.NewSeries(e.Series); ok && c.NewQuotes.Want(e.Series) {
			newSeries = &rec
		}
	}

	cctx, cancel := context.WithTimeout(ctx, e.Last().Add(c.Cfg.WindowFor(e.Series)).Sub(start))
	defer cancel()
	client := &kalshi.EventClient{
		URL:     c.URL,
		Tickers: tickers,
		Header:  c.Header,
		Logf:    func(format string, args ...any) { c.logf("["+e.Event+"] "+format, args...) },
		OnEvent: func(ev kalshi.BookEvent) {
			r := rungs[ev.Market]
			if r == nil {
				return // not a rung of this capture; the feed has rejected it
			}
			if ev.Stale && r.trusted {
				r.rec.Resyncs++
				c.Metrics.Resync(ev.StaleReason)
			}
			r.trusted = !ev.Stale
			if r.trusted && ev.Recv.UnixMilli() <= r.rec.OpenMs {
				r.syncedBeforeOpen = true
			}
			r.rec.Events++
			rec := eventRecord(r.o, ev)
			// Once a rung of a new series is quoted, the event's other
			// rungs are still watched to the end of the capture, for the
			// opening's shape (NewSeriesOpening).
			if newSeries != nil && r.first == nil && c.watchNewSeries(r, rec, *newSeries) {
				raised = true
			}
			// ctx, not cctx: the events of the last instant of the
			// window are still wanted.
			c.Recorder.Send(ctx, rec)
		},
	}
	client.Run(cctx)

	end := c.now().UnixMilli()
	incomplete := 0
	c.mu.Lock()
	for _, t := range tickers {
		r := rungs[t]
		r.rec.EndMs = end
		r.rec.Complete = r.syncedBeforeOpen && r.rec.Resyncs == 0
		if !r.rec.Complete {
			incomplete++
		}
		if err := storage.AppendLine(filepath.Join(c.Dir, capturesFile), r.rec); err != nil {
			c.logf("opens: %v", err)
		}
	}
	c.mu.Unlock()
	if incomplete > 0 {
		c.logf("opens: %s: %d of %d rung(s) captured incompletely (book not synced before the open, or lost during the window)",
			e.Event, incomplete, len(e.Rungs))
	}
	if newSeries != nil && !raised && c.LateQuotes != nil && c.NewQuotes.Want(newSeries.Ticker) {
		c.LateQuotes(*newSeries, e.Event, e.First())
	}
	if raised {
		var qs []RungQuote
		for _, t := range tickers {
			if q := rungs[t].first; q != nil {
				qs = append(qs, *q)
			}
		}
		o := AssessOpening(newSeries.Ticker, e.Event, len(tickers), qs, end)
		if err := storage.AppendLine(filepath.Join(c.Dir, newOpeningsFile), o); err != nil {
			c.logf("opens: %v", err)
		}
		c.logf("opens: new series %s opening: %d of %d rung(s) quoted, mechanical %s", o.Series, o.Quoted, o.Rungs, o.Mechanical)
	}
}
