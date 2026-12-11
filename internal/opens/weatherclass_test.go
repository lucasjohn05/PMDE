package opens

import (
	"context"
	"fmt"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"strings"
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
// +5m follow-ups are on file, the +15m follow-up is taken from a fake
// Kalshi, and only the first fires - once.
func TestWeatherClassReplay(t *testing.T) {
	dir := t.TempDir()
	first := time.Date(2026, 12, 10, 15, 0, 5, 0, time.UTC)
	public := []kalshi.SettlementSource{{Name: "NWS", URL: "https://www.weather.gov/"}}
	type syn struct {
		series   string
		perDay   float64
		public   string
		strikes  float64
		bid, ask string // the first-quoted market's book at +15m ("" = no side)
		want     string // CheckWeatherClass's verdict
	}
	cases := []syn{
		{"KXPASS", 24, "yes", 10, "0.4000", "0.4800", ""},
		{"KXFEWEVENTS", 2, "yes", 10, "0.4000", "0.4800", "2.0 events a day (listing)"},
		{"KXPAIDSOURCE", 24, "no", 10, "0.4000", "0.4800", "settlement source not public (no)"},
		{"KXTIGHT", 24, "yes", 10, "0.4400", "0.4800", "+15m spread 4c"},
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
		} else {
			p.Sources = []kalshi.SettlementSource{{Name: "Bloomberg", URL: "https://www.bloomberg.com/"}}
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
			c.series, c.series, c.bid, c.ask)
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
		if c.public != "yes" {
			p.Sources = []kalshi.SettlementSource{{Name: "Bloomberg", URL: "https://www.bloomberg.com/"}}
		}
		if got := CheckWeatherClass(NewSeriesQuote{}, p, f); got != c.want {
			t.Errorf("%s: CheckWeatherClass %q, want %q", c.series, got, c.want)
		}
	}

	reg := prometheus.NewRegistry()
	clock := first.Add(WeatherClassSpreadAfter + 10*time.Second)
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
	tr.Step(ctx) // the +15m follow-ups: KXPASS fires
	ws, err := storage.ReadJSONL[WeatherClass](filepath.Join(dir, weatherClassFile))
	if err != nil || len(ws) != 1 || ws[0].Series != "KXPASS" {
		t.Fatalf("fired: %+v %v", ws, err)
	}
	if w := ws[0]; w.Mechanical != "yes" || w.At15m.Spread != 800 || w.At15m.Offset != "15m" || w.URL != "https://kalshi.com/markets/kxpass" || w.PerDay != 24 {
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
	for k, v := range map[string]string{"series": "KXPASS", "spread_15m": "8c", "strikes": "10", "events_per_day": "24",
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
		{&NewSeriesFollowUp{Spread: 500}, p, "+15m spread 5c"},
		{&NewSeriesFollowUp{Spread: 501}, p, ""},
		{&NewSeriesFollowUp{Missed: true, Spread: -1}, p, "+15m follow-up missed"},
		{nil, p, "no +15m follow-up yet"},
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

// An hourly series quoted late in its hour: its first-quoted event has
// closed by +15m (bid 0, ask $1), so the series' open event decides,
// once it has been open 15 minutes - at +15m it is 5 minutes old and is
// not read. Made (2c median): no fire. Unmade (nothing two-sided):
// fires, once.
func TestWeatherClassClosedEventReadsOpenEvent(t *testing.T) {
	for _, c := range []struct {
		name      string
		openBook  string // the open event's books
		wantFired bool
		wantWhy   string
	}{
		{"made", `"yes_bid_dollars":"0.4800","yes_bid_size_fp":"20.00","yes_ask_dollars":"0.5000","yes_ask_size_fp":"20.00"`, false,
			"+15m: event closed, open event KXHOUR-E2 median spread 2c"},
		{"unmade", `"yes_bid_dollars":"0.0000","yes_bid_size_fp":"0.00","yes_ask_dollars":"0.0300","yes_ask_size_fp":"50.00"`, true, ""},
	} {
		t.Run(c.name, func(t *testing.T) {
			dir := t.TempDir()
			first := time.Date(2026, 12, 10, 15, 50, 0, 0, time.UTC)
			rec := NewSeriesRecord{T: first.Add(-2 * time.Hour).UnixMilli(), Ticker: "KXHOUR", Title: "Hourly thing", Frequency: "hourly"}
			p := NewSeriesProfile{T: first.UnixMilli(), Series: "KXHOUR", Title: rec.Title, Frequency: "hourly", Why: "followup-5m",
				EventsPerDay: 24, From: "frequency", StrikesPerEvent: 6, PublicSource: "yes"}
			q := NewSeriesQuote{T: first.UnixMilli(), Series: "KXHOUR", Title: rec.Title, DetectedMs: rec.T,
				Market: "KXHOUR-E1-T1", Event: "KXHOUR-E1", OpenMs: first.Add(-50 * time.Minute).UnixMilli(), Bid: 4500, Ask: 5000}
			for path, v := range map[string]any{newProfilesFile: p, newQuotesFile: q,
				newFollowUpsFile: NewSeriesFollowUp{Series: "KXHOUR", Offset: "5m", Market: q.Market, Spread: 500}} {
				if err := storage.AppendLine(filepath.Join(dir, path), v); err != nil {
					t.Fatal(err)
				}
			}
			srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
				var ms []string
				if r.URL.Query().Get("event_ticker") == "KXHOUR-E1" {
					for i := range 6 {
						ms = append(ms, fmt.Sprintf(`{"ticker":"KXHOUR-E1-T%d","event_ticker":"KXHOUR-E1","status":"finalized",`+
							`"open_time":"2026-12-10T15:00:00Z","close_time":"2026-12-10T16:00:00Z",`+
							`"yes_bid_dollars":"0.0000","yes_bid_size_fp":"0.00","yes_ask_dollars":"1.0000","yes_ask_size_fp":"0.00"}`, i+1))
					}
				} else if r.URL.Query().Get("series_ticker") == "KXHOUR" && r.URL.Query().Get("status") == "open" {
					for i := range 6 {
						ms = append(ms, fmt.Sprintf(`{"ticker":"KXHOUR-E2-T%d","event_ticker":"KXHOUR-E2","status":"active",`+
							`"open_time":"2026-12-10T16:00:00Z","close_time":"2026-12-10T17:00:00Z",%s}`, i+1, c.openBook))
					}
				}
				fmt.Fprintf(w, `{"markets":[%s]}`, strings.Join(ms, ","))
			}))
			defer srv.Close()
			clock := first.Add(WeatherClassSpreadAfter + 10*time.Second) // 16:05:10, E2 5 min old
			reg := prometheus.NewRegistry()
			tr := &Tracker{REST: &kalshi.REST{Base: srv.URL, Interval: time.Nanosecond}, Dir: dir, Cfg: DefaultConfig(),
				Metrics: metrics.NewOpens(reg), Now: func() time.Time { return clock },
				Recent: func() []NewSeriesRecord { return []NewSeriesRecord{rec} }}
			if err := tr.Load(); err != nil {
				t.Fatal(err)
			}
			tr.Step(context.Background())
			tr.Step(context.Background())
			fs, _ := storage.ReadJSONL[NewSeriesFollowUp](filepath.Join(dir, newFollowUpsFile))
			if f := fs[len(fs)-1]; f.Offset != "5m" {
				t.Fatalf("+15m taken while the open event was 5 minutes old: %+v", f)
			}
			clock = time.Date(2026, 12, 10, 16, 15, 10, 0, time.UTC)
			tr.Step(context.Background())
			fs, _ = storage.ReadJSONL[NewSeriesFollowUp](filepath.Join(dir, newFollowUpsFile))
			f := fs[len(fs)-1]
			if f.Offset != "15m" || !f.Closed || f.OpenEvent != "KXHOUR-E2" || f.OpenMarkets != 6 ||
				f.OpenEventOpenMs != time.Date(2026, 12, 10, 16, 0, 0, 0, time.UTC).UnixMilli() {
				t.Fatalf("+15m follow-up %+v", f)
			}
			if why := CheckWeatherClass(q, &p, &f); why != c.wantWhy {
				t.Errorf("why %q, want %q", why, c.wantWhy)
			}
			ws, _ := readOptional[WeatherClass](filepath.Join(dir, weatherClassFile))
			if (len(ws) == 1) != c.wantFired || len(ws) > 1 {
				t.Fatalf("fired %+v, want fired=%v", ws, c.wantFired)
			}
			if c.wantFired {
				want := "none two-sided (first-quoted event closed; open event KXHOUR-E2, 6 markets)"
				if got := ws[0].metric().Spread15m; got != want {
					t.Errorf("spread label %q, want %q", got, want)
				}
			}
		})
	}
}

