package wx

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"time"
)

// Scorer runs once (an hourly timer): for every market the watch saw whose
// window closed at least two hours ago, it works out the outcome from MRMS
// Pass 2, reads the market's public trades over REST, and writes each
// trade's price next to the outcome and NBM's probability as of the trade.
//
// Before that it pre-extracts NBM percentiles for trades in the watch's
// live trade log, while their cycle's files are still in the cache.
//
// Output in Dir/scores: markets.jsonl (one line per market scored),
// trades.jsonl (one line per trade). State in Dir/state.
type Scorer struct {
	Dir        string // the watch's data directory
	Cache      string // download cache
	KalshiBase string // REST base, .../trade-api/v2
	MRMSBase   string
	NBMBase    string
	Logf       func(format string, args ...any)
	Now        func() time.Time
	// Hold: how long after the window ends a market waits for missing
	// MRMS hours before it is scored as missing (Kalshi turns to HRRR at
	// 24 h).
	Hold time.Duration
	// NBMFrom: trades before it get no NBM number (each old cycle costs
	// ~25 MB of downloads per 6-hour period); the watch's start.
	NBMFrom time.Time
}

type scoreState struct {
	Done        map[string]string     `json:"done"`         // ticker -> status
	Avail       map[string]availEntry `json:"nbm_avail"`    // QMD file publication times
	TradeOffset map[string]int64      `json:"trade_offset"` // live trade log -> bytes read
}

// kMarket is the part of Kalshi's market record the scorer keeps.
type kMarket struct {
	Ticker          string `json:"ticker"`
	Status          string `json:"status"`
	Result          string `json:"result"`
	ExpirationValue string `json:"expiration_value"`
	Volume          string `json:"volume_fp"`
	CloseTime       string `json:"close_time"`
}

type kTrade struct {
	TradeID   string `json:"trade_id"`
	Ticker    string `json:"ticker"`
	Yes       string `json:"yes_price_dollars"`
	Count     string `json:"count_fp"`
	TakerSide string `json:"taker_side"`
	Created   string `json:"created_time"`
	Block     bool   `json:"is_block_trade"`
}

// MarketScore is one line of scores/markets.jsonl.
type MarketScore struct {
	Ticker       string    `json:"ticker"`
	Series       string    `json:"series"`
	Lat          float64   `json:"lat"`
	Lon          float64   `json:"lon"`
	WindowStart  time.Time `json:"window_start"`
	WindowEnd    time.Time `json:"window_end"`
	Threshold    string    `json:"threshold"`
	FirstRFQ     time.Time `json:"first_rfq_seen"`
	Status       string    `json:"status"` // scored | mrms_missing | not_listed | outside_grid
	MRMSValue    *int      `json:"mrms_value,omitempty"`
	MRMSTotalMM  *float64  `json:"mrms_total_mm,omitempty"`
	MRMSYes      *bool     `json:"mrms_yes,omitempty"`
	MissingHours []string  `json:"missing_hours,omitempty"`
	KalshiStatus string    `json:"kalshi_status,omitempty"`
	KalshiResult string    `json:"kalshi_result,omitempty"`
	KalshiValue  string    `json:"kalshi_expiration_value,omitempty"`
	Agree        *bool     `json:"agree_with_kalshi,omitempty"`
	Volume       string    `json:"volume,omitempty"`
	Trades       int       `json:"trades"`
	ScoredAt     time.Time `json:"scored_at"`
}

// TradeScore is one line of scores/trades.jsonl.
type TradeScore struct {
	Ticker      string    `json:"ticker"`
	Series      string    `json:"series"`
	TradeID     string    `json:"trade_id"`
	Time        time.Time `json:"time"`
	YesBps      int       `json:"yes_bps"`
	Count       string    `json:"count"`
	TakerSide   string    `json:"taker_side"`
	Block       bool      `json:"block,omitempty"`
	HoursBefore float64   `json:"hours_before_window"`
	Outcome     int       `json:"outcome"` // 1 = Yes (from MRMS)
	// Brier score of the trade price, in bps^2 / 10^4 (0..10000).
	BrierPrice int    `json:"brier_price"`
	NBMCycle   string `json:"nbm_cycle,omitempty"`
	// NBM's P(Yes) under the two aggregation bounds, bps.
	NBMComono *int   `json:"nbm_p_comono,omitempty"`
	NBMIndep  *int   `json:"nbm_p_indep,omitempty"`
	BrierNBM  *int   `json:"brier_nbm_mid,omitempty"`
	NBMNote   string `json:"nbm_note,omitempty"`
}

