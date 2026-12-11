package opens

import (
	"cmp"
	"context"
	"net/http"
	"path/filepath"
	"slices"
	"sync"
	"time"

	"github.com/lucasjohn05/pmde/internal/kalshi"
	"github.com/lucasjohn05/pmde/internal/storage"
)

const (
	// sessionGrace is how long a session keeps recording past the
	// latest close_time of its markets: the last instant's events, and
	// a close a few seconds late.
	sessionGrace = 30 * time.Second

	// sessionMax caps one session recording, for a market whose
	// close_time is far off (a week, as with bucket markets that close
	// early when the outcome is known): it is recorded for a day, then
	// picked up again by the next poll while it is still open.
	sessionMax = 24 * time.Hour

	// maxSessionRecordings caps session connections at once. A ladder
	// series has one event trading at a time, plus a connection per
	// batch of rungs added during the day; a gas bucket series has up to
	// four (Friday opens Saturday's to Monday's events while Thursday's
	// is still recorded). This keeps a config mistake from holding the
	// account's connections. A group past the cap is started by a later
	// poll, once a slot frees. Counted in the account's connection
	// budget (ConnectionBudget).
	maxSessionRecordings = 32
)

// Sessions records the whole trading session of the markets of some
// series (Config.Sessions): every book event from open to close, to
// sessions/<series>/<event>.jsonl, in the open capture's EventRecord
// shape. It is for strategy research on a market's whole day, which
// the open capture, a minute or so after each open, does not cover.
//
// It works from the markets' state, not from a schedule: every Poll it
// lists each series' open markets, and its unopened ones opening within
// two Polls, and starts recording what is not already being recorded.
// So a restart in the middle of the day resumes recording (from a fresh
// snapshot, flagged incomplete in sessions.jsonl), and rungs added
// during the day are picked up as they are listed. The rungs of an
// event first seen together share one connection; rungs seen later get
// their own.
//
// Each recording runs until the latest close_time of its markets plus
// sessionGrace, or until Kalshi has closed every one of its markets,
// whichever is first: a bucket event that is decided early (the gas
// state events, a week's close_time, finalized hours in) ends at the
// first poll that finds it closed, instead of holding its connection
// to sessionMax. Recovery is the EventClient's: a seq gap, a dropped
// message or a lost connection gives every rung a stale record and a
// fresh snapshot after the reconnect, so a book is never read across a
// hole.
type Sessions struct {
	REST   *kalshi.REST
	URL    string                      // the websocket endpoint
	Header func() (http.Header, error) // auth headers for each dial

	Series   []string
	Poll     time.Duration
	Recorder *Recorder
	Dir      string // <data-dir>/opens
	Logf     func(format string, args ...any)
	Now      func() time.Time // nil: time.Now

	grace time.Duration // test hook; overrides sessionGrace

	mu     sync.Mutex
	active map[string]bool      // market tickers being recorded
	runs   map[*sessionRun]bool // recordings running
	wg     sync.WaitGroup
}

// sessionRun is a recording in flight, and how to end it early.
type sessionRun struct {
	g      sessionGroup
	cancel context.CancelFunc
}

func (s *Sessions) now() time.Time {
	if s.Now != nil {
		return s.Now()
	}
	return time.Now()
}

func (s *Sessions) logf(format string, args ...any) {
	if s.Logf != nil {
		s.Logf(format, args...)
	}
}

// Run polls and records until ctx is cancelled; it returns once the
// recordings in flight have ended.
func (s *Sessions) Run(ctx context.Context) {
	defer s.wg.Wait()
	t := time.NewTicker(s.Poll)
	defer t.Stop()
	for {
		s.PollOnce(ctx)
		select {
		case <-ctx.Done():
			return
		case <-t.C:
		}
	}
}

