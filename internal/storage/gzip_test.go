package storage

import (
	"compress/gzip"
	"errors"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
)

func writeGz(t *testing.T, path, content string) {
	t.Helper()
	f, err := os.Create(path)
	if err != nil {
		t.Fatal(err)
	}
	zw := gzip.NewWriter(f)
	if _, err := zw.Write([]byte(content)); err != nil {
		t.Fatal(err)
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
}

// TestReadFallsBackToGzip: a reader asking for x.jsonl gets x.jsonl.gz
// once the segment is compressed, the plain file while both exist, and a
// not-exist error when neither does.
func TestReadFallsBackToGzip(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "2026-12-01.jsonl")
	writeGz(t, path+GzExt, "{\"n\":1}\n{\"n\":2}\n")

	got, err := ReadJSONL[jsonlRec](path)
	if err != nil || len(got) != 2 || got[1].N != 2 {
		t.Fatalf("compressed: %+v, %v", got, err)
	}
	if got, err := ReadJSONL[jsonlRec](path + GzExt); err != nil || len(got) != 2 {
		t.Fatalf("asked for the .gz by name: %+v, %v", got, err)
	}

	os.WriteFile(path, []byte("{\"n\":9}\n"), 0o644) // mid-compression: both exist
	if got, err := ReadJSONL[jsonlRec](path); err != nil || len(got) != 1 || got[0].N != 9 {
		t.Fatalf("both exist: %+v, %v; want the plain file", got, err)
	}

	if _, err := ReadJSONL[jsonlRec](filepath.Join(dir, "missing.jsonl")); !os.IsNotExist(err) {
		t.Fatalf("missing: %v, want not-exist", err)
	}
}

// TestReadRejectsDamagedGzip: a truncated .gz is an error, never a
// silently short segment.
func TestReadRejectsDamagedGzip(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "x.jsonl")
	writeGz(t, path+GzExt, strings.Repeat("{\"n\":1}\n", 1000))
	data, _ := os.ReadFile(path + GzExt)
	os.WriteFile(path+GzExt, data[:len(data)-6], 0o644) // cut into the CRC/length trailer
	if _, err := ReadJSONL[jsonlRec](path); err == nil || os.IsNotExist(err) {
		t.Fatalf("truncated gzip read as %v", err)
	}
}

func TestListSegments(t *testing.T) {
	dir := t.TempDir()
	for _, n := range []string{"2026-12-02.ticks.jsonl", "2026-12-01.ticks.jsonl.gz", "2026-12-02.ticks.jsonl.gz",
		"2026-12-02.1s.jsonl", "2026-11-30.ticks.jsonl.gz.tmp123", "notes.txt"} {
		os.WriteFile(filepath.Join(dir, n), nil, 0o644)
	}
	os.Mkdir(filepath.Join(dir, "sub.ticks.jsonl"), 0o755)
	got, err := ListSegments(dir, ".ticks.jsonl")
	want := []string{"2026-12-01.ticks.jsonl", "2026-12-02.ticks.jsonl"}
	if err != nil || !slices.Equal(got, want) {
		t.Fatalf("ListSegments = %q, %v; want %q", got, err, want)
	}
	if got, err := ListSegments(filepath.Join(dir, "none"), ".jsonl"); err != nil || got != nil {
		t.Fatalf("missing dir: %q, %v", got, err)
	}
}

// TestScanJSONL: records arrive in order from a compressed file, a torn
// final line is skipped, and an error from fn stops the scan.
func TestScanJSONL(t *testing.T) {
	path := filepath.Join(t.TempDir(), "x.jsonl")
	writeGz(t, path+GzExt, "{\"n\":1}\n\n{\"n\":2}\n{\"n\":3}\n{\"n\":")
	var got []int
	if err := ScanJSONL(path, func(r jsonlRec) error { got = append(got, r.N); return nil }); err != nil || !slices.Equal(got, []int{1, 2, 3}) {
		t.Fatalf("scan = %v, %v", got, err)
	}
	stop := errors.New("stop")
	got = nil
	err := ScanJSONL(path, func(r jsonlRec) error {
		got = append(got, r.N)
		if r.N == 2 {
			return stop
		}
		return nil
	})
	if err != stop || !slices.Equal(got, []int{1, 2}) {
		t.Fatalf("stopped scan = %v, %v", got, err)
	}
}
