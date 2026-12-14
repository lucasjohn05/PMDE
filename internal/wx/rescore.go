package wx

import (
	"bufio"
	"context"
	"encoding/json"
	"fmt"
	"log"
	"math"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"
)

// Rescorer is the forecast audit (docs/weather-rfq.md, 2026-12-14): it
// re-scores trades already in scores/trades.jsonl against three forecasts,
// each as it stood when the trade happened (latest run whose files were
// published by then):
//
//   - NBM QMD, as the scorer does, with the threshold moved to where MRMS
//     settles (its 0.1 mm hourly steps), next to the old one and 0.254 mm.
//   - NBM core, hourly cycles (~1.5 h latency): P(1-hour > 0.254 mm) per
//     window hour, for "any rain" markets (> 0 / < 1, both series).
//   - HRRR, latest run reaching the window end (18 h; 48 h at 00/06/12/18Z):
//     neighbourhood probability, the share of grid points within r km
//     where the run's hourly amounts, rounded as MRMS stores them, settle
//     the market Yes.
//
// Output: Dir/scores/rescore.jsonl, one line per trade made before its
// window opened. Public data only.
type Rescorer struct {
	Dir      string
	Cache    string // MRMS cache shared with the scorer (audit only)
	NBMBase  string
	HRRRBase string
	MRMSBase string
	Radii    []float64 // km
	Logf     func(format string, args ...any)
	Workers  int
	// Markets > 0: instead of trades, score up to this many scored markets
	// (traded or not) as of their first RFQ, to rescore_markets.jsonl
	// (yes_bps -1; trade_id "traded" or "untraded").
	Markets int

	f     *fetcher
	mu    sync.Mutex
	avail map[string]time.Time // url -> Last-Modified (zero: missing)
	idx   map[string][]idxLine
}

// HRRRBase is NOAA's open-data bucket for the HRRR.
const HRRRBase = "https://noaa-hrrr-bdp-pds.s3.amazonaws.com"

// Rescore is one line of scores/rescore.jsonl. Probabilities in bps.
type Rescore struct {
	Ticker      string    `json:"ticker"`
	Series      string    `json:"series"`
	TradeID     string    `json:"trade_id"`
	Time        time.Time `json:"time"`
	YesBps      int       `json:"yes_bps"`
	Count       string    `json:"count"`
	Outcome     int       `json:"outcome"`
	HoursBefore float64   `json:"hours_before_window"`
	WindowHours int       `json:"window_hours"`
	Threshold   string    `json:"threshold"`
	Lat         float64   `json:"lat"`
	Lon         float64   `json:"lon"`
	// Aligned: the window starts at 00/06/12/18Z and spans whole 6-hour
	// QMD periods (no partial-period scaling).
	Aligned bool `json:"aligned"`

	QMDCycle string            `json:"qmd_cycle,omitempty"`
	QMDAgeH  float64           `json:"qmd_age_h,omitempty"` // trade time - cycle
	QMD      map[string][2]int `json:"qmd,omitempty"`       // variant -> [comonotonic, independent]

	CoreCycle string  `json:"core_cycle,omitempty"`
	CoreAgeH  float64 `json:"core_age_h,omitempty"`
	Core      *[2]int `json:"core,omitempty"` // [hours fully dependent, independent]
	CoreNote  string  `json:"core_note,omitempty"`

	HRRRRun  string         `json:"hrrr_run,omitempty"`
	HRRRAgeH float64        `json:"hrrr_age_h,omitempty"`
	HRRR     map[string]int `json:"hrrr,omitempty"` // "r<km>" -> neighbourhood P
	HRRRNote string         `json:"hrrr_note,omitempty"`
}

type idxLine struct {
	off  int64
	desc string
}

func (rs *Rescorer) init() {
	if rs.Logf == nil {
		rs.Logf = log.Printf
	}
	if rs.Workers <= 0 {
		rs.Workers = 3
	}
	rs.f = newFetcher(rs.Cache)
	rs.avail = map[string]time.Time{}
	rs.idx = map[string][]idxLine{}
}