// The source condition: listed public; else a public agency in the
// primary rules; else Kalshi-only or blank is unknown and passes with a
// note; a paid vendor fails.
func TestWeatherClassPublic(t *testing.T) {
	kalshiOnly := []kalshi.SettlementSource{{Name: "Kalshi", URL: "https://kalshi.com"}}
	paid := []kalshi.SettlementSource{{Name: "Bloomberg", URL: "https://www.bloomberg.com/"}}
	chicago := "If the temperature recorded at Chicago Metro Area for Dec 10, 2026 at 1 PM EST as reported by Synoptic Data, is above 42.99°, then the market resolves to Yes."
	for _, c := range []struct {
		name string
		p    NewSeriesProfile
		ok   bool
		note string
	}{
		{"listed public", NewSeriesProfile{PublicSource: "yes"}, true, ""},
		{"KXTEMPCHIHS: Kalshi listed, rules name Synoptic Data", NewSeriesProfile{PublicSource: "no", Sources: kalshiOnly, Rules: chicago},
			true, "public per the rules: Synoptic Data"},
		{"Kalshi listed, rules name NWS", NewSeriesProfile{PublicSource: "no", Sources: kalshiOnly,
			Rules: "Resolves on the NWS Daily Climate Report."}, true, "public per the rules: NWS"},
		{"paid listed, rules name BLS", NewSeriesProfile{PublicSource: "no", Sources: paid, Rules: "as first released by the BLS"},
			true, "public per the rules: BLS"},
		{"Kalshi listed, nothing in rules", NewSeriesProfile{PublicSource: "no", Sources: kalshiOnly, Rules: "Resolves Yes if it happens."},
			true, "settlement source unknown, check rules"},
		{"blank", NewSeriesProfile{PublicSource: "unknown"}, true, "settlement source unknown, check rules"},
		{"paid, nothing in rules", NewSeriesProfile{PublicSource: "no", Sources: paid, Rules: "Per the Bloomberg terminal."}, false, ""},
		{"acronym inside a word does not count", NewSeriesProfile{PublicSource: "no", Sources: paid, Rules: "The BLSX index."}, false, ""},
	} {
		if v := weatherClassPublic(c.p); v.ok != c.ok || v.note != c.note {
			t.Errorf("%s: %+v, want ok %v note %q", c.name, v, c.ok, c.note)
		}
	}
	w := WeatherClass{Sources: kalshiOnly, SourceNote: "settlement source unknown, check rules"}
	if got := w.metric().Source; got != "Kalshi https://kalshi.com (settlement source unknown, check rules)" {
		t.Errorf("source label %q", got)
	}
}

