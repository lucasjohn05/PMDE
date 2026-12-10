package opens

import (
	"fmt"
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
// rule pmde-weather-class (email and Telegram).
const (
	WeatherClassMinEventsPerDay = 6
	WeatherClassMinStrikes      = 5   // median markets per event
	WeatherClassWideBps         = 500 // the +1h spread must be wider than this, or the book one-sided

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

	// The first-quoted market an hour after its first quote: bid and ask
	// in bps (0 if none), and the spread (-1 unless both sides are there).
	Bid1h    int `json:"bid_1h"`
	Ask1h    int `json:"ask_1h"`
	Spread1h int `json:"spread_1h"`

	FirstQuote NewSeriesQuote            `json:"first_quote"`
	Mechanical string                    `json:"mechanical"` // yes, no, n/a, or unknown (no opening recorded)
	Sources    []kalshi.SettlementSource `json:"sources"`
	URL        string                    `json:"url"`
}

// CheckWeatherClass reports whether a quoted series qualifies, given its
// latest profile and its +1h follow-up (nil if not taken yet). why says
// which criterion failed, "" when it qualifies. All four must hold:
//
//   - events per day >= 6, from a profile that tells (listing or label);
//   - a public settlement source (profile.PublicSource "yes");
//   - an hour after the first quote, the first-quoted market's spread is
//     wider than 5c, or it is not two-sided (one side, or none);
//   - median strikes per event >= 5.
//
// Whether the opening looked mechanical is reported, not required.
func CheckWeatherClass(q NewSeriesQuote, p *NewSeriesProfile, f1h *NewSeriesFollowUp) (why string) {
	if p == nil {
		return "events per day unknown"
	}
	rate, from := weatherClassRate(*p)
	switch {
	case from == "":
		return "events per day unknown"
	case rate < WeatherClassMinEventsPerDay:
		return fmt.Sprintf("%s events a day (%s)", perDay(rate), from)
	case p.PublicSource != "yes":
		return "settlement source not public (" + p.PublicSource + ")"
	case p.StrikesPerEvent < WeatherClassMinStrikes:
		return fmt.Sprintf("%g strikes per event", p.StrikesPerEvent)
	case f1h == nil:
		return "no +1h follow-up yet"
	case f1h.Missed:
		return "+1h follow-up missed"
	case f1h.Spread >= 0 && f1h.Spread <= WeatherClassWideBps:
		return fmt.Sprintf("+1h spread %s", cents(f1h.Spread))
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

// NewWeatherClass is the record of a series that qualified, at t.
func NewWeatherClass(q NewSeriesQuote, p NewSeriesProfile, f1h NewSeriesFollowUp, mechanical string, t time.Time) WeatherClass {
	return WeatherClass{
		T: t.UnixMilli(), Series: q.Series, Title: q.Title, DetectedMs: q.DetectedMs,
		PerDay: func() float64 { r, _ := weatherClassRate(p); return r }(), Strikes: p.StrikesPerEvent,
		Bid1h: f1h.Bid, Ask1h: f1h.Ask, Spread1h: f1h.Spread,
		FirstQuote: q, Mechanical: mechanical, Sources: p.Sources,
		URL: "https://kalshi.com/markets/" + strings.ToLower(q.Series),
	}
}

// metric is the alert's labels.
func (w WeatherClass) metric() metrics.WeatherClassEntry {
	spread := "one-sided"
	switch {
	case w.Spread1h >= 0:
		spread = cents(w.Spread1h)
	case w.Bid1h == 0 && w.Ask1h == 0:
		spread = "no quotes"
	}
	var src []string
	for _, s := range w.Sources {
		src = append(src, strings.TrimSpace(s.Name+" "+s.URL))
	}
	q := w.FirstQuote
	return metrics.WeatherClassEntry{
		Series: w.Series, Title: w.Title, EventsPerDay: perDay(w.PerDay), Strikes: fmt.Sprintf("%g", w.Strikes),
		Spread1h: spread,
		FirstQuote: fmt.Sprintf("%s %s x %s / %s x %s%s", q.Market, cents(q.Bid), centi(q.BidSz), cents(q.Ask), centi(q.AskSz),
			lateNote(q)),
		Mechanical: w.Mechanical, Source: strings.Join(src, "; "), URL: w.URL,
	}
}
