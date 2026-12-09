package opens

import (
	"cmp"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"time"

	"github.com/lucasjohn05/pmde/internal/storage"
)

// weeklyDir holds the weekly summaries, one markdown file per run.
const weeklyDir = "weekly"

// Weekly is what the weekly summary is written from.
type Weekly struct {
	Now  time.Time
	Week time.Duration // the period summarized, ending at Now

	Week7    []SeriesReport // over the week's rows, for capacity
	AllTime  []SeriesReport // over every row, for the wing calibration
	AllWings WingCal        // every series' wing rungs together

	NewSeries []NewSeriesRecord         // detected in the week
	Captured  map[string]int            // captured opens per series, in the week
	Quotes    map[string]NewSeriesQuote // new series' first qualifying quotes
	Titles    map[string]string         // series titles
	BadMakers BadMakers                 // the latest evaluation
	Skips     map[string]int            // skipped opens in the week, by reason
	Captures  struct{ Captures, Markets, Incomplete, Resyncs int }

	Rule   QuoteRule
	Screen ScreenRule

	DataBytes, OpensBytes int64 // under the data directory, and its opens/
	DiskFree, DiskTotal   uint64
	HasDisk               bool

	// Included are the reports other weekly jobs write to the weekly
	// directory (IncludedReports), in that order, as last written.
	Included []Included
}

// IncludedReport is a report another weekly job writes, under the weekly
// directory, for the summary to include as it is: pmde does not compute
// it.
type IncludedReport struct {
	File  string // under the weekly directory
	Title string // the summary's heading for it
	Job   string // what writes it, for the summary's note
}

// Included is one IncludedReport as last written: Text is empty if never.
type Included struct {
	IncludedReport
	Text string
	Time time.Time
}

// EdgeCheckFile is where ladder-mm's weekly edge check job writes its
// report; AlertStrategyFile is the gas alert strategy's weekly paper
// results.
const (
	EdgeCheckFile     = "edge-check.md"
	AlertStrategyFile = "alert-strategy.md"
)

// IncludedReports are the reports the summary includes, in order.
var IncludedReports = []IncludedReport{
	{EdgeCheckFile, "Gas model edge check (ladder-mm)", "mm/deploy/edge-check-weekly.sh"},
	{AlertStrategyFile, "Gas alert strategy (paper)", "gas: python3 -m paper.alerts weekly"},
}

// includedStale is how old an included report can be before the summary
// says its job did not run this week.
const includedStale = 8 * 24 * time.Hour

// LoadWeekly gathers a Weekly from the opens directory dir (under the
// data directory dataDir) for the week ending at now.
func LoadWeekly(dataDir, dir string, now time.Time, opts Options) (Weekly, error) {
	w := Weekly{Now: now, Week: 7 * 24 * time.Hour, Rule: opts.Rule}
	if w.Rule == (QuoteRule{}) {
		w.Rule = DefaultQuoteRule()
	}
	from := now.Add(-w.Week).UnixMilli()
	in := func(ms int64) bool { return ms >= from && ms <= now.UnixMilli() }

	rows, err := LoadRows(dir)
	if err != nil {
		return w, err
	}
	var week []OpenRow
	for _, r := range rows {
		if in(r.OpenMs) {
			week = append(week, r)
		}
	}
	opts.MinOpens = 1
	if w.Screen = opts.Screen; w.Screen == (ScreenRule{}) {
		w.Screen = DefaultScreenRule()
	}
	weekQuoters, err := LoadQuoters(dir, now.Add(-w.Week), now, w.Rule)
	if err != nil {
		return w, err
	}
	allOpts := opts
	opts.Quoters = weekQuoters
	w.Week7 = Report(week, opts)
	opts = allOpts
	w.AllTime = Report(rows, opts)
	held := make([]OpenRow, len(rows))
	for i, r := range rows {
		held[i] = applyRule(r, w.Rule)
	}
	w.AllWings = wingCalibrate("all series", held, opts.Seed, max(opts.Resamples, 1), cmp.Or(opts.WingInterval, 0.9))

	if w.Titles, err = SeriesTitles(dir); err != nil {
		return w, err
	}
	news, err := readOptional[NewSeriesRecord](filepath.Join(dir, newSeriesFile))
	if err != nil {
		return w, err
	}
	for _, n := range news {
		if in(n.T) {
			w.NewSeries = append(w.NewSeries, n)
		}
	}
	quotes, err := readOptional[NewSeriesQuote](filepath.Join(dir, newQuotesFile))
	if err != nil {
		return w, err
	}
	w.Quotes = map[string]NewSeriesQuote{}
	for _, q := range quotes {
		if _, ok := w.Quotes[q.Series]; !ok {
			w.Quotes[q.Series] = q
		}
	}
	caps, err := readOptional[CaptureRecord](filepath.Join(dir, capturesFile))
	if err != nil {
		return w, err
	}
	w.Captured = map[string]int{}
	conns := map[string]bool{}
	for _, c := range caps {
		if !in(c.OpenMs) {
			continue
		}
		w.Captured[c.Series]++
		w.Captures.Markets++
		w.Captures.Resyncs += c.Resyncs
		if !c.Complete {
			w.Captures.Incomplete++
		}
		conns[fmt.Sprint(c.Event, c.StartMs)] = true
	}
	w.Captures.Captures = len(conns)
	skips, err := readOptional[SkipRecord](filepath.Join(dir, skipsFile))
	if err != nil {
		return w, err
	}
	w.Skips = map[string]int{}
	for _, s := range skips {
		if in(s.T) {
			w.Skips[s.Reason] += s.Markets
		}
	}
	if w.BadMakers, err = LoadBadMakers(dir); err != nil {
		return w, err
	}
	w.DataBytes, w.OpensBytes = dirSize(dataDir), dirSize(dir)
	w.DiskFree, w.DiskTotal, w.HasDisk = diskSpace(dataDir)
	for _, r := range IncludedReports {
		inc := Included{IncludedReport: r}
		path := filepath.Join(dir, weeklyDir, r.File)
		if b, err := os.ReadFile(path); err == nil {
			inc.Text = string(b)
			if st, err := os.Stat(path); err == nil {
				inc.Time = st.ModTime()
			}
		} else if !errors.Is(err, os.ErrNotExist) {
			return w, fmt.Errorf("opens: %w", err)
		}
		w.Included = append(w.Included, inc)
	}
	return w, nil
}

