package opens

import (
	"cmp"
	"context"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"sync"
	"time"

	"github.com/lucasjohn05/pmde/internal/kalshi"
	"github.com/lucasjohn05/pmde/internal/metrics"
	"github.com/lucasjohn05/pmde/internal/storage"
)

// File and directory names under the opens directory.
const (
	seriesDir      = "series"
	newSeriesFile  = "new_series.jsonl"
	eventsMetaFile = "events.jsonl"
	eventsDir      = "events"
	capturesFile   = "captures.jsonl"
	sessionsDir    = "sessions"
	sessionsFile   = "sessions.jsonl"
	backfillFile   = "backfill.jsonl"
)

// seriesOverlap is how far before the last series poll an incremental
// poll's min_updated_ts reaches, so a series updated while the last
// poll was in flight (or sitting in Kalshi's response cache) isn't
// missed.
const seriesOverlap = 10 * time.Minute

// emptyRecheck: a new series whose last market poll found no unopened
// markets ranks last under the max_new_series cap (Watched), until this
// long after that poll; then it is unchecked again and gets a slot when
// one is free, so a series that lists new events later is seen.
const emptyRecheck = time.Hour

// NewSeriesRecord is one line of new_series.jsonl: a series that was in
// no earlier snapshot.
type NewSeriesRecord struct {
	T         int64  `json:"t"` // when it was first seen, Unix ms
	Ticker    string `json:"ticker"`
	Title     string `json:"title"`
	Category  string `json:"category"`
	Frequency string `json:"frequency"`

	SettlementSources []kalshi.SettlementSource `json:"settlement_sources,omitempty"`
}

// Discovery polls Kalshi's REST API for series, markets and events, and
// keeps the Schedule of markets about to open in the watched series:
// the config's allowlist plus, if enabled, recently detected series.
//
// It persists a snapshot of the whole series list once per UTC day and
// logs every series that was not in an earlier snapshot. One goroutine
// (Run) owns it; the Schedule is what it shares.
type Discovery struct {
	REST     *kalshi.REST
	Dir      string // <data-dir>/opens
	Cfg      Config
	Schedule *Schedule
	Metrics  *metrics.Opens
	Logf     func(format string, args ...any)
	Now      func() time.Time // nil: time.Now

	// EventsPerDay ranks new series under the max_new_series cap
	// (Watched): the Tracker's profile. Nil, or ok false: the series'
	// frequency label.
	EventsPerDay func(series string) (perDay float64, ok bool)

	mu sync.Mutex // guards newSeries, newInfo and unopened, which other goroutines read

	known      map[string]bool            // every series ticker seen so far
	baseline   bool                       // a snapshot exists, so an unknown series is a new one
	newSeries  map[string]time.Time       // newly detected series -> first seen; guarded by mu
	newInfo    map[string]NewSeriesRecord // the same series' records; guarded by mu
	snapDay    string                     // UTC day of the last snapshot written
	lastSeries time.Time                  // start of the last successful series poll
	watched    map[string]bool            // as of the last market poll
	events     map[string]bool            // event tickers already written to events.jsonl
	unopened   map[string]unopenedCount   // new series -> its last market poll; guarded by mu
}

// unopenedCount is what a market poll found for a series.
type unopenedCount struct {
	n  int // unopened markets
	at time.Time
}

func (d *Discovery) now() time.Time {
	if d.Now != nil {
		return d.Now()
	}
	return time.Now()
}

func (d *Discovery) logf(format string, args ...any) {
	if d.Logf != nil {
		d.Logf(format, args...)
	}
}

