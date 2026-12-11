package opens

import (
	"cmp"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"math"
	"net/url"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"sync"
	"time"

	"github.com/lucasjohn05/pmde/internal/kalshi"
	"github.com/lucasjohn05/pmde/internal/metrics"
	"github.com/lucasjohn05/pmde/internal/storage"
)

// What the scanner learns about each new series besides its first
// quote (docs/open-scanner.md, "New series: profile, opening, follow-ups
// and the digest"). Files under the opens directory, all append-only;
// the last line per series (and offset) is current.
const (
	newProfilesFile  = "new_series_profiles.jsonl"
	newOpeningsFile  = "new_series_openings.jsonl"
	newFollowUpsFile = "new_series_followups.jsonl"
	lateChecksFile   = "late_checks.json" // pending late-quote checks, rewritten on each change
	digestDir        = "digest"
)

const (
	// SingleAlertEventsPerDay: a new series listing at least this many
	// events a day keeps the single (per-series) alert; every other
	// quoted series is only in the daily digest.
	SingleAlertEventsPerDay = 10

	// DigestHourUTC is when the daily digest is written. It covers the
	// series first quoted in the 24 hours ending digestLag before then,
	// so each has its +1h follow-up.
	DigestHourUTC = 14
	digestLag     = time.Hour

	// digestShown is how long the digest stays exposed as a metric, for
	// the email rule to fire on.
	digestShown = 3 * time.Hour

	// trackerTick is how often the Tracker looks for work.
	trackerTick = 30 * time.Second

	// followUpGiveUp: a follow-up not taken within this of its due time
	// (the scanner was down) is recorded as missed, not taken late.
	followUpGiveUp = 6 * time.Hour

	// Mechanical-opening thresholds: at least this share of the quoted
	// rungs with equal sizes on both sides, and at the event's most
	// common spread; all first quotes within mechanicalSpanMs.
	mechanicalShare  = 0.8
	mechanicalSpanMs = 1000
)

// FollowUpOffsets are when, after a new series' first quote, its event's
// books are looked at again.
var FollowUpOffsets = []struct {
	Name string
	D    time.Duration
}{{"5m", 5 * time.Minute}, {"1h", time.Hour}, {"24h", 24 * time.Hour}}

// LateQuoteChecks are when, after a new-series event's open, the
// Tracker looks at its top of book again if the capture window (60 s by
// default) ended without the series' first quote: some makers quote
// minutes in (the hourly temperature series: a median of 7-8 minutes in
// Nov-Dec 2026). One REST call per event per check; the first that
// meets the quote rule is recorded as the series' first quote, late.
// Pending checks are saved to late_checks.json and read back by Load,
// so a restart keeps them; one whose last check fell due over
// followUpGiveUp before the restart is dropped.
var LateQuoteChecks = []struct {
	Name string
	D    time.Duration
}{{"5m", 5 * time.Minute}, {"15m", 15 * time.Minute}, {"1h", time.Hour}}

// lateCheck is one event waiting for its late-quote checks.
type lateCheck struct {
	s     NewSeriesRecord
	event string
	open  time.Time
	next  int // index into LateQuoteChecks; guarded by Tracker.mu
}

// lateCheckFile is one entry of late_checks.json.
type lateCheckFile struct {
	Series NewSeriesRecord `json:"series"`
	Event  string          `json:"event"`
	OpenMs int64           `json:"open_ms"`
	Next   int             `json:"next"`
}

// saveLateLocked rewrites late_checks.json from t.late. t.mu is held.
// A failed write is logged: the checks still run, but a restart before
// the next good write loses the latest change.
func (t *Tracker) saveLateLocked() {
	out := make([]lateCheckFile, 0, len(t.late))
	for _, c := range t.late {
		out = append(out, lateCheckFile{Series: c.s, Event: c.event, OpenMs: c.open.UnixMilli(), Next: c.next})
	}
	slices.SortFunc(out, func(a, b lateCheckFile) int { return cmp.Compare(a.Event, b.Event) })
	b, err := json.Marshal(out)
	if err == nil {
		err = writeFileAtomic(filepath.Join(t.Dir, lateChecksFile), b)
	}
	if err != nil {
		t.logf("opens: saving late-quote checks: %v", err)
	}
}

// loadLateLocked reads late_checks.json back. t.mu is held.
func (t *Tracker) loadLateLocked(now time.Time) error {
	t.late = map[string]*lateCheck{}
	b, err := os.ReadFile(filepath.Join(t.Dir, lateChecksFile))
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	var in []lateCheckFile
	if err := json.Unmarshal(b, &in); err != nil {
		return fmt.Errorf("%s: %w", lateChecksFile, err)
	}
	dropped := 0
	for _, f := range in {
		open := time.UnixMilli(f.OpenMs)
		last := open.Add(LateQuoteChecks[len(LateQuoteChecks)-1].D)
		if f.Next < 0 || f.Next >= len(LateQuoteChecks) || now.Sub(last) > followUpGiveUp {
			dropped++
			continue
		}
		t.late[f.Event] = &lateCheck{s: f.Series, event: f.Event, open: open, next: f.Next}
	}
	if len(in) > 0 {
		t.logf("opens: %d pending late-quote check(s) restored, %d too old dropped", len(t.late), dropped)
	}
	if dropped > 0 {
		t.saveLateLocked()
	}
	return nil
}

// paidSourceHosts are settlement-source hosts whose data is not free to
// read. A guess, kept short: a source on another host with a URL counts
// as public.
var paidSourceHosts = []string{"bloomberg.com", "refinitiv.com", "lseg.com", "spglobal.com", "opisnet.com",
	"opis.com", "argusmedia.com", "factset.com", "wsj.com", "ft.com"}

// --- the opening's shape -----------------------------------------------

// RungQuote is one rung's first qualifying quote in a capture.
type RungQuote struct {
	Market string `json:"market"`
	T      int64  `json:"t"` // Unix ms
	Bid    int    `json:"bid"`
	Ask    int    `json:"ask"`
	BidSz  int64  `json:"bid_sz"`
	AskSz  int64  `json:"ask_sz"`
}

