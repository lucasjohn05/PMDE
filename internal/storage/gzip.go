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

// readData returns a file's bytes, decompressed if it is gzip. A path
// ending in .gz is read through gzip. Any other path is read as is, or,
// if it doesn't exist, from path+".gz": old segments are compressed in
// place, and every reader asks for the .jsonl name. If both exist (a
// compression in progress), the plain file wins. A missing file is
// reported as the error for the path asked for (os.IsNotExist holds).
func readData(path string) ([]byte, error) {
	if strings.HasSuffix(path, GzExt) {
		return readGzip(path)
	}
	data, err := os.ReadFile(path)
	if err == nil || !errors.Is(err, fs.ErrNotExist) {
		return data, err
	}
	gz, gerr := readGzip(path + GzExt)
	if gerr == nil {
		return gz, nil
	}
	if errors.Is(gerr, fs.ErrNotExist) {
		return nil, err
	}
	return nil, gerr
}

// readGzip decompresses a whole gzip file. Reading to the end checks the
// stream's CRC and length, so a truncated or corrupt file is an error.
func readGzip(path string) ([]byte, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	zr, err := gzip.NewReader(f)
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	data, err := io.ReadAll(zr)
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	return data, nil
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
