package storage

import (
	"context"
	"time"

	"github.com/lucasjohn05/pmde/internal/metrics"
)

// Maintenance keeps the data volume from filling up unnoticed: every
// minute it records the volume's free space and warns in the log past
// WarnUsed; every hour it compresses old segments (Compact).
type Maintenance struct {
	Dir      string
	Compact  CompactConfig
	Compress bool    // run Compact (the -compress flag)
	WarnUsed float64 // log a warning when this share of the volume is used, e.g. 0.8
	Metrics  *metrics.Disk
	Logf     func(string, ...any)

	warned time.Time // last warning, to repeat it hourly, not every minute
}

const (
	diskCheckEvery = time.Minute
	compactEvery   = time.Hour
	compactFirst   = 2 * time.Minute // after startup: let the recorders settle
)

// Run checks the disk and compacts until ctx is cancelled.
func (m *Maintenance) Run(ctx context.Context) {
	m.CheckDisk(time.Now())
	check := time.NewTicker(diskCheckEvery)
	defer check.Stop()
	compact := time.NewTimer(compactFirst)
	defer compact.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case now := <-check.C:
			m.CheckDisk(now)
		case now := <-compact.C:
			if m.Compress {
				m.compactOnce(now)
				m.CheckDisk(time.Now())
			}
			compact.Reset(compactEvery)
		}
	}
}

// CheckDisk records the volume's size and free space, and logs a
// warning when it is WarnUsed full or more: at once on crossing, then
// hourly while it stays there.
func (m *Maintenance) CheckDisk(now time.Time) {
	size, free, err := DiskUsage(m.Dir)
	if err != nil || size == 0 {
		return // not on Unix; the metric stays absent and the alert's no-data rule applies
	}
	m.Metrics.Usage(size, free)
	used := 1 - float64(free)/float64(size)
	if m.WarnUsed <= 0 || used < m.WarnUsed {
		m.warned = time.Time{}
		return
	}
	if m.warned.IsZero() || now.Sub(m.warned) >= time.Hour {
		m.warned = now
		m.logf("storage: WARNING: the data volume is %.0f%% full (%.1f GB free of %.1f GB); recording stops when it is full",
			100*used, float64(free)/1e9, float64(size)/1e9)
	}
}

func (m *Maintenance) compactOnce(now time.Time) {
	start := time.Now()
	st, err := Compact(m.Dir, now, m.Compact, m.logf)
	if err != nil {
		m.logf("storage: compact: %v", err)
	}
	m.Metrics.Compacted(st.Compressed, st.Skipped, st.Deleted, st.BytesBefore-st.BytesAfter)
	if st.Compressed+st.Skipped+st.Deleted > 0 {
		m.logf("storage: compacted %d segment(s), %.1f MB -> %.1f MB, in %v; %d skipped, %d deleted by retention",
			st.Compressed, float64(st.BytesBefore)/1e6, float64(st.BytesAfter)/1e6, time.Since(start).Round(time.Second), st.Skipped, st.Deleted)
	}
}

func (m *Maintenance) logf(format string, args ...any) {
	if m.Logf != nil {
		m.Logf(format, args...)
	}
}