// NewSeriesOpening is one line of new_series_openings.jsonl: the shape
// of the opening in which a new series was first quoted, from every
// rung's first qualifying quote in that capture.
type NewSeriesOpening struct {
	T          int64       `json:"t"` // when the capture ended
	Series     string      `json:"series"`
	Event      string      `json:"event"`
	Rungs      int         `json:"rungs"`  // in the capture
	Quoted     int         `json:"quoted"` // rungs with a qualifying quote
	Quotes     []RungQuote `json:"quotes"`
	EqualSizes float64     `json:"equal_sizes"` // share of quoted rungs with bid size == ask size
	SameSpread float64     `json:"same_spread"` // share at the most common spread
	Spread     int         `json:"spread"`      // that spread, bps
	PostSpanMs int64       `json:"post_span_ms"`
	// Mechanical is "yes" when at least two rungs are quoted and all three
	// signs hold (equal sizes, one spread, posted within a second), "no"
	// when not, and "n/a" with a single quoted rung.
	Mechanical string `json:"mechanical"`
}

// AssessOpening judges whether the first quotes qs of an event look
// posted by a program.
func AssessOpening(series, event string, rungs int, qs []RungQuote, t int64) NewSeriesOpening {
	o := NewSeriesOpening{T: t, Series: series, Event: event, Rungs: rungs, Quoted: len(qs), Quotes: qs, Mechanical: "n/a"}
	if len(qs) == 0 {
		return o
	}
	equal, spreads := 0, map[int]int{}
	lo, hi := qs[0].T, qs[0].T
	for _, q := range qs {
		if q.BidSz == q.AskSz {
			equal++
		}
		spreads[q.Ask-q.Bid]++
		lo, hi = min(lo, q.T), max(hi, q.T)
	}
	best := 0
	for sp, n := range spreads {
		if n > best || (n == best && sp < o.Spread) {
			o.Spread, best = sp, n
		}
	}
	n := float64(len(qs))
	o.EqualSizes, o.SameSpread, o.PostSpanMs = float64(equal)/n, float64(best)/n, hi-lo
	if len(qs) >= 2 {
		o.Mechanical = "no"
		if o.EqualSizes >= mechanicalShare && o.SameSpread >= mechanicalShare && o.PostSpanMs <= mechanicalSpanMs {
			o.Mechanical = "yes"
		}
	}
	return o
}

// --- the profile -----------------------------------------------------------

// NewSeriesProfile is one line of new_series_profiles.jsonl: what a new
// series' listing says about it, from its open and unopened markets.
type NewSeriesProfile struct {
	T         int64  `json:"t"`
	Series    string `json:"series"`
	Title     string `json:"title"`
	Frequency string `json:"frequency"` // Kalshi's label
	Why       string `json:"why"`       // detected, followup-5m, followup-24h

	Events     int `json:"events"`      // events listed (open or unopened)
	CloseTimes int `json:"close_times"` // distinct event close times among them

	// EventsPerDay is from the listing when it holds at least two close
	// times (events per close time, over the median gap between close
	// times), else from Frequency; From says which ("listing",
	// "frequency", or "" when neither tells).
	EventsPerDay  float64 `json:"events_per_day"`
	EventsPerWeek float64 `json:"events_per_week"`
	From          string  `json:"from"`

	StrikesPerEvent float64 `json:"strikes_per_event"` // median markets per event
	MaxStrikes      int     `json:"max_strikes"`

	Sources []kalshi.SettlementSource `json:"sources,omitempty"`
	Rules   string                    `json:"rules,omitempty"` // rules_primary of one market
	// PublicSource is "yes" if a settlement source has a URL off
	// kalshi.com and off paidSourceHosts, "no" if the sources have only
	// those, "unknown" if none is listed.
	PublicSource string `json:"public_source"`
}

// frequencyPerDay is the events a day Kalshi's frequency label implies,
// or 0 if it says nothing usable (one_off, custom).
func frequencyPerDay(f string) float64 {
	switch f {
	case "fifteen_min":
		return 96
	case "hourly":
		return 24
	case "daily":
		return 1
	case "weekly":
		return 1.0 / 7
	case "monthly":
		return 12.0 / 365
	case "quarterly":
		return 4.0 / 365
	case "annual":
		return 1.0 / 365
	}
	return 0
}

// Profile builds a series' profile from its listed markets.
func Profile(s NewSeriesRecord, markets []kalshi.Market, t time.Time, why string) NewSeriesProfile {
	p := NewSeriesProfile{T: t.UnixMilli(), Series: s.Ticker, Title: s.Title, Frequency: s.Frequency, Why: why,
		Sources: s.SettlementSources, PublicSource: publicSource(s.SettlementSources)}
	byEvent := map[string][]kalshi.Market{}
	for _, m := range markets {
		byEvent[cmp.Or(m.Event, m.Ticker)] = append(byEvent[cmp.Or(m.Event, m.Ticker)], m)
		if p.Rules == "" {
			p.Rules = m.Rules
		}
	}
	p.Events = len(byEvent)
	var strikes []float64
	closes := map[int64]int{}
	for _, ms := range byEvent {
		strikes = append(strikes, float64(len(ms)))
		p.MaxStrikes = max(p.MaxStrikes, len(ms))
		var c time.Time
		for _, m := range ms {
			if m.Close.After(c) {
				c = m.Close
			}
		}
		if !c.IsZero() {
			closes[c.UnixMilli()]++
		}
	}
	p.StrikesPerEvent = median(strikes)
	p.CloseTimes = len(closes)
	if len(closes) >= 2 {
		ts := make([]int64, 0, len(closes))
		for c := range closes {
			ts = append(ts, c)
		}
		slices.Sort(ts)
		var gaps []float64
		for i := 1; i < len(ts); i++ {
			gaps = append(gaps, float64(ts[i]-ts[i-1])/float64(24*time.Hour/time.Millisecond))
		}
		if g := median(gaps); g > 0 {
			p.EventsPerDay = float64(p.Events) / float64(len(closes)) / g
			p.From = "listing"
		}
	}
	if p.From == "" {
		if f := frequencyPerDay(s.Frequency); f > 0 {
			p.EventsPerDay, p.From = f, "frequency"
		}
	}
	p.EventsPerWeek = p.EventsPerDay * 7
	return p
}