// A series past its new-series window (Cfg.NewSeriesFor) never fires,
// even when everything else qualifies and an update reaches it: here a
// +15m follow-up on file says wide, and the +24h follow-up of a quote
// near the end of the window refreshes the profile after the window has
// run out. The same series a minute inside the window fires.
func TestWeatherClassOnlyWithinNewSeriesWindow(t *testing.T) {
	for _, c := range []struct {
		name      string
		age       time.Duration // since detection, at the +24h follow-up
		wantFired bool
	}{
		{"past the window", DefaultConfig().NewSeriesFor + time.Minute, false},
		{"inside the window", DefaultConfig().NewSeriesFor - time.Minute, true},
	} {
		t.Run(c.name, func(t *testing.T) {
			dir := t.TempDir()
			clock := time.Date(2026, 12, 11, 12, 0, 0, 0, time.UTC)
			first := clock.Add(-24*time.Hour - 30*time.Second)
			detected := clock.Add(-c.age)
			rec := NewSeriesRecord{T: detected.UnixMilli(), Ticker: "KXOLD", Title: "Old thing", Frequency: "hourly"}
			p := NewSeriesProfile{T: first.UnixMilli(), Series: "KXOLD", Title: rec.Title, Frequency: "hourly",
				EventsPerDay: 24, From: "frequency", StrikesPerEvent: 6, PublicSource: "yes"}
			q := NewSeriesQuote{T: first.UnixMilli(), Series: "KXOLD", Title: rec.Title, DetectedMs: rec.T,
				Market: "KXOLD-E1-T1", Event: "KXOLD-E1", OpenMs: first.Add(-time.Minute).UnixMilli(), Bid: 4000, Ask: 5000}
			for _, v := range []any{
				NewSeriesFollowUp{Series: "KXOLD", Offset: "5m", Market: q.Market, Spread: 1000},
				NewSeriesFollowUp{Series: "KXOLD", Offset: "1h", Market: q.Market, Spread: 1000},
				NewSeriesFollowUp{Series: "KXOLD", Offset: weatherSpreadOffset, Market: q.Market, Spread: 1000},
			} {
				if err := storage.AppendLine(filepath.Join(dir, newFollowUpsFile), v); err != nil {
					t.Fatal(err)
				}
			}
			for path, v := range map[string]any{newProfilesFile: p, newQuotesFile: q} {
				if err := storage.AppendLine(filepath.Join(dir, path), v); err != nil {
					t.Fatal(err)
				}
			}
			srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
				fmt.Fprint(w, `{"markets":[{"ticker":"KXOLD-E1-T1","event_ticker":"KXOLD-E1","open_time":"2026-12-10T11:00:00Z",`+
					`"yes_bid_dollars":"0.4000","yes_bid_size_fp":"20.00","yes_ask_dollars":"0.5000","yes_ask_size_fp":"20.00"}]}`)
			}))
			defer srv.Close()
			tr := &Tracker{REST: &kalshi.REST{Base: srv.URL, Interval: time.Nanosecond}, Dir: dir, Cfg: DefaultConfig(),
				Metrics: metrics.NewOpens(prometheus.NewRegistry()), Now: func() time.Time { return clock },
				Recent: func() []NewSeriesRecord { return nil }}
			// Started before the +24h follow-up was due, so it is taken.
			clock = first.Add(time.Hour)
			if err := tr.Load(); err != nil {
				t.Fatal(err)
			}
			clock = first.Add(24*time.Hour + 30*time.Second)
			tr.Step(context.Background())
			fs, _ := storage.ReadJSONL[NewSeriesFollowUp](filepath.Join(dir, newFollowUpsFile))
			if f := fs[len(fs)-1]; f.Offset != "24h" {
				t.Fatalf("+24h follow-up not taken: %+v", f)
			}
			ws, _ := readOptional[WeatherClass](filepath.Join(dir, weatherClassFile))
			if fired := len(ws) == 1; fired != c.wantFired || len(ws) > 1 {
				t.Errorf("fired %+v, want fired=%v", ws, c.wantFired)
			}
		})
	}
}