func brier(pBps, outcome int) int {
	d := pBps - outcome*10000
	return d * d / 10000
}

// Run scores everything due and returns counts.
func (s *Scorer) Run(ctx context.Context) error {
	if s.Logf == nil {
		s.Logf = log.Printf
	}
	if s.Now == nil {
		s.Now = time.Now
	}
	now := s.Now().UTC()
	stateDir, outDir := filepath.Join(s.Dir, "state"), filepath.Join(s.Dir, "scores")
	for _, d := range []string{stateDir, outDir, s.Cache} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			return err
		}
	}
	st := scoreState{Done: map[string]string{}, Avail: map[string]availEntry{}, TradeOffset: map[string]int64{}}
	statePath := filepath.Join(stateDir, "score_state.json")
	if b, err := os.ReadFile(statePath); err == nil {
		if err := json.Unmarshal(b, &st); err != nil {
			return fmt.Errorf("state: %w", err)
		}
	}
	f := newFetcher(s.Cache)
	nb := &nbm{f: f, base: s.NBMBase, avail: st.Avail, store: map[string][]float32{}, idx: map[string]string{}}
	storePath := filepath.Join(stateDir, "nbm_store.jsonl")
	if err := loadStore(storePath, nb.store); err != nil {
		return err
	}
	sw, err := os.OpenFile(storePath, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o644)
	if err != nil {
		return err
	}
	defer sw.Close()
	nb.storeW = sw
	save := func() error {
		b, err := json.Marshal(st)
		if err != nil {
			return err
		}
		tmp := statePath + ".tmp"
		if err := os.WriteFile(tmp, b, 0o644); err != nil {
			return err
		}
		return os.Rename(tmp, statePath)
	}

	markets, err := loadMarkets(s.Dir)
	if err != nil {
		return err
	}

	// 1. NBM for trades in the live log, while their cycle is cached.
	if err := s.preExtract(ctx, nb, markets, &st); err != nil {
		s.Logf("wx score: pre-extract: %v", err)
	}
	if err := save(); err != nil {
		return err
	}

	// 2. Markets due: window ended at least 2 h ago, not yet scored.
	var due []marketLine
	for _, m := range markets {
		if _, done := st.Done[m.Ticker]; done || m.ParseError != "" {
			continue
		}
		if !now.Before(m.WindowEnd.Add(2 * time.Hour)) {
			due = append(due, m)
		}
	}
	sort.Slice(due, func(i, j int) bool { return due[i].WindowEnd.Before(due[j].WindowEnd) })
	s.Logf("wx score: %d market(s) seen, %d due", len(markets), len(due))
	if len(due) == 0 {
		cleanCache(s.Cache, now)
		return save()
	}

	kms, err := s.listMarkets(ctx, due)
	if err != nil {
		return fmt.Errorf("kalshi markets: %w", err)
	}
	s.Logf("wx score: Kalshi lists %d of them", len(kms))

	// MRMS: every hour any due market needs, each file decoded once.
	cellOf := map[string]int{}
	hourCells := map[time.Time]map[int]bool{}
	for _, m := range due {
		mk, _ := ParseTicker(m.Ticker)
		c, ok := mrmsCell(mk.LatMilli, mk.LonMilli)
		if !ok {
			cellOf[m.Ticker] = -1
			continue
		}
		cellOf[m.Ticker] = c
		for h := 1; h <= mk.Hours; h++ {
			end := mk.Start.Add(time.Duration(h) * time.Hour)
			if hourCells[end] == nil {
				hourCells[end] = map[int]bool{}
			}
			hourCells[end][c] = true
		}
	}
	hourVals := map[time.Time]map[int]int{} // nil map: file not published
	for end, set := range hourCells {
		cells := make([]int, 0, len(set))
		for c := range set {
			cells = append(cells, c)
		}
		v, err := mrmsHour(ctx, f, s.MRMSBase, end, cells)
		if errors.Is(err, errNotFound) {
			continue
		}
		if err != nil {
			return fmt.Errorf("mrms %s: %w", end.Format(time.RFC3339), err)
		}
		hv := map[int]int{}
		for i, c := range cells {
			hv[c] = v[i]
		}
		hourVals[end] = hv
	}
	s.Logf("wx score: MRMS: %d hour file(s) needed, %d published", len(hourCells), len(hourVals))

	mw, err := os.OpenFile(filepath.Join(outDir, "markets.jsonl"), os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o644)
	if err != nil {
		return err
	}
	defer mw.Close()
	tw, err := os.OpenFile(filepath.Join(outDir, "trades.jsonl"), os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o644)
	if err != nil {
		return err
	}
	defer tw.Close()

	type ready struct {
		ms     MarketScore
		mk     Market
		trades []kTrade
	}
	var batch []ready
	scored, waiting := 0, 0
	// After Kalshi refuses a trade list (429 past the retries), markets
	// that need one wait for the next run instead of failing this one.
	throttled := false
	for _, m := range due {
		mk, _ := ParseTicker(m.Ticker)
		ms := MarketScore{Ticker: m.Ticker, Series: m.Series, Lat: m.Lat, Lon: m.Lon, WindowStart: m.WindowStart,
			WindowEnd: m.WindowEnd, Threshold: m.Threshold, FirstRFQ: m.FirstRFQ, ScoredAt: now}
		km, listed := kms[m.Ticker]
		if !listed {
			if now.Before(m.WindowEnd.Add(12 * time.Hour)) {
				waiting++
				continue
			}
			ms.Status = "not_listed"
		}
		ms.KalshiStatus, ms.KalshiResult, ms.KalshiValue, ms.Volume = km.Status, km.Result, km.ExpirationValue, km.Volume
		c := cellOf[m.Ticker]
		if c < 0 {
			ms.Status = "outside_grid"
		}
		if ms.Status == "" {
			hourly := make([]int, 0, mk.Hours)
			for h := 1; h <= mk.Hours; h++ {
				end := mk.Start.Add(time.Duration(h) * time.Hour)
				hv := hourVals[end]
				v, ok := hv[c]
				if hv == nil || !ok || v < 0 {
					ms.MissingHours = append(ms.MissingHours, end.Format("2006-01-02T15Z"))
					continue
				}
				hourly = append(hourly, v)
			}
			if len(ms.MissingHours) > 0 {
				if now.Before(m.WindowEnd.Add(s.Hold)) {
					waiting++
					continue
				}
				ms.Status = "mrms_missing"
			} else {
				o := outcome(mk, hourly)
				ms.Status = "scored"
				mm := float64(o.TotalTenthsMM) / 10
				ms.MRMSValue, ms.MRMSTotalMM, ms.MRMSYes = &o.Value, &mm, &o.Yes
				if km.Result == "yes" || km.Result == "no" {
					agree := (km.Result == "yes") == o.Yes
					ms.Agree = &agree
				}
			}
		}
		var trades []kTrade
		if vol, _ := strconv.ParseFloat(km.Volume, 64); vol > 0 {
			if throttled {
				waiting++
				continue
			}
			trades, err = s.marketTrades(ctx, m.Ticker)
			if err != nil {
				if ctx.Err() != nil {
					return ctx.Err()
				}
				s.Logf("wx score: trades %s: %v; markets with trades wait for the next run", m.Ticker, err)
				throttled = true
				waiting++
				continue
			}
		}
		ms.Trades = len(trades)
		batch = append(batch, ready{ms, mk, trades})
		if len(batch)%500 == 0 {
			s.Logf("wx score: %d market(s) through MRMS and trades", len(batch))
		}
	}

	// NBM for every trade of a scored rain-total market, batched by file.
	type tradeRef struct {
		bi, ti int
		cycle  time.Time
		ps     []period
		cell   int
		note   string
	}
	var refs []tradeRef
	need := map[string]map[int]bool{} // fileKey -> cells
	needAt := map[string][2]any{}
	for bi, r := range batch {
		if r.ms.Status != "scored" {
			continue
		}
		for ti, t := range r.trades {
			ref := tradeRef{bi: bi, ti: ti}
			if r.mk.Series != SeriesRain {
				ref.note = "no NBM comparison for rain hours"
				refs = append(refs, ref)
				continue
			}
			tt, err := time.Parse(time.RFC3339Nano, t.Created)
			if err != nil {
				ref.note = "bad trade time"
				refs = append(refs, ref)
				continue
			}
			if tt.Before(s.NBMFrom) {
				ref.note = "trade before the watch: no NBM"
				refs = append(refs, ref)
				continue
			}
			ps := windowPeriods(r.mk.Start, r.mk.End())
			cyc, ok, note, err := nb.asOf(ctx, tt, ps, r.mk.Start)
			if err != nil {
				return fmt.Errorf("nbm as-of: %w", err)
			}
			ref.ps, ref.note = ps, note
			if ok {
				cell, inGrid := nbmCell(r.mk)
				if !inGrid {
					ref.note = "point outside the NBM grid"
				} else {
					ref.cycle, ref.cell = cyc, cell
					for _, p := range ps {
						fh := int(p.end.Sub(cyc).Hours())
						k := fileKey(cyc, fh)
						if need[k] == nil {
							need[k] = map[int]bool{}
							needAt[k] = [2]any{cyc, fh}
						}
						need[k][cell] = true
					}
				}
			}
			refs = append(refs, ref)
		}
	}
	s.Logf("wx score: NBM: %d trade(s), %d file period(s) to read", len(refs), len(need))
	for k, set := range need {
		cells := make([]int, 0, len(set))
		for c := range set {
			cells = append(cells, c)
		}
		cyc, fh := needAt[k][0].(time.Time), needAt[k][1].(int)
		if _, err := nb.percentiles(ctx, cyc, fh, cells); err != nil {
			s.Logf("wx score: nbm %s: %v", k, err)
		}
	}
	tradeScores := make([][]TradeScore, len(batch))
	for _, ref := range refs {
		r := batch[ref.bi]
		t := r.trades[ref.ti]
		tt, _ := time.Parse(time.RFC3339Nano, t.Created)
		bps, err := DollarsToBps(t.Yes)
		if err != nil {
			s.Logf("wx score: %s trade %s: %v", r.ms.Ticker, t.TradeID, err)
			continue
		}
		out := 0
		if *r.ms.MRMSYes {
			out = 1
		}
		ts := TradeScore{Ticker: r.ms.Ticker, Series: r.ms.Series, TradeID: t.TradeID, Time: tt, YesBps: bps,
			Count: t.Count, TakerSide: t.TakerSide, Block: t.Block, Outcome: out, BrierPrice: brier(bps, out),
			HoursBefore: r.mk.Start.Sub(tt).Hours(), NBMNote: ref.note}
		if !ref.cycle.IsZero() {
			ts.NBMCycle = ref.cycle.Format("2006-01-02T15Z")
			qs := make([][]float64, 0, len(ref.ps))
			ws := make([]float64, 0, len(ref.ps))
			for _, p := range ref.ps {
				q, ok := nb.store[storeKey(ref.cycle, int(p.end.Sub(ref.cycle).Hours()), ref.cell)]
				if !ok {
					break
				}
				qf := make([]float64, len(q))
				for i, v := range q {
					qf[i] = float64(v)
				}
				qs, ws = append(qs, qf), append(ws, p.weight)
			}
			if len(qs) != len(ref.ps) {
				ts.NBMNote = "NBM percentiles not available"
			} else {
				lo, hi := rainBand(r.mk)
				pc, pi := probBounds(qs, ws, lo, hi)
				c, i := toBps(pc), toBps(pi)
				mid := (c + i) / 2
				b := brier(mid, out)
				ts.NBMComono, ts.NBMIndep, ts.BrierNBM = &c, &i, &b
			}
		}
		tradeScores[ref.bi] = append(tradeScores[ref.bi], ts)
	}

	enc := func(fh *os.File, v any) error {
		b, err := json.Marshal(v)
		if err != nil {
			return err
		}
		_, err = fh.Write(append(b, '\n'))
		return err
	}
	for bi, r := range batch {
		for _, ts := range tradeScores[bi] {
			if err := enc(tw, ts); err != nil {
				return err
			}
		}
		if err := enc(mw, r.ms); err != nil {
			return err
		}
		st.Done[r.ms.Ticker] = r.ms.Status
		scored++
	}
	withTrades := 0
	for _, r := range batch {
		if len(r.trades) > 0 {
			withTrades++
		}
	}
	s.Logf("wx score: scored %d market(s) (%d with trades), %d waiting; %d NBM message(s) read",
		scored, withTrades, waiting, nb.fetched)
	cleanCache(s.Cache, now)
	return save()
}