func publicSource(ss []kalshi.SettlementSource) string {
	if len(ss) == 0 {
		return "unknown"
	}
	for _, s := range ss {
		u, err := url.Parse(strings.TrimSpace(s.URL))
		if err != nil || u.Host == "" {
			continue
		}
		host := strings.ToLower(strings.TrimPrefix(u.Hostname(), "www."))
		if host == "kalshi.com" || strings.HasSuffix(host, ".kalshi.com") {
			continue
		}
		paid := false
		for _, h := range paidSourceHosts {
			if host == h || strings.HasSuffix(host, "."+h) {
				paid = true
			}
		}
		if !paid {
			return "yes"
		}
	}
	return "no"
}

// --- follow-ups --------------------------------------------------------------

// NewSeriesFollowUp is one line of new_series_followups.jsonl: the books
// of a new series' first-quoted event at an offset after its first
// quote, from Kalshi's market listing (top of book only).
type NewSeriesFollowUp struct {
	T      int64  `json:"t"` // when it was taken (or found missed)
	Series string `json:"series"`
	Event  string `json:"event"`
	Market string `json:"market"` // the first-quoted market
	Offset string `json:"offset"` // 5m, 1h, 24h
	DueMs  int64  `json:"due_ms"`
	Missed bool   `json:"missed,omitempty"` // not taken within followUpGiveUp of due

	// The first-quoted market: best yes bid and ask (0 if none), sizes in
	// hundredths, and the spread (-1 unless both sides are there).
	Bid    int   `json:"bid"`
	Ask    int   `json:"ask"`
	BidSz  int64 `json:"bid_sz"`
	AskSz  int64 `json:"ask_sz"`
	Spread int   `json:"spread"`

	// The event's markets: how many, how many two-sided, and the median
	// spread of those (-1 if none).
	Markets      int `json:"markets"`
	TwoSided     int `json:"two_sided"`
	MedianSpread int `json:"median_spread"`

	// Closed: the first-quoted market had closed when this was taken
	// (Kalshi then shows bid 0, ask $1, no size). At the weather-class
	// alert's +15m the series' event open at that moment is read as well
	// (user, 2026-12-10): OpenEvent ("" if none), when it opened, its
	// markets, how many are two-sided and their median spread (0 if
	// none).
	Closed           bool   `json:"closed,omitempty"`
	OpenEvent        string `json:"open_event,omitempty"`
	OpenEventOpenMs  int64  `json:"open_event_open_ms,omitempty"`
	OpenMarkets      int    `json:"open_markets,omitempty"`
	OpenTwoSided     int    `json:"open_two_sided,omitempty"`
	OpenMedianSpread int    `json:"open_median_spread,omitempty"`
}

// marketClosed reports whether m no longer trades at t.
func marketClosed(m kalshi.Market, t time.Time) bool {
	switch m.Status {
	case "closed", "determined", "disputed", "amended", "finalized", "settled":
		return true
	}
	return !m.Close.IsZero() && !m.Close.After(t)
}

// ReadOpenEvent fills f's Open* fields from ms, a series' markets: the
// open event closing soonest at t.
func ReadOpenEvent(f *NewSeriesFollowUp, ms []kalshi.Market, t time.Time) {
	byEvent := map[string][]kalshi.Market{}
	var next time.Time
	for _, m := range ms {
		if marketClosed(m, t) || m.Open.After(t) || m.Event == f.Event {
			continue
		}
		byEvent[m.Event] = append(byEvent[m.Event], m)
		if f.OpenEvent == "" || m.Close.Before(next) || (m.Close.Equal(next) && m.Event < f.OpenEvent) {
			f.OpenEvent, next = m.Event, m.Close
		}
	}
	var spreads []float64
	for _, m := range byEvent[f.OpenEvent] {
		if ms := m.Open.UnixMilli(); f.OpenEventOpenMs == 0 || ms < f.OpenEventOpenMs {
			f.OpenEventOpenMs = ms
		}
		f.OpenMarkets++
		if m.YesBid > 0 && m.YesAsk > 0 && m.YesBid < m.YesAsk {
			f.OpenTwoSided++
			spreads = append(spreads, float64(m.YesAsk-m.YesBid))
		}
	}
	if len(spreads) > 0 {
		f.OpenMedianSpread = int(math.Round(median(spreads)))
	}
}

// FollowUp summarizes an event's markets for the follow-up of q.
func FollowUp(q NewSeriesQuote, event, offset string, due time.Time, ms []kalshi.Market, t time.Time) NewSeriesFollowUp {
	f := NewSeriesFollowUp{T: t.UnixMilli(), Series: q.Series, Event: event, Market: q.Market, Offset: offset,
		DueMs: due.UnixMilli(), Spread: -1, MedianSpread: -1, Markets: len(ms)}
	var spreads []float64
	for _, m := range ms {
		two := m.YesBid > 0 && m.YesAsk > 0 && m.YesBid < m.YesAsk
		if two {
			f.TwoSided++
			spreads = append(spreads, float64(m.YesAsk-m.YesBid))
		}
		if m.Ticker == q.Market {
			f.Closed = marketClosed(m, t)
			f.Bid, f.Ask, f.BidSz, f.AskSz = m.YesBid, m.YesAsk, m.YesBidSz, m.YesAskSz
			if two {
				f.Spread = m.YesAsk - m.YesBid
			}
		}
	}
	if len(spreads) > 0 {
		f.MedianSpread = int(math.Round(median(spreads)))
	}
	return f
}

// --- the digest -------------------------------------------------------------

// DigestRow is one series of a digest, with what it is ranked on.
type DigestRow struct {
	Quote      NewSeriesQuote
	Profile    *NewSeriesProfile
	Opening    *NewSeriesOpening
	FollowUps  map[string]NewSeriesFollowUp // by offset
	WideAt1h   bool                         // the first-quoted market's spread at +1h is over the quote rule's, or one-sided
	Mechanical string
}

