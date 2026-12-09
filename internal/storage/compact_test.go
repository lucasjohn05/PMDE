package storage

import (
	"errors"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
	"time"

	"github.com/prometheus/client_golang/prometheus"
	"github.com/prometheus/client_golang/prometheus/testutil"

	"github.com/lucasjohn05/pmde/internal/metrics"
)

// compactNow is 2026-12-05 10:00 UTC: yesterday is 12-04, so days up to
// 12-03 are due.
var compactNow = time.Date(2026, 12, 5, 10, 0, 0, 0, time.UTC)

func put(t *testing.T, path, content string, mtime time.Time) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.Chtimes(path, mtime, mtime); err != nil {
		t.Fatal(err)
	}
}

func files(t *testing.T, dir string) []string {
	t.Helper()
	var out []string
	filepath.WalkDir(dir, func(p string, d os.DirEntry, err error) error {
		if err == nil && !d.IsDir() {
			rel, _ := filepath.Rel(dir, p)
			out = append(out, filepath.ToSlash(rel))
		}
		return nil
	})
	slices.Sort(out)
	return out
}

func TestCompact(t *testing.T) {
	dir := t.TempDir()
	old := compactNow.Add(-48 * time.Hour)
	ticks := strings.Repeat("{\"t\":1,\"ok\":false}\n", 500)
	put(t, filepath.Join(dir, "kalshi/KX-A/2026-12-03.ticks.jsonl"), ticks, old)
	put(t, filepath.Join(dir, "kalshi/KX-A/2026-12-03.1s.jsonl"), "{\"t\":1}\n", old)
	put(t, filepath.Join(dir, "kalshi/KX-A/2026-12-04.ticks.jsonl"), ticks, old)                               // yesterday: kept
	put(t, filepath.Join(dir, "kalshi/KX-A/2026-12-05.ticks.jsonl"), ticks, compactNow)                        // today: kept
	put(t, filepath.Join(dir, "opens/events/S/2026-11-30.jsonl"), "{\"n\":1}\n", old)                          // an open capture day
	put(t, filepath.Join(dir, "opens/events/S/2026-12-01.jsonl"), "{\"n\":1}\n", compactNow.Add(-time.Minute)) // written a minute ago: left
	put(t, filepath.Join(dir, "opens/sessions/S/S-26DEC01.jsonl"), "{\"n\":1}\n", old)                         // a session quiet 48h: compressed
	put(t, filepath.Join(dir, "opens/sessions/S/S-26DEC04.jsonl"), "{\"n\":1}\n", old.Add(time.Minute))         // quiet just under 48h: left
	put(t, filepath.Join(dir, "opens/sessions.jsonl"), "{\"n\":1}\n", old)                                      // a log: never
	put(t, filepath.Join(dir, "opens/captures.jsonl"), "{\"n\":1}\n", old)                                     // a log: never
	put(t, filepath.Join(dir, "runs.jsonl"), "{\"n\":1}\n", old)
	put(t, filepath.Join(dir, "opens/events/T/2026-11-29.jsonl"), "{\"n\":2}\n", old)
	put(t, filepath.Join(dir, "opens/events/T/2026-11-29.jsonl.gz"), "not ours", old) // a .gz already there: skipped, both kept
	put(t, filepath.Join(dir, "opens/events/T/2026-11-28.jsonl.gz.tmp123"), "x", old) // a crash's leftover: removed

	var logs []string
	logf := func(f string, a ...any) { logs = append(logs, f) }
	st, err := Compact(dir, compactNow, CompactConfig{}, logf)
	if err != nil {
		t.Fatal(err)
	}
	if st.Compressed != 4 || st.Skipped != 1 || st.Deleted != 0 {
		t.Fatalf("stats %+v, logs %q", st, logs)
	}
	want := []string{
		"kalshi/KX-A/2026-12-03.1s.jsonl.gz",
		"kalshi/KX-A/2026-12-03.ticks.jsonl.gz",
		"kalshi/KX-A/2026-12-04.ticks.jsonl",
		"kalshi/KX-A/2026-12-05.ticks.jsonl",
		"opens/captures.jsonl",
		"opens/events/S/2026-11-30.jsonl.gz",
		"opens/events/S/2026-12-01.jsonl",
		"opens/events/T/2026-11-29.jsonl",
		"opens/events/T/2026-11-29.jsonl.gz",
		"opens/sessions.jsonl",
		"opens/sessions/S/S-26DEC01.jsonl.gz",
		"opens/sessions/S/S-26DEC04.jsonl",
		"runs.jsonl",
	}
	if got := files(t, dir); !slices.Equal(got, want) {
		t.Fatalf("files after compaction:\n%s\nwant:\n%s", strings.Join(got, "\n"), strings.Join(want, "\n"))
	}
	if st.BytesBefore != int64(len(ticks)+len("{\"t\":1}\n")+2*len("{\"n\":1}\n")) || st.BytesAfter <= 0 || st.BytesAfter >= st.BytesBefore {
		t.Errorf("bytes %d -> %d", st.BytesBefore, st.BytesAfter)
	}
	// Read back through the readers, by the plain name.
	got, err := ReadTicks(filepath.Join(dir, "kalshi/KX-A/2026-12-03.ticks.jsonl"))
	if err != nil || len(got) != 500 {
		t.Fatalf("compressed ticks: %d, %v", len(got), err)
	}
	gz, _ := os.Stat(filepath.Join(dir, "kalshi/KX-A/2026-12-03.ticks.jsonl.gz"))
	if gz.Mode().Perm() != 0o644 && os.PathSeparator == '/' {
		t.Errorf("mode %v, want the original's", gz.Mode())
	}

	// A second pass has nothing to do but the same skip.
	if st, _ := Compact(dir, compactNow, CompactConfig{}, logf); st.Compressed != 0 || st.Skipped != 1 {
		t.Errorf("second pass %+v", st)
	}
}

