package wx

import (
	"bufio"
	"bytes"
	"compress/gzip"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"math/rand/v2"
	"net/http"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync/atomic"
	"time"

	"github.com/gorilla/websocket"
)

// Watcher logs every rfq_created / rfq_deleted on a weather point market
// (ticker starting KXRFQRAIN: rain totals and rain hours) from the
// communications channel, and every public trade on those markets from the
// trade channel, over one authenticated websocket connection. It
// reconnects (and so resubscribes) on Kalshi error 25 or when no RFQ has
// arrived for quietLimit.
//
// The trade channel only delivers KXRFQ markets to a subscription that
// names them, so each market is added when its first RFQ arrives and
// removed once its window (trading) has closed. The live trade log is
// best effort; the scorer re-reads each traded market's full trade list
// over REST.
//
// Files in Dir (UTC dates): rfq-YYYYMMDD.jsonl, trades-YYYYMMDD.jsonl,
// status.jsonl (connects, disconnects, sequence gaps, drops, errors,
// hourly counts).
type Watcher struct {
	URL    string
	Header func() (http.Header, error)
	Dir    string
	Logf   func(format string, args ...any)
	// Compress asks for permessage-deflate.
	Compress bool

	out      *output
	active   map[string]time.Time // trade-subscribed markets: window end
	seen     map[string]time.Time // markets seen this run: window end
	pending  []string             // markets to add to the trade subscription
	tradeSID int64
	commsSID int64
	nextID   int64
	counts   map[string]int64 // since the last hourly status line
	subSent  bool             // trade subscribe sent, "subscribed" not yet back
	drops    atomic.Int64     // queue full (reader side)
	messages atomic.Int64     // read from the socket
	skipped  atomic.Int64     // prefiltered: another market
	rfqs     int64            // RFQ messages on weather markets handled
}

const (
	readTimeout  = 60 * time.Second
	writeTimeout = 10 * time.Second
	queueSize    = 8192
	// Markets per subscribe / update_subscription command, and the pause
	// between commands when re-adding many after a reconnect (error 27 is
	// "sent too fast").
	batchSize  = 500
	batchPause = 300 * time.Millisecond
	// quietLimit: the communications channel carries thousands of RFQs a
	// second; this long without one means the subscription is gone (Kalshi
	// can drop it, e.g. error 25, and keep the socket open).
	quietLimit = 2 * time.Minute
)

// Run logs until ctx is done, reconnecting with backoff. It returns
// ctx.Err() (or a file error).
func (w *Watcher) Run(ctx context.Context) error {
	if w.Logf == nil {
		w.Logf = log.Printf
	}
	w.out = &output{dir: w.Dir, gz: map[string]bool{"rfq": true}}
	defer w.out.close()
	w.active = map[string]time.Time{}
	w.seen = map[string]time.Time{}
	w.counts = map[string]int64{}
	if err := os.MkdirAll(w.Dir, 0o755); err != nil {
		return err
	}
	w.status("start", nil)
	for attempt := 0; ; attempt++ {
		start := time.Now()
		err := w.session(ctx)
		if ctx.Err() != nil {
			w.status("stop", w.countFields(map[string]any{"reason": ctx.Err().Error()}))
			return ctx.Err()
		}
		var fe fileError
		if errors.As(err, &fe) {
			w.status("fatal", map[string]any{"error": err.Error()})
			return err
		}
		if time.Since(start) > 2*time.Minute {
			attempt = 0
		}
		d := min(time.Duration(1<<min(attempt, 6))*time.Second, time.Minute)
		d += time.Duration(rand.Int64N(int64(time.Second)))
		w.status("disconnect", map[string]any{"error": errString(err), "retry_in_s": d.Seconds()})
		w.Logf("wx: disconnected: %v; retry in %v", err, d.Round(time.Second))
		select {
		case <-ctx.Done():
			w.status("stop", map[string]any{"reason": ctx.Err().Error()})
			return ctx.Err()
		case <-time.After(d):
		}
	}
}

type fileError struct{ error }

func errString(err error) string {
	if err == nil {
		return ""
	}
	return err.Error()
}