// PollOnce lists the markets of every session series and starts a
// recording for each group of markets not already being recorded.
func (s *Sessions) PollOnce(ctx context.Context) {
	now := s.now()
	for _, series := range s.Series {
		var markets []kalshi.Market
		failed := false
		for _, status := range []string{"open", "unopened"} {
			ms, err := s.REST.Markets(ctx, kalshi.MarketsQuery{Series: series, Status: status})
			if err != nil {
				if ctx.Err() == nil {
					s.logf("sessions: %s: listing %s markets: %v", series, status, err)
				}
				failed = true
				break
			}
			markets = append(markets, ms...)
		}
		if failed {
			continue
		}
		s.endClosed(ctx, series, markets, now)
		s.mu.Lock()
		groups := sessionGroups(series, markets, s.active, now, 2*s.Poll, cmp.Or(s.grace, sessionGrace))
		s.mu.Unlock()
		for _, g := range groups {
			s.start(ctx, g)
		}
	}
}

// endClosed ends the recordings of series that Kalshi closed before
// their close_time. A recording none of whose markets is in listed (the
// series' open and unopened markets, just fetched) is checked market by
// market; it is ended only if Kalshi returns every one of its markets
// and every one is closed (closed, determined, finalized, ...), so a
// listing that came back short ends nothing. A recording past its
// latest close_time is left to its deadline.
func (s *Sessions) endClosed(ctx context.Context, series string, listed []kalshi.Market, now time.Time) {
	in := make(map[string]bool, len(listed))
	for _, m := range listed {
		in[m.Ticker] = true
	}
	var gone []*sessionRun
	s.mu.Lock()
	for r := range s.runs {
		if r.g.Series != series || !now.Before(r.g.Close()) {
			continue
		}
		if !slices.ContainsFunc(r.g.Markets, func(m kalshi.Market) bool { return in[m.Ticker] }) {
			gone = append(gone, r)
		}
	}
	s.mu.Unlock()
	slices.SortFunc(gone, func(a, b *sessionRun) int { return cmp.Compare(a.g.Event, b.g.Event) })
	for _, r := range gone {
		tickers := make([]string, 0, len(r.g.Markets))
		for _, m := range r.g.Markets {
			tickers = append(tickers, m.Ticker)
		}
		ms, err := s.REST.Markets(ctx, kalshi.MarketsQuery{Tickers: tickers})
		if err != nil {
			if ctx.Err() == nil {
				s.logf("sessions: %s: checking its markets' status: %v", r.g.Event, err)
			}
			continue
		}
		status := map[string]string{}
		for _, m := range ms {
			if marketClosed(m, now) {
				status[m.Ticker] = m.Status
			}
		}
		closed := true
		for _, t := range tickers {
			if _, ok := status[t]; !ok {
				closed = false
				break
			}
		}
		if closed {
			s.logf("sessions: %s closed by Kalshi (%s) before its close_time %s: ending its recording",
				r.g.Event, status[tickers[0]], r.g.Close().UTC().Format(time.RFC3339))
			r.cancel()
		}
	}
}

// sessionGroup is the markets of one event that one recording covers.
type sessionGroup struct {
	Series  string
	Event   string
	Markets []kalshi.Market // by ticker
	Until   time.Time       // when the recording stops
}

// Close is the latest close_time of g's markets.
func (g sessionGroup) Close() time.Time {
	var c time.Time
	for _, m := range g.Markets {
		if m.Close.After(c) {
			c = m.Close
		}
	}
	return c
}

// sessionGroups picks the markets to start recording at now: those of
// markets that are open, or unopened with an open_time within ahead,
// that are not in active and have not passed their close_time. They are
// grouped by event, each group recorded until its latest close_time
// plus grace, at most sessionMax from now. Groups come back by
// event ticker.
func sessionGroups(series string, markets []kalshi.Market, active map[string]bool, now time.Time, ahead, grace time.Duration) []sessionGroup {
	byEvent := map[string][]kalshi.Market{}
	seen := map[string]bool{}
	for _, m := range markets {
		switch {
		case active[m.Ticker], seen[m.Ticker]:
			continue
		case m.Close.IsZero() || !now.Before(m.Close):
			continue // closed, or no close_time to stop at
		case m.Open.Sub(now) > ahead:
			continue // opens later: a later poll takes it
		}
		seen[m.Ticker] = true
		ev := cmp.Or(m.Event, m.Ticker)
		byEvent[ev] = append(byEvent[ev], m)
	}
	out := make([]sessionGroup, 0, len(byEvent))
	for ev, ms := range byEvent {
		slices.SortFunc(ms, func(a, b kalshi.Market) int { return cmp.Compare(a.Ticker, b.Ticker) })
		var until time.Time
		for _, m := range ms {
			if m.Close.After(until) {
				until = m.Close
			}
		}
		until = until.Add(grace)
		if limit := now.Add(sessionMax); until.After(limit) {
			until = limit
		}
		out = append(out, sessionGroup{Series: series, Event: ev, Markets: ms, Until: until})
	}
	slices.SortFunc(out, func(a, b sessionGroup) int { return cmp.Compare(a.Event, b.Event) })
	return out
}