// nbmCell is the NBM grid point nearest a market's point. The NBM CONUS
// grid is fixed; its projection comes from a decoded message, so the first
// call loads it.
var nbmGrid *lambert

func nbmCell(m Market) (int, bool) {
	if nbmGrid == nil {
		return 0, false
	}
	return nbmGrid.index(float64(m.LatMilli)/1000, float64(m.LonMilli)/1000)
}

// NBMConusGrid is NBM's 2.5 km CONUS Lambert grid, as decoded from a QMD
// message (2026-12-12): the projection used for point lookups.
var NBMConusGrid = lambert{nx: 2345, ny: 1597, la1: 19.229, lo1: 233.7234, lov: 265, latin1: 25, latin2: 25,
	dx: 2539.703, dy: 2539.703, radius: 6371200, scanMode: 0x40}

func init() { g := NBMConusGrid; nbmGrid = &g }

// preExtract reads the live trade log written since the last run and
// stores NBM percentiles for each rain-total trade's as-of cycle.
func (s *Scorer) preExtract(ctx context.Context, nb *nbm, markets map[string]marketLine, st *scoreState) error {
	files, _ := filepath.Glob(filepath.Join(s.Dir, "trades-*.jsonl"))
	need := map[string]map[int]bool{}
	needAt := map[string][2]any{}
	n := 0
	for _, path := range files {
		name := filepath.Base(path)
		fh, err := os.Open(path)
		if err != nil {
			return err
		}
		off := st.TradeOffset[name]
		if _, err := fh.Seek(off, 0); err != nil {
			fh.Close()
			return err
		}
		r := bufio.NewReader(fh)
		for {
			line, err := r.ReadBytes('\n')
			if err != nil {
				break // a partial last line is read next run
			}
			off += int64(len(line))
			var l struct {
				Msg struct {
					Ticker string `json:"market_ticker"`
					TS     int64  `json:"ts"`
				} `json:"msg"`
			}
			if json.Unmarshal(line, &l) != nil {
				continue
			}
			mk, err := ParseTicker(l.Msg.Ticker)
			if err != nil || mk.Series != SeriesRain {
				continue
			}
			ps := windowPeriods(mk.Start, mk.End())
			cyc, ok, _, err := nb.asOf(ctx, time.Unix(l.Msg.TS, 0), ps, mk.Start)
			if err != nil {
				fh.Close()
				return err
			}
			cell, in := nbmCell(mk)
			if !ok || !in {
				continue
			}
			n++
			for _, p := range ps {
				f := int(p.end.Sub(cyc).Hours())
				k := fileKey(cyc, f)
				if need[k] == nil {
					need[k] = map[int]bool{}
					needAt[k] = [2]any{cyc, f}
				}
				need[k][cell] = true
			}
		}
		fh.Close()
		st.TradeOffset[name] = off
	}
	for k, set := range need {
		cells := make([]int, 0, len(set))
		for c := range set {
			cells = append(cells, c)
		}
		if _, err := nb.percentiles(ctx, needAt[k][0].(time.Time), needAt[k][1].(int), cells); err != nil {
			s.Logf("wx score: pre-extract %s: %v", k, err)
		}
	}
	s.Logf("wx score: pre-extract: %d live rain trade(s), %d NBM file(s)", n, len(need))
	return nil
}