// eventsTier buckets events a day for the ranking: 4 for 10 or more, 3
// for 1 to 10, 2 for weekly to daily, 1 for less, 0 unknown.
func eventsTier(p *NewSeriesProfile) int {
	if p == nil || p.From == "" {
		return 0
	}
	switch e := p.EventsPerDay; {
	case e >= SingleAlertEventsPerDay:
		return 4
	case e >= 1:
		return 3
	case e >= 1.0/7:
		return 2
	default:
		return 1
	}
}

// RankDigest orders rows: events a day (by tier) first, then a spread
// still wide an hour after the first quote, then a mechanical opening,
// then a public settlement source, then events a day exactly, then the
// series ticker.
func RankDigest(rows []DigestRow) {
	b := func(x bool) int {
		if x {
			return 1
		}
		return 0
	}
	epd := func(r DigestRow) float64 {
		if r.Profile == nil {
			return 0
		}
		return r.Profile.EventsPerDay
	}
	public := func(r DigestRow) bool { return r.Profile != nil && r.Profile.PublicSource == "yes" }
	slices.SortStableFunc(rows, func(x, y DigestRow) int {
		return cmp.Or(
			cmp.Compare(eventsTier(y.Profile), eventsTier(x.Profile)),
			cmp.Compare(b(y.WideAt1h), b(x.WideAt1h)),
			cmp.Compare(b(y.Mechanical == "yes"), b(x.Mechanical == "yes")),
			cmp.Compare(b(public(y)), b(public(x))),
			cmp.Compare(epd(y), epd(x)),
			cmp.Compare(x.Quote.Series, y.Quote.Series),
		)
	})
}

// --- the Tracker --------------------------------------------------------------

// Tracker profiles every new series, takes the follow-ups of each new
// series' first quote, and writes the daily digest. One goroutine (Run);
// it reads the files the Discovery and the capture write, so it needs
// nothing from them but RecentNewSeries.
type Tracker struct {
	REST      *kalshi.REST
	Dir       string // <data-dir>/opens
	Cfg       Config
	Metrics   *metrics.Opens
	Logf      func(format string, args ...any)
	Now       func() time.Time // nil: time.Now
	Recent    func() []NewSeriesRecord
	NewQuotes *NewSeriesQuotes // promoted when a profile shows enough events a day

	mu        sync.Mutex
	loaded    bool
	started   time.Time                   // Load: follow-ups missed before this are not recorded
	profiles  map[string]NewSeriesProfile // latest per series
	followUps map[string]bool             // series|offset done
	shownAt   time.Time                   // when the exposed digest was written

	late map[string]*lateCheck // event -> pending late-quote checks

	// The weather-class alert's inputs and what it fired for.
	quotes  map[string]NewSeriesQuote    // first quote per series, as of the last Step
	at15m   map[string]NewSeriesFollowUp // +15m follow-up per series
	weather map[string]WeatherClass      // series the alert fired for

	snapDay string                               // the series snapshot sources was read from
	sources map[string][]kalshi.SettlementSource // by series, from that snapshot
}

func (t *Tracker) now() time.Time {
	if t.Now != nil {
		return t.Now()
	}
	return time.Now()
}

func (t *Tracker) logf(format string, args ...any) {
	if t.Logf != nil {
		t.Logf(format, args...)
	}
}

// Single reports whether series gets the single alert: its latest
// profile lists at least SingleAlertEventsPerDay events a day. Safe for
// concurrent use (NewSeriesQuotes calls it from captures).
func (t *Tracker) Single(series string) bool {
	t.mu.Lock()
	defer t.mu.Unlock()
	p, ok := t.profiles[series]
	return ok && p.From != "" && p.EventsPerDay >= SingleAlertEventsPerDay
}

// WatchLate queues an event whose capture ended without its series'
// first quote for the late-quote checks (LateQuoteChecks). Safe for
// concurrent use (captures call it).
func (t *Tracker) WatchLate(s NewSeriesRecord, event string, open time.Time) {
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.late == nil {
		t.late = map[string]*lateCheck{}
	}
	if _, ok := t.late[event]; !ok {
		t.late[event] = &lateCheck{s: s, event: event, open: open}
		t.saveLateLocked()
	}
}

// lateQuotes takes the due late-quote checks. A check fallen behind
// (the tracker was busy) is folded into the latest one due.
func (t *Tracker) lateQuotes(ctx context.Context) {
	now := t.now()
	t.mu.Lock()
	var due []lateCheck // copies: c.next changes only under t.mu
	for _, c := range t.late {
		if !now.Before(c.open.Add(LateQuoteChecks[c.next].D)) {
			due = append(due, *c)
		}
	}
	t.mu.Unlock()
	slices.SortFunc(due, func(a, b lateCheck) int { return cmp.Or(a.open.Compare(b.open), cmp.Compare(a.event, b.event)) })
	for _, c := range due {
		if ctx.Err() != nil {
			return
		}
		if t.NewQuotes != nil && !t.NewQuotes.Want(c.s.Ticker) {
			t.dropLate(c.event) // quoted meanwhile, by another event's capture or check
			continue
		}
		for c.next+1 < len(LateQuoteChecks) && !now.Before(c.open.Add(LateQuoteChecks[c.next+1].D)) {
			c.next++
		}
		name := LateQuoteChecks[c.next].Name
		ms, err := t.REST.Markets(ctx, kalshi.MarketsQuery{Event: c.event})
		if err != nil {
			if ctx.Err() == nil {
				t.logf("opens: late-quote check %s +%s: %v", c.event, name, err)
			}
			return // the next Step retries
		}
		if q, ok := LateQuote(c.s, c.event, c.open, ms, t.Cfg.Quote, t.now(), "rest+"+name); ok && t.NewQuotes != nil {
			t.NewQuotes.Quoted(q, t.now())
			t.dropLate(c.event)
			continue
		}
		if c.next+1 == len(LateQuoteChecks) {
			t.dropLate(c.event)
			continue
		}
		t.mu.Lock()
		if p := t.late[c.event]; p != nil {
			p.next = c.next + 1
			t.saveLateLocked()
		}
		t.mu.Unlock()
	}
}