func (w *Watcher) session(ctx context.Context) error {
	header, err := w.Header()
	if err != nil {
		return fmt.Errorf("headers: %w", err)
	}
	// A large read buffer: the communications channel runs at thousands
	// of messages a second.
	dialer := websocket.Dialer{HandshakeTimeout: 45 * time.Second, ReadBufferSize: 1 << 16, Proxy: http.ProxyFromEnvironment, EnableCompression: w.Compress}
	conn, resp, err := dialer.DialContext(ctx, w.URL, header)
	if err != nil {
		if resp != nil {
			body, _ := io.ReadAll(io.LimitReader(resp.Body, 512))
			return fmt.Errorf("dial: %w (status %d: %s)", err, resp.StatusCode, body)
		}
		return fmt.Errorf("dial: %w", err)
	}
	defer conn.Close()
	stop := context.AfterFunc(ctx, func() { conn.Close() })
	defer stop()

	w.tradeSID, w.commsSID, w.subSent = 0, 0, false
	// Every market still open, subscribed or still queued, goes back into
	// the new trade subscription.
	w.pending = w.pending[:0]
	for t, end := range w.seen {
		if _, err := ParseTicker(t); err == nil && time.Now().Before(end) {
			w.pending = append(w.pending, t)
		}
	}
	clear(w.active)
	w.status("connect", map[string]any{"readd_markets": len(w.pending)})
	w.Logf("wx: connected; %d market(s) to re-add to trades", len(w.pending))

	conn.SetReadDeadline(time.Now().Add(readTimeout))
	conn.SetPingHandler(func(data string) error {
		conn.SetReadDeadline(time.Now().Add(readTimeout))
		err := conn.WriteControl(websocket.PongMessage, []byte(data), time.Now().Add(writeTimeout))
		var ne interface{ Timeout() bool }
		if errors.Is(err, websocket.ErrCloseSent) || (errors.As(err, &ne) && ne.Timeout()) {
			return nil
		}
		return err
	})
	if err := w.send(conn, "subscribe", map[string]any{"channels": []string{"communications"}}); err != nil {
		return err
	}

	// The reader never blocks: a full queue drops the message and counts
	// it (logged as a status line); the scorer's REST sweep covers trades.
	q := make(chan []byte, queueSize)
	readErr := make(chan error, 1)
	go func() {
		var buf bytes.Buffer
		for {
			_, r, err := conn.NextReader()
			if err == nil {
				buf.Reset()
				_, err = buf.ReadFrom(r)
			}
			if err != nil {
				readErr <- err
				close(q)
				return
			}
			conn.SetReadDeadline(time.Now().Add(readTimeout))
			w.messages.Add(1)
			// The communications channel carries every RFQ on Kalshi
			// (thousands a second, nearly all combos): a message naming
			// a market that isn't a rain market is counted and dropped here,
			// before it is copied or parsed.
			raw := buf.Bytes()
			if i := bytes.Index(raw, marketKey); i >= 0 && !bytes.HasPrefix(raw[i+len(marketKey):], kxrfq) {
				w.skipped.Add(1)
				continue
			}
			select {
			case q <- bytes.Clone(raw):
			default:
				w.drops.Add(1)
			}
		}
	}()

	flush := time.NewTicker(2 * time.Second)
	defer flush.Stop()
	// Markets go onto the trade subscription one batch per tick, so a
	// reconnect's re-add never stalls message handling.
	add := time.NewTicker(batchPause)
	defer add.Stop()
	lastTraffic, lastProgress := time.Now(), w.skipped.Load()+w.rfqs
	prune := time.NewTicker(5 * time.Minute)
	defer prune.Stop()
	hourly := time.NewTicker(time.Hour)
	defer hourly.Stop()
	lastDrops := w.drops.Load()
	for {
		select {
		case msg, ok := <-q:
			if !ok {
				return <-readErr
			}
			if err := w.handle(conn, msg); err != nil {
				return err
			}
		case <-flush.C:
			if err := w.out.flush(); err != nil {
				return fileError{err}
			}
			if d := w.drops.Load(); d != lastDrops {
				w.status("drops", map[string]any{"total": d, "new": d - lastDrops})
				lastDrops = d
			}
			if p := w.skipped.Load() + w.rfqs; p != lastProgress {
				lastTraffic, lastProgress = time.Now(), p
			} else if time.Since(lastTraffic) > quietLimit {
				return fmt.Errorf("no RFQ traffic for %v", quietLimit)
			}
		case <-add.C:
			if err := w.addPending(conn); err != nil {
				return err
			}
		case <-prune.C:
			if err := w.pruneClosed(conn); err != nil {
				return err
			}
		case <-hourly.C:
			w.status("hourly", w.countFields(nil))
		}
	}
}

func (w *Watcher) send(conn *websocket.Conn, cmd string, params map[string]any) error {
	w.nextID++
	b, err := json.Marshal(map[string]any{"id": w.nextID, "cmd": cmd, "params": params})
	if err != nil {
		return err
	}
	conn.SetWriteDeadline(time.Now().Add(writeTimeout))
	if err := conn.WriteMessage(websocket.TextMessage, b); err != nil {
		return fmt.Errorf("%s: %w", cmd, err)
	}
	return nil
}

