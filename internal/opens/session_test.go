package opens

import (
	"context"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/gorilla/websocket"

	"github.com/lucasjohn05/pmde/internal/kalshi"
	"github.com/lucasjohn05/pmde/internal/storage"
)

func TestSessionGroups(t *testing.T) {
	now := time.Date(2026, 12, 4, 13, 0, 0, 0, time.UTC)
	closeAt := time.Date(2026, 12, 5, 4, 59, 0, 0, time.UTC)
	mk := func(ticker, event string, open, close time.Time) kalshi.Market {
		return kalshi.Market{Ticker: ticker, Event: event, Open: open, Close: close}
	}
	markets := []kalshi.Market{
		mk("G-26DEC05-3.48", "G-26DEC05", now.Add(-time.Hour), closeAt),
		mk("G-26DEC05-3.47", "G-26DEC05", now.Add(-time.Hour), closeAt),
		mk("G-26DEC05-3.49", "G-26DEC05", now.Add(90*time.Second), closeAt.Add(time.Minute)), // opens within ahead
		mk("G-26DEC05-3.50", "G-26DEC05", now.Add(10*time.Minute), closeAt),                  // opens later
		mk("G-26DEC05-3.46", "G-26DEC05", now.Add(-time.Hour), closeAt),                      // already recorded
		mk("G-26DEC04-3.48", "G-26DEC04", now.Add(-25*time.Hour), now),                       // closed
		mk("G-26DEC12-3.48", "G-26DEC12", now.Add(-time.Hour), now.Add(7*24*time.Hour)),      // far close
		mk("G-26DEC05-3.48", "G-26DEC05", now.Add(-time.Hour), closeAt),                      // listed twice
		mk("NOEVENT", "", now.Add(-time.Hour), closeAt),
	}
	active := map[string]bool{"G-26DEC05-3.46": true}
	got := sessionGroups("G", markets, active, now, 2*time.Minute, sessionGrace)
	if len(got) != 3 {
		t.Fatalf("got %d groups, want 3: %+v", len(got), got)
	}
	g := got[0]
	if g.Event != "G-26DEC05" || len(g.Markets) != 3 ||
		g.Markets[0].Ticker != "G-26DEC05-3.47" || g.Markets[2].Ticker != "G-26DEC05-3.49" {
		t.Errorf("first group %+v", g)
	}
	if want := closeAt.Add(time.Minute + sessionGrace); !g.Until.Equal(want) {
		t.Errorf("until %v, want the latest close plus grace, %v", g.Until, want)
	}
	if g := got[1]; g.Event != "G-26DEC12" || !g.Until.Equal(now.Add(sessionMax)) {
		t.Errorf("far close: %+v, want capped at %v", g, now.Add(sessionMax))
	}
	if g := got[2]; g.Event != "NOEVENT" || g.Series != "G" {
		t.Errorf("market without an event: %+v", g)
	}
}

// sessionKalshi serves GET /markets for both statuses Sessions asks for.
type sessionKalshi struct {
	mu       sync.Mutex
	open     []string // market JSON
	unopened []string
	byTicker map[string]string // market JSON for a tickers= query
	tickerQs int               // tickers= queries served
}

func (f *sessionKalshi) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	f.mu.Lock()
	defer f.mu.Unlock()
	if r.URL.Path != "/markets" {
		http.NotFound(w, r)
		return
	}
	var ms []string
	if ts := r.URL.Query().Get("tickers"); ts != "" {
		f.tickerQs++
		for _, t := range strings.Split(ts, ",") {
			if m, ok := f.byTicker[t]; ok {
				ms = append(ms, m)
			}
		}
		fmt.Fprintf(w, `{"cursor":"","markets":[%s]}`, strings.Join(ms, ","))
		return
	}
	switch r.URL.Query().Get("status") {
	case "open":
		ms = f.open
	case "unopened":
		ms = f.unopened
	default:
		http.Error(w, "unexpected status", http.StatusBadRequest)
		return
	}
	fmt.Fprintf(w, `{"cursor":"","markets":[%s]}`, strings.Join(ms, ","))
}

func sessionMarketJSON(ticker, event string, open, close time.Time) string {
	return fmt.Sprintf(`{"ticker":%q,"event_ticker":%q,"status":"active","result":"","yes_sub_title":"Above %s",`+
		`"strike_type":"greater","floor_strike":3.48,"open_time":%q,"close_time":%q,"volume_fp":"0.00"}`,
		ticker, event, ticker, open.Format(time.RFC3339Nano), close.Format(time.RFC3339Nano))
}

