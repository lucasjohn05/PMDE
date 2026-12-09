package opens

import (
	"context"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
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
	tr.Step(ctx) // the +5m and +1h follow-ups (the +5m refreshes the profile); no digest before 14:00
	if !tr.Single("KXHOURLY") || tr.Single("KXWEEKLY") {
		t.Errorf("single: hourly %v weekly %v", tr.Single("KXHOURLY"), tr.Single("KXWEEKLY"))
	}
	if n := testutil.CollectAndCount(reg, "opens_new_series_quoted"); n != 1 {
		t.Errorf("KXHOURLY (24 a day) should be promoted to the single alert; %d exposed", n)
	}
	fus, _ := storage.ReadJSONL[NewSeriesFollowUp](filepath.Join(dir, newFollowUpsFile))
	if len(fus) != 4 {
		t.Fatalf("want 5m and 1h for both series, got %+v", fus)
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
