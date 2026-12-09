// Package opens is the open scanner: it finds Kalshi markets about to
// open, records their order books through the open, joins the result
// with how the markets settled, and ranks series by how crude and how
// consistent their opening quotes are. It records and reports only;
// nothing here places an order.
//
// Layout, under <data-dir>/opens:
//
//	series/<YYYY-MM-DD>.jsonl        daily snapshot of Kalshi's series list
//	new_series.jsonl                 series first seen after the first snapshot
//	events.jsonl                     events of the markets scheduled
//	events/<series>/<YYYY-MM-DD>.jsonl   captured book events (EventRecord)
//	captures.jsonl                   one line per finished capture
//	backfill.jsonl                   one row per market: opening quote and result
package opens

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"math"
	"os"
	"strings"
	"time"

	"go.yaml.in/yaml/v3"

	"github.com/lucasjohn05/pmde/internal/storage"
)

// Config is the open scanner's YAML config.
type Config struct {
	// Series is the allowlist: series tickers whose market opens are
	// captured and whose settled markets are backfilled.
	Series []string

	// BackfillOnly are series that are backfilled and reported on but
	// not captured: no sizes, but their results, opening prices and
	// trades.
	BackfillOnly []string

	// IncludeNewSeries also captures series first seen within
	// NewSeriesFor, at most MaxNewSeries of them (the most recent).
	IncludeNewSeries bool
	NewSeriesFor     time.Duration
	MaxNewSeries     int

	// Lead is how long before open_time a capture subscribes; Window how
	// long after open_time it records.
	Lead, Window time.Duration

	// SeriesWindows records some series for longer than Window: a
	// series whose ticker starts with Prefix records for that Window
	// (the longest matching prefix wins). Only the recording changes;
	// rungs are still grouped into events over Window, and the
	// backfill's flow window is still Window. See WindowFor.
	SeriesWindows []SeriesWindow

	// Sessions are series whose markets are recorded for their whole
	// trading session, from open_time (or from when the scanner sees
	// them open) to close_time, to sessions/<series>/<event>.jsonl. This
	// is separate from the open capture and does not change it: the
	// same markets' opens are still captured, for Window, if the series
	// is also in Series. Session connections are not counted in
	// MaxConcurrent. See Sessions.
	Sessions []string

	// MaxConcurrent caps captures running at once. A capture is one
	// websocket connection covering the rungs of one event that open
	// together; an event past the cap is skipped whole and counted.
	MaxConcurrent int

	// MarketPoll and SeriesPoll are how often the unopened markets of
	// the watched series, and the series list, are polled.
	MarketPoll, SeriesPoll time.Duration

	// Quote is what counts as a two-sided quote, in every command.
	Quote QuoteRule

	// BadMaker is when pmde-opens badmakers flags a series.
	BadMaker BadMakerRule

	// Screen is the screening band the report and triage flag
	// candidates with (see ScreenRule).
	Screen ScreenRule
}

// SeriesWindow is one series_windows entry.
type SeriesWindow struct {
	Prefix string
	Window time.Duration
}

// WindowFor is how long after open_time a capture of the series records.
func (c Config) WindowFor(series string) time.Duration {
	w, best := c.Window, -1
	for _, sw := range c.SeriesWindows {
		if strings.HasPrefix(series, sw.Prefix) && len(sw.Prefix) > best {
			w, best = sw.Window, len(sw.Prefix)
		}
	}
	return w
}

// DefaultConfig is what an empty config file means, except that Series
// is then empty and only new series are captured.
func DefaultConfig() Config {
	return Config{
		IncludeNewSeries: true,
		NewSeriesFor:     14 * 24 * time.Hour,
		MaxNewSeries:     100,
		Lead:             5 * time.Second,
		Window:           60 * time.Second,
		MaxConcurrent:    50,
		MarketPoll:       time.Minute,
		SeriesPoll:       15 * time.Minute,
		Quote:            DefaultQuoteRule(),
		BadMaker:         DefaultBadMakerRule(),
		Screen:           DefaultScreenRule(),
	}
}