func TestCompactRetention(t *testing.T) {
	dir := t.TempDir()
	old := compactNow.Add(-48 * time.Hour)
	put(t, filepath.Join(dir, "k/M/2026-11-01.ticks.jsonl.gz"), "x", old)        // 34 days back: deleted
	put(t, filepath.Join(dir, "k/M/2026-11-04.ticks.jsonl.gz"), "x", old)        // 31 days: deleted
	put(t, filepath.Join(dir, "k/M/2026-11-05.ticks.jsonl.gz"), "x", old)        // 30 days: kept
	put(t, filepath.Join(dir, "k/M/2026-11-02.ticks.jsonl"), "{}\n", compactNow) // uncompressed (still being written?): never deleted
	put(t, filepath.Join(dir, "k/M/backfill.jsonl.gz"), "x", old)                // not a daily segment
	st, err := Compact(dir, compactNow, CompactConfig{RetainDays: 30}, func(string, ...any) {})
	if err != nil || st.Deleted != 2 {
		t.Fatalf("%+v, %v", st, err)
	}
	want := []string{"k/M/2026-11-02.ticks.jsonl", "k/M/2026-11-05.ticks.jsonl.gz", "k/M/backfill.jsonl.gz"}
	if got := files(t, dir); !slices.Equal(got, want) {
		t.Fatalf("after retention %q, want %q", got, want)
	}
	// RetainDays 0 keeps everything.
	put(t, filepath.Join(dir, "k/M/2020-01-01.ticks.jsonl.gz"), "x", old)
	if st, _ := Compact(dir, compactNow, CompactConfig{}, func(string, ...any) {}); st.Deleted != 0 {
		t.Errorf("retention off deleted %d", st.Deleted)
	}
}

func TestCheckDisk(t *testing.T) {
	dir := t.TempDir()
	size, free, err := DiskUsage(dir)
	if errors.Is(err, errors.ErrUnsupported) {
		t.Skip("DiskUsage needs Unix")
	}
	if err != nil || size == 0 || free > size {
		t.Fatalf("DiskUsage = %d, %d, %v", size, free, err)
	}
	reg := prometheus.NewRegistry()
	var logs []string
	m := &Maintenance{Dir: dir, WarnUsed: 1e-9, Metrics: metrics.NewDisk(reg), Logf: func(f string, a ...any) { logs = append(logs, f) }}
	now := time.Now()
	m.CheckDisk(now)
	m.CheckDisk(now.Add(time.Minute)) // still over: not again within the hour
	m.CheckDisk(now.Add(61 * time.Minute))
	if len(logs) != 2 || !strings.Contains(logs[0], "WARNING") {
		t.Fatalf("warnings %q, want 2", logs)
	}
	if n, _ := testutil.GatherAndCount(reg, "data_dir_size_bytes", "data_dir_free_bytes"); n != 2 {
		t.Errorf("%d disk series, want 2", n)
	}
	m.WarnUsed = 1.01 // never reached
	logs = nil
	m.CheckDisk(now.Add(3 * time.Hour))
	if len(logs) != 0 {
		t.Errorf("warned under the threshold: %q", logs)
	}
}