// published is a file's Last-Modified (zero when it isn't there).
func (rs *Rescorer) published(ctx context.Context, url string) (time.Time, error) {
	rs.mu.Lock()
	t, ok := rs.avail[url]
	rs.mu.Unlock()
	if ok {
		return t, nil
	}
	t, err := rs.f.head(ctx, url)
	if err == errNotFound {
		t, err = time.Time{}, nil
	}
	if err != nil {
		return time.Time{}, err
	}
	rs.mu.Lock()
	rs.avail[url] = t
	rs.mu.Unlock()
	return t, nil
}

// field fetches and decodes the one message of url whose .idx description
// ends with suffix.
func (rs *Rescorer) field(ctx context.Context, url, suffix string) ([]float32, lambert, error) {
	rs.mu.Lock()
	ls, ok := rs.idx[url]
	rs.mu.Unlock()
	if !ok {
		b, err := rs.f.get(ctx, url+".idx", 0, 0, "")
		if err != nil {
			return nil, lambert{}, fmt.Errorf("%s.idx: %w", url, err)
		}
		sc := bufio.NewScanner(strings.NewReader(string(b)))
		for sc.Scan() {
			p := strings.SplitN(sc.Text(), ":", 3)
			if len(p) < 3 {
				continue
			}
			var off int64
			if _, err := fmt.Sscan(p[1], &off); err != nil {
				return nil, lambert{}, fmt.Errorf("%s.idx: %q", url, sc.Text())
			}
			ls = append(ls, idxLine{off, p[2]})
		}
		rs.mu.Lock()
		rs.idx[url] = ls
		rs.mu.Unlock()
	}
	at := -1
	for i, l := range ls {
		if strings.HasSuffix(l.desc, suffix) {
			if at >= 0 {
				return nil, lambert{}, fmt.Errorf("%s: two messages end %q", url, suffix)
			}
			at = i
		}
	}
	if at < 0 || at+1 >= len(ls) {
		return nil, lambert{}, fmt.Errorf("%s: no message ending %q", url, suffix)
	}
	b, err := rs.f.get(ctx, url, ls[at].off, ls[at+1].off, "")
	if err != nil {
		return nil, lambert{}, err
	}
	m, err := parseGrib(b)
	if err != nil {
		return nil, lambert{}, err
	}
	g, err := m.lambert()
	if err != nil {
		return nil, lambert{}, err
	}
	v, err := decodeComplex(m)
	if err != nil {
		return nil, lambert{}, err
	}
	if len(v) != g.nx*g.ny {
		return nil, lambert{}, fmt.Errorf("%s: %d values for %dx%d", url, len(v), g.nx, g.ny)
	}
	g.unscan(v)
	return v, g, nil
}

func coreURL(base string, cycle time.Time, fh int) string {
	c := cycle.UTC()
	return fmt.Sprintf("%s/blend.%s/%s/core/blend.t%sz.core.f%03d.co.grib2",
		base, c.Format("20060102"), c.Format("15"), c.Format("15"), fh)
}

func hrrrURL(base string, run time.Time, fh int) string {
	r := run.UTC()
	return fmt.Sprintf("%s/hrrr.%s/conus/hrrr.t%sz.wrfsfcf%02d.grib2", base, r.Format("20060102"), r.Format("15"), fh)
}

// hourSuffix is the .idx ending of the 1-hour accumulation ending at fh
// (HRRR), or its probability of exceeding 0.254 mm (NBM core).
func hourSuffix(fh int, prob bool) string {
	s := fmt.Sprintf(":APCP:surface:%d-%d hour acc fcst:", fh-1, fh)
	if prob {
		s += "prob >0.254:prob fcst 255/255"
	}
	return s
}