// configFile is the YAML shape. Durations are strings ("5s", "15m"), or
// a number of days for new_series_days.
type configFile struct {
	Series           []string `yaml:"series"`
	BackfillOnly     []string `yaml:"backfill_only"`
	Sessions         []string `yaml:"sessions"`
	IncludeNewSeries *bool    `yaml:"include_new_series"`
	NewSeriesDays    *int     `yaml:"new_series_days"`
	MaxNewSeries     *int     `yaml:"max_new_series"`
	Lead             string   `yaml:"lead"`
	Window           string   `yaml:"window"`
	SeriesWindows    []struct {
		Prefix string `yaml:"prefix"`
		Window string `yaml:"window"`
	} `yaml:"series_windows"`
	MaxConcurrent *int   `yaml:"max_concurrent"`
	MarketPoll    string `yaml:"market_poll"`
	SeriesPoll    string `yaml:"series_poll"`
	Quote         *struct {
		MaxSpreadBps *int     `yaml:"max_spread_bps"`
		MinSize      *float64 `yaml:"min_size"` // contracts
	} `yaml:"quote"`
	Screen *struct {
		MinWindowNotional *float64 `yaml:"min_window_notional"`
		MaxWindowNotional *float64 `yaml:"max_window_notional"`
		MinTopQuoterShare *float64 `yaml:"min_top_quoter_share"`
		MinSpreadBps      *float64 `yaml:"min_spread_bps"`
	} `yaml:"screen"`
	BadMaker *struct {
		WindowDays        *int     `yaml:"window_days"`
		MinQuotedShare    *float64 `yaml:"min_quoted_share"`
		MinMedianCapacity *float64 `yaml:"min_median_capacity"`
		MinModalShare     *float64 `yaml:"min_modal_share"`
		MinEvents         *int     `yaml:"min_events"`
		WingInterval      *float64 `yaml:"wing_interval"`
		NotifyEveryDays   *int     `yaml:"notify_every_days"`
	} `yaml:"bad_maker"`
}

// LoadConfig reads and validates a scanner config file.
func LoadConfig(path string) (Config, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return Config{}, fmt.Errorf("reading opens config: %w", err)
	}
	c, err := ParseConfig(data)
	if err != nil {
		return Config{}, fmt.Errorf("%s: %w", path, err)
	}
	return c, nil
}

// The account's websocket connection budget. Kalshi limits concurrent
// connections per user, across all of the account's API keys: 200 on
// the Basic, Advanced and Expert tiers (docs.kalshi.com, "Rate limits";
// a handshake past it gets 429). pmde, the scanner and mm_live all
// trade or record on one account, so the scanner's own worst case
// (MaxConcurrent captures plus the session cap) must leave room for
// pmde and for live trading: ParseConfig refuses a max_concurrent that
// doesn't (decided 2026-12-09).
const (
	KalshiConnectionLimit = 200
	// PMDEConnections is pmde's allowance: one connection per Kalshi
	// market in pairs.yaml (2 in Dec 2026; TestPairsWithinPMDEAllowance
	// keeps the file within it).
	PMDEConnections = 4
	// LiveTradingReserve is kept free for mm_live (2 connections) and
	// its reconnects.
	LiveTradingReserve = 10
)

// ConnectionBudget is the scanner's worst case at maxConcurrent plus
// pmde's allowance and the live-trading reserve.
func ConnectionBudget(maxConcurrent int) int {
	return maxConcurrent + maxSessionRecordings + PMDEConnections + LiveTradingReserve
}