// Load restores what earlier runs learned: the latest series snapshot
// and the new-series log. Call it once before polling.
func (d *Discovery) Load() error {
	d.mu.Lock()
	defer d.mu.Unlock()
	d.known, d.newSeries, d.newInfo = map[string]bool{}, map[string]time.Time{}, map[string]NewSeriesRecord{}
	d.watched, d.events, d.unopened = map[string]bool{}, map[string]bool{}, map[string]unopenedCount{}

	latest, day, err := LatestSnapshot(d.Dir)
	if err != nil {
		return err
	}
	if latest != "" {
		snap, err := storage.ReadJSONL[kalshi.Series](latest)
		if err != nil {
			return fmt.Errorf("opens: %w", err)
		}
		for _, s := range snap {
			d.known[s.Ticker] = true
		}
		d.baseline = true
		d.snapDay = day
	}
	recs, err := storage.ReadJSONL[NewSeriesRecord](filepath.Join(d.Dir, newSeriesFile))
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		return fmt.Errorf("opens: %w", err)
	}
	for _, r := range recs {
		d.known[r.Ticker] = true
		d.newSeries[r.Ticker] = time.UnixMilli(r.T)
		d.newInfo[r.Ticker] = r
	}
	evs, err := storage.ReadJSONL[kalshi.Event](filepath.Join(d.Dir, eventsMetaFile))
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		return fmt.Errorf("opens: %w", err)
	}
	for _, e := range evs {
		d.events[e.Ticker] = true
	}
	return nil
}

// Run polls until ctx is cancelled: everything once at the start, then
// the series list every SeriesPoll and the watched series' unopened
// markets every MarketPoll. A failed poll is logged and counted, and
// tried again at the next interval; the REST client has already retried
// with backoff by then.
func (d *Discovery) Run(ctx context.Context) {
	d.poll(ctx, true)
	markets := time.NewTicker(d.Cfg.MarketPoll)
	defer markets.Stop()
	series := time.NewTicker(d.Cfg.SeriesPoll)
	defer series.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-series.C:
			d.poll(ctx, true)
		case <-markets.C:
			d.poll(ctx, false)
		}
	}
}

func (d *Discovery) poll(ctx context.Context, series bool) {
	if series {
		if err := d.PollSeries(ctx); err != nil && ctx.Err() == nil {
			d.Metrics.PollError("series")
			d.logf("opens: series poll: %v", err)
		}
	}
	if err := d.PollMarkets(ctx); err != nil && ctx.Err() == nil {
		d.logf("opens: market poll: %v", err)
	}
}

// PollSeries fetches the series list and records what is new. The first
// poll of each UTC day fetches the whole list and writes it as that
// day's snapshot, as does the first poll after a restart; later polls
// that day ask only for series updated since the last poll.
//
// The very first snapshot is the baseline: with nothing to compare
// against, none of its series counts as new.
func (d *Discovery) PollSeries(ctx context.Context) error {
	start := d.now()
	day := start.UTC().Format("2006-01-02")
	// Also full on the first poll after a restart: there is no last
	// poll to be incremental from. It rewrites today's snapshot.
	full := day != d.snapDay || d.lastSeries.IsZero()
	var since time.Time
	if !full {
		since = d.lastSeries.Add(-seriesOverlap)
	}
	list, err := d.REST.SeriesList(ctx, since)
	if err != nil {
		return err
	}
	if full {
		if len(list) == 0 {
			return errors.New("the series list came back empty; not writing a snapshot")
		}
		slices.SortFunc(list, func(a, b kalshi.Series) int { return cmp.Compare(a.Ticker, b.Ticker) })
		if err := storage.WriteJSONL(filepath.Join(d.Dir, seriesDir, day+".jsonl"), list); err != nil {
			return err
		}
		d.snapDay = day
		d.logf("opens: wrote the %s series snapshot (%d series)", day, len(list))
	}
	for _, s := range list {
		if s.Ticker == "" || d.known[s.Ticker] {
			continue
		}
		d.known[s.Ticker] = true
		if !d.baseline {
			continue
		}
		rec := NewSeriesRecord{T: start.UnixMilli(), Ticker: s.Ticker, Title: s.Title, Category: s.Category, Frequency: s.Frequency,
			SettlementSources: s.SettlementSources}
		if err := storage.AppendLine(filepath.Join(d.Dir, newSeriesFile), rec); err != nil {
			return err
		}
		d.mu.Lock()
		d.newSeries[s.Ticker], d.newInfo[s.Ticker] = start, rec
		d.mu.Unlock()
		d.Metrics.NewSeries()
		d.logf("opens: new series %s (%s; %s, %s)", s.Ticker, s.Title, s.Category, s.Frequency)
	}
	d.baseline = true
	d.lastSeries = start
	return nil
}