// settleBand is the window total, in mm, for which a rain-total market
// settles Yes, allowing for MRMS's 0.1 mm steps: the total in tenths T
// settles Yes for T in [tlo, thi]; a continuous forecast amount x is
// counted as tenths round(10x), so the band is [tlo-0.5, thi+0.5]/10.
func settleBand(m Market) (lo, hi float64) {
	tlo, thi := -1, -1
	for t := 0; t <= 20000; t++ {
		if m.Yes((t*100 + 127) / 254) {
			if tlo < 0 {
				tlo = t
			}
			thi = t
		}
	}
	lo, hi = math.Inf(-1), math.Inf(1)
	if tlo > 0 {
		lo = (float64(tlo) - 0.5) / 10
	}
	if thi >= 0 && thi < 20000 {
		hi = (float64(thi) + 0.5) / 10
	}
	return lo, hi
}

// anyRain reports whether a market is "some rain" (> 0) or "no rain"
// (< 1) in either series: the event an hourly P(> 0.254 mm) speaks to.
func anyRain(m Market) (ok, yesIsRain bool) {
	switch {
	case m.Kind == 'G' && m.Lo == 0:
		return true, true
	case m.Kind == 'L' && m.Hi == 1:
		return true, false
	}
	return false, false
}

// nbhd is a market point's neighbourhood on a forecast grid.
type nbhd struct {
	cells []int
	dist  []float64 // km
}

func neighbourhood(g lambert, lat, lon, maxKm float64) (nbhd, bool) {
	c, ok := g.index(lat, lon)
	if !ok {
		return nbhd{}, false
	}
	ci, cj := c%g.nx, c/g.nx
	k := int(maxKm*1000/g.dx) + 1
	var n nbhd
	for dj := -k; dj <= k; dj++ {
		for di := -k; di <= k; di++ {
			i, j := ci+di, cj+dj
			if i < 0 || j < 0 || i >= g.nx || j >= g.ny {
				continue
			}
			d := math.Hypot(float64(di)*g.dx, float64(dj)*g.dy) / 1000
			if d <= maxKm+1e-9 {
				n.cells = append(n.cells, j*g.nx+i)
				n.dist = append(n.dist, d)
			}
		}
	}
	return n, true
}

// job is one forecast message and what to do with it.
type job struct {
	url, suffix string
	use         func(v []float32, g lambert)
}

// runJobs fetches and decodes jobs with a few workers; use runs under rs.mu.
func (rs *Rescorer) runJobs(ctx context.Context, name string, jobs []job) error {
	ch := make(chan job)
	var wg sync.WaitGroup
	var done int
	for w := 0; w < rs.Workers; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for j := range ch {
				v, g, err := rs.field(ctx, j.url, j.suffix)
				if err != nil {
					rs.Logf("wx rescore: %s: %v", name, err)
					continue
				}
				rs.mu.Lock()
				j.use(v, g)
				done++
				if done%200 == 0 {
					rs.Logf("wx rescore: %s: %d of %d messages", name, done, len(jobs))
				}
				rs.mu.Unlock()
			}
		}()
	}
	for _, j := range jobs {
		select {
		case ch <- j:
		case <-ctx.Done():
			close(ch)
			wg.Wait()
			return ctx.Err()
		}
	}
	close(ch)
	wg.Wait()
	rs.Logf("wx rescore: %s: %d of %d messages read", name, done, len(jobs))
	return nil
}