// start begins recording g, unless maxSessionRecordings are running.
func (s *Sessions) start(ctx context.Context, g sessionGroup) {
	s.mu.Lock()
	if s.active == nil {
		s.active, s.runs = map[string]bool{}, map[*sessionRun]bool{}
	}
	if len(s.runs) >= maxSessionRecordings {
		s.mu.Unlock()
		s.logf("sessions: %s (%d market(s)) not started: %d recordings running; retrying next poll",
			g.Event, len(g.Markets), maxSessionRecordings)
		return
	}
	rctx, cancel := context.WithCancel(ctx)
	run := &sessionRun{g: g, cancel: cancel}
	s.runs[run] = true
	for _, m := range g.Markets {
		s.active[m.Ticker] = true
	}
	s.mu.Unlock()
	s.logf("sessions: recording %s (%d market(s)) until %s", g.Event, len(g.Markets), g.Until.UTC().Format(time.RFC3339))
	s.wg.Go(func() {
		defer func() {
			cancel()
			s.mu.Lock()
			delete(s.runs, run)
			for _, m := range g.Markets {
				delete(s.active, m.Ticker)
			}
			s.mu.Unlock()
		}()
		s.record(ctx, rctx, g)
	})
}

// record runs one session recording: one connection, one subscription
// naming every market of g, until g.Until or until run (ctx's child) is
// cancelled. It ends with a line per market in sessions.jsonl.
func (s *Sessions) record(ctx, run context.Context, g sessionGroup) {
	start := s.now()
	type state struct {
		o                Opening
		rec              CaptureRecord
		trusted          bool
		syncedBeforeOpen bool
	}
	rungs := make(map[string]*state, len(g.Markets))
	tickers := make([]string, 0, len(g.Markets))
	for _, m := range g.Markets {
		tickers = append(tickers, m.Ticker)
		rungs[m.Ticker] = &state{o: Opening{Market: m, Series: g.Series}, rec: CaptureRecord{
			Market: m.Ticker, Series: g.Series, Event: m.Event,
			OpenMs: m.Open.UnixMilli(), StartMs: start.UnixMilli(), Rungs: len(g.Markets),
		}}
	}
	rctx, cancel := context.WithDeadline(run, g.Until)
	defer cancel()
	client := &kalshi.EventClient{
		URL:     s.URL,
		Tickers: tickers,
		Header:  s.Header,
		Logf:    func(format string, args ...any) { s.logf("[session "+g.Event+"] "+format, args...) },
		OnEvent: func(ev kalshi.BookEvent) {
			r := rungs[ev.Market]
			if r == nil {
				return
			}
			if ev.Stale && r.trusted {
				r.rec.Resyncs++
			}
			r.trusted = !ev.Stale
			if r.trusted && ev.Recv.UnixMilli() <= r.rec.OpenMs {
				r.syncedBeforeOpen = true
			}
			r.rec.Events++
			s.Recorder.SendSession(ctx, eventRecord(r.o, ev))
		},
	}
	client.Run(rctx)

	end := s.now().UnixMilli()
	lost := 0
	for _, t := range tickers {
		r := rungs[t]
		r.rec.EndMs = end
		r.rec.Complete = r.syncedBeforeOpen && r.rec.Resyncs == 0
		if r.rec.Resyncs > 0 {
			lost++
		}
		if err := storage.AppendLine(filepath.Join(s.Dir, sessionsFile), r.rec); err != nil {
			s.logf("sessions: %v", err)
		}
	}
	s.logf("sessions: %s ended: %d market(s), %d with resyncs", g.Event, len(tickers), lost)
}