func loadStore(path string, store map[string][]float32) error {
	fh, err := os.Open(path)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	defer fh.Close()
	sc := bufio.NewScanner(fh)
	sc.Buffer(make([]byte, 1<<16), 1<<20)
	for sc.Scan() {
		var l struct {
			K string    `json:"k"`
			Q []float32 `json:"q"`
		}
		if json.Unmarshal(sc.Bytes(), &l) == nil && len(l.Q) == len(nbmLevels) {
			store[l.K] = l.Q
		}
	}
	return sc.Err()
}

// loadMarkets reads every markets-*.jsonl, first sighting per ticker.
func loadMarkets(dir string) (map[string]marketLine, error) {
	files, err := filepath.Glob(filepath.Join(dir, "markets-*.jsonl"))
	if err != nil {
		return nil, err
	}
	sort.Strings(files)
	out := map[string]marketLine{}
	for _, path := range files {
		fh, err := os.Open(path)
		if err != nil {
			return nil, err
		}
		sc := bufio.NewScanner(fh)
		for sc.Scan() {
			var m marketLine
			if json.Unmarshal(sc.Bytes(), &m) != nil || m.Ticker == "" {
				continue
			}
			if _, ok := out[m.Ticker]; !ok {
				out[m.Ticker] = m
			}
		}
		fh.Close()
		if err := sc.Err(); err != nil {
			return nil, err
		}
	}
	return out, nil
}

