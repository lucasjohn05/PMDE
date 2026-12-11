package opens

import (
	"context"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/prometheus/client_golang/prometheus"
	"github.com/prometheus/client_golang/prometheus/testutil"

	"github.com/lucasjohn05/pmde/internal/kalshi"
	"github.com/lucasjohn05/pmde/internal/metrics"
	"github.com/lucasjohn05/pmde/internal/storage"
)

func TestAssessOpening(t *testing.T) {
	q := func(m string, t int64, bid, ask int, bs, as int64) RungQuote {
		return RungQuote{Market: m, T: t, Bid: bid, Ask: ask, BidSz: bs, AskSz: as}
	}
	// A ladder posted by a program: same size both sides, one spread, one instant.
	o := AssessOpening("S", "S-1", 4, []RungQuote{
		q("a", 1000, 2000, 2600, 5000, 5000), q("b", 1100, 4000, 4600, 5000, 5000), q("c", 1300, 6000, 6600, 5000, 5000),
	}, 9)
	if o.Mechanical != "yes" || o.Quoted != 3 || o.Rungs != 4 || o.Spread != 600 || o.EqualSizes != 1 || o.PostSpanMs != 300 {
		t.Errorf("mechanical ladder: %+v", o)
	}
	// Posted over two minutes: not mechanical.
	o = AssessOpening("S", "S-1", 3, []RungQuote{q("a", 0, 2000, 2600, 5000, 5000), q("b", 120000, 4000, 4600, 5000, 5000)}, 9)
	if o.Mechanical != "no" {
		t.Errorf("slow ladder: %+v", o)
	}
	// Uneven sizes: not mechanical.
	o = AssessOpening("S", "S-1", 3, []RungQuote{q("a", 0, 2000, 2600, 5000, 1000), q("b", 10, 4000, 4600, 3000, 5000)}, 9)
	if o.Mechanical != "no" || o.EqualSizes != 0 {
		t.Errorf("uneven: %+v", o)
	}
	// One rung: can't say.
	if o := AssessOpening("S", "S-1", 1, []RungQuote{q("a", 0, 2000, 2600, 5000, 5000)}, 9); o.Mechanical != "n/a" || o.EqualSizes != 1 {
		t.Errorf("single rung: %+v", o)
	}
}

var trackerNow = time.Date(2026, 12, 9, 15, 0, 0, 0, time.UTC)

func mkt(event, ticker string, close time.Time) kalshi.Market {
	return kalshi.Market{Ticker: ticker, Event: event, Open: close.Add(-time.Hour), Close: close, Rules: "If it rains, Yes."}
}

func TestProfile(t *testing.T) {
	base := trackerNow
	var ms []kalshi.Market
	// Hourly events, three strikes each, two cities closing together: 48 a day.
	for h := 0; h < 4; h++ {
		for _, city := range []string{"NY", "LA"} {
			ev := fmt.Sprintf("KXT%s-%d", city, h)
			for k := 0; k < 3; k++ {
				ms = append(ms, mkt(ev, fmt.Sprintf("%s-%d", ev, k), base.Add(time.Duration(h)*time.Hour)))
			}
		}
	}
	s := NewSeriesRecord{Ticker: "KXT", Title: "Temp", Frequency: "hourly",
		SettlementSources: []kalshi.SettlementSource{{Name: "NWS", URL: "https://www.weather.gov/"}}}
	p := Profile(s, ms, trackerNow, "detected")
	if p.Events != 8 || p.CloseTimes != 4 || p.From != "listing" || p.EventsPerDay != 48 || p.EventsPerWeek != 336 ||
		p.StrikesPerEvent != 3 || p.MaxStrikes != 3 || p.PublicSource != "yes" || p.Rules != "If it rains, Yes." {
		t.Errorf("profile %+v", p)
	}
	// One event listed: from the frequency label.
	p = Profile(NewSeriesRecord{Ticker: "X", Frequency: "weekly"}, ms[:3], trackerNow, "detected")
	if p.From != "frequency" || p.EventsPerDay != 1.0/7 {
		t.Errorf("weekly from label: %+v", p)
	}
	// Nothing listed, a one-off: unknown.
	if p := Profile(NewSeriesRecord{Ticker: "X", Frequency: "one_off"}, nil, trackerNow, "detected"); p.From != "" || p.EventsPerDay != 0 || p.PublicSource != "unknown" {
		t.Errorf("one-off: %+v", p)
	}
}