// addPending puts one batch of queued markets on the trade subscription:
// subscribe with the first batch, add_markets after.
func (w *Watcher) addPending(conn *websocket.Conn) error {
	if len(w.pending) > 0 {
		n := min(len(w.pending), batchSize)
		batch := w.pending[:n]
		if w.tradeSID == 0 {
			// One subscribe in flight at a time: wait for "subscribed".
			if w.subSent {
				return nil
			}
			if err := w.send(conn, "subscribe", map[string]any{"channels": []string{"trade"}, "market_tickers": batch}); err != nil {
				return err
			}
			w.subSent = true
		} else {
			if err := w.send(conn, "update_subscription", map[string]any{
				"sids": []int64{w.tradeSID}, "market_tickers": batch, "action": "add_markets",
			}); err != nil {
				return err
			}
		}
		for _, t := range batch {
			m, _ := ParseTicker(t)
			w.active[t] = m.End()
		}
		w.pending = w.pending[n:]
	}
	return nil
}

// pruneClosed drops markets whose window has ended from the trade
// subscription, keeping it bounded (the market-limit error is 26).
func (w *Watcher) pruneClosed(conn *websocket.Conn) error {
	now := time.Now()
	for t, end := range w.seen {
		if now.After(end.Add(10 * time.Minute)) {
			delete(w.seen, t)
		}
	}
	if w.tradeSID == 0 {
		return nil
	}
	var gone []string
	for t, end := range w.active {
		// A few minutes' grace for trades stamped at the close.
		if now.After(end.Add(10 * time.Minute)) {
			gone = append(gone, t)
		}
	}
	// Removing the last market would widen the subscription to every
	// non-KXRFQ market, so always keep one.
	if len(gone) == len(w.active) && len(gone) > 0 {
		gone = gone[1:]
	}
	for i := 0; i < len(gone); i += batchSize {
		batch := gone[i:min(i+batchSize, len(gone))]
		if err := w.send(conn, "update_subscription", map[string]any{
			"sids": []int64{w.tradeSID}, "market_tickers": batch, "action": "delete_markets",
		}); err != nil {
			return err
		}
		for _, t := range batch {
			delete(w.active, t)
		}
		time.Sleep(batchPause)
	}
	if len(gone) > 0 {
		w.status("pruned", map[string]any{"removed": len(gone), "active_markets": len(w.active)})
	}
	return nil
}

// marketKey is how a message names its market: every RFQ and trade
// message carries it, control messages don't.
var marketKey, kxrfq = []byte(`"market_ticker":"`), []byte(rainPrefix)

// rainPrefix starts both weather series' tickers (KXRFQRAIN,
// KXRFQRAINHOURS); other KXRFQ markets (concerts) are skipped.
const rainPrefix = "KXRFQRAIN"

type envelope struct {
	Type string          `json:"type"`
	SID  int64           `json:"sid"`
	Seq  int64           `json:"seq"`
	ID   int64           `json:"id"`
	Msg  json.RawMessage `json:"msg"`
}