// NewSeries returns the record of a series detected as new, whenever
// that was; ok is false for a series that was never new. Safe to call
// from any goroutine.
func (d *Discovery) NewSeries(ticker string) (rec NewSeriesRecord, ok bool) {
	d.mu.Lock()
	defer d.mu.Unlock()
	rec, ok = d.newInfo[ticker]
	return rec, ok
}

// RecentNewSeries is every series detected as new within NewSeriesFor
// of now, most recent first. Safe to call from any goroutine.
func (d *Discovery) RecentNewSeries() []NewSeriesRecord {
	now := d.now()
	d.mu.Lock()
	defer d.mu.Unlock()
	var out []NewSeriesRecord
	for _, r := range d.newInfo {
		if now.Sub(time.UnixMilli(r.T)) <= d.Cfg.NewSeriesFor {
			out = append(out, r)
		}
	}
	slices.SortFunc(out, func(a, b NewSeriesRecord) int {
		if c := cmp.Compare(b.T, a.T); c != 0 {
			return c
		}
		return cmp.Compare(a.Ticker, b.Ticker)
	})
	return out
}

// Watched is the series whose opens are captured: the allowlist, plus
// (with IncludeNewSeries) up to MaxNewSeries of the series detected
// within NewSeriesFor. Sorted.
//
// Under the cap, new series are ranked by what they are likely to give,
// not by age alone (decided 2026-12-09, after the 12-05 restart detected
// 166 series at once and the cap kept the first 100 by ticker, most with
// no markets or already open):
//
//  1. markets still to open (the last market poll found some), then
//     unchecked (never polled, or found empty over emptyRecheck ago),
//     then found empty;
//  2. more events a day first (EventsPerDay, else the frequency label);
//  3. more recently detected first;
//  4. ticker.
//
// Unchecked series take the slots the empty ones leave, so a batch is
// sorted out within a few market polls.
func (d *Discovery) Watched() []string {
	set := map[string]bool{}
	for _, s := range d.Cfg.Series {
		set[s] = true
	}
	if d.Cfg.IncludeNewSeries {
		now := d.now()
		type cand struct {
			ticker string
			at     time.Time
			class  int // 0 has unopened markets, 1 unchecked, 2 empty
			perDay float64
		}
		var cands []cand
		d.mu.Lock()
		for ticker, at := range d.newSeries {
			// A new series' ticker becomes a directory name; one that
			// isn't safe as one is not captured.
			if now.Sub(at) > d.Cfg.NewSeriesFor || set[ticker] || !storage.SafeComponent(ticker) {
				continue
			}
			c := cand{ticker: ticker, at: at, class: 1}
			if u, ok := d.unopened[ticker]; ok {
				switch {
				case u.n > 0:
					c.class = 0
				case now.Sub(u.at) < emptyRecheck:
					c.class = 2
				}
			}
			c.perDay = frequencyPerDay(d.newInfo[ticker].Frequency)
			cands = append(cands, c)
		}
		d.mu.Unlock()
		if d.EventsPerDay != nil {
			for i := range cands {
				if v, ok := d.EventsPerDay(cands[i].ticker); ok {
					cands[i].perDay = v
				}
			}
		}
		slices.SortFunc(cands, func(a, b cand) int {
			return cmp.Or(cmp.Compare(a.class, b.class), cmp.Compare(b.perDay, a.perDay),
				b.at.Compare(a.at), cmp.Compare(a.ticker, b.ticker))
		})
		for _, c := range cands[:min(len(cands), d.Cfg.MaxNewSeries)] {
			set[c.ticker] = true
		}
	}
	out := make([]string, 0, len(set))
	for s := range set {
		out = append(out, s)
	}
	slices.Sort(out)
	return out
}