func (t *Tracker) dropLate(event string) {
	t.mu.Lock()
	defer t.mu.Unlock()
	if _, ok := t.late[event]; ok {
		delete(t.late, event)
		t.saveLateLocked()
	}
}

// LateQuote is the best quote under rule among an event's markets' top
// of book (the narrowest spread, then the larger smaller side, then
// ticker), as the series' first quote seen late at t by source.
func LateQuote(s NewSeriesRecord, event string, open time.Time, ms []kalshi.Market, rule QuoteRule, t time.Time, source string) (NewSeriesQuote, bool) {
	var best *kalshi.Market
	for i := range ms {
		m := &ms[i]
		if !rule.Meets(m.YesBid, m.YesAsk, m.YesBidSz, m.YesAskSz) {
			continue
		}
		if best == nil || cmp.Or(cmp.Compare(m.YesAsk-m.YesBid, best.YesAsk-best.YesBid),
			cmp.Compare(min(best.YesBidSz, best.YesAskSz), min(m.YesBidSz, m.YesAskSz)), cmp.Compare(m.Ticker, best.Ticker)) < 0 {
			best = m
		}
	}
	if best == nil {
		return NewSeriesQuote{}, false
	}
	return NewSeriesQuote{T: t.UnixMilli(), Series: s.Ticker, Title: s.Title, DetectedMs: s.T, Market: best.Ticker,
		Event: event, OpenMs: open.UnixMilli(), Bid: best.YesBid, Ask: best.YesAsk, BidSz: best.YesBidSz, AskSz: best.YesAskSz,
		Late: true, Source: source}, true
}

// EventsPerDay is series' events a day from its latest profile; ok is
// false without a profile that tells. For Discovery.Watched. Safe for
// concurrent use.
func (t *Tracker) EventsPerDay(series string) (float64, bool) {
	t.mu.Lock()
	defer t.mu.Unlock()
	p, ok := t.profiles[series]
	return p.EventsPerDay, ok && p.From != ""
}

// Load reads back the profiles and follow-ups already taken.
func (t *Tracker) Load() error {
	t.mu.Lock()
	defer t.mu.Unlock()
	t.profiles, t.followUps = map[string]NewSeriesProfile{}, map[string]bool{}
	ps, err := readOptional[NewSeriesProfile](filepath.Join(t.Dir, newProfilesFile))
	if err != nil {
		return err
	}
	for _, p := range ps {
		t.profiles[p.Series] = p
	}
	fs, err := readOptional[NewSeriesFollowUp](filepath.Join(t.Dir, newFollowUpsFile))
	if err != nil {
		return err
	}
	t.at15m, t.quotes, t.weather = map[string]NewSeriesFollowUp{}, map[string]NewSeriesQuote{}, map[string]WeatherClass{}
	for _, f := range fs {
		t.followUps[f.Series+"|"+f.Offset] = true
		if f.Offset == weatherSpreadOffset {
			t.at15m[f.Series] = f
		}
	}
	ws, err := readOptional[WeatherClass](filepath.Join(t.Dir, weatherClassFile))
	if err != nil {
		return err
	}
	for _, w := range ws {
		t.weather[w.Series] = w
		if t.now().Sub(time.UnixMilli(w.T)) < weatherClassShown {
			t.Metrics.SetWeatherClass(w.metric(), time.UnixMilli(w.T))
		}
	}
	if err := t.loadLateLocked(t.now()); err != nil {
		return err
	}
	t.loaded = true
	t.started = t.now()
	return nil
}

// Run works until ctx is cancelled.
func (t *Tracker) Run(ctx context.Context) {
	tick := time.NewTicker(trackerTick)
	defer tick.Stop()
	for {
		t.Step(ctx)
		select {
		case <-ctx.Done():
			return
		case <-tick.C:
		}
	}
}

// Step does whatever is due: profiles of new series without one, due
// follow-ups, and the digest. Errors are logged; the next Step retries.
func (t *Tracker) Step(ctx context.Context) {
	if !t.loaded {
		if err := t.Load(); err != nil {
			t.logf("opens: tracker: %v", err)
			return
		}
	}
	for _, s := range t.Recent() {
		if ctx.Err() != nil {
			return
		}
		t.mu.Lock()
		p, has := t.profiles[s.Ticker]
		t.mu.Unlock()
		switch {
		case !has:
			t.profile(ctx, s, "detected")
		case len(p.Sources) == 0 && len(s.SettlementSources) == 0 && len(t.snapshotSources(s.Ticker)) > 0:
			t.profile(ctx, s, "sources") // profiled before its sources were known
		}
	}
	t.lateQuotes(ctx)
	quotes, err := readOptional[NewSeriesQuote](filepath.Join(t.Dir, newQuotesFile))
	if err != nil {
		t.logf("opens: tracker: %v", err)
		return
	}
	t.mu.Lock()
	for _, q := range quotes {
		if _, ok := t.quotes[q.Series]; !ok {
			t.quotes[q.Series] = q
		}
	}
	for s, w := range t.weather {
		if t.now().Sub(time.UnixMilli(w.T)) >= weatherClassShown {
			t.Metrics.ForgetWeatherClass(s)
		}
	}
	t.mu.Unlock()
	for _, q := range quotes {
		if ctx.Err() != nil {
			return
		}
		t.followUp(ctx, q)
		t.weatherSpread(ctx, q)
	}
	if err := t.digest(quotes); err != nil {
		t.logf("opens: digest: %v", err)
	}
}

func (t *Tracker) profile(ctx context.Context, s NewSeriesRecord, why string) {
	if len(s.SettlementSources) == 0 {
		// Records from before settlement sources were kept: the latest
		// series snapshot has them.
		s.SettlementSources = t.snapshotSources(s.Ticker)
	}
	var markets []kalshi.Market
	for _, status := range []string{"open", "unopened"} {
		ms, err := t.REST.Markets(ctx, kalshi.MarketsQuery{Series: s.Ticker, Status: status})
		if err != nil {
			if ctx.Err() == nil {
				t.logf("opens: profile %s: %v", s.Ticker, err)
			}
			return
		}
		markets = append(markets, ms...)
	}
	p := Profile(s, markets, t.now(), why)
	if err := storage.AppendLine(filepath.Join(t.Dir, newProfilesFile), p); err != nil {
		t.logf("opens: %v", err)
		return
	}
	t.mu.Lock()
	t.profiles[s.Ticker] = p
	t.mu.Unlock()
	if t.NewQuotes != nil && t.Single(s.Ticker) {
		t.NewQuotes.Promote(s.Ticker, t.now())
	}
	t.weatherClass(s.Ticker)
}