// Run re-scores every trade in scores/trades.jsonl made before its window.
func (rs *Rescorer) Run(ctx context.Context) error {
	rs.init()
	scoreDir := filepath.Join(rs.Dir, "scores")
	var trades []TradeScore
	if err := readJSONL(filepath.Join(scoreDir, "trades.jsonl"), func(b []byte) error {
		var t TradeScore
		if err := json.Unmarshal(b, &t); err != nil {
			return err
		}
		trades = append(trades, t)
		return nil
	}); err != nil {
		return err
	}
	markets := map[string]MarketScore{}
	if err := readJSONL(filepath.Join(scoreDir, "markets.jsonl"), func(b []byte) error {
		var m MarketScore
		if err := json.Unmarshal(b, &m); err != nil {
			return err
		}
		markets[m.Ticker] = m
		return nil
	}); err != nil {
		return err
	}
	store := map[string][]float32{}
	if err := loadStore(filepath.Join(rs.Dir, "state", "nbm_store.jsonl"), store); err != nil {
		return err
	}

	outName := "rescore.jsonl"
	if rs.Markets > 0 {
		outName = "rescore_markets.jsonl"
		trades = trades[:0]
		var all []MarketScore
		for _, m := range markets {
			if mk, err := ParseTicker(m.Ticker); err == nil && m.Status == "scored" && m.FirstRFQ.Before(mk.Start) {
				all = append(all, m)
			}
		}
		sort.Slice(all, func(i, j int) bool { return all[i].Ticker < all[j].Ticker })
		step := max(1, len(all)/rs.Markets)
		for i := 0; i < len(all); i += step {
			m := all[i]
			mk, _ := ParseTicker(m.Ticker)
			o, id := 0, "untraded"
			if m.MRMSYes != nil && *m.MRMSYes {
				o = 1
			}
			if m.Trades > 0 {
				id = "traded"
			}
			trades = append(trades, TradeScore{Ticker: m.Ticker, Series: m.Series, TradeID: id, Time: m.FirstRFQ,
				YesBps: -1, Outcome: o, HoursBefore: mk.Start.Sub(m.FirstRFQ).Hours()})
		}
	}
	var out []*Rescore
	var mks []Market
	for _, t := range trades {
		ms, ok := markets[t.Ticker]
		mk, err := ParseTicker(t.Ticker)
		if !ok || ms.Status != "scored" || err != nil || !t.Time.Before(mk.Start) {
			continue
		}
		r := &Rescore{Ticker: t.Ticker, Series: t.Series, TradeID: t.TradeID, Time: t.Time, YesBps: t.YesBps,
			Count: t.Count, Outcome: t.Outcome, HoursBefore: t.HoursBefore, WindowHours: mk.Hours,
			Threshold: mk.Threshold(), Lat: ms.Lat, Lon: ms.Lon,
			Aligned: mk.Start.Hour()%6 == 0 && mk.Hours%6 == 0}
		if t.NBMCycle != "" && mk.Series == SeriesRain {
			rs.qmd(r, mk, t.NBMCycle, store)
		}
		out = append(out, r)
		mks = append(mks, mk)
	}
	rs.Logf("wx rescore: %d trade(s) before their window", len(out))
	if err := rs.core(ctx, out, mks); err != nil {
		return err
	}
	if err := rs.hrrr(ctx, out, mks); err != nil {
		return err
	}
	tmp := filepath.Join(scoreDir, outName+".tmp")
	fh, err := os.Create(tmp)
	if err != nil {
		return err
	}
	w := bufio.NewWriter(fh)
	for _, r := range out {
		b, _ := json.Marshal(r)
		w.Write(append(b, '\n'))
	}
	if err := w.Flush(); err != nil {
		return err
	}
	if err := fh.Close(); err != nil {
		return err
	}
	return os.Rename(tmp, filepath.Join(scoreDir, outName))
}

