package storage

import (
	"bytes"
	"compress/gzip"
	"crypto/sha256"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"time"
)

// Old daily segments are compressed in place (x.jsonl -> x.jsonl.gz),
// and every reader reads either (openData). On 2026-12-05 the droplet's
// disk filled with uncompressed segments and every recorder stopped.
//
// A daily segment is a file named by its UTC day: <YYYY-MM-DD>.jsonl or
// <YYYY-MM-DD>.<kind>.jsonl, anywhere under the data directory (tick
// segments, the open scanner's events/<series>/<day>.jsonl and series
// snapshots). The open scanner's per-event session recordings,
// sessions/<series>/<event>.jsonl, are compressed too, once unmodified
// for sessionQuiet. Other files (runs.jsonl, captures.jsonl,
// sessions.jsonl) are append-only logs and are never touched.

var segmentDay = regexp.MustCompile(`^(\d{4}-\d{2}-\d{2})(\.[a-z0-9]+)?\.jsonl$`)

// sessionsDir is the directory holding the per-event session recordings
// (opens/sessions/<series>/<event>.jsonl): a file directly in a
// subdirectory of a directory of this name.
const sessionsDir = "sessions"

// sessionQuiet is how long a session recording must go unmodified
// before it is compressed. A recording runs to its markets' close_time,
// at most 24h at a time, and every (re)start writes a snapshot, so a
// file quiet for two days is no longer being written. RetainDays never
// deletes these.
const sessionQuiet = 48 * time.Hour

// isSession reports whether path is a per-event session recording.
func isSession(path, name string) bool {
	if !strings.HasSuffix(name, ".jsonl") || name == "sessions.jsonl" {
		return false
	}
	return filepath.Base(filepath.Dir(filepath.Dir(path))) == sessionsDir
}

// compressQuiet is how long a segment must go unmodified before it is
// compressed: a guard on top of the day rule, so a file still being
// written (a clock far off, a recorder catching up) is left alone.
const compressQuiet = time.Hour

const dayLayout = "2006-01-02"

// gzTmp marks a compression in progress; one left by a crash is removed
// once it is compressQuiet old (the original is still there).
const gzTmp = ".gz.tmp"

// CompactConfig says what Compact does.
type CompactConfig struct {
	// RetainDays deletes compressed daily segments whose day is more
	// than this many days before today. 0 (the default) keeps
	// everything. Uncompressed segments are never deleted.
	RetainDays int
	// MinFree is the free space, in bytes, to leave on the volume: a
	// segment is compressed only if its size/3 plus this is free (a
	// .gz is well under a third of a JSON Lines file).
	MinFree uint64
}

// CompactStats is what one Compact pass did.
type CompactStats struct {
	Compressed  int
	BytesBefore int64 // the compressed segments' sizes, uncompressed
	BytesAfter  int64 // and compressed
	Deleted     int   // compressed segments removed by RetainDays
	Skipped     int   // segments due but not compressed (no room, a mismatch); logged
}

// Compact compresses every daily segment under dir whose day is before
// yesterday (UTC; the day ended more than a day ago) and that has not
// been modified for compressQuiet, and every session recording not
// modified for sessionQuiet, then applies RetainDays. Each file is
// compressed to a temporary file, which is read back and checked against
// the original (length and SHA-256) before it is renamed into place and
// the original removed. Errors on one file are logged and the pass goes
// on; the error returned is only for the walk itself.
func Compact(dir string, now time.Time, cfg CompactConfig, logf func(string, ...any)) (CompactStats, error) {
	var st CompactStats
	today := now.UTC().Truncate(24 * time.Hour)
	cutoff := today.AddDate(0, 0, -1).Format(dayLayout) // compress days < yesterday
	var keepFrom string
	if cfg.RetainDays > 0 {
		keepFrom = today.AddDate(0, 0, -cfg.RetainDays).Format(dayLayout)
	}
	err := filepath.WalkDir(dir, func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			logf("storage: compact: %v", err)
			return nil // an unreadable directory doesn't stop the pass
		}
		if !d.Type().IsRegular() {
			return nil
		}
		name := d.Name()
		if strings.Contains(name, gzTmp) {
			removeStaleTmp(path, now, logf)
			return nil
		}
		if gz, ok := strings.CutSuffix(name, GzExt); ok {
			if m := segmentDay.FindStringSubmatch(gz); m != nil && keepFrom != "" && m[1] < keepFrom {
				if err := os.Remove(path); err != nil {
					logf("storage: retention: %v", err)
				} else {
					st.Deleted++
				}
			}
			return nil
		}
		quiet := compressQuiet
		if isSession(path, name) {
			quiet = sessionQuiet
		} else if m := segmentDay.FindStringSubmatch(name); m == nil || m[1] >= cutoff {
			return nil
		}
		info, err := d.Info()
		if err != nil || now.Sub(info.ModTime()) < quiet {
			return nil
		}
		if cfg.MinFree > 0 {
			if _, free, err := DiskUsage(filepath.Dir(path)); err == nil && free < uint64(info.Size())/3+cfg.MinFree {
				logf("storage: compact: not compressing %s (%d bytes): %d bytes free", path, info.Size(), free)
				st.Skipped++
				return nil
			}
		}
		after, err := compressFile(path, info)
		if err != nil {
			logf("storage: compact: %v (original kept)", err)
			st.Skipped++
			return nil
		}
		st.Compressed++
		st.BytesBefore += info.Size()
		st.BytesAfter += after
		return nil
	})
	return st, err
}