// nestHeadings moves every markdown heading of s down by n levels, so a
// report can be included under a heading of its own. Lines in fenced code
// blocks are left alone.
func nestHeadings(s string, n int) string {
	lines := strings.Split(s, "\n")
	fenced := false
	for i, l := range lines {
		if strings.HasPrefix(l, "```") {
			fenced = !fenced
		}
		if !fenced && strings.HasPrefix(l, "#") {
			lines[i] = strings.Repeat("#", n) + l
		}
	}
	return strings.Join(lines, "\n")
}

func readOptional[T any](path string) ([]T, error) {
	recs, err := storage.ReadJSONL[T](path)
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		return nil, fmt.Errorf("opens: %w", err)
	}
	return recs, nil
}

// dirSize is the total size of the regular files under dir.
func dirSize(dir string) int64 {
	var n int64
	filepath.WalkDir(dir, func(_ string, d fs.DirEntry, err error) error {
		if err == nil && d.Type().IsRegular() {
			if info, err := d.Info(); err == nil {
				n += info.Size()
			}
		}
		return nil
	})
	return n
}

// WeeklyPath is where the summary for the week ending at now goes.
func WeeklyPath(dir string, now time.Time) string {
	return filepath.Join(dir, weeklyDir, now.UTC().Format("2006-01-02")+".md")
}

