package opens

import (
	"fmt"
	"net/url"
	"regexp"
	"strings"
	"time"

	"github.com/lucasjohn05/pmde/internal/kalshi"
	"github.com/lucasjohn05/pmde/internal/metrics"
)

// The weather-class alert (user, 2026-12-10; an alerting-only exception
// to the feature freeze): a new series that looks like Kalshi's hourly
// temperature markets did for Philip Lesniak - many events a day, many
// strikes, a public settlement source, and a book still wide an hour
// after the first quote. It fires once per series, through the Grafana
// rule pmde-weather-class (email).
//
// The spread is read 15 minutes after the first quote, not an hour
// (user, 2026-12-11): an hourly series' +1h lands a few minutes into the
// next event, before its makers have quoted, so whether it fired
// depended on the minute. +15m reads the first-quoted event itself,
// where the hourly temperature books had settled to 4-5c.
const (
	WeatherClassMinEventsPerDay = 6
	WeatherClassMinStrikes      = 5   // median markets per event
	WeatherClassWideBps         = 500 // the +15m spread must be wider than this, or the book one-sided

	// WeatherClassSpreadAfter is when, after the first quote, the spread
	// is read, for a series of at least WeatherClassMinEventsPerDay
	// events a day; weatherSpreadOffset is that follow-up's offset in
	// new_series_followups.jsonl. If the first-quoted event has closed by
	// then, the series' open event is read once it has been open this
	// long.
	WeatherClassSpreadAfter = 15 * time.Minute
	weatherSpreadOffset     = "15m"

	// weatherClassShown is how long a fired series stays exposed as a
	// metric, for the rule to fire on (its repeat interval is longer).
	weatherClassShown = 24 * time.Hour

	weatherClassFile = "new_series_weather_class.jsonl"
)

// WeatherClass is one line of new_series_weather_class.jsonl: a series
// the alert fired for, with what it fired on.
type WeatherClass struct {
	T          int64   `json:"t"` // when it fired
	Series     string  `json:"series"`
	Title      string  `json:"title"`
	DetectedMs int64   `json:"detected_ms"`
	PerDay     float64 `json:"events_per_day"`
	Strikes    float64 `json:"strikes_per_event"`

	// The +15m follow-up it fired on: the first-quoted market, or, when
	// that had closed, the series' event open then.
	At15m NewSeriesFollowUp `json:"at_15m"`

	// SourceNote says how the source condition was met when the listed
	// sources did not show it: "public per the rules: <agency>", or
	// "settlement source unknown, check rules".
	SourceNote string `json:"source_note,omitempty"`

	FirstQuote NewSeriesQuote            `json:"first_quote"`
	Mechanical string                    `json:"mechanical"` // yes, no, n/a, or unknown (no opening recorded)
	Sources    []kalshi.SettlementSource `json:"sources"`
	URL        string                    `json:"url"`
}

// CheckWeatherClass reports whether a quoted series qualifies, given its
// latest profile and its +15m follow-up (nil if not taken yet). why says
// which criterion failed, "" when it qualifies. All four must hold:
//
//   - events per day >= 6, from a profile that tells (listing or label);
//   - a public settlement source: listed (profile.PublicSource "yes"), or a
//     public agency named in the primary rules; a source listed only as
//     Kalshi, or blank, is "unknown" and passes too, noted in the email;
//   - 15 minutes after the first quote, the first-quoted market's spread
//     is wider than 5c, or it is not two-sided (one side, or none). If
//     that market has closed by then, the series' open event is read
//     instead, 15 minutes into it: wide if its median two-sided spread
//     is over 5c or none of its markets are two-sided (user, 2026-12-10
//     and 12-11);
//   - median strikes per event >= 5.
//
// Whether the opening looked mechanical is reported, not required.
func CheckWeatherClass(q NewSeriesQuote, p *NewSeriesProfile, f *NewSeriesFollowUp) (why string) {
	if p == nil {
		return "events per day unknown"
	}
	rate, from := weatherClassRate(*p)
	switch {
	case from == "":
		return "events per day unknown"
	case rate < WeatherClassMinEventsPerDay:
		return fmt.Sprintf("%s events a day (%s)", perDay(rate), from)
	case !weatherClassPublic(*p).ok:
		return "settlement source not public (" + p.PublicSource + ")"
	case p.StrikesPerEvent < WeatherClassMinStrikes:
		return fmt.Sprintf("%g strikes per event", p.StrikesPerEvent)
	case f == nil:
		return "no +15m follow-up yet"
	case f.Missed:
		return "+15m follow-up missed"
	case f.Closed && f.OpenEvent == "":
		return "event closed by +15m, no open event to read"
	case f.Closed && f.OpenTwoSided > 0 && f.OpenMedianSpread <= WeatherClassWideBps:
		return fmt.Sprintf("+15m: event closed, open event %s median spread %s", f.OpenEvent, cents(f.OpenMedianSpread))
	case !f.Closed && f.Spread >= 0 && f.Spread <= WeatherClassWideBps:
		return fmt.Sprintf("+15m spread %s", cents(f.Spread))
	}
	return ""
}

// WeatherClassMinCloseTimes: a rate from the listing counts for the
// alert only when it rests on at least this many close times. Two close
// times two hours apart in 2028 gave KXMEDIACOVER (video-game covers) 36
// events a day; with fewer the frequency label is used instead.
const WeatherClassMinCloseTimes = 3