func TestPublicSource(t *testing.T) {
	for _, c := range []struct {
		urls []string
		want string
	}{
		{nil, "unknown"},
		{[]string{"https://kalshi.com/"}, "no"},
		{[]string{"https://www.bloomberg.com/quote/X"}, "no"},
		{[]string{"https://kalshi.com/", "https://gasprices.aaa.com/"}, "yes"},
		{[]string{"not a url"}, "no"},
	} {
		var ss []kalshi.SettlementSource
		for _, u := range c.urls {
			ss = append(ss, kalshi.SettlementSource{Name: "x", URL: u})
		}
		if got := publicSource(ss); got != c.want {
			t.Errorf("%v: %s, want %s", c.urls, got, c.want)
		}
	}
}

func TestFollowUp(t *testing.T) {
	q := NewSeriesQuote{Series: "S", Market: "S-1-A"}
	ms := []kalshi.Market{
		{Ticker: "S-1-A", YesBid: 4000, YesAsk: 5500, YesBidSz: 1000, YesAskSz: 2000},
		{Ticker: "S-1-B", YesBid: 2000, YesAsk: 2300},
		{Ticker: "S-1-C", YesBid: 1000},
	}
	f := FollowUp(q, "S-1", "1h", trackerNow, ms, trackerNow)
	if f.Spread != 1500 || f.Bid != 4000 || f.AskSz != 2000 || f.Markets != 3 || f.TwoSided != 2 || f.MedianSpread != 900 {
		t.Errorf("follow-up %+v", f)
	}
}

func TestRankDigest(t *testing.T) {
	prof := func(e float64, public string) *NewSeriesProfile {
		return &NewSeriesProfile{EventsPerDay: e, From: "listing", PublicSource: public}
	}
	rows := []DigestRow{
		{Quote: NewSeriesQuote{Series: "weekly-wide"}, Profile: prof(0.2, "yes"), WideAt1h: true, Mechanical: "yes"},
		{Quote: NewSeriesQuote{Series: "hourly-tight"}, Profile: prof(24, "no")},
		{Quote: NewSeriesQuote{Series: "daily-tight-public"}, Profile: prof(2, "yes")},
		{Quote: NewSeriesQuote{Series: "daily-wide"}, Profile: prof(1, "no"), WideAt1h: true},
		{Quote: NewSeriesQuote{Series: "daily-tight-mech"}, Profile: prof(1.5, "no"), Mechanical: "yes"},
		{Quote: NewSeriesQuote{Series: "unknown"}},
		{Quote: NewSeriesQuote{Series: "hourly96"}, Profile: prof(96, "no")},
	}
	RankDigest(rows)
	var got []string
	for _, r := range rows {
		got = append(got, r.Quote.Series)
	}
	want := "hourly96 hourly-tight daily-wide daily-tight-mech daily-tight-public weekly-wide unknown"
	if strings.Join(got, " ") != want {
		t.Errorf("rank:\n%s\nwant\n%s", strings.Join(got, " "), want)
	}
}