// An open market is recorded from a snapshot to its close, to one file
// per event, and a second poll during the recording starts nothing new.
func TestSessionsRecordOpenToClose(t *testing.T) {
	const (
		event  = "KXAAAGASD-26DEC05"
		ticker = event + "-3.4800"
	)
	now := time.Now()
	closeAt := now.Add(1500 * time.Millisecond)
	fake := &sessionKalshi{open: []string{sessionMarketJSON(ticker, event, now.Add(-time.Hour), closeAt)}}
	rest := httptest.NewServer(fake)
	defer rest.Close()
	v := &wsVenue{script: func(conn *websocket.Conn, tickers []string) {
		wsSend(conn,
			[]byte(fmt.Sprintf(`{"type":"orderbook_snapshot","sid":1,"seq":1,"msg":{"market_ticker":%q,"yes_dollars_fp":[["0.4100","3.00"]],"no_dollars_fp":[["0.5800","1013.00"]]}}`, ticker)),
			wsDelta(2, ticker, "yes", "0.4000", "5.00"),
		)
	}}
	ws := httptest.NewServer(v)
	defer ws.Close()

	dir := t.TempDir()
	rec := NewRecorder(dir, nil, nil)
	var logMu sync.Mutex
	var logs []string
	s := &Sessions{
		REST:     &kalshi.REST{Base: rest.URL, Interval: time.Nanosecond, MaxRetries: 1},
		URL:      "ws" + strings.TrimPrefix(ws.URL, "http"),
		Series:   []string{"KXAAAGASD"},
		Poll:     time.Hour, // polled by hand below
		Recorder: rec,
		Dir:      dir,
		grace:    time.Millisecond,
		Logf: func(f string, a ...any) {
			logMu.Lock()
			logs = append(logs, fmt.Sprintf(f, a...))
			logMu.Unlock()
		},
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	recDone := make(chan struct{})
	go func() { defer close(recDone); rec.Run(ctx) }()

	s.PollOnce(ctx)
	waitFor(t, 5*time.Second, "the subscription", func() bool { return len(v.subscriptions()) == 1 })
	s.PollOnce(ctx) // the market is still listed open: already recorded
	sessionsLog := filepath.Join(dir, sessionsFile)
	waitFor(t, 10*time.Second, "the recording to end", func() bool {
		_, err := os.Stat(sessionsLog)
		return err == nil
	})
	s.wg.Wait()
	cancel()
	<-recDone

	if n := len(v.subscriptions()); n != 1 {
		t.Errorf("%d subscriptions, want 1 (the second poll must not start another)", n)
	}
	recs, err := storage.ReadJSONL[EventRecord](filepath.Join(dir, sessionsDir, "KXAAAGASD", event+".jsonl"))
	if err != nil {
		t.Fatal(err)
	}
	if len(recs) != 2 || recs[0].Type != "snapshot" || recs[1].Type != "delta" {
		t.Fatalf("records %+v, want the snapshot and the delta", recs)
	}
	if r := recs[1]; r.Market != ticker || r.Event != event || r.Series != "KXAAAGASD" || r.Floor != "3.48" ||
		r.Bid == nil || *r.Bid != 4100 || r.Ask == nil || *r.Ask != 4200 {
		t.Errorf("delta record %+v", r)
	}
	if _, err := os.Stat(filepath.Join(dir, eventsDir)); !os.IsNotExist(err) {
		t.Errorf("a session wrote to the open capture's events directory (%v)", err)
	}
	caps, err := storage.ReadJSONL[CaptureRecord](sessionsLog)
	if err != nil || len(caps) != 1 {
		t.Fatalf("sessions.jsonl: %+v, %v", caps, err)
	}
	c := caps[0]
	if c.Market != ticker || c.Events != 2 || c.Resyncs != 0 || c.Complete {
		t.Errorf("session record %+v, want 2 events, no resyncs, and incomplete (started after the open)", c)
	}
	// EndMs is whole ms; closeAt has ns: compare at the record's precision.
	if end := time.UnixMilli(c.EndMs); end.Before(closeAt.Truncate(time.Millisecond)) {
		t.Errorf("recording ended at %v, before the close %v", end, closeAt)
	}
}

func TestParseConfigSessions(t *testing.T) {
	c, err := ParseConfig([]byte("series: [A]\nsessions: [KXAAAGASD]\n"))
	if err != nil || len(c.Sessions) != 1 || c.Sessions[0] != "KXAAAGASD" {
		t.Fatalf("%+v, %v", c.Sessions, err)
	}
	for _, bad := range []string{"series: [A]\nsessions: [\"../x\"]\n", "series: [A]\nsessions: [B, B]\n"} {
		if _, err := ParseConfig([]byte(bad)); err == nil {
			t.Errorf("no error for %q", bad)
		}
	}
}

// A bucket event closed early by Kalshi (its close_time a week off) ends
// its recording at the next poll that finds it closed, and frees its
// connection. A market missing from the listing but still active per
// Kalshi, or one Kalshi does not return, keeps recording.
func TestSessionsEndWhenKalshiClosesEarly(t *testing.T) {
	const event = "KXAAAGASCDIL-26DEC11"
	tickers := []string{event + "-3.0", event + "-3.1"}
	now := time.Now()
	weekOff := now.Add(7 * 24 * time.Hour)
	market := func(ticker, status string) string {
		return strings.Replace(sessionMarketJSON(ticker, event, now.Add(-time.Hour), weekOff),
			`"status":"active"`, fmt.Sprintf(`"status":%q`, status), 1)
	}
	fake := &sessionKalshi{open: []string{market(tickers[0], "active"), market(tickers[1], "active")}}
	rest := httptest.NewServer(fake)
	defer rest.Close()
	v := &wsVenue{script: func(conn *websocket.Conn, ts []string) {
		var msgs [][]byte
		for i, tk := range ts {
			msgs = append(msgs, []byte(fmt.Sprintf(`{"type":"orderbook_snapshot","sid":1,"seq":%d,"msg":{"market_ticker":%q,"yes_dollars_fp":[["0.4100","3.00"]],"no_dollars_fp":[["0.5800","10.00"]]}}`, i+1, tk)))
		}
		wsSend(conn, msgs...)
	}}
	ws := httptest.NewServer(v)
	defer ws.Close()

	dir := t.TempDir()
	rec := NewRecorder(dir, nil, nil)
	var logMu sync.Mutex
	var logs []string
	s := &Sessions{
		REST:     &kalshi.REST{Base: rest.URL, Interval: time.Nanosecond, MaxRetries: 1},
		URL:      "ws" + strings.TrimPrefix(ws.URL, "http"),
		Series:   []string{"KXAAAGASCDIL"},
		Poll:     time.Hour, // polled by hand below
		Recorder: rec,
		Dir:      dir,
		Logf: func(f string, a ...any) {
			logMu.Lock()
			logs = append(logs, fmt.Sprintf(f, a...))
			logMu.Unlock()
		},
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	recDone := make(chan struct{})
	go func() { defer close(recDone); rec.Run(ctx) }()
	running := func() int {
		s.mu.Lock()
		defer s.mu.Unlock()
		return len(s.runs)
	}
	ended := func() bool {
		_, err := os.Stat(filepath.Join(dir, sessionsFile))
		return err == nil
	}

	s.PollOnce(ctx)
	waitFor(t, 5*time.Second, "the subscription", func() bool { return len(v.subscriptions()) == 1 })

	// Gone from the listing, but Kalshi returns only one of the two
	// markets: not ended.
	fake.mu.Lock()
	fake.open = nil
	fake.byTicker = map[string]string{tickers[0]: market(tickers[0], "finalized")}
	fake.mu.Unlock()
	s.PollOnce(ctx)
	// Gone from the listing, both returned, one still active: not ended.
	fake.mu.Lock()
	fake.byTicker[tickers[1]] = market(tickers[1], "active")
	fake.mu.Unlock()
	s.PollOnce(ctx)
	time.Sleep(200 * time.Millisecond)
	if ended() || running() != 1 {
		t.Fatalf("recording ended with a market not shown closed (running %d)", running())
	}

	// Both closed: the next poll ends it.
	fake.mu.Lock()
	fake.byTicker[tickers[1]] = market(tickers[1], "closed")
	fake.mu.Unlock()
	s.PollOnce(ctx)
	waitFor(t, 5*time.Second, "the recording to end", ended)
	s.wg.Wait()
	if n := running(); n != 0 {
		t.Errorf("%d recordings still running", n)
	}
	s.PollOnce(ctx) // not listed open: nothing restarts, nothing is checked
	fake.mu.Lock()
	if fake.tickerQs != 3 {
		t.Errorf("%d tickers= queries, want 3 (one per poll that found it unlisted while it ran)", fake.tickerQs)
	}
	fake.mu.Unlock()
	cancel()
	<-recDone

	if n := len(v.subscriptions()); n != 1 {
		t.Errorf("%d subscriptions, want 1", n)
	}
	caps, err := storage.ReadJSONL[CaptureRecord](filepath.Join(dir, sessionsFile))
	if err != nil || len(caps) != 2 {
		t.Fatalf("sessions.jsonl: %+v, %v", caps, err)
	}
	if end := time.UnixMilli(caps[0].EndMs); end.After(now.Add(time.Minute)) {
		t.Errorf("recording ended at %v, want right after the poll", end)
	}
	logMu.Lock()
	defer logMu.Unlock()
	found := false
	for _, l := range logs {
		if strings.Contains(l, event+" closed by Kalshi") {
			found = true
		}
	}
	if !found {
		t.Errorf("no 'closed by Kalshi' log line in %q", logs)
	}
}
