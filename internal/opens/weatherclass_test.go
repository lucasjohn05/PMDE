package opens

import (
	"context"
	"fmt"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"testing"
	"time"

	"github.com/lucasjohn05/pmde/internal/kalshi"
	"github.com/lucasjohn05/pmde/internal/metrics"
	"github.com/lucasjohn05/pmde/internal/storage"
	"github.com/prometheus/client_golang/prometheus"
	"github.com/prometheus/client_golang/prometheus/testutil"
)

// One synthetic series meets all four criteria; each of the others
// fails exactly one. Replayed through the Tracker: the profiles and the
// +5m follow-ups are on file, the +1h follow-up is taken from a fake
// Kalshi, and only the first fires - once.
func TestWeatherClassReplay(t *testing.T) {
	dir := t.TempDir()
	first := time.Date(2026, 12, 10, 15, 0, 5, 0, time.UTC)
	public := []kalshi.SettlementSource{{Name: "NWS", URL: "https://www.weather.gov/"}}
	type syn struct {
		series      string
		perDay      float64
		public      string
		strikes     float64
		bid1h, ask1 string // the first-quoted market's book at +1h ("" = no side)
		want        string // CheckWeatherClass's verdict
	}
	cases := []syn{
		{"KXPASS", 24, "yes", 10, "0.4000", "0.4800", ""},
		{"KXFEWEVENTS", 2, "yes", 10, "0.4000", "0.4800", "2.0 events a day (listing)"},
		{"KXPAIDSOURCE", 24, "no", 10, "0.4000", "0.4800", "settlement source not public (no)"},
		{"KXTIGHT", 24, "yes", 10, "0.4400", "0.4800", "+1h spread 4c"},
		{"KXFEWSTRIKES", 24, "yes", 3, "0.4000", "0.4800", "3 strikes per event"},
	}
	var recent []NewSeriesRecord
	for _, c := range cases {
		rec := NewSeriesRecord{T: first.Add(-2 * time.Hour).UnixMilli(), Ticker: c.series, Title: "Title " + c.series, Frequency: "hourly"}
		recent = append(recent, rec)
		p := NewSeriesProfile{T: first.UnixMilli(), Series: c.series, Title: rec.Title, Frequency: "hourly", Why: "followup-5m",
			EventsPerDay: c.perDay, From: "listing", CloseTimes: 24, StrikesPerEvent: c.strikes, PublicSource: c.public}
		if c.public == "yes" {
			p.Sources = public
		}
		q := NewSeriesQuote{T: first.UnixMilli(), Series: c.series, Title: rec.Title, DetectedMs: rec.T,
			Market: c.series + "-E1-T1", Event: c.series + "-E1", OpenMs: first.Add(-5 * time.Second).UnixMilli(),
			Bid: 4500, Ask: 5000, BidSz: 2000, AskSz: 2000}
		for path, v := range map[string]any{
			newProfilesFile:  p,
			newQuotesFile:    q,
			newFollowUpsFile: NewSeriesFollowUp{Series: c.series, Offset: "5m", Market: q.Market, Spread: 500},
		} {
			if err := storage.AppendLine(filepath.Join(dir, path), v); err != nil {
				t.Fatal(err)
			}
		}
	}
	if err := storage.AppendLine(filepath.Join(dir, newOpeningsFile), NewSeriesOpening{Series: "KXPASS", Mechanical: "yes"}); err != nil {
		t.Fatal(err)
	}
	book := map[string]syn{}
	for _, c := range cases {
		book[c.series+"-E1"] = c
	}
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		c := book[r.URL.Query().Get("event_ticker")]
		fmt.Fprintf(w, `{"markets":[{"ticker":"%s-E1-T1","event_ticker":"%s-E1","open_time":"2026-12-10T15:00:00Z",`+
			`"yes_bid_dollars":%q,"yes_bid_size_fp":"20.00","yes_ask_dollars":%q,"yes_ask_size_fp":"20.00"}]}`,
			c.series, c.series, c.bid1h, c.ask1)
	}))
	defer srv.Close()

	for _, c := range cases {
		f := &NewSeriesFollowUp{Spread: -1}
		if c.series == "KXTIGHT" {
			f.Spread = 400
		} else {
			f.Spread = 800
		}
		var p *NewSeriesProfile
		p = &NewSeriesProfile{EventsPerDay: c.perDay, From: "listing", CloseTimes: 24, PublicSource: c.public, StrikesPerEvent: c.strikes}
		if got := CheckWeatherClass(NewSeriesQuote{}, p, f); got != c.want {
			t.Errorf("%s: CheckWeatherClass %q, want %q", c.series, got, c.want)
		}
	}

	reg := prometheus.NewRegistry()
	clock := first.Add(time.Hour + 10*time.Second)
	newTracker := func(reg *prometheus.Registry) *Tracker {
		tr := &Tracker{REST: &kalshi.REST{Base: srv.URL, Interval: time.Nanosecond}, Dir: dir, Cfg: DefaultConfig(),
			Metrics: metrics.NewOpens(reg), Now: func() time.Time { return clock }, Recent: func() []NewSeriesRecord { return recent }}
		if err := tr.Load(); err != nil {
			t.Fatal(err)
		}
		return tr
	}
	tr := newTracker(reg)
	ctx := context.Background()
	tr.Step(ctx) // first quotes known
	tr.Step(ctx) // the +1h follow-ups: KXPASS fires
	ws, err := storage.ReadJSONL[WeatherClass](filepath.Join(dir, weatherClassFile))
	if err != nil || len(ws) != 1 || ws[0].Series != "KXPASS" {
		t.Fatalf("fired: %+v %v", ws, err)
	}
	if w := ws[0]; w.Mechanical != "yes" || w.Spread1h != 800 || w.URL != "https://kalshi.com/markets/kxpass" || w.PerDay != 24 {
		t.Errorf("record %+v", w)
	}
	if n := testutil.CollectAndCount(reg, "opens_weather_class"); n != 1 {
		t.Fatalf("opens_weather_class: %d series exposed, want 1", n)
	}
	mfs, err := reg.Gather()
	if err != nil {
		t.Fatal(err)
	}
	got := map[string]string{}
	for _, mf := range mfs {
		if mf.GetName() == "opens_weather_class" {
			for _, l := range mf.GetMetric()[0].GetLabel() {
				got[l.GetName()] = l.GetValue()
			}
		}
	}
	for k, v := range map[string]string{"series": "KXPASS", "spread_1h": "8c", "strikes": "10", "events_per_day": "24",
		"mechanical": "yes", "first_quote": "KXPASS-E1-T1 45c x 20 / 50c x 20", "source": "NWS https://www.weather.gov/",
		"url": "https://kalshi.com/markets/kxpass", "title": "Title KXPASS"} {
		if got[k] != v {
			t.Errorf("label %s = %q, want %q", k, got[k], v)
		}
	}

	// Once: a later update (the +24h follow-up refreshes the profile) and
	// a restart do not fire it again; the restart keeps it exposed for
	// its day, and it is gone after.
	clock = first.Add(24*time.Hour + time.Minute)
	tr.Step(ctx)
	reg2 := prometheus.NewRegistry()
	clock = first.Add(2 * time.Hour)
	tr2 := newTracker(reg2)
	tr2.Step(ctx)
	if ws, _ := storage.ReadJSONL[WeatherClass](filepath.Join(dir, weatherClassFile)); len(ws) != 1 {
		t.Errorf("fired again: %+v", ws)
	}
	if n := testutil.CollectAndCount(reg2, "opens_weather_class"); n != 1 {
		t.Errorf("after restart: %d exposed, want 1", n)
	}
	clock = first.Add(26 * time.Hour)
	tr2.Step(ctx)
	if n := testutil.CollectAndCount(reg2, "opens_weather_class"); n != 0 {
		t.Errorf("still exposed after %v: %d", weatherClassShown, n)
	}
}

