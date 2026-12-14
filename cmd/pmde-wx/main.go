// Command pmde-wx is a research watch on Kalshi's on-request weather point
// markets (KXRFQRAIN, KXRFQRAINHOURS). It never orders, quotes or
// requests quotes. docs/weather-rfq.md.
//
//	pmde-wx watch -dir /opt/wx/data -until 2026-12-15T19:30:00Z
//
// watch logs every rfq_created / rfq_deleted on those markets and every
// public trade on them, over one authenticated websocket connection, and
// exits 0 at -until (or straight away when started after it).
//
// It needs KALSHI_KEY_PATH and KALSHI_KEY_ID, as pmde-scan does.
//
//	pmde-wx score -dir /opt/wx/data -cache /opt/wx/cache -until 2026-12-19T00:00:00Z
//
// score runs once (an hourly timer): every market the watch saw whose
// window closed 2 h ago or more gets its outcome from MRMS Pass 2
// (s3://noaa-mrms-pds), its public trades over REST, and NBM's
// probability as of each trade (s3://noaa-nbm-grib2-pds, QMD
// percentiles). Public data only; no key. Exits 0 after -until.
//
//	pmde-wx rescore -dir /opt/wx/data -radii 0,10,25
//	pmde-wx audit -dir /opt/wx/data -cache /opt/wx/cache -cycles 2026-12-12T12Z,...
//
// rescore and audit are the one-off forecast audit (docs/weather-rfq.md):
// rescore writes scores/rescore.jsonl (NBM QMD with the settlement
// threshold, NBM core hourly, HRRR neighbourhood probability, each as of
// the trade); audit scores QMD's 6-hour probability against MRMS at the
// market points with the period shifted, and the 2 km outcome spread.
package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"log"
	"net/http"
	"os"
	"os/signal"
	"strconv"
	"strings"
	"syscall"
	"time"

	"github.com/lucasjohn05/pmde/internal/kalshi"
	"github.com/lucasjohn05/pmde/internal/wx"
)

const kalshiURL = "wss://external-api-ws.kalshi.com/trade-api/ws/v2"

func main() {
	if len(os.Args) < 2 {
		fmt.Fprintln(os.Stderr, "usage: pmde-wx watch|score|rescore|audit [flags]")
		os.Exit(2)
	}
	switch os.Args[1] {
	case "watch":
		watch(os.Args[2:])
	case "score":
		score(os.Args[2:])
	case "rescore":
		rescore(os.Args[2:])
	case "audit":
		audit(os.Args[2:])
	default:
		fmt.Fprintf(os.Stderr, "pmde-wx: unknown command %q\n", os.Args[1])
		os.Exit(2)
	}
}

func watch(args []string) {
	fs := flag.NewFlagSet("watch", flag.ExitOnError)
	dir := fs.String("dir", "data/wx", "output directory")
	untilS := fs.String("until", "", "stop at this time (RFC 3339, required)")
	url := fs.String("url", kalshiURL, "Kalshi websocket URL")
	compress := fs.Bool("compress", false, "ask for permessage-deflate")
	fs.Parse(args)

	until, err := time.Parse(time.RFC3339, *untilS)
	if err != nil {
		log.Fatalf("-until: %v", err)
	}
	if !time.Now().Before(until) {
		log.Printf("wx: past -until %s; nothing to do", until.Format(time.RFC3339))
		return
	}
	keyPath, keyID := os.Getenv("KALSHI_KEY_PATH"), os.Getenv("KALSHI_KEY_ID")
	if keyPath == "" || keyID == "" {
		log.Fatalf("KALSHI_KEY_PATH and KALSHI_KEY_ID must be set")
	}
	privKey, err := kalshi.LoadPrivateKey(keyPath)
	if err != nil {
		log.Fatalf("%v", err)
	}

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	ctx, cancel := context.WithDeadline(ctx, until)
	defer cancel()

	log.Printf("wx: watching until %s, writing to %s (1 Kalshi connection)", until.Format(time.RFC3339), *dir)
	w := &wx.Watcher{
		URL:      *url,
		Header:   func() (http.Header, error) { return kalshi.SignedHeader(privKey, keyID) },
		Dir:      *dir,
		Compress: *compress,
	}
	err = w.Run(ctx)
	switch {
	case errors.Is(err, context.DeadlineExceeded):
		log.Printf("wx: reached -until; stopping")
	case errors.Is(err, context.Canceled):
		log.Printf("wx: signal; stopping")
	default:
		log.Fatalf("wx: %v", err)
	}
}