func (w *Watcher) handle(conn *websocket.Conn, raw []byte) error {
	recv := time.Now().UTC()
	var env envelope
	if err := json.Unmarshal(raw, &env); err != nil {
		w.status("bad_json", map[string]any{"error": err.Error(), "raw": truncate(string(raw), 300)})
		return nil
	}
	switch env.Type {
	case "subscribed":
		var m struct {
			Channel string `json:"channel"`
			SID     int64  `json:"sid"`
		}
		json.Unmarshal(env.Msg, &m)
		switch m.Channel {
		case "trade":
			w.tradeSID = m.SID
			w.subSent = false
		case "communications":
			w.commsSID = m.SID
		}
		w.status("subscribed", map[string]any{"channel": m.Channel, "sid": m.SID})
	case "rfq_created", "rfq_deleted":
		var m struct {
			MarketTicker string `json:"market_ticker"`
		}
		if err := json.Unmarshal(env.Msg, &m); err != nil {
			return nil
		}
		w.rfqs++
		if !strings.HasPrefix(m.MarketTicker, rainPrefix) {
			w.counts[env.Type+"_other"]++
			return nil
		}
		w.counts[env.Type]++
		var r rfqMsg
		if err := json.Unmarshal(env.Msg, &r); err != nil {
			w.status("bad_rfq", map[string]any{"error": err.Error(), "msg": env.Msg})
			return nil
		}
		line := rfqLine{Recv: recv, Event: strings.TrimPrefix(env.Type, "rfq_"), ID: r.ID,
			Ticker: r.MarketTicker, Contracts: r.Contracts, Cost: r.Cost, TS: r.CreatedTS, Batch: r.Batch}
		if env.Type == "rfq_deleted" {
			line.TS = r.DeletedTS
		}
		// RFQs on KXRFQ markets are obscured; one that executed is
		// deleted with the creator's real id (communications channel docs).
		if r.Creator != obscured {
			line.Creator = r.Creator
		}
		if err := w.out.write("rfq", recv, line); err != nil {
			return fileError{err}
		}
		if _, ok := w.seen[r.MarketTicker]; !ok {
			if err := w.newMarket(recv, r.MarketTicker); err != nil {
				return err
			}
		}
	case "trade":
		w.counts["trade"]++
		var m struct {
			Ticker string `json:"market_ticker"`
			Yes    string `json:"yes_price_dollars"`
			Count  string `json:"count_fp"`
		}
		json.Unmarshal(env.Msg, &m)
		line := map[string]any{"recv": recv, "msg": env.Msg}
		if bps, err := DollarsToBps(m.Yes); err == nil {
			line["yes_bps"] = bps
		}
		if err := w.out.write("trades", recv, line); err != nil {
			return fileError{err}
		}
	case "error":
		w.status("ws_error", map[string]any{"id": env.ID, "msg": env.Msg})
		w.Logf("wx: error from Kalshi: %s", env.Msg)
		var e struct {
			Code int `json:"code"`
		}
		json.Unmarshal(env.Msg, &e)
		// 25: "Subscription buffer overflow". Kalshi drops the subscription
		// but keeps the socket: reconnect to subscribe again.
		if e.Code == 25 {
			return fmt.Errorf("kalshi error 25 (subscription buffer overflow): resubscribing")
		}
		// A failed first trade subscribe: let the next flush retry it.
		w.subSent = false
	case "ok":
		// update_subscription acks: nothing to keep.
	default:
		w.counts["other_"+env.Type]++
	}
	return nil
}

// countFields adds the counts since the last hourly line to fields and
// resets them.
func (w *Watcher) countFields(fields map[string]any) map[string]any {
	if fields == nil {
		fields = map[string]any{}
	}
	fields["active_markets"] = len(w.active)
	fields["drops_total"] = w.drops.Load()
	fields["messages_total"] = w.messages.Load()
	fields["skipped_total"] = w.skipped.Load()
	var ms runtime.MemStats
	runtime.ReadMemStats(&ms)
	fields["heap_alloc_mb"] = ms.HeapAlloc >> 20
	fields["sys_mb"] = ms.Sys >> 20
	fields["seen_markets"] = len(w.seen)
	fields["pending_markets"] = len(w.pending)
	for k, v := range w.counts {
		fields[k] = v
	}
	clear(w.counts)
	return fields
}

// obscured is the shared placeholder creator id (SHA-256 of nothing).
const obscured = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"

type rfqMsg struct {
	ID           string `json:"id"`
	Creator      string `json:"creator_id"`
	MarketTicker string `json:"market_ticker"`
	Contracts    string `json:"contracts_fp"`
	Cost         string `json:"target_cost_dollars"`
	CreatedTS    string `json:"created_ts"`
	DeletedTS    string `json:"deleted_ts"`
	Batch        string `json:"rfq_batch_id"`
}

// rfqLine is one rfq_created / rfq_deleted. The market's point, window
// and threshold are in the markets file, once per ticker.
type rfqLine struct {
	Recv      time.Time `json:"recv"`
	Event     string    `json:"ev"` // created | deleted
	ID        string    `json:"id"`
	Ticker    string    `json:"ticker"`
	Contracts string    `json:"contracts,omitempty"`
	Cost      string    `json:"cost,omitempty"`
	TS        string    `json:"ts"`                // created_ts / deleted_ts
	Creator   string    `json:"creator,omitempty"` // only when not obscured
	Batch     string    `json:"batch,omitempty"`
}

// marketLine is written the first time a run sees a ticker.
type marketLine struct {
	FirstRFQ    time.Time `json:"first_rfq"`
	Ticker      string    `json:"ticker"`
	Series      string    `json:"series"`
	Lat         float64   `json:"lat"`
	Lon         float64   `json:"lon"`
	WindowStart time.Time `json:"window_start"`
	WindowEnd   time.Time `json:"window_end"`
	Hours       int       `json:"window_hours"`
	Threshold   string    `json:"threshold"`
	ParseError  string    `json:"parse_error,omitempty"`
}