// weatherClass evaluates series for the weather-class alert after its
// profile or follow-ups changed, and fires it once if it qualifies.
// Only updates trigger it: at startup nothing already recorded is
// evaluated, so a deploy does not fire for old series. Only a series
// still new (detected within Cfg.NewSeriesFor) is evaluated: a late
// follow-up or profile refresh of one quoted near the end of its window
// does not fire after it.
func (t *Tracker) weatherClass(series string) {
	t.mu.Lock()
	_, fired := t.weather[series]
	q, quoted := t.quotes[series]
	p, hasP := t.profiles[series]
	f, hasF := t.at15m[series]
	t.mu.Unlock()
	if fired || !quoted || !t.stillNew(q) {
		return
	}
	var pp *NewSeriesProfile
	if hasP {
		pp = &p
	}
	var ff *NewSeriesFollowUp
	if hasF {
		ff = &f
	}
	if why := CheckWeatherClass(q, pp, ff); why != "" {
		return
	}
	w := NewWeatherClass(q, p, f, t.mechanical(series), t.now())
	if err := storage.AppendLine(filepath.Join(t.Dir, weatherClassFile), w); err != nil {
		t.logf("opens: %v", err)
		return
	}
	t.mu.Lock()
	t.weather[series] = w
	t.mu.Unlock()
	t.Metrics.SetWeatherClass(w.metric(), time.UnixMilli(w.T))
	t.logf("opens: WEATHER-CLASS MARKET %s (%s): %s events a day, %g strikes, +1h %s, mechanical %s",
		w.Series, w.Title, perDay(w.PerDay), w.Strikes, w.metric().Spread15m, w.Mechanical)
}

// stillNew reports whether q's series is within Cfg.NewSeriesFor of its
// detection (always, with no NewSeriesFor set).
func (t *Tracker) stillNew(q NewSeriesQuote) bool {
	return t.Cfg.NewSeriesFor <= 0 || t.now().Sub(time.UnixMilli(q.DetectedMs)) <= t.Cfg.NewSeriesFor
}

// weatherSpread takes the weather-class alert's spread follow-up of q,
// WeatherClassSpreadAfter after its first quote, for a series still new
// whose profile shows at least WeatherClassMinEventsPerDay events a day.
// If the first-quoted market has closed, the series' open event is read
// once it has been open WeatherClassSpreadAfter: until then this returns
// and the next Step tries again. Nothing is recorded for a series that
// does not qualify by then, or past followUpGiveUp.
func (t *Tracker) weatherSpread(ctx context.Context, q NewSeriesQuote) {
	now := t.now()
	due := time.UnixMilli(q.T).Add(WeatherClassSpreadAfter)
	t.mu.Lock()
	done := t.followUps[q.Series+"|"+weatherSpreadOffset]
	p, hasP := t.profiles[q.Series]
	t.mu.Unlock()
	if done || !hasP || now.Before(due) || now.Sub(due) > followUpGiveUp || !t.stillNew(q) {
		return
	}
	if rate, from := weatherClassRate(p); from == "" || rate < WeatherClassMinEventsPerDay {
		return
	}
	event := cmp.Or(q.Event, eventOfMarket(q.Market))
	ms, err := t.REST.Markets(ctx, kalshi.MarketsQuery{Event: event})
	if err != nil {
		if ctx.Err() == nil {
			t.logf("opens: follow-up %s %s: %v", q.Series, weatherSpreadOffset, err)
		}
		return
	}
	f := FollowUp(q, event, weatherSpreadOffset, due, ms, now)
	if f.Closed {
		sm, err := t.REST.Markets(ctx, kalshi.MarketsQuery{Series: q.Series, Status: "open"})
		if err != nil {
			if ctx.Err() == nil {
				t.logf("opens: follow-up %s %s, open event: %v", q.Series, weatherSpreadOffset, err)
			}
			return
		}
		ReadOpenEvent(&f, sm, now)
		if f.OpenEvent != "" && now.Sub(time.UnixMilli(f.OpenEventOpenMs)) < WeatherClassSpreadAfter {
			return // the open event is too young to read yet
		}
	}
	if err := storage.AppendLine(filepath.Join(t.Dir, newFollowUpsFile), f); err != nil {
		t.logf("opens: %v", err)
		return
	}
	t.mu.Lock()
	t.followUps[q.Series+"|"+weatherSpreadOffset] = true
	t.at15m[q.Series] = f
	if _, ok := t.quotes[q.Series]; !ok {
		t.quotes[q.Series] = q
	}
	t.mu.Unlock()
	t.weatherClass(q.Series)
}

// mechanical is the verdict on series' recorded opening, or "unknown"
// (a late quote, found after the capture, has none).
func (t *Tracker) mechanical(series string) string {
	ops, err := readOptional[NewSeriesOpening](filepath.Join(t.Dir, newOpeningsFile))
	if err != nil {
		t.logf("opens: tracker: %v", err)
	}
	m := "unknown"
	for _, o := range ops {
		if o.Series == series {
			m = o.Mechanical
		}
	}
	return m
}

// snapshotSources is series' settlement sources in the latest series
// snapshot (read once per snapshot day), or nil.
func (t *Tracker) snapshotSources(series string) []kalshi.SettlementSource {
	path, day, err := LatestSnapshot(t.Dir)
	if err != nil || path == "" {
		return nil
	}
	if day != t.snapDay {
		snap, err := storage.ReadJSONL[kalshi.Series](path)
		if err != nil {
			t.logf("opens: tracker: %v", err)
			return nil
		}
		t.sources = map[string][]kalshi.SettlementSource{}
		for _, s := range snap {
			if len(s.SettlementSources) > 0 {
				t.sources[s.Ticker] = s.SettlementSources
			}
		}
		t.snapDay = day
	}
	return t.sources[series]
}

