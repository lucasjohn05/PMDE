// Package wx watches Kalshi's on-request weather point markets (RFQ cover
// markets, KXRFQRAIN and KXRFQRAINHOURS) and scores their trades against
// the MRMS outcome and NBM's forecast. Research only: it never orders.
// docs/weather-rfq.md.
package wx

import (
	"fmt"
	"strconv"
	"strings"
	"time"
)

// Series this package scores. Any other KXRFQ series is logged but not
// scored.
const (
	SeriesRain      = "KXRFQRAIN"      // window total, hundredths of an inch
	SeriesRainHours = "KXRFQRAINHOURS" // hours with at least 0.01 in
)

// Market is everything a weather point ticker says. Kalshi's weather RFQ
// guide: "A ticker fully defines its market".
//
//	KXRFQRAIN-41034N111422W-26DEC1407Z-24H-G2
//	series    point         start(UTC) len threshold
type Market struct {
	Ticker string
	Series string
	// Point in thousandths of a degree; south and west negative.
	LatMilli, LonMilli int
	Start              time.Time // UTC, whole hour
	Hours              int       // 1..25
	// Threshold: Kind 'G' (yes if value > Lo), 'L' (yes if value < Hi),
	// 'B' (yes if Lo <= value <= Hi, inclusive per rules_primary). Units:
	// hundredths of an inch for rain totals, hours for rain hours.
	Kind   byte
	Lo, Hi int
}

// End is the window end, which is also when trading closes.
func (m Market) End() time.Time { return m.Start.Add(time.Duration(m.Hours) * time.Hour) }

// EventTicker is the ticker without its threshold.
func (m Market) EventTicker() string {
	i := strings.LastIndexByte(m.Ticker, '-')
	return m.Ticker[:i]
}

// Yes says how a market with this threshold settles on value (rounded
// hundredths of an inch, or a count of hours).
func (m Market) Yes(value int) bool {
	switch m.Kind {
	case 'G':
		return value > m.Lo
	case 'L':
		return value < m.Hi
	default:
		return m.Lo <= value && value <= m.Hi
	}
}

// Threshold renders the threshold the way the market's subtitle does.
func (m Market) Threshold() string {
	f := func(v int) string {
		if m.Series == SeriesRainHours {
			return strconv.Itoa(v) + " h"
		}
		return fmt.Sprintf("%d.%02d in", v/100, v%100)
	}
	switch m.Kind {
	case 'G':
		return "> " + f(m.Lo)
	case 'L':
		return "< " + f(m.Hi)
	default:
		return f(m.Lo) + " to " + f(m.Hi)
	}
}

var months = map[string]time.Month{
	"JAN": 1, "FEB": 2, "MAR": 3, "APR": 4, "MAY": 5, "JUN": 6,
	"JUL": 7, "AUG": 8, "SEP": 9, "OCT": 10, "NOV": 11, "DEC": 12,
}

// ParseTicker reads a weather point market ticker.
func ParseTicker(t string) (Market, error) {
	parts := strings.Split(t, "-")
	if len(parts) != 5 {
		return Market{}, fmt.Errorf("ticker %q: want 5 segments, got %d", t, len(parts))
	}
	m := Market{Ticker: t, Series: parts[0]}
	if !strings.HasPrefix(m.Series, "KXRFQ") {
		return Market{}, fmt.Errorf("ticker %q: not a KXRFQ series", t)
	}
	var err error
	if m.LatMilli, m.LonMilli, err = parsePoint(parts[1]); err != nil {
		return Market{}, fmt.Errorf("ticker %q: %w", t, err)
	}
	if m.Start, err = parseStart(parts[2]); err != nil {
		return Market{}, fmt.Errorf("ticker %q: %w", t, err)
	}
	h, ok := strings.CutSuffix(parts[3], "H")
	if !ok {
		return Market{}, fmt.Errorf("ticker %q: window %q has no H", t, parts[3])
	}
	if m.Hours, err = strconv.Atoi(h); err != nil || m.Hours < 1 || m.Hours > 25 {
		return Market{}, fmt.Errorf("ticker %q: window %q not 1..25 hours", t, parts[3])
	}
	if err = m.parseThreshold(parts[4]); err != nil {
		return Market{}, fmt.Errorf("ticker %q: %w", t, err)
	}
	return m, nil
}

// parsePoint reads "41034N111422W".
func parsePoint(s string) (lat, lon int, err error) {
	i := strings.IndexAny(s, "NS")
	if i <= 0 || i == len(s)-1 {
		return 0, 0, fmt.Errorf("point %q: no N/S", s)
	}
	if lat, err = strconv.Atoi(s[:i]); err != nil {
		return 0, 0, fmt.Errorf("point %q: %w", s, err)
	}
	if s[i] == 'S' {
		lat = -lat
	}
	rest := s[i+1:]
	last := rest[len(rest)-1]
	if last != 'E' && last != 'W' {
		return 0, 0, fmt.Errorf("point %q: no E/W", s)
	}
	if lon, err = strconv.Atoi(rest[:len(rest)-1]); err != nil {
		return 0, 0, fmt.Errorf("point %q: %w", s, err)
	}
	if last == 'W' {
		lon = -lon
	}
	if lat < -90000 || lat > 90000 || lon < -180000 || lon > 180000 {
		return 0, 0, fmt.Errorf("point %q out of range", s)
	}
	return lat, lon, nil
}

// parseStart reads "26DEC1407Z": 2026-12-14 07:00 UTC.
func parseStart(s string) (time.Time, error) {
	if len(s) != 10 || s[9] != 'Z' {
		return time.Time{}, fmt.Errorf("start %q: want YYMONDDHHZ", s)
	}
	yy, err1 := strconv.Atoi(s[0:2])
	mon, ok := months[s[2:5]]
	dd, err2 := strconv.Atoi(s[5:7])
	hh, err3 := strconv.Atoi(s[7:9])
	if err1 != nil || !ok || err2 != nil || err3 != nil || dd < 1 || dd > 31 || hh > 23 {
		return time.Time{}, fmt.Errorf("start %q: want YYMONDDHHZ", s)
	}
	t := time.Date(2000+yy, mon, dd, hh, 0, 0, 0, time.UTC)
	if t.Day() != dd {
		return time.Time{}, fmt.Errorf("start %q: no such day", s)
	}
	return t, nil
}

// parseThreshold reads "G2", "L1", "B1_5"; a leading M is a minus sign.
func (m *Market) parseThreshold(s string) error {
	if s == "" {
		return fmt.Errorf("empty threshold")
	}
	num := func(v string) (int, error) {
		neg := strings.HasPrefix(v, "M")
		n, err := strconv.Atoi(strings.TrimPrefix(v, "M"))
		if err != nil || n < 0 {
			return 0, fmt.Errorf("threshold %q", s)
		}
		if neg {
			n = -n
		}
		return n, nil
	}
	m.Kind = s[0]
	var err error
	switch m.Kind {
	case 'G':
		m.Lo, err = num(s[1:])
	case 'L':
		m.Hi, err = num(s[1:])
	case 'B':
		lo, hi, ok := strings.Cut(s[1:], "_")
		if !ok {
			return fmt.Errorf("threshold %q: B needs lo_hi", s)
		}
		if m.Lo, err = num(lo); err == nil {
			m.Hi, err = num(hi)
		}
		if err == nil && m.Lo > m.Hi {
			err = fmt.Errorf("threshold %q: lo > hi", s)
		}
	default:
		err = fmt.Errorf("threshold %q: kind %q", s, m.Kind)
	}
	return err
}
