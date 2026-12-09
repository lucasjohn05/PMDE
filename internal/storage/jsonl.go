package storage

import (
	"bufio"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"sync"
)

// Appender appends records to one JSON Lines file, with the same
// guarantees as the tick segments it shares its code with: a line a
// crash left torn is cut off when the file is opened, writes are
// buffered, and Flush pushes them to the OS and fsyncs. It is for
// record streams other than Ticks (the open scanner's). Not safe for
// concurrent use.
type Appender struct {
	seg segment
}

// OpenAppender opens path for appending, creating it and its directory
// if needed. cut is how many bytes of a torn final line were removed.
func OpenAppender(path string) (a *Appender, cut int64, err error) {
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return nil, 0, fmt.Errorf("storage: %w", err)
	}
	a = &Appender{seg: segment{path: path}}
	cut, err = a.open()
	if err != nil {
		return nil, 0, err
	}
	return a, cut, nil
}

func (a *Appender) open() (int64, error) {
	f, cut, err := openSegment(a.seg.path)
	if err != nil {
		return 0, fmt.Errorf("storage: opening %s: %w", a.seg.path, err)
	}
	a.seg.f, a.seg.w = f, bufio.NewWriter(f)
	return cut, nil
}

// Path is the file the Appender writes.
func (a *Appender) Path() string { return a.seg.path }

// Append buffers rec as one line. After a write error the Appender
// reopens its file on the next Append (segment.drop): the records
// buffered when the write failed are lost, and their count is in the
// error.
func (a *Appender) Append(rec any) error {
	line, err := json.Marshal(rec)
	if err != nil {
		return fmt.Errorf("storage: encoding a record for %s: %w", a.seg.path, err)
	}
	if a.seg.f == nil {
		if _, err := a.open(); err != nil {
			return err
		}
	}
	a.seg.pending++
	if _, err := a.seg.w.Write(append(line, '\n')); err != nil {
		return a.fail("writing", err)
	}
	a.seg.dirty = true
	return nil
}

// Flush writes out what is buffered and fsyncs, if anything was appended
// since the last Flush.
func (a *Appender) Flush() error {
	if a.seg.f == nil || !a.seg.dirty {
		return nil
	}
	if err := a.seg.w.Flush(); err != nil {
		return a.fail("writing", err)
	}
	if err := a.seg.f.Sync(); err != nil {
		return a.fail("syncing", err)
	}
	a.seg.dirty, a.seg.pending = false, 0
	return nil
}

func (a *Appender) fail(what string, err error) error {
	n := a.seg.pending
	a.seg.drop()
	a.seg.lost = 0 // reported here, not kept
	return fmt.Errorf("storage: %s %s (%d buffered record(s) lost): %w", what, a.seg.path, n, err)
}

// Close flushes and closes the file.
func (a *Appender) Close() error {
	err := a.Flush()
	if a.seg.f == nil {
		return err
	}
	f := a.seg.f
	a.seg.f, a.seg.w = nil, nil
	if cerr := f.Close(); err == nil && cerr != nil {
		err = fmt.Errorf("storage: closing %s: %w", a.seg.path, cerr)
	}
	return err
}

// appendLocks serializes AppendLine per path. Opening a segment seeks
// to the end and cuts a line without its newline as torn, so two
// unserialized calls on one file overwrite each other's line, or cut a
// line the other is still writing (sessions.jsonl, when every session
// ended at once on shutdown).
var appendLocks sync.Map // cleaned path -> *sync.Mutex

// AppendLine appends one record to path and fsyncs: for logs that get a
// line now and then, where holding the file open isn't worth it. Safe for
// concurrent use within the process.
func AppendLine(path string, rec any) error {
	mu, _ := appendLocks.LoadOrStore(filepath.Clean(path), new(sync.Mutex))
	mu.(*sync.Mutex).Lock()
	defer mu.(*sync.Mutex).Unlock()
	a, _, err := OpenAppender(path)
	if err != nil {
		return err
	}
	if err := a.Append(rec); err != nil {
		a.Close()
		return err
	}
	return a.Close()
}

// ReadJSONL decodes a JSON Lines file of T. As with ReadTicks, a torn
// final line is skipped and a bad line anywhere else is an error. A
// missing file is an error (os.IsNotExist).
func ReadJSONL[T any](path string) ([]T, error) {
	return readLines[T](path)
}

// ScanJSONL calls fn with each record of a JSON Lines file of T, in file
// order, without holding the file: for readers that keep only some
// records. Its rules are ReadJSONL's; an error from fn stops the scan.
func ScanJSONL[T any](path string, fn func(T) error) error {
	return scanLines(path, fn)
}

// WriteJSONL replaces path with recs, one per line. It writes a
// temporary file next to path, fsyncs it and renames it over path, so a
// reader (or a crash) sees the old file or the new one, never half.
func WriteJSONL[T any](path string, recs []T) error {
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return fmt.Errorf("storage: %w", err)
	}
	tmp, err := os.CreateTemp(filepath.Dir(path), filepath.Base(path)+".tmp*")
	if err != nil {
		return fmt.Errorf("storage: %w", err)
	}
	defer os.Remove(tmp.Name()) // no-op once renamed
	w := bufio.NewWriter(tmp)
	enc := json.NewEncoder(w)
	for _, r := range recs {
		if err := enc.Encode(r); err != nil {
			tmp.Close()
			return fmt.Errorf("storage: writing %s: %w", path, err)
		}
	}
	if err := w.Flush(); err == nil {
		err = tmp.Sync()
	}
	if cerr := tmp.Close(); err == nil {
		err = cerr
	}
	if err == nil {
		err = os.Rename(tmp.Name(), path)
	}
	if err != nil {
		return fmt.Errorf("storage: writing %s: %w", path, err)
	}
	return nil
}

// SafeComponent reports whether s can be used as one directory or file
// name under the data directory: letters, digits, '.', '_' and '-'
// only, and not "." or "..".
func SafeComponent(s string) bool {
	return safeComponent(s)
}
