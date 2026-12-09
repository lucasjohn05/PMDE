package storage

import (
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
)

type jsonlRec struct {
	N int    `json:"n"`
	S string `json:"s,omitempty"`
}

func TestAppenderRepairsTornLineAndRoundTrips(t *testing.T) {
	path := filepath.Join(t.TempDir(), "sub", "x.jsonl")
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	// A complete line, then one a crash cut short.
	if err := os.WriteFile(path, []byte("{\"n\":1}\n{\"n\":2,\"s\":\"to"), 0o644); err != nil {
		t.Fatal(err)
	}
	a, cut, err := OpenAppender(path)
	if err != nil {
		t.Fatal(err)
	}
	if cut != int64(len("{\"n\":2,\"s\":\"to")) {
		t.Errorf("cut %d bytes", cut)
	}
	if err := a.Append(jsonlRec{N: 3, S: "three"}); err != nil {
		t.Fatal(err)
	}
	// Buffered: not on disk until Flush.
	if got, _ := ReadJSONL[jsonlRec](path); len(got) != 1 {
		t.Errorf("before Flush: %d records on disk, want 1", len(got))
	}
	if err := a.Flush(); err != nil {
		t.Fatal(err)
	}
	if err := a.Close(); err != nil {
		t.Fatal(err)
	}
	if err := AppendLine(path, jsonlRec{N: 4}); err != nil {
		t.Fatal(err)
	}
	got, err := ReadJSONL[jsonlRec](path)
	if err != nil {
		t.Fatal(err)
	}
	want := []jsonlRec{{N: 1}, {N: 3, S: "three"}, {N: 4}}
	if len(got) != len(want) {
		t.Fatalf("got %+v, want %+v", got, want)
	}
	for i := range want {
		if got[i] != want[i] {
			t.Errorf("record %d: got %+v, want %+v", i, got[i], want[i])
		}
	}
}

func TestWriteJSONLReplacesAtomically(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "deep", "rows.jsonl")
	if err := WriteJSONL(path, []jsonlRec{{N: 1}, {N: 2}}); err != nil {
		t.Fatal(err)
	}
	if err := WriteJSONL(path, []jsonlRec{{N: 9}}); err != nil {
		t.Fatal(err)
	}
	got, err := ReadJSONL[jsonlRec](path)
	if err != nil || len(got) != 1 || got[0].N != 9 {
		t.Fatalf("got %+v, err %v", got, err)
	}
	entries, err := os.ReadDir(filepath.Dir(path))
	if err != nil {
		t.Fatal(err)
	}
	if len(entries) != 1 {
		t.Errorf("%d files left in the directory, want only rows.jsonl", len(entries))
	}
}

// TestAppenderRecoversFromWriteError: after a failed write, the next
// Append reopens the file; the error says how many records were lost.
func TestAppenderRecoversFromWriteError(t *testing.T) {
	path := filepath.Join(t.TempDir(), "x.jsonl")
	a, _, err := OpenAppender(path)
	if err != nil {
		t.Fatal(err)
	}
	if err := a.Append(jsonlRec{N: 1}); err != nil {
		t.Fatal(err)
	}
	if err := a.Flush(); err != nil {
		t.Fatal(err)
	}
	a.seg.f.Close()
	a.Append(jsonlRec{N: 2})
	if err := a.Flush(); err == nil || !strings.Contains(err.Error(), "1 buffered record(s) lost") {
		t.Fatalf("Flush on a failed file: %v", err)
	}
	if err := a.Append(jsonlRec{N: 3}); err != nil {
		t.Fatalf("Append after the error: %v", err)
	}
	if err := a.Close(); err != nil {
		t.Fatal(err)
	}
	got, err := ReadJSONL[jsonlRec](path)
	if err != nil || len(got) != 2 || got[0].N != 1 || got[1].N != 3 {
		t.Fatalf("records = %+v, %v; want 1 and 3", got, err)
	}
}

// Many goroutines appending to one file at once, as every session does
// to sessions.jsonl when the scanner shuts down: every line must survive
// whole.
func TestAppendLineConcurrent(t *testing.T) {
	path := filepath.Join(t.TempDir(), "log.jsonl")
	const writers, each = 8, 10
	var wg sync.WaitGroup
	for w := range writers {
		wg.Go(func() {
			for i := range each {
				if err := AppendLine(path, jsonlRec{N: w*each + i, S: strings.Repeat("x", 200)}); err != nil {
					t.Error(err)
				}
			}
		})
	}
	wg.Wait()
	got, err := ReadJSONL[jsonlRec](path)
	if err != nil {
		t.Fatal(err)
	}
	seen := make(map[int]bool, len(got))
	for _, r := range got {
		seen[r.N] = true
	}
	if len(got) != writers*each || len(seen) != writers*each {
		t.Fatalf("got %d lines, %d distinct; want %d", len(got), len(seen), writers*each)
	}
}