// WriteWeekly writes the summary as markdown.
func WriteWeekly(out io.Writer, w Weekly) error {
	var b strings.Builder
	day := func(t time.Time) string { return t.UTC().Format("2006-01-02") }
	p := func(format string, args ...any) { fmt.Fprintf(&b, format, args...) }
	title := func(s string) string { return w.Titles[s] }
	p("# Open scanner, week to %s\n\n", day(w.Now))
	p("%s to %s UTC. Quote rule: %v. Generated by `pmde-opens weekly`; see docs/open-scanner.md for every column.\n\n",
		w.Now.Add(-w.Week).UTC().Format("2006-01-02 15:04"), w.Now.UTC().Format("2006-01-02 15:04"), w.Rule)

	// Candidates first: they are what the alert is for.
	p("## Bad-maker candidates\n\n")
	if w.BadMakers.EvaluatedMs == 0 {
		p("No evaluation yet (`pmde-opens badmakers` has not run).\n\n")
	} else {
		cands := w.BadMakers.Candidates()
		p("From the evaluation of %s (%s).\n\n", time.UnixMilli(w.BadMakers.EvaluatedMs).UTC().Format("2006-01-02 15:04 UTC"), w.BadMakers.Rule.Thresholds())
		if len(cands) == 0 {
			p("None.\n\n")
		} else {
			p("| Series | Title | Quoted | Capacity/day | One quote | Events | Net edge [lo] | Wings against/expected (top) | Window $/day | Life $/day | Quoters (top) | Screen |\n|---|---|--:|--:|---|--:|--:|--:|--:|--:|--:|---|\n")
			for _, e := range cands {
				name := e.Series
				if e.Test {
					name += " (delivery test)"
				}
				p("| %s | %s | %.0f%% of %d | %.0f | %.0f%%: %s x %s, %d bps | %d | %.0f [%.0f] | %d / %.1f (%.1f) | %s | %s | %s | %s |\n",
					name, e.Title, e.QuotedShare*100, e.CaptureOpens, e.MedianCapacity, e.ComboShare*100,
					centi(e.ComboBidSz), centi(e.ComboAskSz), e.ComboSpreadBps, e.SettledEvents,
					e.NetEdgeBps, e.NetEdgeLoBps, e.WingAgainst, e.WingExpected, e.WingHi,
					na(e.HasNotional, "%s", dollars(e.WindowNotionalPerDay)), na(e.HasNotional, "%s", dollars(e.LifeNotionalPerDay)),
					na(e.HasQuoters, "%d (%.0f%%)", e.Quoters, e.TopQuoterShare*100), e.Screen)
			}
			p("\n")
		}
	}

	p("## Screening band\n\n")
	p("This week's rows and captures, screened on %v. Separate from the bad-maker criteria.\n\n", w.Screen)
	var screened []SeriesReport
	unknown := 0
	for _, r := range w.Week7 {
		if r.Screen.Candidate {
			screened = append(screened, r)
		}
		if len(r.Screen.Unknown) > 0 {
			unknown++
		}
	}
	if len(screened) == 0 {
		p("No candidates. %d of %d series could not be fully judged (no notional yet, never captured, or no quotes).\n\n", unknown, len(w.Week7))
	} else {
		p("| Series | Title | Window $/day | Life $/day | Quoters | Top quoter | Spread |\n|---|---|--:|--:|--:|---|--:|\n")
		for _, r := range screened {
			p("| %s | %s | %s | %s | %d | %s | %.0f |\n", r.Series, title(r.Series), dollars(r.WindowNotionalPerDay),
				na(r.LifeDays > 0, "%s", dollars(r.LifeNotionalPerDay)), r.Quoters.Count(), topQuoter(r), r.SpreadBps)
		}
		p("\n%d of %d series could not be fully judged.\n\n", unknown, len(w.Week7))
	}

	p("## Top 10 series by capacity\n\n")
	top := slices.Clone(w.Week7)
	top = slices.DeleteFunc(top, func(r SeriesReport) bool { return r.CapDays == 0 })
	slices.SortStableFunc(top, func(a, c SeriesReport) int {
		return cmp.Or(cmp.Compare(c.Contracts, a.Contracts), cmp.Compare(a.Series, c.Series))
	})
	if len(top) == 0 {
		p("No captured opens this week.\n\n")
	} else {
		p("Median daily contracts (and dollars at risk) on qualifying opening quotes, both sides, all rungs; ntm is a mid of 10-90c.\n\n")
		p("| # | Series | Title | Days | Contracts/day (ntm / wing) | $ at risk/day (ntm / wing) | Quoted / captured | Spread | Traded/day | Quote traded / pulled | Window $/day | Life $/day | Quoters | Top quoter | Screen |\n|--:|---|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|---|---|\n")
		for i, r := range top[:min(10, len(top))] {
			flow := "-"
			if r.QuoteFlowOpens > 0 {
				flow = fmt.Sprintf("%.0f%% / %.0f%%", r.TradedShare*100, r.PulledShare*100)
			}
			p("| %d | %s | %s | %d | %.0f (%.0f / %.0f) | %.0f (%.0f / %.0f) | %d / %d | %s | %.0f | %s | %s | %s | %s | %s | %s |\n",
				i+1, r.Series, title(r.Series), r.CapDays, r.Contracts, r.NTMContracts, r.WingContracts,
				r.Dollars, r.NTMDollars, r.WingDollars, r.Captured, r.CaptureOpens,
				na(r.Quoted > 0, "%.0f", r.SpreadBps), r.TradedPerDay, flow,
				na(r.WindowDays > 0, "%s", dollars(r.WindowNotionalPerDay)), na(r.LifeDays > 0, "%s", dollars(r.LifeNotionalPerDay)),
				na(r.HasQuoters, "%d", r.Quoters.Count()), topQuoter(r), r.Screen.String())
		}
		p("\n")
	}

	p("## New series this week\n\n")
	if len(w.NewSeries) == 0 {
		p("None detected.\n\n")
	} else {
		p("| Series | Title | Category | Frequency | First seen | Opens captured | Quoted |\n|---|---|---|---|---|--:|---|\n")
		for _, n := range w.NewSeries {
			quoted := "no"
			if q, ok := w.Quotes[n.Ticker]; ok {
				quoted = fmt.Sprintf("yes, %s: %s x %s / %s x %s, %d bps", time.UnixMilli(q.T).UTC().Format("01-02 15:04"),
					cents(q.Bid), centi(q.BidSz), cents(q.Ask), centi(q.AskSz), q.Ask-q.Bid)
			}
			p("| %s | %s | %s | %s | %s | %d | %s |\n", n.Ticker, n.Title, n.Category, n.Frequency,
				time.UnixMilli(n.T).UTC().Format("2006-01-02 15:04"), w.Captured[n.Ticker], quoted)
		}
		p("\n")
	}

	p("## Wing calibration so far\n\n")
	p("Every settled open on record, opening price against result, for rungs whose opening mid was under 10c (low) or over 90c (high). ")
	p("Against: a low rung that resolved yes, or a high one no. Expected is what calibrated quotes would give, with the %.0f%% interval for that count from the event simulation. Events are the sample size.\n\n",
		cmp.Or(w.AllWings.Interval, 0.9)*100)
	p("| Series | Low: rungs (events) | Low: mean mid / yes | High: rungs (events) | High: mean mid / yes | Against / expected | Interval |\n|---|--:|--:|--:|--:|--:|--:|\n")
	row := func(name string, c WingCal) {
		low, high := "-", "-"
		if c.LowN > 0 {
			low = fmt.Sprintf("%.1fc / %.1f%%", c.LowMeanBps/100, c.LowYes*100)
		}
		if c.HighN > 0 {
			high = fmt.Sprintf("%.1fc / %.1f%%", c.HighMeanBps/100, c.HighYes*100)
		}
		flag := ""
		if float64(c.Against) > c.Hi {
			flag = " **above**"
		}
		p("| %s | %d (%d) | %s | %d (%d) | %s | %d / %.1f%s | %.0f-%.0f |\n",
			name, c.LowN, c.LowEvents, low, c.HighN, c.HighEvents, high, c.Against, c.Expected, flag, c.Lo, c.Hi)
	}
	n := 0
	for _, r := range w.AllTime {
		if r.Wing.Events > 0 {
			row(r.Series, r.Wing)
			n++
		}
	}
	if n == 0 {
		p("| (no settled wing rungs yet) | | | | | | |\n")
	} else {
		row("**all series**", w.AllWings)
	}
	p("\n")

	p("## Scanner health\n\n")
	p("| | This week |\n|---|--:|\n")
	p("| Captures (connections) | %d |\n| Markets captured | %d |\n| Captured incompletely | %d |\n| Resyncs during captures | %d |\n",
		w.Captures.Captures, w.Captures.Markets, w.Captures.Incomplete, w.Captures.Resyncs)
	for _, reason := range []string{"concurrency", "late", "vanished"} {
		p("| Skipped opens: %s | %d |\n", reason, w.Skips[reason])
	}
	if w.HasDisk {
		p("| Disk free | %.1f GB of %.1f GB (%.0f%%) |\n", float64(w.DiskFree)/1e9, float64(w.DiskTotal)/1e9, float64(w.DiskFree)/float64(w.DiskTotal)*100)
	} else {
		p("| Disk free | unknown on this OS |\n")
	}
	p("| Data directory | %.1f MB, of which opens/ %.1f MB |\n", float64(w.DataBytes)/1e6, float64(w.OpensBytes)/1e6)
	p("\nSkips are counted from opens/skips.jsonl, captures and resyncs from captures.jsonl, by open time.\n")

	for _, inc := range w.Included {
		p("\n## %s\n\n", inc.Title)
		if inc.Text == "" {
			p("Not run yet: no %s in opens/%s/.\n", inc.File, weeklyDir)
			continue
		}
		p("Written %s by %s.", inc.Time.UTC().Format("2006-01-02 15:04 UTC"), inc.Job)
		if age := w.Now.Sub(inc.Time); age > includedStale {
			p(" **Stale: %.0f days old; the weekly job did not run.**", age.Hours()/24)
		}
		p(" Its headings are nested under this one.\n\n%s", nestHeadings(inc.Text, 2))
	}
	_, err := io.WriteString(out, b.String())
	return err
}