// qmd recomputes the QMD probability from stored percentiles under three
// thresholds: old (rainBand), settle (settleBand), and 0.254 mm for
// "any rain" markets (QMD's own lowest probability threshold).
func (rs *Rescorer) qmd(r *Rescore, mk Market, cycleS string, store map[string][]float32) {
	cyc, err := time.Parse("2006-01-02T15Z", cycleS)
	if err != nil {
		return
	}
	cell, ok := nbmCell(mk)
	if !ok {
		return
	}
	ps := windowPeriods(mk.Start, mk.End())
	var qs [][]float64
	var ws []float64
	for _, p := range ps {
		q, ok := store[storeKey(cyc, int(p.end.Sub(cyc).Hours()), cell)]
		if !ok {
			return
		}
		qf := make([]float64, len(q))
		for i, v := range q {
			qf[i] = float64(v)
		}
		qs, ws = append(qs, qf), append(ws, p.weight)
	}
	r.QMDCycle, r.QMDAgeH = cycleS, r.Time.Sub(cyc).Hours()
	r.QMD = map[string][2]int{}
	put := func(name string, lo, hi float64) {
		c, i := probBounds(qs, ws, lo, hi)
		r.QMD[name] = [2]int{toBps(c), toBps(i)}
	}
	lo, hi := rainBand(mk)
	put("old", lo, hi)
	lo, hi = settleBand(mk)
	put("settle", lo, hi)
	if ok, yesRain := anyRain(mk); ok {
		if yesRain {
			put("p254", 0.254, math.Inf(1))
		} else {
			put("p254", math.Inf(-1), 0.254)
		}
	}
}

// core: NBM core hourly cycles, for "any rain" markets.
func (rs *Rescorer) core(ctx context.Context, out []*Rescore, mks []Market) error {
	type pairKey struct {
		ticker string
		cycle  time.Time
	}
	probs := map[pairKey][]float64{} // per window hour, -1 until read
	var refs []pairKey
	cellOf := map[string]int{}
	for i, r := range out {
		mk := mks[i]
		refs = append(refs, pairKey{})
		ok, _ := anyRain(mk)
		if !ok {
			continue
		}
		cell, inGrid := nbmCell(mk)
		if !inGrid {
			r.CoreNote = "outside the NBM grid"
			continue
		}
		cellOf[mk.Ticker] = cell
		var pick time.Time
		for c := r.Time.Truncate(time.Hour); !c.Before(r.Time.Add(-12 * time.Hour)); c = c.Add(-time.Hour) {
			fhEnd := int(mk.End().Sub(c).Hours())
			if fhEnd > 36 {
				r.CoreNote = "window ends beyond the 36 hourly hours of NBM core"
				break
			}
			lm, err := rs.published(ctx, coreURL(rs.NBMBase, c, fhEnd))
			if err != nil {
				return err
			}
			if !lm.IsZero() && !lm.After(r.Time) {
				pick = c
				break
			}
		}
		if pick.IsZero() {
			if r.CoreNote == "" {
				r.CoreNote = "no NBM core cycle published in the 12 h before the trade"
			}
			continue
		}
		k := pairKey{mk.Ticker, pick}
		refs[i] = k
		r.CoreCycle, r.CoreAgeH = pick.Format("2006-01-02T15Z"), r.Time.Sub(pick).Hours()
		if _, ok := probs[k]; !ok {
			p := make([]float64, mk.Hours)
			for h := range p {
				p[h] = -1
			}
			probs[k] = p
		}
	}
	// One job per (cycle, fh) message, filling every pair that needs it.
	type msgKey struct {
		cycle time.Time
		fh    int
	}
	users := map[msgKey][]func(v []float32){}
	for k, p := range probs {
		mk, _ := ParseTicker(k.ticker)
		cell := cellOf[k.ticker]
		for h := range p {
			fh := int(mk.Start.Sub(k.cycle).Hours()) + h + 1
			key := msgKey{k.cycle, fh}
			users[key] = append(users[key], func(v []float32) { p[h] = float64(v[cell]) / 100 })
		}
	}
	var jobs []job
	for k, us := range users {
		jobs = append(jobs, job{url: coreURL(rs.NBMBase, k.cycle, k.fh), suffix: hourSuffix(k.fh, true),
			use: func(v []float32, g lambert) {
				if !sameGrid(g, NBMConusGrid) {
					return
				}
				for _, u := range us {
					u(v)
				}
			}})
	}
	sort.Slice(jobs, func(i, j int) bool { return jobs[i].url < jobs[j].url })
	rs.Logf("wx rescore: NBM core: %d market-cycle pair(s), %d message(s)", len(probs), len(jobs))
	if err := rs.runJobs(ctx, "NBM core", jobs); err != nil {
		return err
	}
	for i, r := range out {
		k := refs[i]
		if k.ticker == "" {
			continue
		}
		p := probs[k]
		mx, none := 0.0, 1.0
		for _, v := range p {
			if v < 0 || v > 1 || math.IsNaN(v) {
				r.CoreNote = "NBM core hour missing"
				r.Core = nil
				break
			}
			mx, none = math.Max(mx, v), none*(1-v)
		}
		if r.CoreNote != "" {
			continue
		}
		dep, ind := mx, 1-none
		if _, yesRain := anyRain(mks[i]); !yesRain {
			dep, ind = 1-dep, 1-ind
		}
		r.Core = &[2]int{toBps(dep), toBps(ind)}
	}
	return nil
}