// cleanCache drops cached NBM messages for cycles more than 30 h old and
// MRMS files more than 4 days old.
func cleanCache(dir string, now time.Time) {
	cycles, _ := filepath.Glob(filepath.Join(dir, "nbm", "*"))
	for _, c := range cycles {
		t, err := time.Parse("2006010215", filepath.Base(c))
		if err == nil && now.Sub(t) > 30*time.Hour {
			os.RemoveAll(c)
		}
	}
	files, _ := filepath.Glob(filepath.Join(dir, "mrms", "*.grib2.gz"))
	for _, f := range files {
		t, err := time.Parse("20060102-15", strings.TrimSuffix(filepath.Base(f), ".grib2.gz"))
		if err == nil && now.Sub(t) > 96*time.Hour {
			os.Remove(f)
		}
	}
}

// kalshiGet GETs a public REST path, paced and retried on 429.
func (s *Scorer) kalshiGet(ctx context.Context, path string, q url.Values, v any) error {
	u := s.KalshiBase + path + "?" + q.Encode()
	for attempt := 0; ; attempt++ {
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(250 * time.Millisecond):
		}
		req, err := http.NewRequestWithContext(ctx, "GET", u, nil)
		if err != nil {
			return err
		}
		resp, err := http.DefaultClient.Do(req)
		if err != nil {
			if attempt < 4 {
				continue
			}
			return err
		}
		if resp.StatusCode == 429 || resp.StatusCode >= 500 {
			resp.Body.Close()
			if attempt < 6 {
				time.Sleep(time.Duration(attempt+1) * 2 * time.Second)
				continue
			}
			return fmt.Errorf("%s: HTTP %d", path, resp.StatusCode)
		}
		defer resp.Body.Close()
		if resp.StatusCode != 200 {
			return fmt.Errorf("%s: HTTP %d", path, resp.StatusCode)
		}
		return json.NewDecoder(resp.Body).Decode(v)
	}
}