func score(args []string) {
	fs := flag.NewFlagSet("score", flag.ExitOnError)
	dir := fs.String("dir", "data/wx", "the watch's output directory")
	cache := fs.String("cache", "data/wx-cache", "download cache")
	untilS := fs.String("until", "", "do nothing after this time (RFC 3339, optional)")
	hold := fs.Duration("hold", 26*time.Hour, "how long after a window ends to wait for missing MRMS hours")
	nbmFromS := fs.String("nbm-from", "", "NBM only for trades from this time (RFC 3339; the watch's start)")
	fs.Parse(args)
	if *untilS != "" {
		until, err := time.Parse(time.RFC3339, *untilS)
		if err != nil {
			log.Fatalf("-until: %v", err)
		}
		if !time.Now().Before(until) {
			log.Printf("wx score: past -until %s; nothing to do", until.Format(time.RFC3339))
			return
		}
	}
	var nbmFrom time.Time
	if *nbmFromS != "" {
		var err error
		if nbmFrom, err = time.Parse(time.RFC3339, *nbmFromS); err != nil {
			log.Fatalf("-nbm-from: %v", err)
		}
	}
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	s := &wx.Scorer{NBMFrom: nbmFrom, Dir: *dir, Cache: *cache, KalshiBase: kalshi.RESTBase, MRMSBase: wx.MRMSBase,
		NBMBase: wx.NBMBase, Hold: *hold}
	start := time.Now()
	if err := s.Run(ctx); err != nil {
		log.Fatalf("wx score: %v", err)
	}
	log.Printf("wx score: done in %v", time.Since(start).Round(time.Second))
}

func floats(s string) []float64 {
	var out []float64
	for _, f := range strings.Split(s, ",") {
		v, err := strconv.ParseFloat(strings.TrimSpace(f), 64)
		if err != nil {
			log.Fatalf("%q: %v", s, err)
		}
		out = append(out, v)
	}
	return out
}

func ints(s string) []int {
	var out []int
	for _, f := range floats(s) {
		out = append(out, int(f))
	}
	return out
}

func rescore(args []string) {
	fs := flag.NewFlagSet("rescore", flag.ExitOnError)
	dir := fs.String("dir", "data/wx", "the watch's output directory (scores/ inside)")
	radii := fs.String("radii", "0,10,25", "HRRR neighbourhood radii, km")
	workers := fs.Int("workers", 3, "parallel downloads")
	markets := fs.Int("markets", 0, "score up to this many markets as of their first RFQ instead of trades")
	fs.Parse(args)
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	rs := &wx.Rescorer{Dir: *dir, NBMBase: wx.NBMBase, HRRRBase: wx.HRRRBase, MRMSBase: wx.MRMSBase,
		Radii: floats(*radii), Workers: *workers, Markets: *markets}
	start := time.Now()
	if err := rs.Run(ctx); err != nil {
		log.Fatalf("wx rescore: %v", err)
	}
	log.Printf("wx rescore: done in %v", time.Since(start).Round(time.Second))
}

func audit(args []string) {
	fs := flag.NewFlagSet("audit", flag.ExitOnError)
	dir := fs.String("dir", "data/wx", "the watch's output directory (scores/ inside)")
	cache := fs.String("cache", "data/wx-cache", "download cache (MRMS hours)")
	cyclesS := fs.String("cycles", "", "QMD cycles, comma separated (2006-01-02T15Z)")
	fhs := fs.String("fh", "12,18,24,30,36", "forecast hours ending each 6-hour period")
	shifts := fs.String("shifts", "-12,-6,-3,0,3,6,12", "hours to move the MRMS period")
	points := fs.Int("points", 4000, "market points to use at most")
	fs.Parse(args)
	var cycles []time.Time
	for _, c := range strings.Split(*cyclesS, ",") {
		t, err := time.Parse("2006-01-02T15Z", strings.TrimSpace(c))
		if err != nil {
			log.Fatalf("-cycles: %v", err)
		}
		cycles = append(cycles, t)
	}
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	rs := &wx.Rescorer{Dir: *dir, Cache: *cache, NBMBase: wx.NBMBase, MRMSBase: wx.MRMSBase}
	res, rep, err := rs.Audit(ctx, cycles, ints(*fhs), ints(*shifts), *points)
	if err != nil {
		log.Fatalf("wx audit: %v", err)
	}
	b, _ := json.MarshalIndent(map[string]any{"shifts": res, "two_km": rep}, "", "  ")
	fmt.Println(string(b))
}