// The Tracker end to end against a fake Kalshi: profiles the new series,
// takes the follow-ups, writes and exposes the digest, and promotes a
// series with 10+ events a day to the single alert.
func TestTracker(t *testing.T) {
	dir := t.TempDir()
	now := time.Date(2026, 12, 9, 13, 0, 0, 0, time.UTC)
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		q := r.URL.Query()
		var ms []string
		switch {
		case q.Get("series_ticker") == "KXHOURLY" && q.Get("status") == "open":
			for h := 0; h < 3; h++ {
				ms = append(ms, fmt.Sprintf(`{"ticker":"KXHOURLY-%d-A","event_ticker":"KXHOURLY-%d","open_time":"2026-12-09T%02d:00:00Z","close_time":"2026-12-09T%02d:00:00Z","rules_primary":"Hourly rule."}`, h, h, 10+h, 11+h))
			}
		case q.Get("series_ticker") == "KXWEEKLY" && q.Get("status") == "unopened":
			ms = append(ms, `{"ticker":"KXWEEKLY-1-A","event_ticker":"KXWEEKLY-1","open_time":"2026-12-10T00:00:00Z","close_time":"2026-12-17T00:00:00Z"}`)
		case q.Get("event_ticker") == "KXHOURLY-0":
			ms = append(ms, `{"ticker":"KXHOURLY-0-A","event_ticker":"KXHOURLY-0","open_time":"2026-12-09T10:00:00Z","yes_bid_dollars":"0.4000","yes_bid_size_fp":"50.00","yes_ask_dollars":"0.5800","yes_ask_size_fp":"50.00"}`)
		case q.Get("event_ticker") == "KXWEEKLY-1":
			ms = append(ms, `{"ticker":"KXWEEKLY-1-A","event_ticker":"KXWEEKLY-1","open_time":"2026-12-09T10:00:00Z","yes_bid_dollars":"0.4500","yes_bid_size_fp":"50.00","yes_ask_dollars":"0.4800","yes_ask_size_fp":"50.00"}`)
		}
		fmt.Fprintf(w, `{"markets":[%s]}`, strings.Join(ms, ","))
	}))
	defer srv.Close()

	// KXHOURLY's record predates settlement sources: they come from the snapshot.
	if err := storage.WriteJSONL(filepath.Join(dir, seriesDir, "2026-12-09.jsonl"), []kalshi.Series{
		{Ticker: "KXHOURLY", SettlementSources: []kalshi.SettlementSource{{Name: "Kalshi", URL: "https://kalshi.com/"}}}}); err != nil {
		t.Fatal(err)
	}
	recent := []NewSeriesRecord{
		{T: now.Add(-3 * time.Hour).UnixMilli(), Ticker: "KXHOURLY", Title: "Hourly", Frequency: "hourly"},
		{T: now.Add(-3 * time.Hour).UnixMilli(), Ticker: "KXWEEKLY", Title: "Weekly", Frequency: "weekly",
			SettlementSources: []kalshi.SettlementSource{{Name: "BLS", URL: "https://www.bls.gov/"}}},
	}
	quote := func(series, market string, at time.Time) NewSeriesQuote {
		return NewSeriesQuote{T: at.UnixMilli(), Series: series, Title: series, DetectedMs: recent[0].T, Market: market,
			Bid: 4000, Ask: 4600, BidSz: 5000, AskSz: 5000}
	}
	// Quoted 2 h before now, without an event (old records): the event comes from the market ticker.
	for _, q := range []NewSeriesQuote{quote("KXHOURLY", "KXHOURLY-0-A", now.Add(-2*time.Hour)), quote("KXWEEKLY", "KXWEEKLY-1-A", now.Add(-2*time.Hour))} {
		if err := storage.AppendLine(filepath.Join(dir, newQuotesFile), q); err != nil {
			t.Fatal(err)
		}
	}
	if err := storage.AppendLine(filepath.Join(dir, newOpeningsFile),
		AssessOpening("KXWEEKLY", "KXWEEKLY-1", 1, []RungQuote{{Market: "KXWEEKLY-1-A", BidSz: 5000, AskSz: 5000}}, 0)); err != nil {
		t.Fatal(err)
	}

	reg := prometheus.NewRegistry()
	m := metrics.NewOpens(reg)
	clock := now.Add(-2 * time.Hour) // started just as the quotes came in
	tr := &Tracker{
		REST: &kalshi.REST{Base: srv.URL, Interval: time.Nanosecond}, Dir: dir, Cfg: DefaultConfig(), Metrics: m,
		Now: func() time.Time { return clock }, Recent: func() []NewSeriesRecord { return recent },
	}
	nq := &NewSeriesQuotes{Dir: dir, For: 14 * 24 * time.Hour, Metrics: m, Single: tr.Single}
	tr.NewQuotes = nq
	if err := nq.Load(clock); err != nil {
		t.Fatal(err)
	}
	if n := testutil.CollectAndCount(reg, "opens_new_series_quoted"); n != 0 {
		t.Fatalf("no profile yet: no single alert, got %d", n)
	}
	ctx := context.Background()
	tr.Step(ctx) // profiles
	clock = now
	tr.Step(ctx) // the +5m and +1h follow-ups (the +5m refreshes the profile), and the hourly one's +15m; no digest before 14:00
	if !tr.Single("KXHOURLY") || tr.Single("KXWEEKLY") {
		t.Errorf("single: hourly %v weekly %v", tr.Single("KXHOURLY"), tr.Single("KXWEEKLY"))
	}
	if n := testutil.CollectAndCount(reg, "opens_new_series_quoted"); n != 1 {
		t.Errorf("KXHOURLY (24 a day) should be promoted to the single alert; %d exposed", n)
	}
	fus, _ := storage.ReadJSONL[NewSeriesFollowUp](filepath.Join(dir, newFollowUpsFile))
	var offsets []string
	for _, f := range fus {
		offsets = append(offsets, f.Series+" "+f.Offset)
	}
	slices.Sort(offsets)
	// The weather-class +15m only for the series of 6+ events a day.
	if want := []string{"KXHOURLY 15m", "KXHOURLY 1h", "KXHOURLY 5m", "KXWEEKLY 1h", "KXWEEKLY 5m"}; !slices.Equal(offsets, want) {
		t.Fatalf("follow-ups %v, want %v", offsets, want)
	}
	clock = time.Date(2026, 12, 9, 14, 0, 30, 0, time.UTC)
	tr.Step(ctx)
	md, err := os.ReadFile(filepath.Join(dir, digestDir, "2026-12-09.md"))
	if err != nil {
		t.Fatal(err)
	}
	s := string(md)
	hourly, weekly := strings.Index(s, "| 1 | KXHOURLY |"), strings.Index(s, "| 2 | KXWEEKLY |")
	if hourly < 0 || weekly < hourly {
		t.Errorf("digest:\n%s", s)
	}
	for _, want := range []string{"Kalshi (https://kalshi.com/); public: no", "| 24 | 1 |", "| 18c |", "| 0.14 |", "| 3c |", "public: yes", "Rules: Hourly rule."} {
		if !strings.Contains(s, want) {
			t.Errorf("digest lacks %q:\n%s", want, s)
		}
	}
	if n := testutil.CollectAndCount(reg, "opens_new_series_digest"); n != 2 {
		t.Errorf("digest metric: %d series", n)
	}
	clock = clock.Add(4 * time.Hour)
	tr.Step(ctx)
	if n := testutil.CollectAndCount(reg, "opens_new_series_digest"); n != 0 {
		t.Errorf("digest still shown after %v: %d", digestShown, n)
	}
}