// weatherClassRate is the events a day the alert goes by, and where it
// came from ("" if unknown).
func weatherClassRate(p NewSeriesProfile) (float64, string) {
	if p.From == "listing" && p.CloseTimes < WeatherClassMinCloseTimes {
		if f := frequencyPerDay(p.Frequency); f > 0 {
			return f, "frequency"
		}
		return 0, ""
	}
	return p.EventsPerDay, p.From
}

// Public agencies named in a market's primary rules (user, 2026-12-10):
// acronyms matched as written, names in any case. Synoptic Data is here
// because it is what Kalshi's weather series list and settle on
// (KXTEMPCHIHS lists only "Kalshi" but its rules name Synoptic Data).
// Only rules_primary is scanned: rules_secondary of the weather markets
// names NWS as a reference that is "not authoritative".
var (
	publicAcronyms = regexp.MustCompile(`\b(NWS|NOAA|USDA|BLS|EIA|AAA|FOMC|BEA|USGS|CDC|NASA|FRED|EPA|FAA)\b`)
	publicNames    = regexp.MustCompile(`(?i)\b(National Weather Service|National Oceanic and Atmospheric|Department of Agriculture|` +
		`Bureau of Labor Statistics|Energy Information Administration|Federal Reserve|Bureau of Economic Analysis|` +
		`Census Bureau|Synoptic Data|American Automobile Association)\b`)
)

type sourceVerdict struct {
	ok   bool
	note string
}

// weatherClassPublic is the alert's settlement-source condition: a
// public source listed; else a public agency named in the rules; else,
// if the listed source is only Kalshi or blank, unknown - which still
// passes, with a note for the email. A source listed and not public
// (a paid data vendor) fails.
func weatherClassPublic(p NewSeriesProfile) sourceVerdict {
	if p.PublicSource == "yes" {
		return sourceVerdict{ok: true}
	}
	if m := publicAcronyms.FindString(p.Rules); m != "" {
		return sourceVerdict{true, "public per the rules: " + m}
	}
	if m := publicNames.FindString(p.Rules); m != "" {
		return sourceVerdict{true, "public per the rules: " + m}
	}
	if onlyKalshiOrBlank(p.Sources) {
		return sourceVerdict{true, "settlement source unknown, check rules"}
	}
	return sourceVerdict{}
}

// onlyKalshiOrBlank reports whether ss names no source beyond Kalshi.
func onlyKalshiOrBlank(ss []kalshi.SettlementSource) bool {
	for _, s := range ss {
		u, err := url.Parse(strings.TrimSpace(s.URL))
		if err != nil || u.Host == "" {
			continue
		}
		host := strings.ToLower(strings.TrimPrefix(u.Hostname(), "www."))
		if host != "kalshi.com" && !strings.HasSuffix(host, ".kalshi.com") {
			return false
		}
	}
	return true
}

// NewWeatherClass is the record of a series that qualified, at t.
func NewWeatherClass(q NewSeriesQuote, p NewSeriesProfile, f15 NewSeriesFollowUp, mechanical string, t time.Time) WeatherClass {
	return WeatherClass{
		T: t.UnixMilli(), Series: q.Series, Title: q.Title, DetectedMs: q.DetectedMs,
		PerDay: func() float64 { r, _ := weatherClassRate(p); return r }(), Strikes: p.StrikesPerEvent,
		At15m:      f15,
		SourceNote: weatherClassPublic(p).note,
		FirstQuote: q, Mechanical: mechanical, Sources: p.Sources,
		URL: "https://kalshi.com/markets/" + strings.ToLower(q.Series),
	}
}

// metric is the alert's labels.
func (w WeatherClass) metric() metrics.WeatherClassEntry {
	f := w.At15m
	spread := "one-sided"
	switch {
	case f.Closed && f.OpenTwoSided > 0:
		spread = fmt.Sprintf("%s median (first-quoted event closed; open event %s, %d of %d markets two-sided)",
			cents(f.OpenMedianSpread), f.OpenEvent, f.OpenTwoSided, f.OpenMarkets)
	case f.Closed:
		spread = fmt.Sprintf("none two-sided (first-quoted event closed; open event %s, %d markets)", f.OpenEvent, f.OpenMarkets)
	case f.Spread >= 0:
		spread = cents(f.Spread)
	case f.Bid == 0 && f.Ask == 0:
		spread = "no quotes"
	}
	var src []string
	for _, s := range w.Sources {
		src = append(src, strings.TrimSpace(s.Name+" "+s.URL))
	}
	q := w.FirstQuote
	return metrics.WeatherClassEntry{
		Series: w.Series, Title: w.Title, EventsPerDay: perDay(w.PerDay), Strikes: fmt.Sprintf("%g", w.Strikes),
		Spread15m: spread,
		FirstQuote: fmt.Sprintf("%s %s x %s / %s x %s%s", q.Market, cents(q.Bid), centi(q.BidSz), cents(q.Ask), centi(q.AskSz),
			lateNote(q)),
		Mechanical: w.Mechanical, Source: sourceLabel(strings.Join(src, "; "), w.SourceNote), URL: w.URL,
	}
}

func sourceLabel(listed, note string) string {
	switch {
	case note == "":
		return listed
	case listed == "":
		return note
	}
	return listed + " (" + note + ")"
}