// One-sided or empty an hour on counts as wide; a missed follow-up or
// an unknown events-per-day does not qualify.
func TestCheckWeatherClassEdges(t *testing.T) {
	p := &NewSeriesProfile{EventsPerDay: 24, From: "listing", CloseTimes: 24, PublicSource: "yes", StrikesPerEvent: 5}
	for _, c := range []struct {
		f    *NewSeriesFollowUp
		p    *NewSeriesProfile
		want string
	}{
		{&NewSeriesFollowUp{Spread: -1, Bid: 4000}, p, ""},
		{&NewSeriesFollowUp{Spread: -1}, p, ""},
		{&NewSeriesFollowUp{Spread: 500}, p, "+1h spread 5c"},
		{&NewSeriesFollowUp{Spread: 501}, p, ""},
		{&NewSeriesFollowUp{Missed: true, Spread: -1}, p, "+1h follow-up missed"},
		{nil, p, "no +1h follow-up yet"},
		{&NewSeriesFollowUp{Spread: 900}, &NewSeriesProfile{EventsPerDay: 24, PublicSource: "yes", StrikesPerEvent: 5}, "events per day unknown"},
		{&NewSeriesFollowUp{Spread: 900}, &NewSeriesProfile{EventsPerDay: 6, From: "frequency", PublicSource: "yes", StrikesPerEvent: 5}, ""},
		// KXMEDIACOVER on 12-10: 6 events, 2 close times 2 h apart in 2028.
		{&NewSeriesFollowUp{Spread: 1000}, &NewSeriesProfile{EventsPerDay: 36, From: "listing", CloseTimes: 2, Frequency: "one_off",
			PublicSource: "yes", StrikesPerEvent: 12}, "events per day unknown"},
		{&NewSeriesFollowUp{Spread: 1000}, &NewSeriesProfile{EventsPerDay: 36, From: "listing", CloseTimes: 2, Frequency: "hourly",
			PublicSource: "yes", StrikesPerEvent: 12}, ""},
		{&NewSeriesFollowUp{Spread: 1000}, &NewSeriesProfile{EventsPerDay: 24, From: "listing", CloseTimes: 2, Frequency: "daily",
			PublicSource: "yes", StrikesPerEvent: 12}, "1.0 events a day (frequency)"},
	} {
		if got := CheckWeatherClass(NewSeriesQuote{}, c.p, c.f); got != c.want {
			t.Errorf("%+v %+v: %q, want %q", c.f, c.p, got, c.want)
		}
	}
}