// followUp takes q's due follow-ups.
func (t *Tracker) followUp(ctx context.Context, q NewSeriesQuote) {
	now := t.now()
	first := time.UnixMilli(q.T)
	for _, o := range FollowUpOffsets {
		key := q.Series + "|" + o.Name
		t.mu.Lock()
		done := t.followUps[key]
		t.mu.Unlock()
		due := first.Add(o.D)
		if done || now.Before(due) {
			continue
		}
		event := q.Event
		if event == "" {
			event = eventOfMarket(q.Market)
		}
		var f NewSeriesFollowUp
		if due.Add(followUpGiveUp).Before(t.started) {
			continue // due long before the tracker ran: nothing to record
		}
		if now.Sub(due) > followUpGiveUp {
			f = NewSeriesFollowUp{T: now.UnixMilli(), Series: q.Series, Event: event, Market: q.Market, Offset: o.Name,
				DueMs: due.UnixMilli(), Missed: true, Spread: -1, MedianSpread: -1}
		} else {
			ms, err := t.REST.Markets(ctx, kalshi.MarketsQuery{Event: event})
			if err != nil {
				if ctx.Err() == nil {
					t.logf("opens: follow-up %s %s: %v", q.Series, o.Name, err)
				}
				return
			}
			f = FollowUp(q, event, o.Name, due, ms, t.now())
		}
		if err := storage.AppendLine(filepath.Join(t.Dir, newFollowUpsFile), f); err != nil {
			t.logf("opens: %v", err)
			return
		}
		t.mu.Lock()
		t.followUps[key] = true
		if _, ok := t.quotes[q.Series]; !ok {
			t.quotes[q.Series] = q
		}
		rec, has := t.profiles[q.Series]
		t.mu.Unlock()
		t.weatherClass(q.Series)
		// Refresh the profile at +5m and +24h: a series quoted soon
		// after it was detected may have listed little then.
		if !f.Missed && (o.Name == "5m" || o.Name == "24h") {
			s := NewSeriesRecord{Ticker: q.Series, Title: q.Title}
			if has {
				s.Frequency, s.SettlementSources = rec.Frequency, rec.Sources
			}
			for _, r := range t.Recent() {
				if r.Ticker == q.Series {
					s = r
				}
			}
			t.profile(ctx, s, "followup-"+o.Name)
		}
	}
}

// eventOfMarket is a market ticker's event: everything before its last
// dash (KXGGCOUNT-10JAN27DEB-1 -> KXGGCOUNT-10JAN27DEB).
func eventOfMarket(m string) string {
	if i := strings.LastIndexByte(m, '-'); i > 0 {
		return m[:i]
	}
	return m
}

// digest writes the day's digest once its time has come, and keeps it
// exposed for digestShown.
func (t *Tracker) digest(quotes []NewSeriesQuote) error {
	now := t.now().UTC()
	at := time.Date(now.Year(), now.Month(), now.Day(), DigestHourUTC, 0, 0, 0, time.UTC)
	if now.Before(at) {
		at = at.AddDate(0, 0, -1)
	}
	if !t.shownAt.IsZero() && now.Sub(t.shownAt) > digestShown {
		t.Metrics.SetDigest(nil, t.shownAt)
		t.shownAt = time.Time{}
	}
	day := at.Format("2006-01-02")
	path := filepath.Join(t.Dir, digestDir, day+".md")
	if _, err := os.Stat(path); err == nil {
		return nil // written
	} else if !errors.Is(err, os.ErrNotExist) {
		return err
	}
	rows, err := t.digestRows(quotes, at.Add(-digestLag-24*time.Hour), at.Add(-digestLag))
	if err != nil {
		return err
	}
	if err := writeFileAtomic(path, []byte(DigestMarkdown(day, rows, t.Cfg.Quote))); err != nil {
		return err
	}
	t.logf("opens: wrote the %s new-series digest (%d series)", day, len(rows))
	if now.Sub(at) > digestShown {
		return nil // written late (the scanner was down at digest time): not emailed
	}
	es := make([]metrics.DigestEntry, 0, len(rows))
	for i, r := range rows {
		es = append(es, digestEntry(i+1, r))
	}
	t.Metrics.SetDigest(es, now)
	t.shownAt = now
	return nil
}

// digestRows gathers the series first quoted in [from, to), ranked.
func (t *Tracker) digestRows(quotes []NewSeriesQuote, from, to time.Time) ([]DigestRow, error) {
	openings, err := readOptional[NewSeriesOpening](filepath.Join(t.Dir, newOpeningsFile))
	if err != nil {
		return nil, err
	}
	fus, err := readOptional[NewSeriesFollowUp](filepath.Join(t.Dir, newFollowUpsFile))
	if err != nil {
		return nil, err
	}
	op := map[string]NewSeriesOpening{}
	for _, o := range openings {
		op[o.Series] = o
	}
	fu := map[string]map[string]NewSeriesFollowUp{}
	for _, f := range fus {
		if fu[f.Series] == nil {
			fu[f.Series] = map[string]NewSeriesFollowUp{}
		}
		fu[f.Series][f.Offset] = f
	}
	var rows []DigestRow
	seen := map[string]bool{}
	for _, q := range quotes {
		at := time.UnixMilli(q.T)
		if seen[q.Series] || at.Before(from) || !at.Before(to) {
			continue
		}
		seen[q.Series] = true
		r := DigestRow{Quote: q, FollowUps: fu[q.Series], Mechanical: "unknown"}
		t.mu.Lock()
		if p, ok := t.profiles[q.Series]; ok {
			r.Profile = &p
		}
		t.mu.Unlock()
		if o, ok := op[q.Series]; ok {
			r.Opening, r.Mechanical = &o, o.Mechanical
		}
		if f, ok := r.FollowUps["1h"]; ok && !f.Missed {
			r.WideAt1h = f.Spread < 0 || f.Spread > t.Cfg.Quote.MaxSpreadBps
		}
		rows = append(rows, r)
	}
	RankDigest(rows)
	return rows, nil
}