// PollMarkets fetches the unopened markets of every watched series and
// updates the Schedule. It keeps going past a series that fails, and
// returns the errors joined.
func (d *Discovery) PollMarkets(ctx context.Context) error {
	watched := d.Watched()
	now := map[string]bool{}
	for _, s := range watched {
		now[s] = true
	}
	for s := range d.watched {
		if !now[s] {
			d.Schedule.Drop(s) // aged out of the new-series window
		}
	}
	d.watched = now
	d.Metrics.SetWatched(len(watched))

	var errs []error
	var newEvents []string
	for _, series := range watched {
		if ctx.Err() != nil {
			return ctx.Err()
		}
		markets, err := d.REST.Markets(ctx, kalshi.MarketsQuery{Series: series, Status: "unopened"})
		if err != nil {
			// Not applied: a partial list would make the rest of the
			// series' markets look like they had vanished.
			d.Metrics.PollError("markets")
			errs = append(errs, fmt.Errorf("%s: %w", series, err))
			continue
		}
		d.mu.Lock()
		if _, isNew := d.newSeries[series]; isNew {
			d.unopened[series] = unopenedCount{n: len(markets), at: d.now()}
		}
		d.mu.Unlock()
		added, vanished := d.Schedule.Update(series, markets)
		if vanished > 0 {
			d.Metrics.Skipped(metrics.SkipVanished, vanished)
			recordSkip(d.Dir, d.now(), series, "", vanished, metrics.SkipVanished, d.Logf)
			d.logf("opens: %s: %d scheduled market(s) left the unopened list before their open_time", series, vanished)
		}
		if added > 0 {
			d.logf("opens: %s: scheduled %d market(s)", series, added)
		}
		for _, m := range markets {
			if m.Event != "" && !d.events[m.Event] {
				d.events[m.Event] = true
				newEvents = append(newEvents, m.Event)
			}
		}
	}
	d.Metrics.SetScheduled(d.Schedule.Len())
	if err := d.recordEvents(ctx, newEvents); err != nil {
		d.Metrics.PollError("events")
		errs = append(errs, err)
	}
	return errors.Join(errs...)
}

// recordEvents fetches the events the newly scheduled markets belong to
// and appends them to events.jsonl: their titles, and whether their
// markets are mutually exclusive. Captures don't depend on it, so on
// failure the events are forgotten and fetched again with the next
// market of theirs that shows up.
func (d *Discovery) recordEvents(ctx context.Context, tickers []string) error {
	if len(tickers) == 0 {
		return nil
	}
	slices.Sort(tickers)
	events, err := d.REST.Events(ctx, tickers)
	if err == nil {
		var a *storage.Appender
		if a, _, err = storage.OpenAppender(filepath.Join(d.Dir, eventsMetaFile)); err == nil {
			for _, e := range events {
				if aerr := a.Append(e); aerr != nil {
					err = aerr
					break
				}
			}
			if cerr := a.Close(); err == nil {
				err = cerr
			}
		}
	}
	if err != nil {
		for _, t := range tickers {
			delete(d.events, t)
		}
		return fmt.Errorf("events: %w", err)
	}
	return nil
}

func sortOpenings(os []Opening) {
	slices.SortFunc(os, func(a, b Opening) int {
		if c := a.Market.Open.Compare(b.Market.Open); c != 0 {
			return c
		}
		return cmp.Compare(a.Market.Ticker, b.Market.Ticker)
	})
}
