package storage

import (
	"compress/gzip"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"strings"
)

// GzExt is the suffix of a compressed segment: x.jsonl becomes
// x.jsonl.gz (see CompressOld).
const GzExt = ".gz"

// openData opens a file for reading, decompressing it if it is gzip. A
// path ending in .gz is read through gzip. Any other path is opened as
// is, or, if it doesn't exist, as path+".gz": old segments are compressed
// in place, and every reader asks for the .jsonl name. If both exist (a
// compression in progress), the plain file wins. A missing file is
// reported as the error for the path asked for (os.IsNotExist holds).
//
// Reading a gzip stream to its end checks its CRC and length, so a
// truncated or corrupt file fails the read, never ends it early.
func openData(path string) (io.Reader, func() error, error) {
	if strings.HasSuffix(path, GzExt) {
		return openGzip(path)
	}
	f, err := os.Open(path)
	if err == nil {
		return f, f.Close, nil
	}
	if !errors.Is(err, fs.ErrNotExist) {
		return nil, nil, err
	}
	r, closeFn, gerr := openGzip(path + GzExt)
	if gerr == nil {
		return r, closeFn, nil
	}
	if errors.Is(gerr, fs.ErrNotExist) {
		return nil, nil, err
	}
	return nil, nil, gerr
}

func openGzip(path string) (io.Reader, func() error, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, nil, err
	}
	zr, err := gzip.NewReader(f)
	if err != nil {
		f.Close()
		return nil, nil, fmt.Errorf("%s: %w", path, err)
	}
	return zr, f.Close, nil
}

// SegmentName is a directory entry's name with any .gz suffix removed, so
// a listing treats x.jsonl and x.jsonl.gz as the same segment.
func SegmentName(name string) string {
	return strings.TrimSuffix(name, GzExt)
}

// ListSegments returns the names in dir that end in suffix or in
// suffix+".gz", with the .gz removed, sorted, each once: a segment that is
// being compressed (both files exist) is listed once. Read each with the
// listed name (readData finds the .gz). A missing dir is an empty list.
func ListSegments(dir, suffix string) ([]string, error) {
	entries, err := os.ReadDir(dir)
	if errors.Is(err, fs.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	var out []string
	for _, e := range entries {
		name := SegmentName(e.Name())
		if e.IsDir() || !strings.HasSuffix(name, suffix) {
			continue
		}
		if len(out) > 0 && out[len(out)-1] == name {
			continue // x.jsonl sorts right before x.jsonl.gz
		}
		out = append(out, name)
	}
	return out, nil
}