func digestEntry(rank int, r DigestRow) metrics.DigestEntry {
	e := metrics.DigestEntry{Rank: rank, Series: r.Quote.Series, Title: r.Quote.Title, EventsPerDay: "unknown",
		Spread1h: "not taken", Mechanical: r.Mechanical, PublicSource: "unknown",
		FirstQuote: fmt.Sprintf("%s %s/%s%s", r.Quote.Market, cents(r.Quote.Bid), cents(r.Quote.Ask), lateNote(r.Quote))}
	if r.Profile != nil {
		if r.Profile.From != "" {
			e.EventsPerDay = perDay(r.Profile.EventsPerDay)
		}
		e.PublicSource = r.Profile.PublicSource
	}
	if f, ok := r.FollowUps["1h"]; ok {
		e.Spread1h = spreadText(f)
	}
	return e
}

// lateNote marks a first quote found after the capture window.
func lateNote(q NewSeriesQuote) string {
	if !q.Late {
		return ""
	}
	return fmt.Sprintf(" (late, %s, %+.0f min after open)", q.Source, float64(q.T-q.OpenMs)/60000)
}

func perDay(x float64) string {
	switch {
	case x >= 10:
		return fmt.Sprintf("%.0f", x)
	case x >= 1:
		return fmt.Sprintf("%.1f", x)
	default:
		return fmt.Sprintf("%.2f", x)
	}
}

func spreadText(f NewSeriesFollowUp) string {
	switch {
	case f.Missed:
		return "missed"
	case f.Spread < 0:
		return "one-sided"
	default:
		return cents(f.Spread)
	}
}

// DigestMarkdown is the digest file: the ranked table, then each
// series' detail.
func DigestMarkdown(day string, rows []DigestRow, rule QuoteRule) string {
	var b strings.Builder
	p := func(format string, args ...any) { fmt.Fprintf(&b, format, args...) }
	p("# New series digest, %s\n\n", day)
	p("New series first quoted (%v) in the 24 hours to %02d:00 UTC, less an hour so each has its +1h follow-up. "+
		"Ranked by events a day (tiers: 10+, 1-10, weekly-daily, less, unknown), then a spread still wider than %s "+
		"(or one-sided) an hour after the first quote, a mechanical opening, a public settlement source. "+
		"Series with %d+ events a day also get a single alert.\n\n", rule, DigestHourUTC, cents(rule.MaxSpreadBps), SingleAlertEventsPerDay)
	if len(rows) == 0 {
		p("None.\n")
		return b.String()
	}
	p("| # | Series | Title | Events/day | Strikes | First quote | +5m | +1h | +24h | Mechanical | Public source |\n")
	p("|---|---|---|---|---|---|---|---|---|---|---|\n")
	for i, r := range rows {
		e := digestEntry(i+1, r)
		strikes := ""
		if r.Profile != nil && r.Profile.Events > 0 {
			strikes = fmt.Sprintf("%g", r.Profile.StrikesPerEvent)
		}
		col := func(off string) string {
			if f, ok := r.FollowUps[off]; ok {
				return spreadText(f)
			}
			return ""
		}
		p("| %d | %s | %s | %s | %s | %s %s x %s / %s x %s%s | %s | %s | %s | %s | %s |\n", i+1, r.Quote.Series,
			strings.ReplaceAll(r.Quote.Title, "|", "/"), e.EventsPerDay, strikes, r.Quote.Market,
			cents(r.Quote.Bid), centi(r.Quote.BidSz), cents(r.Quote.Ask), centi(r.Quote.AskSz), lateNote(r.Quote),
			col("5m"), col("1h"), col("24h"), r.Mechanical, e.PublicSource)
	}
	p("\n## Detail\n")
	for i, r := range rows {
		p("\n### %d. %s\n\n", i+1, r.Quote.Series)
		if pr := r.Profile; pr != nil {
			p("- Listing (%s): %d event(s), %d close time(s); %s events a day (%s), %.1f a week; Kalshi says %q.\n",
				time.UnixMilli(pr.T).UTC().Format("01-02 15:04Z"), pr.Events, pr.CloseTimes, perDay(pr.EventsPerDay),
				cmp.Or(pr.From, "unknown"), pr.EventsPerWeek, pr.Frequency)
			p("- Strikes per event: median %g, most %d.\n", pr.StrikesPerEvent, pr.MaxStrikes)
			var src []string
			for _, s := range pr.Sources {
				src = append(src, fmt.Sprintf("%s (%s)", s.Name, s.URL))
			}
			p("- Settlement source: %s; public: %s.\n", cmp.Or(strings.Join(src, "; "), "none listed"), pr.PublicSource)
			if pr.Rules != "" {
				p("- Rules: %s\n", strings.ReplaceAll(pr.Rules, "\n", " "))
			}
		} else {
			p("- No profile yet.\n")
		}
		if o := r.Opening; o != nil {
			p("- Opening (%s): %d of %d rung(s) quoted; equal sizes %.0f%%, at the %s spread %.0f%%, posted within %.1f s: mechanical %s.\n",
				o.Event, o.Quoted, o.Rungs, o.EqualSizes*100, cents(o.Spread), o.SameSpread*100, float64(o.PostSpanMs)/1000, o.Mechanical)
		}
		for _, off := range FollowUpOffsets {
			if f, ok := r.FollowUps[off.Name]; ok && !f.Missed {
				p("- +%s: %s bid %s x %s, ask %s x %s; event %d of %d market(s) two-sided, median spread %s.\n", off.Name,
					f.Market, cents(f.Bid), centi(f.BidSz), cents(f.Ask), centi(f.AskSz), f.TwoSided, f.Markets, spreadOrNone(f.MedianSpread))
			}
		}
	}
	return b.String()
}

func spreadOrNone(bps int) string {
	if bps < 0 {
		return "none"
	}
	return cents(bps)
}

// writeFileAtomic writes path through a temporary file in its directory.
func writeFileAtomic(path string, b []byte) error {
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, b, 0o644); err != nil {
		return err
	}
	return os.Rename(tmp, path)
}