func TestLateQuote(t *testing.T) {
	rule := DefaultQuoteRule()
	s := NewSeriesRecord{T: 1, Ticker: "KXNEW", Title: "New"}
	open := time.Date(2026, 12, 9, 15, 0, 0, 0, time.UTC)
	at := open.Add(15 * time.Minute)
	ms := []kalshi.Market{
		{Ticker: "KXNEW-1-A", YesBid: 100, YesAsk: 9900, YesBidSz: 50000, YesAskSz: 50000}, // 1c/99c stub
		{Ticker: "KXNEW-1-B", YesBid: 4000, YesAsk: 4800, YesBidSz: 2000, YesAskSz: 2000},  // 8c
		{Ticker: "KXNEW-1-C", YesBid: 4000, YesAsk: 4600, YesBidSz: 2000, YesAskSz: 500},   // 6c, but 5 contracts
		{Ticker: "KXNEW-1-D", YesBid: 3000, YesAsk: 3600, YesBidSz: 1500, YesAskSz: 1000},  // 6c, 10 contracts
	}
	q, ok := LateQuote(s, "KXNEW-1", open, ms, rule, at, "rest+15m")
	if !ok || q.Market != "KXNEW-1-D" || !q.Late || q.Source != "rest+15m" || q.T != at.UnixMilli() ||
		q.OpenMs != open.UnixMilli() || q.Event != "KXNEW-1" || q.DetectedMs != 1 {
		t.Errorf("late quote %+v %v", q, ok)
	}
	if _, ok := LateQuote(s, "KXNEW-1", open, ms[:1], rule, at, "rest+5m"); ok {
		t.Error("a stub book is not a quote")
	}
}