// compressFile gzips path to path.gz, checks the result, and removes
// path. It returns the .gz's size. On any error the original is left as
// it was and no .gz is left behind.
func compressFile(path string, info fs.FileInfo) (int64, error) {
	gzPath := path + GzExt
	if _, err := os.Lstat(gzPath); err == nil {
		return 0, fmt.Errorf("%s already exists", gzPath)
	}
	src, err := os.Open(path)
	if err != nil {
		return 0, err
	}
	defer src.Close()
	tmp, err := os.CreateTemp(filepath.Dir(path), filepath.Base(path)+gzTmp+"*")
	if err != nil {
		return 0, err
	}
	defer os.Remove(tmp.Name()) // no-op once renamed
	defer tmp.Close()
	if err := tmp.Chmod(info.Mode().Perm()); err != nil {
		return 0, err
	}

	srcHash := sha256.New()
	zw, _ := gzip.NewWriterLevel(tmp, gzip.DefaultCompression)
	zw.Name, zw.ModTime = filepath.Base(path), info.ModTime()
	n, err := io.Copy(zw, io.TeeReader(src, srcHash))
	if err == nil {
		err = zw.Close()
	}
	if err == nil {
		err = tmp.Sync()
	}
	if err != nil {
		return 0, fmt.Errorf("compressing %s: %w", path, err)
	}
	if n != info.Size() {
		return 0, fmt.Errorf("%s changed while being compressed (%d bytes read, %d expected)", path, n, info.Size())
	}

	// Read it back, as gzip -t would, and compare with what was read.
	if _, err := tmp.Seek(0, io.SeekStart); err != nil {
		return 0, err
	}
	zr, err := gzip.NewReader(tmp)
	if err != nil {
		return 0, fmt.Errorf("checking %s: %w", tmp.Name(), err)
	}
	gotHash := sha256.New()
	got, err := io.Copy(gotHash, zr)
	if err != nil {
		return 0, fmt.Errorf("checking %s: %w", tmp.Name(), err)
	}
	if got != n || !bytes.Equal(gotHash.Sum(nil), srcHash.Sum(nil)) {
		return 0, fmt.Errorf("checking %s: it decompresses to something else than %s", tmp.Name(), path)
	}
	size, err := tmp.Seek(0, io.SeekEnd)
	if err != nil {
		return 0, err
	}

	// The original must not have changed since it was read.
	if now, err := os.Stat(path); err != nil || now.Size() != info.Size() || !now.ModTime().Equal(info.ModTime()) {
		return 0, fmt.Errorf("%s changed while being compressed", path)
	}
	if err := tmp.Close(); err != nil {
		return 0, err
	}
	src.Close() // before the remove: Windows can't remove an open file
	if err := os.Rename(tmp.Name(), gzPath); err != nil {
		return 0, err
	}
	syncDir(filepath.Dir(path)) // the rename is on disk before the original goes
	if err := os.Remove(path); err != nil {
		// Both exist: readers use the plain file, and the next pass
		// refuses to overwrite the .gz. Reported, not fatal.
		return 0, fmt.Errorf("compressed %s but could not remove it: %w", path, err)
	}
	return size, nil
}

func removeStaleTmp(path string, now time.Time, logf func(string, ...any)) {
	info, err := os.Stat(path)
	if err != nil || now.Sub(info.ModTime()) < compressQuiet {
		return
	}
	if err := os.Remove(path); err != nil && !errors.Is(err, fs.ErrNotExist) {
		logf("storage: compact: %v", err)
	}
}

// syncDir fsyncs a directory, so a rename in it survives a crash. Not
// every platform can (Windows can't open a directory for it); best effort.
func syncDir(dir string) {
	if d, err := os.Open(dir); err == nil {
		d.Sync()
		d.Close()
	}
}
