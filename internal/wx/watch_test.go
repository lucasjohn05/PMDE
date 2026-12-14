package wx

import (
	"bufio"
	"compress/gzip"
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func readLines(t *testing.T, path string) []map[string]any {
	t.Helper()
	f, err := os.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	var r = bufio.NewReader(f)
	var sc *bufio.Scanner
	if strings.HasSuffix(path, ".gz") {
		z, err := gzip.NewReader(r)
		if err != nil {
			t.Fatal(err)
		}
		sc = bufio.NewScanner(z)
	} else {
		sc = bufio.NewScanner(r)
	}
	var out []map[string]any
	for sc.Scan() {
		var m map[string]any
		if err := json.Unmarshal(sc.Bytes(), &m); err != nil {
			t.Fatalf("%s: %v", path, err)
		}
		out = append(out, m)
	}
	if err := sc.Err(); err != nil {
		t.Fatal(err)
	}
	return out
}

func TestHandleLogsWeatherRFQsAndTrades(t *testing.T) {
	dir := t.TempDir()
	w := &Watcher{Dir: dir, Logf: t.Logf}
	w.out = &output{dir: dir, gz: map[string]bool{"rfq": true}}
	w.active, w.seen, w.counts = map[string]time.Time{}, map[string]time.Time{}, map[string]int64{}

	future := time.Now().UTC().Add(48*time.Hour).Format("06Jan0215") + "Z"
	tk := "KXRFQRAIN-41034N111422W-" + strings.ToUpper(future) + "-24H-G2"
	msgs := []string{
		`{"type":"subscribed","id":1,"msg":{"channel":"communications","sid":1}}`,
		`{"type":"rfq_created","sid":1,"seq":5,"msg":{"id":"r1","creator_id":"` + obscured + `","market_ticker":"` + tk + `","contracts_fp":"50.00","created_ts":"2026-12-12T19:13:22.84Z"}}`,
		`{"type":"rfq_created","sid":1,"seq":6,"msg":{"id":"r2","creator_id":"` + obscured + `","market_ticker":"` + tk + `","contracts_fp":"10.00","created_ts":"2026-12-12T19:13:25Z"}}`,
		`{"type":"rfq_deleted","sid":1,"seq":7,"msg":{"id":"r1","creator_id":"872716e4abc","market_ticker":"` + tk + `","contracts_fp":"50.00","deleted_ts":"2026-12-12T19:13:26Z"}}`,
		`{"type":"rfq_created","sid":1,"seq":8,"msg":{"id":"r3","creator_id":"x","market_ticker":"KXRFQRAIN-bad","created_ts":"2026-12-12T19:13:27Z"}}`,
		`{"type":"trade","sid":2,"seq":1,"msg":{"trade_id":"t1","market_ticker":"` + tk + `","yes_price_dollars":"0.7400","count_fp":"2.00","ts":1797102806}}`,
		`{"type":"rfq_batch_created","sid":1,"seq":9,"msg":{"rfq_batch_id":"b"}}`,
	}
	for _, m := range msgs {
		if err := w.handle(nil, []byte(m)); err != nil {
			t.Fatal(err)
		}
	}
	if len(w.pending) != 1 || w.pending[0] != tk {
		t.Errorf("pending %v, want just %s", w.pending, tk)
	}
	w.out.close()
	// A second run the same day appends a second gzip member.
	w.out = &output{dir: dir, gz: map[string]bool{"rfq": true}}
	if err := w.handle(nil, []byte(msgs[2])); err != nil {
		t.Fatal(err)
	}
	w.out.close()

	day := time.Now().UTC().Format("20060102")
	rfq := readLines(t, filepath.Join(dir, "rfq-"+day+".jsonl.gz"))
	if len(rfq) != 5 {
		t.Fatalf("rfq lines %d, want 5: %v", len(rfq), rfq)
	}
	if rfq[0]["ev"] != "created" || rfq[0]["contracts"] != "50.00" || rfq[0]["creator"] != nil {
		t.Errorf("rfq[0] = %v", rfq[0])
	}
	if rfq[2]["ev"] != "deleted" || rfq[2]["creator"] != "872716e4abc" {
		t.Errorf("an executed RFQ keeps the real creator: %v", rfq[2])
	}
	mk := readLines(t, filepath.Join(dir, "markets-"+day+".jsonl"))
	if len(mk) != 2 || mk[0]["threshold"] != "> 0.02 in" || mk[0]["lat"] != 41.034 || mk[1]["parse_error"] == nil {
		t.Errorf("markets = %v", mk)
	}
	tr := readLines(t, filepath.Join(dir, "trades-"+day+".jsonl"))
	if len(tr) != 1 || tr[0]["yes_bps"] != float64(7400) {
		t.Errorf("trades = %v", tr)
	}
}

func TestHandleSkipsConcertsAndReconnectsOnError25(t *testing.T) {
	dir := t.TempDir()
	w := &Watcher{Dir: dir, Logf: t.Logf}
	w.out = &output{dir: dir, gz: map[string]bool{"rfq": true}}
	w.active, w.seen, w.counts = map[string]time.Time{}, map[string]time.Time{}, map[string]int64{}
	concert := `{"type":"rfq_created","sid":1,"seq":1,"msg":{"id":"c1","market_ticker":"KXRFQCONCERT-X","created_ts":"2026-12-12T19:13:27Z"}}`
	if err := w.handle(nil, []byte(concert)); err != nil {
		t.Fatal(err)
	}
	if len(w.seen) != 0 || w.counts["rfq_created_other"] != 1 || w.rfqs != 1 {
		t.Errorf("concert RFQ: seen %v counts %v rfqs %d", w.seen, w.counts, w.rfqs)
	}
	if err := w.handle(nil, []byte(`{"id":0,"type":"error","msg":{"code":27,"msg":"too fast"}}`)); err != nil {
		t.Errorf("error 27 ends the session: %v", err)
	}
	if err := w.handle(nil, []byte(`{"id":0,"type":"error","msg":{"code":25,"msg":"Subscription buffer overflow"}}`)); err == nil {
		t.Error("error 25 must end the session")
	}
	w.out.close()
}