// An event handed over by a capture is checked at +5m (nothing), then
// +15m (a quote): it is recorded as the series' first quote, late, and
// not checked again.
func TestTrackerLateQuotes(t *testing.T) {
	dir := t.TempDir()
	open := time.Date(2026, 12, 9, 9, 0, 0, 0, time.UTC)
	clock := open.Add(time.Minute)
	var mu sync.Mutex
	calls := map[string]int{}
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		ev := r.URL.Query().Get("event_ticker")
		mu.Lock()
		calls[ev]++
		mu.Unlock()
		book := ""
		if ev == "KXLATE-1" && !clock.Before(open.Add(15*time.Minute)) {
			book = `,"yes_bid_dollars":"0.4200","yes_bid_size_fp":"30.00","yes_ask_dollars":"0.4800","yes_ask_size_fp":"25.00"`
		}
		fmt.Fprintf(w, `{"markets":[{"ticker":"%s-A","event_ticker":%q,"open_time":"2026-12-09T09:00:00Z"%s}]}`, ev, ev, book)
	}))
	defer srv.Close()
	m := metrics.NewOpens(prometheus.NewRegistry())
	tr := &Tracker{REST: &kalshi.REST{Base: srv.URL, Interval: time.Nanosecond}, Dir: dir, Cfg: DefaultConfig(), Metrics: m,
		Now: func() time.Time { return clock }, Recent: func() []NewSeriesRecord { return nil }}
	nq := &NewSeriesQuotes{Dir: dir, For: 14 * 24 * time.Hour, Metrics: m}
	tr.NewQuotes = nq
	ctx := context.Background()
	rec := NewSeriesRecord{T: open.Add(-time.Hour).UnixMilli(), Ticker: "KXLATE", Title: "Late"}
	tr.WatchLate(rec, "KXLATE-1", open)
	tr.WatchLate(rec, "KXLATE-1", open) // once per event
	// A series quoted meanwhile is dropped without a call.
	tr.WatchLate(NewSeriesRecord{Ticker: "KXDONE"}, "KXDONE-1", open)
	nq.Quoted(NewSeriesQuote{T: open.UnixMilli(), Series: "KXDONE", Market: "KXDONE-0-A", DetectedMs: open.UnixMilli()}, open)

	tr.Step(ctx) // +1m: nothing due
	for _, step := range []time.Duration{5 * time.Minute, 16 * time.Minute, 2 * time.Hour} {
		clock = open.Add(step)
		tr.Step(ctx)
	}
	mu.Lock()
	defer mu.Unlock()
	// KXLATE-1: the +5m and +15m checks, then the late quote's own +5m
	// and +1h follow-ups (taken at the 2 h step).
	if calls["KXLATE-1"] != 4 || calls["KXDONE-1"] != 0 {
		t.Errorf("REST calls %v, want 4 for KXLATE-1 and none for KXDONE-1", calls)
	}
	if len(tr.late) != 0 {
		t.Errorf("still pending: %v", tr.late)
	}
	qs, err := storage.ReadJSONL[NewSeriesQuote](filepath.Join(dir, newQuotesFile))
	if err != nil || len(qs) != 2 {
		t.Fatalf("quotes %+v %v", qs, err)
	}
	q := qs[1]
	if q.Series != "KXLATE" || !q.Late || q.Source != "rest+15m" || q.Market != "KXLATE-1-A" || q.Bid != 4200 || q.Ask != 4800 ||
		q.T != open.Add(16*time.Minute).UnixMilli() || q.OpenMs != open.UnixMilli() {
		t.Errorf("late quote %+v", q)
	}
	if note := lateNote(q); note != " (late, rest+15m, +16 min after open)" {
		t.Errorf("digest note %q", note)
	}
}

// A check fallen far behind is folded into the latest one due: one call.
func TestTrackerLateQuotesCatchUp(t *testing.T) {
	open := time.Date(2026, 12, 9, 9, 0, 0, 0, time.UTC)
	var calls int
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		calls++
		fmt.Fprint(w, `{"markets":[]}`)
	}))
	defer srv.Close()
	m := metrics.NewOpens(prometheus.NewRegistry())
	tr := &Tracker{REST: &kalshi.REST{Base: srv.URL, Interval: time.Nanosecond}, Dir: t.TempDir(), Cfg: DefaultConfig(), Metrics: m,
		Now: func() time.Time { return open.Add(3 * time.Hour) }, Recent: func() []NewSeriesRecord { return nil }}
	tr.NewQuotes = &NewSeriesQuotes{Dir: tr.Dir, For: 14 * 24 * time.Hour, Metrics: m}
	tr.WatchLate(NewSeriesRecord{Ticker: "KXSLOW"}, "KXSLOW-1", open)
	tr.Step(context.Background())
	tr.Step(context.Background())
	if calls != 1 || len(tr.late) != 0 {
		t.Errorf("%d calls, %d pending; want 1 and 0", calls, len(tr.late))
	}
}