// ParseConfig parses and validates a scanner config:
//
//	series: [KXHIGHNY, KXHIGHCHI]
//	backfill_only: [KXCS2MAP]
//	sessions: [KXAAAGASD]
//	include_new_series: true
//	new_series_days: 14
//	max_new_series: 100
//	lead: 5s
//	window: 60s
//	series_windows:
//	  - {prefix: KXAAAGASCD, window: 30m}
//	max_concurrent: 50
//	market_poll: 1m
//	series_poll: 15m
//	quote:
//	  max_spread_bps: 1000
//	  min_size: 10
//
// Everything but series has a default (DefaultConfig). Unknown keys are
// errors, as in the pair config.
func ParseConfig(data []byte) (Config, error) {
	dec := yaml.NewDecoder(bytes.NewReader(data))
	dec.KnownFields(true)
	var f configFile
	if err := dec.Decode(&f); err != nil && !errors.Is(err, io.EOF) {
		return Config{}, fmt.Errorf("parsing opens config: %w", err)
	}
	c := DefaultConfig()
	seen := map[string]bool{}
	for _, s := range f.Series {
		switch {
		case !storage.SafeComponent(s):
			// It becomes a directory name and a URL path segment.
			return Config{}, fmt.Errorf("series %q is not a series ticker (letters, digits, '.', '_', '-')", s)
		case seen[s]:
			return Config{}, fmt.Errorf("series %q is listed twice", s)
		}
		seen[s] = true
		c.Series = append(c.Series, s)
	}
	for _, s := range f.BackfillOnly {
		switch {
		case !storage.SafeComponent(s):
			return Config{}, fmt.Errorf("backfill_only: %q is not a series ticker", s)
		case seen[s]:
			return Config{}, fmt.Errorf("series %q is listed twice (in series or backfill_only)", s)
		}
		seen[s] = true
		c.BackfillOnly = append(c.BackfillOnly, s)
	}
	seenSession := map[string]bool{}
	for _, s := range f.Sessions {
		switch {
		case !storage.SafeComponent(s):
			return Config{}, fmt.Errorf("sessions: %q is not a series ticker", s)
		case seenSession[s]:
			return Config{}, fmt.Errorf("sessions: %q is listed twice", s)
		}
		seenSession[s] = true
		c.Sessions = append(c.Sessions, s)
	}
	if f.IncludeNewSeries != nil {
		c.IncludeNewSeries = *f.IncludeNewSeries
	}
	if f.NewSeriesDays != nil {
		if *f.NewSeriesDays < 1 {
			return Config{}, errors.New("new_series_days must be at least 1")
		}
		c.NewSeriesFor = time.Duration(*f.NewSeriesDays) * 24 * time.Hour
	}
	if f.MaxNewSeries != nil {
		if *f.MaxNewSeries < 0 {
			return Config{}, errors.New("max_new_series must not be negative")
		}
		c.MaxNewSeries = *f.MaxNewSeries
	}
	if f.MaxConcurrent != nil {
		if *f.MaxConcurrent < 1 {
			return Config{}, errors.New("max_concurrent must be at least 1")
		}
		c.MaxConcurrent = *f.MaxConcurrent
	}
	if n := ConnectionBudget(c.MaxConcurrent); n > KalshiConnectionLimit {
		return Config{}, fmt.Errorf("max_concurrent %d: captures + %d sessions + pmde's %d + the %d reserved for live trading is %d, over Kalshi's %d connections per account",
			c.MaxConcurrent, maxSessionRecordings, PMDEConnections, LiveTradingReserve, n, KalshiConnectionLimit)
	}
	for _, d := range []struct {
		name string
		s    string
		min  time.Duration
		dst  *time.Duration
	}{
		{"lead", f.Lead, time.Second, &c.Lead},
		{"window", f.Window, time.Second, &c.Window},
		{"market_poll", f.MarketPoll, 5 * time.Second, &c.MarketPoll},
		{"series_poll", f.SeriesPoll, time.Minute, &c.SeriesPoll},
	} {
		if d.s == "" {
			continue
		}
		v, err := time.ParseDuration(d.s)
		if err != nil {
			return Config{}, fmt.Errorf("%s: %w", d.name, err)
		}
		if v < d.min {
			return Config{}, fmt.Errorf("%s must be at least %v", d.name, d.min)
		}
		*d.dst = v
	}
	seenPrefix := map[string]bool{}
	for _, sw := range f.SeriesWindows {
		if sw.Prefix == "" || seenPrefix[sw.Prefix] {
			return Config{}, fmt.Errorf("series_windows: prefix %q is empty or listed twice", sw.Prefix)
		}
		seenPrefix[sw.Prefix] = true
		v, err := time.ParseDuration(sw.Window)
		if err != nil {
			return Config{}, fmt.Errorf("series_windows %s: %w", sw.Prefix, err)
		}
		// A capture is one connection for its whole window; 2h is far
		// past any opening quote and keeps a typo from holding slots.
		if v < c.Window || v > 2*time.Hour {
			return Config{}, fmt.Errorf("series_windows %s: window must be between window (%v) and 2h", sw.Prefix, c.Window)
		}
		c.SeriesWindows = append(c.SeriesWindows, SeriesWindow{Prefix: sw.Prefix, Window: v})
	}
	if sc := f.Screen; sc != nil {
		r := &c.Screen
		for _, v := range []struct {
			name string
			src  *float64
			dst  *float64
		}{
			{"min_window_notional", sc.MinWindowNotional, &r.MinWindowNotional},
			{"max_window_notional", sc.MaxWindowNotional, &r.MaxWindowNotional},
			{"min_top_quoter_share", sc.MinTopQuoterShare, &r.MinTopQuoterShare},
			{"min_spread_bps", sc.MinSpreadBps, &r.MinSpreadBps},
		} {
			if v.src != nil {
				if *v.src < 0 {
					return Config{}, fmt.Errorf("screen.%s must not be negative", v.name)
				}
				*v.dst = *v.src
			}
		}
		if r.MinTopQuoterShare > 1 {
			return Config{}, errors.New("screen.min_top_quoter_share is a share, at most 1")
		}
		if r.MaxWindowNotional < r.MinWindowNotional {
			return Config{}, errors.New("screen.max_window_notional is below min_window_notional")
		}
	}
	if q := f.Quote; q != nil {
		if q.MaxSpreadBps != nil {
			if *q.MaxSpreadBps < 1 || *q.MaxSpreadBps > 9999 {
				return Config{}, errors.New("quote.max_spread_bps must be between 1 and 9999")
			}
			c.Quote.MaxSpreadBps = *q.MaxSpreadBps
		}
		if q.MinSize != nil {
			// At least one contract: a fraction of a contract is
			// never a quote.
			if *q.MinSize < 1 || *q.MinSize > 1e9 {
				return Config{}, errors.New("quote.min_size must be at least 1 contract")
			}
			c.Quote.MinSizeCenti = int64(math.Round(*q.MinSize * 100))
		}
	}
	if b := f.BadMaker; b != nil {
		r := &c.BadMaker
		for _, v := range []struct {
			name     string
			src      *float64
			dst      *float64
			min, max float64
		}{
			{"min_quoted_share", b.MinQuotedShare, &r.MinQuotedShare, 0, 1},
			{"min_median_capacity", b.MinMedianCapacity, &r.MinMedianCapacity, 0, math.Inf(1)},
			{"min_modal_share", b.MinModalShare, &r.MinModalShare, 0, 1},
			{"wing_interval", b.WingInterval, &r.WingInterval, 0.5, 0.999},
		} {
			if v.src == nil {
				continue
			}
			if *v.src < v.min || *v.src > v.max {
				return Config{}, fmt.Errorf("bad_maker.%s must be between %v and %v", v.name, v.min, v.max)
			}
			*v.dst = *v.src
		}
		for _, v := range []struct {
			name string
			src  *int
			dst  *int
			min  int
		}{
			{"window_days", b.WindowDays, &r.WindowDays, 1},
			{"min_events", b.MinEvents, &r.MinEvents, 1},
			// The alert fires until a day before the next notification
			// may go out, so it needs two days at least.
			{"notify_every_days", b.NotifyEveryDays, &r.NotifyEveryDays, 2},
		} {
			if v.src == nil {
				continue
			}
			if *v.src < v.min {
				return Config{}, fmt.Errorf("bad_maker.%s must be at least %d", v.name, v.min)
			}
			*v.dst = *v.src
		}
	}
	if len(c.Series) == 0 && !c.IncludeNewSeries {
		return Config{}, errors.New("nothing to scan: no series listed and include_new_series is false")
	}
	return c, nil
}
