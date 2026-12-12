package wx

import (
	"bytes"
	"compress/gzip"
	"context"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"time"
)

// errNotFound is a 404/403 from S3: the file isn't there (yet).
var errNotFound = errors.New("not found")

// fetcher does HTTP GETs with retries and an optional on-disk cache.
type fetcher struct {
	client *http.Client
	cache  string // directory; "" for none
}

func newFetcher(cache string) *fetcher {
	return &fetcher{client: &http.Client{Timeout: 3 * time.Minute}, cache: cache}
}

// get fetches url, or bytes [from, to) of it when to > 0. A cached copy
// under key is used and written when key != "".
func (f *fetcher) get(ctx context.Context, url string, from, to int64, key string) ([]byte, error) {
	if key != "" && f.cache != "" {
		if b, err := os.ReadFile(filepath.Join(f.cache, key)); err == nil {
			return b, nil
		}
	}
	var lastErr error
	for attempt := 0; attempt < 4; attempt++ {
		if attempt > 0 {
			select {
			case <-ctx.Done():
				return nil, ctx.Err()
			case <-time.After(time.Duration(attempt*attempt) * 2 * time.Second):
			}
		}
		req, err := http.NewRequestWithContext(ctx, "GET", url, nil)
		if err != nil {
			return nil, err
		}
		req.Header.Set("User-Agent", "pmde-wx research")
		if to > 0 {
			req.Header.Set("Range", "bytes="+strconv.FormatInt(from, 10)+"-"+strconv.FormatInt(to-1, 10))
		}
		resp, err := f.client.Do(req)
		if err != nil {
			lastErr = err
			continue
		}
		b, err := io.ReadAll(resp.Body)
		resp.Body.Close()
		switch {
		case resp.StatusCode == 404 || resp.StatusCode == 403:
			return nil, errNotFound
		case resp.StatusCode == 429 || resp.StatusCode >= 500:
			lastErr = fmt.Errorf("%s: HTTP %d", url, resp.StatusCode)
			continue
		case resp.StatusCode != 200 && resp.StatusCode != 206:
			return nil, fmt.Errorf("%s: HTTP %d: %.200s", url, resp.StatusCode, b)
		case err != nil:
			lastErr = err
			continue
		}
		if to > 0 && int64(len(b)) != to-from {
			lastErr = fmt.Errorf("%s: range got %d bytes, want %d", url, len(b), to-from)
			continue
		}
		if key != "" && f.cache != "" {
			p := filepath.Join(f.cache, key)
			if err := os.MkdirAll(filepath.Dir(p), 0o755); err == nil {
				tmp := p + ".tmp"
				if os.WriteFile(tmp, b, 0o644) == nil {
					os.Rename(tmp, p)
				}
			}
		}
		return b, nil
	}
	return nil, lastErr
}

// head returns a URL's Last-Modified time.
func (f *fetcher) head(ctx context.Context, url string) (time.Time, error) {
	req, err := http.NewRequestWithContext(ctx, "HEAD", url, nil)
	if err != nil {
		return time.Time{}, err
	}
	req.Header.Set("User-Agent", "pmde-wx research")
	resp, err := f.client.Do(req)
	if err != nil {
		return time.Time{}, err
	}
	resp.Body.Close()
	if resp.StatusCode == 404 || resp.StatusCode == 403 {
		return time.Time{}, errNotFound
	}
	if resp.StatusCode != 200 {
		return time.Time{}, fmt.Errorf("%s: HTTP %d", url, resp.StatusCode)
	}
	return http.ParseTime(resp.Header.Get("Last-Modified"))
}

// MRMSBase is NOAA's open-data bucket for MRMS (anonymous HTTPS).
const MRMSBase = "https://noaa-mrms-pds.s3.amazonaws.com"

// mrmsURL is the Pass 2 1-hour QPE file for the hour ending at end.
func mrmsURL(base string, end time.Time) string {
	d, h := end.UTC().Format("20060102"), end.UTC().Format("20060102-150405")
	return base + "/CONUS/MultiSensor_QPE_01H_Pass2_00.00/" + d +
		"/MRMS_MultiSensor_QPE_01H_Pass2_00.00_" + h + ".grib2.gz"
}

// mrmsHour fetches (or reads from cache) and decodes the hour ending at
// end, returning tenths of a millimetre per cell (-1: no value).
// errNotFound means the file isn't published yet.
func mrmsHour(ctx context.Context, f *fetcher, base string, end time.Time, cells []int) ([]int, error) {
	key := "mrms/" + end.UTC().Format("20060102-15") + ".grib2.gz"
	gz, err := f.get(ctx, mrmsURL(base, end), 0, 0, key)
	if err != nil {
		return nil, err
	}
	z, err := gzip.NewReader(bytes.NewReader(gz))
	if err != nil {
		return nil, fmt.Errorf("mrms %s: %w", end.Format(time.RFC3339), err)
	}
	raw, err := io.ReadAll(z)
	if err != nil {
		return nil, fmt.Errorf("mrms %s: %w", end.Format(time.RFC3339), err)
	}
	return decodeMRMS(raw, cells)
}

// Outcome is a market's settlement value computed from MRMS Pass 2 the way
// the contract terms describe it.
type Outcome struct {
	// Value: rounded hundredths of an inch (rain total) or a count of
	// hours with >= 0.01 in (rain hours).
	Value int
	Yes   bool
	// TotalTenthsMM is the unrounded window total.
	TotalTenthsMM int
}

// outcome applies a market's rule to its hourly amounts (tenths of mm,
// one per hour of the window, none missing).
func outcome(m Market, hourly []int) Outcome {
	o := Outcome{}
	for _, t := range hourly {
		o.TotalTenthsMM += t
		// Rain hours: an hour counts at 0.254 mm or more, unrounded. MRMS
		// is in tenths of a mm, so that is 0.3 mm (3 tenths) or more.
		if m.Series == SeriesRainHours && t*100 >= 254 {
			o.Value++
		}
	}
	if m.Series != SeriesRainHours {
		// mm / 25.4, rounded to 0.01 in with halves up:
		// floor(tenths*100/254 + 1/2) = floor((tenths*100 + 127) / 254).
		o.Value = (o.TotalTenthsMM*100 + 127) / 254
	}
	o.Yes = m.Yes(o.Value)
	return o
}