// Pending late checks survive a restart: a second Tracker on the same
// directory picks them up where the first left off; one too old is
// dropped.
func TestTrackerLateChecksSurviveRestart(t *testing.T) {
	dir := t.TempDir()
	open := time.Date(2026, 12, 9, 9, 0, 0, 0, time.UTC)
	clock := open
	var mu sync.Mutex
	calls := map[string]int{}
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		ev := r.URL.Query().Get("event_ticker")
		mu.Lock()
		calls[ev]++
		mu.Unlock()
		book := ""
		if ev == "KXA-1" && !clock.Before(open.Add(15*time.Minute)) {
			book = `,"yes_bid_dollars":"0.4200","yes_bid_size_fp":"30.00","yes_ask_dollars":"0.4800","yes_ask_size_fp":"25.00"`
		}
		fmt.Fprintf(w, `{"markets":[{"ticker":"%s-X","event_ticker":%q,"open_time":"2026-12-09T09:00:00Z"%s}]}`, ev, ev, book)
	}))
	defer srv.Close()
	newTracker := func() *Tracker {
		m := metrics.NewOpens(prometheus.NewRegistry())
		tr := &Tracker{REST: &kalshi.REST{Base: srv.URL, Interval: time.Nanosecond}, Dir: dir, Cfg: DefaultConfig(), Metrics: m,
			Now: func() time.Time { return clock }, Recent: func() []NewSeriesRecord { return nil }}
		tr.NewQuotes = &NewSeriesQuotes{Dir: dir, For: 14 * 24 * time.Hour, Metrics: m}
		if err := tr.NewQuotes.Load(clock); err != nil {
			t.Fatal(err)
		}
		if err := tr.Load(); err != nil {
			t.Fatal(err)
		}
		return tr
	}
	saved := func() []lateCheckFile {
		t.Helper()
		b, err := os.ReadFile(filepath.Join(dir, lateChecksFile))
		if err != nil {
			t.Fatal(err)
		}
		var fs []lateCheckFile
		if err := json.Unmarshal(b, &fs); err != nil {
			t.Fatal(err)
		}
		return fs
	}
	ctx := context.Background()

	tr := newTracker()
	tr.WatchLate(NewSeriesRecord{T: open.Add(-time.Hour).UnixMilli(), Ticker: "KXA", Title: "A"}, "KXA-1", open)
	tr.WatchLate(NewSeriesRecord{T: open.Add(-time.Hour).UnixMilli(), Ticker: "KXB", Title: "B"}, "KXB-1", open)
	if fs := saved(); len(fs) != 2 || fs[0].Next != 0 || fs[0].Series.Title != "A" {
		t.Fatalf("saved on add: %+v", fs)
	}
	clock = open.Add(5 * time.Minute)
	tr.Step(ctx) // +5m: nothing yet on either
	if fs := saved(); len(fs) != 2 || fs[0].Next != 1 || fs[1].Next != 1 {
		t.Fatalf("saved after +5m: %+v", fs)
	}

	// Restart: a new Tracker takes the +15m checks.
	clock = open.Add(16 * time.Minute)
	tr2 := newTracker()
	tr2.Step(ctx)
	qs, err := storage.ReadJSONL[NewSeriesQuote](filepath.Join(dir, newQuotesFile))
	if err != nil || len(qs) != 1 || qs[0].Series != "KXA" || qs[0].Source != "rest+15m" {
		t.Fatalf("after restart: quotes %+v %v", qs, err)
	}
	if fs := saved(); len(fs) != 1 || fs[0].Event != "KXB-1" || fs[0].Next != 2 {
		t.Fatalf("saved after +15m: %+v", fs)
	}
	mu.Lock()
	if calls["KXA-1"] != 2 || calls["KXB-1"] != 2 {
		t.Errorf("calls %v: want +5m and +15m for each, none repeated", calls)
	}
	mu.Unlock()

	// A restart long after the last check was due drops it.
	clock = open.Add(time.Hour + followUpGiveUp + time.Minute)
	tr3 := newTracker()
	if len(tr3.late) != 0 || len(saved()) != 0 {
		t.Errorf("stale check kept: %v %+v", tr3.late, saved())
	}
}