// newMarket records a ticker's first RFQ of this run and queues it for
// the trade subscription while its window is open.
func (w *Watcher) newMarket(recv time.Time, ticker string) error {
	line := marketLine{FirstRFQ: recv, Ticker: ticker}
	mk, err := ParseTicker(ticker)
	if err != nil {
		line.ParseError = err.Error()
		// Keep it out of the trade subscription, but remember it for a day
		// so it is written once.
		w.seen[ticker] = recv.Add(24 * time.Hour)
	} else {
		line.Series, line.Threshold = mk.Series, mk.Threshold()
		line.Lat, line.Lon = float64(mk.LatMilli)/1000, float64(mk.LonMilli)/1000
		line.WindowStart, line.WindowEnd, line.Hours = mk.Start, mk.End(), mk.Hours
		w.seen[ticker] = mk.End()
		if recv.Before(mk.End()) {
			w.pending = append(w.pending, ticker)
		}
	}
	if err := w.out.write("markets", recv, line); err != nil {
		return fileError{err}
	}
	return nil
}

func (w *Watcher) status(event string, fields map[string]any) {
	line := map[string]any{"ts": time.Now().UTC(), "event": event}
	for k, v := range fields {
		line[k] = v
	}
	if err := w.out.write("status", time.Time{}, line); err != nil {
		w.Logf("wx: status write: %v", err)
	}
	w.out.flush()
}

func truncate(s string, n int) string {
	if len(s) <= n {
		return s
	}
	return s[:n]
}

// DollarsToBps parses a fixed-point dollar price ("0.7400") into integer
// basis points without going through a float.
func DollarsToBps(s string) (int, error) {
	if strings.HasPrefix(s, "-") || strings.HasPrefix(s, "+") {
		return 0, fmt.Errorf("price %q: signed", s)
	}
	whole, frac, _ := strings.Cut(s, ".")
	if len(frac) > 4 {
		if strings.Trim(frac[4:], "0") != "" {
			return 0, fmt.Errorf("price %q finer than a basis point", s)
		}
		frac = frac[:4]
	}
	frac += strings.Repeat("0", 4-len(frac))
	w, err := strconv.Atoi(whole)
	if err != nil {
		return 0, fmt.Errorf("price %q: %w", s, err)
	}
	f, err := strconv.Atoi(frac)
	if err != nil {
		return 0, fmt.Errorf("price %q: %w", s, err)
	}
	bps := w*10000 + f
	if bps < 0 || bps > 10000 {
		return 0, fmt.Errorf("price %q out of range", s)
	}
	return bps, nil
}

// output appends JSON lines to per-day files. Kinds in gz are gzipped
// (rfq: about 30 lines a second); a restart appends a new gzip member,
// which zcat and Go's gzip reader read as one stream.
type output struct {
	dir   string
	gz    map[string]bool
	files map[string]*dayFile
}

type dayFile struct {
	day string
	f   *os.File
	z   *gzip.Writer // nil when not gzipped
	w   *bufio.Writer
}

func (df *dayFile) flush() error {
	if err := df.w.Flush(); err != nil {
		return err
	}
	if df.z != nil {
		return df.z.Flush()
	}
	return nil
}

func (df *dayFile) close() error {
	err := df.w.Flush()
	if df.z != nil {
		err = errors.Join(err, df.z.Close())
	}
	return errors.Join(err, df.f.Close())
}

func (o *output) write(kind string, t time.Time, v any) error {
	if o.files == nil {
		o.files = map[string]*dayFile{}
	}
	day := ""
	name := kind
	if !t.IsZero() {
		day = t.UTC().Format("20060102")
		name += "-" + day
	}
	name += ".jsonl"
	if o.gz[kind] {
		name += ".gz"
	}
	df := o.files[kind]
	if df == nil || df.day != day {
		if df != nil {
			if err := df.close(); err != nil {
				return err
			}
		}
		f, err := os.OpenFile(filepath.Join(o.dir, name), os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o644)
		if err != nil {
			return err
		}
		df = &dayFile{day: day, f: f}
		var dst io.Writer = f
		if o.gz[kind] {
			df.z = gzip.NewWriter(f)
			dst = df.z
		}
		df.w = bufio.NewWriterSize(dst, 64<<10)
		o.files[kind] = df
	}
	b, err := json.Marshal(v)
	if err != nil {
		return err
	}
	df.w.Write(b)
	return df.w.WriteByte('\n')
}

func (o *output) flush() error {
	for _, df := range o.files {
		if err := df.flush(); err != nil {
			return err
		}
	}
	return nil
}

func (o *output) close() {
	for _, df := range o.files {
		df.close()
	}
}