// hrrr: neighbourhood probabilities from the latest HRRR run.
func (rs *Rescorer) hrrr(ctx context.Context, out []*Rescore, mks []Market) error {
	maxR := 0.0
	for _, r := range rs.Radii {
		maxR = math.Max(maxR, r)
	}
	type pairKey struct {
		ticker string
		run    time.Time
	}
	type acc struct {
		mk     Market
		n      nbhd
		tenths []int // per neighbourhood cell: window total, tenths of mm
		wet    []int // hours >= 0.254 mm (3 tenths)
		hours  int   // messages applied
	}
	accs := map[pairKey]*acc{}
	refs := make([]pairKey, len(out))
	for i, r := range out {
		mk := mks[i]
		var pick time.Time
		for run := r.Time.Truncate(time.Hour); !run.Before(r.Time.Add(-18 * time.Hour)); run = run.Add(-time.Hour) {
			maxFH := 18
			if run.Hour()%6 == 0 {
				maxFH = 48
			}
			fhEnd := int(mk.End().Sub(run).Hours())
			if fhEnd > maxFH {
				continue
			}
			lm, err := rs.published(ctx, hrrrURL(rs.HRRRBase, run, fhEnd))
			if err != nil {
				return err
			}
			if !lm.IsZero() && !lm.After(r.Time) {
				pick = run
				break
			}
		}
		if pick.IsZero() {
			r.HRRRNote = "no HRRR run published in the 18 h before the trade reaches the window end"
			continue
		}
		k := pairKey{mk.Ticker, pick}
		refs[i] = k
		r.HRRRRun, r.HRRRAgeH = pick.Format("2006-01-02T15Z"), r.Time.Sub(pick).Hours()
		if accs[k] == nil {
			accs[k] = &acc{mk: mk}
		}
	}
	type msgKey struct {
		run time.Time
		fh  int
	}
	users := map[msgKey][]*acc{}
	for k, a := range accs {
		f0 := int(a.mk.Start.Sub(k.run).Hours())
		for h := 1; h <= a.mk.Hours; h++ {
			m := msgKey{k.run, f0 + h}
			users[m] = append(users[m], a)
		}
	}
	var jobs []job
	for k, as := range users {
		jobs = append(jobs, job{url: hrrrURL(rs.HRRRBase, k.run, k.fh), suffix: hourSuffix(k.fh, false),
			use: func(v []float32, g lambert) {
				for _, a := range as {
					if a.n.cells == nil {
						n, ok := neighbourhood(g, float64(a.mk.LatMilli)/1000, float64(a.mk.LonMilli)/1000, maxR)
						if !ok {
							continue
						}
						a.n = n
						a.tenths, a.wet = make([]int, len(n.cells)), make([]int, len(n.cells))
					}
					for i, c := range a.n.cells {
						x := float64(v[c])
						if math.IsNaN(x) || x < 0 {
							x = 0
						}
						t := int(math.Round(x * 10))
						a.tenths[i] += t
						if t*100 >= 254 {
							a.wet[i]++
						}
					}
					a.hours++
				}
			}})
	}
	sort.Slice(jobs, func(i, j int) bool { return jobs[i].url < jobs[j].url })
	rs.Logf("wx rescore: HRRR: %d market-run pair(s), %d message(s)", len(accs), len(jobs))
	if err := rs.runJobs(ctx, "HRRR", jobs); err != nil {
		return err
	}
	for i, r := range out {
		k := refs[i]
		if k.ticker == "" {
			continue
		}
		a := accs[k]
		if a.n.cells == nil || a.hours != a.mk.Hours {
			r.HRRRNote = fmt.Sprintf("HRRR: %d of %d hours read", a.hours, a.mk.Hours)
			continue
		}
		r.HRRR = map[string]int{}
		for _, rad := range rs.Radii {
			yes, n := 0, 0
			for ci := range a.n.cells {
				if a.n.dist[ci] > rad+1e-9 {
					continue
				}
				n++
				val := a.wet[ci]
				if a.mk.Series != SeriesRainHours {
					val = (a.tenths[ci]*100 + 127) / 254
				}
				if a.mk.Yes(val) {
					yes++
				}
			}
			if n > 0 {
				r.HRRR[fmt.Sprintf("r%g", rad)] = toBps(float64(yes) / float64(n))
			}
		}
	}
	return nil
}