// listMarkets fetches Kalshi's records for the due markets, listing each
// series by close time (KXRFQ markets only list with series_ticker set).
func (s *Scorer) listMarkets(ctx context.Context, due []marketLine) (map[string]kMarket, error) {
	want := map[string]bool{}
	bySeries := map[string][2]time.Time{}
	for _, m := range due {
		want[m.Ticker] = true
		r, ok := bySeries[m.Series]
		if !ok || m.WindowEnd.Before(r[0]) {
			r[0] = m.WindowEnd
		}
		if !ok || m.WindowEnd.After(r[1]) {
			r[1] = m.WindowEnd
		}
		bySeries[m.Series] = r
	}
	out := map[string]kMarket{}
	for series, r := range bySeries {
		cursor := ""
		for {
			q := url.Values{"series_ticker": {series}, "limit": {"1000"},
				"min_close_ts": {strconv.FormatInt(r[0].Add(-time.Minute).Unix(), 10)},
				"max_close_ts": {strconv.FormatInt(r[1].Add(time.Minute).Unix(), 10)}}
			if cursor != "" {
				q.Set("cursor", cursor)
			}
			var page struct {
				Markets []kMarket `json:"markets"`
				Cursor  string    `json:"cursor"`
			}
			if err := s.kalshiGet(ctx, "/markets", q, &page); err != nil {
				return nil, err
			}
			for _, m := range page.Markets {
				if want[m.Ticker] {
					out[m.Ticker] = m
				}
			}
			if page.Cursor == "" || len(page.Markets) == 0 {
				break
			}
			cursor = page.Cursor
		}
	}
	return out, nil
}

// marketTrades reads every public trade of a market.
func (s *Scorer) marketTrades(ctx context.Context, ticker string) ([]kTrade, error) {
	var all []kTrade
	cursor := ""
	for {
		q := url.Values{"ticker": {ticker}, "limit": {"1000"}}
		if cursor != "" {
			q.Set("cursor", cursor)
		}
		var page struct {
			Trades []kTrade `json:"trades"`
			Cursor string   `json:"cursor"`
		}
		if err := s.kalshiGet(ctx, "/markets/trades", q, &page); err != nil {
			return nil, err
		}
		all = append(all, page.Trades...)
		if page.Cursor == "" || len(page.Trades) == 0 {
			break
		}
		cursor = page.Cursor
	}
	sort.Slice(all, func(i, j int) bool { return all[i].Created < all[j].Created })
	return all, nil
}