func readJSONL(path string, each func([]byte) error) error {
	fh, err := os.Open(path)
	if err != nil {
		return err
	}
	defer fh.Close()
	sc := bufio.NewScanner(fh)
	sc.Buffer(make([]byte, 1<<20), 1<<20)
	for sc.Scan() {
		if err := each(sc.Bytes()); err != nil {
			return fmt.Errorf("%s: %w", path, err)
		}
	}
	return sc.Err()
}

// AuditResult is one row of the grid audit: QMD's 6-hour P(> 0.254 mm)
// scored against MRMS over the same 6 hours moved by ShiftH.
type AuditResult struct {
	ShiftH int     `json:"shift_h"`
	N      int     `json:"n"`
	Brier  float64 `json:"brier"`
	Base   float64 `json:"base_rate"`
	Clim   float64 `json:"brier_climatology"`
}

// Audit checks NBM QMD's time alignment and the 1 km cell question at the
// market points (up to maxPoints of them): for each cycle and 6-hour
// period ending fh, QMD's own P(> 0.254 mm) against the MRMS 6-hour total
// (>= 3 tenths) at each point, for the matching period and shifted ones.
// It also reports how often the MRMS outcome 2 km east or north differs.
func (rs *Rescorer) Audit(ctx context.Context, cycles []time.Time, fhs, shifts []int, maxPoints int) ([]AuditResult, map[string]float64, error) {
	rs.init()
	seen := map[[2]int]bool{}
	var pts [][2]int // lat, lon in thousandths
	if err := readJSONL(filepath.Join(rs.Dir, "scores", "markets.jsonl"), func(b []byte) error {
		var m MarketScore
		if err := json.Unmarshal(b, &m); err != nil {
			return err
		}
		k := [2]int{int(math.Round(m.Lat * 1000)), int(math.Round(m.Lon * 1000))}
		if !seen[k] {
			seen[k] = true
			pts = append(pts, k)
		}
		return nil
	}); err != nil {
		return nil, nil, err
	}
	sort.Slice(pts, func(i, j int) bool { return pts[i][0]*1000000+pts[i][1] < pts[j][0]*1000000+pts[j][1] })
	if len(pts) > maxPoints {
		step := float64(len(pts)) / float64(maxPoints)
		var keep [][2]int
		for i := 0; i < maxPoints; i++ {
			keep = append(keep, pts[int(float64(i)*step)])
		}
		pts = keep
	}
	type pt struct{ nbm, c, east, north int }
	var P []pt
	var mcells []int
	for _, p := range pts {
		nc, ok1 := NBMConusGrid.index(float64(p[0])/1000, float64(p[1])/1000)
		mc, ok2 := mrmsCell(p[0], p[1])
		if !ok1 || !ok2 || mc < 2*mrmsGrid.ni || mc%mrmsGrid.ni >= mrmsGrid.ni-2 {
			continue
		}
		P = append(P, pt{nc, mc, mc + 2, mc - 2*mrmsGrid.ni})
		mcells = append(mcells, mc, mc+2, mc-2*mrmsGrid.ni)
	}
	rs.Logf("wx audit: %d points", len(P))
	// QMD probabilities per (cycle, fh).
	type ck struct {
		c  time.Time
		fh int
	}
	prob := map[ck][]float64{}
	var jobs []job
	for _, c := range cycles {
		for _, fh := range fhs {
			k := ck{c, fh}
			jobs = append(jobs, job{url: qmdURL(rs.NBMBase, c, fh),
				suffix: fmt.Sprintf(":APCP:surface:%d-%d hour acc fcst:prob >0.254:prob fcst 255/255", fh-6, fh),
				use: func(v []float32, g lambert) {
					if !sameGrid(g, NBMConusGrid) {
						return
					}
					p := make([]float64, len(P))
					for i, q := range P {
						p[i] = float64(v[q.nbm]) / 100
					}
					prob[k] = p
				}})
		}
	}
	if err := rs.runJobs(ctx, "QMD prob", jobs); err != nil {
		return nil, nil, err
	}
	// MRMS hours, each decoded once.
	hours := map[time.Time][]int{}
	need := map[time.Time]bool{}
	for k := range prob {
		for _, s := range shifts {
			end := k.c.Add(time.Duration(k.fh+s) * time.Hour)
			for h := 0; h < 6; h++ {
				need[end.Add(-time.Duration(h)*time.Hour)] = true
			}
		}
	}
	for end := range need {
		v, err := mrmsHour(ctx, rs.f, rs.MRMSBase, end, mcells)
		if err == errNotFound {
			continue
		}
		if err != nil {
			return nil, nil, err
		}
		hours[end] = v
	}
	rs.Logf("wx audit: MRMS %d of %d hours", len(hours), len(need))
	window := func(end time.Time, i, which int) (int, bool) {
		t := 0
		for h := 0; h < 6; h++ {
			v, ok := hours[end.Add(-time.Duration(h)*time.Hour)]
			if !ok || v[3*i+which] < 0 {
				return 0, false
			}
			t += v[3*i+which]
		}
		return t, true
	}
	var res []AuditResult
	rep := map[string]float64{}
	var nRep, diffE, diffN, wet0 int
	for _, s := range shifts {
		r := AuditResult{ShiftH: s}
		var sb, yes float64
		for k, p := range prob {
			end := k.c.Add(time.Duration(k.fh+s) * time.Hour)
			for i := range P {
				t, ok := window(end, i, 0)
				if !ok || math.IsNaN(p[i]) {
					continue
				}
				o := 0.0
				if t >= 3 {
					o = 1
				}
				sb += (p[i] - o) * (p[i] - o)
				yes += o
				r.N++
				if s == 0 {
					te, ok1 := window(end, i, 1)
					tn, ok2 := window(end, i, 2)
					if ok1 && ok2 {
						nRep++
						if (te >= 3) != (t >= 3) {
							diffE++
						}
						if (tn >= 3) != (t >= 3) {
							diffN++
						}
						if t >= 3 || te >= 3 || tn >= 3 {
							wet0++
						}
					}
				}
			}
		}
		if r.N > 0 {
			r.Brier, r.Base = sb/float64(r.N), yes/float64(r.N)
			r.Clim = r.Base * (1 - r.Base)
		}
		res = append(res, r)
	}
	if nRep > 0 {
		rep["pairs"] = float64(nRep)
		rep["differ_2km_east"] = float64(diffE) / float64(nRep)
		rep["differ_2km_north"] = float64(diffN) / float64(nRep)
		rep["differ_given_any_wet_east"] = float64(diffE) / math.Max(1, float64(wet0))
		rep["differ_given_any_wet_north"] = float64(diffN) / math.Max(1, float64(wet0))
	}
	return res, rep, nil
}
