package wx

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"math"
	"math/rand/v2"
	"os"
	"sort"
	"strconv"
	"strings"
	"time"
)

// NBM's probability that a rain-total market resolves Yes, from the
// National Blend of Models QMD 6-hour precipitation percentiles (0%,
// 5%, ..., 100%), as of a trade time.
//
// The issue: markets have arbitrary windows (whole UTC hours, up to 25 h);
// QMD gives the distribution of each 6-hour total ending 00/06/12/18Z,
// not of their sums. Two bounds are reported:
//
//   - comonotonic: the periods' totals move together (same percentile in
//     every period), so a window quantile is the weighted sum of period
//     quantiles. Underestimates the spread of the sum, so it
//     understates P(any rain) over a long window.
//   - independent: periods drawn independently (Monte Carlo, fixed seed,
//     20,000 draws). Overstates P(any rain).
//
// A period the window covers only in part is scaled by the share of its
// hours covered (rain spread evenly over the 6 hours).

// NBMBase is NOAA's open-data bucket for the National Blend of Models.
const NBMBase = "https://noaa-nbm-grib2-pds.s3.amazonaws.com"

var nbmLevels = func() []int {
	l := make([]int, 21)
	for i := range l {
		l[i] = 5 * i
	}
	return l
}()

func qmdURL(base string, cycle time.Time, fh int) string {
	c := cycle.UTC()
	return fmt.Sprintf("%s/blend.%s/%s/qmd/blend.t%sz.qmd.f%03d.co.grib2",
		base, c.Format("20060102"), c.Format("15"), c.Format("15"), fh)
}

// period is one QMD 6-hour accumulation (end-6h, end] and the share of it
// a window covers.
type period struct {
	end    time.Time
	weight float64
}

// windowPeriods lists the 6-hour periods ending 00/06/12/18Z that overlap
// [start, end).
func windowPeriods(start, end time.Time) []period {
	var ps []period
	v := start.Truncate(6 * time.Hour).Add(6 * time.Hour)
	for ; v.Add(-6 * time.Hour).Before(end); v = v.Add(6 * time.Hour) {
		lo, hi := v.Add(-6*time.Hour), v
		if start.After(lo) {
			lo = start
		}
		if end.Before(hi) {
			hi = end
		}
		ps = append(ps, period{end: v, weight: hi.Sub(lo).Hours() / 6})
	}
	return ps
}

// nbm finds and caches QMD percentiles.
type nbm struct {
	f       *fetcher
	base    string
	avail   map[string]availEntry // "YYYYMMDDHH/fFFF"
	store   map[string][]float32  // "YYYYMMDDHH/fFFF/cell" -> 21 percentiles, mm
	storeW  *os.File
	idx     map[string]string // cached .idx text by file key
	fetched int               // messages fetched this run
}

type availEntry struct {
	LastModified time.Time `json:"last_modified,omitempty"`
	Missing      bool      `json:"missing,omitempty"`
	Checked      time.Time `json:"checked"`
}

func fileKey(cycle time.Time, fh int) string {
	return cycle.UTC().Format("2006010215") + "/f" + fmt.Sprintf("%03d", fh)
}

// availableAt says whether a cycle's file for fh was published by t.
func (n *nbm) availableAt(ctx context.Context, cycle time.Time, fh int, t time.Time) (bool, error) {
	k := fileKey(cycle, fh)
	e, ok := n.avail[k]
	// A file seen missing at Checked was also missing at any earlier t.
	if ok && (!e.Missing || !t.After(e.Checked)) {
		return !e.Missing && !e.LastModified.After(t), nil
	}
	lm, err := n.f.head(ctx, qmdURL(n.base, cycle, fh))
	now := time.Now().UTC()
	switch {
	case errors.Is(err, errNotFound):
		n.avail[k] = availEntry{Missing: true, Checked: now}
		return false, nil
	case err != nil:
		return false, err
	}
	n.avail[k] = availEntry{LastModified: lm.UTC(), Checked: now}
	return !lm.After(t), nil
}

// asOf picks the newest cycle (00/06/12/18Z, up to 36 h back) whose files
// for every period were published by t. ok=false: none, or the window has
// begun (a forecast made then covers only what is left of it).
func (n *nbm) asOf(ctx context.Context, t time.Time, ps []period, start time.Time) (cycle time.Time, ok bool, note string, err error) {
	if !t.Before(start) {
		return time.Time{}, false, "trade inside the window", nil
	}
	for c := t.UTC().Truncate(6 * time.Hour); !c.Before(t.Add(-36 * time.Hour)); c = c.Add(-6 * time.Hour) {
		all := true
		for _, p := range ps {
			fh := int(p.end.Sub(c).Hours())
			if fh < 6 {
				all = false
				break
			}
			a, err := n.availableAt(ctx, c, fh, t)
			if err != nil {
				return time.Time{}, false, "", err
			}
			if !a {
				all = false
				break
			}
		}
		if all {
			return c, true, "", nil
		}
	}
	return time.Time{}, false, "no QMD cycle published in the 36 h before the trade", nil
}

func storeKey(cycle time.Time, fh, cell int) string {
	return fileKey(cycle, fh) + "/" + strconv.Itoa(cell)
}

// percentiles returns the 21 percentiles (mm) of the 6-hour total ending
// cycle+fh at each cell, fetching what the store lacks.
func (n *nbm) percentiles(ctx context.Context, cycle time.Time, fh int, cells []int) (map[int][]float32, error) {
	out := map[int][]float32{}
	var need []int
	for _, c := range cells {
		if q, ok := n.store[storeKey(cycle, fh, c)]; ok {
			out[c] = q
		} else {
			need = append(need, c)
		}
	}
	if len(need) == 0 {
		return out, nil
	}
	url := qmdURL(n.base, cycle, fh)
	ik := fileKey(cycle, fh)
	text, ok := n.idx[ik]
	if !ok {
		b, err := n.f.get(ctx, url+".idx", 0, 0, "")
		if err != nil {
			return nil, fmt.Errorf("nbm idx %s: %w", ik, err)
		}
		text = string(b)
		n.idx[ik] = text
	}
	ranges, err := percentileRanges(text, fh)
	if err != nil {
		return nil, fmt.Errorf("nbm %s: %w", ik, err)
	}
	vals := make([][]float32, len(need))
	for i := range vals {
		vals[i] = make([]float32, len(nbmLevels))
	}
	for li, r := range ranges {
		key := fmt.Sprintf("nbm/%s/p%03d.grib2", ik, nbmLevels[li])
		b, err := n.f.get(ctx, url, r[0], r[1], key)
		if err != nil {
			return nil, fmt.Errorf("nbm %s p%d: %w", ik, nbmLevels[li], err)
		}
		n.fetched++
		m, err := parseGrib(b)
		if err != nil {
			return nil, err
		}
		g, err := m.lambert()
		if err != nil {
			return nil, err
		}
		field, err := decodeComplex(m)
		if err != nil {
			return nil, err
		}
		if !sameGrid(g, NBMConusGrid) {
			return nil, fmt.Errorf("nbm %s: grid %+v is not the CONUS grid point lookups assume", ik, g)
		}
		if len(field) != g.nx*g.ny {
			return nil, fmt.Errorf("nbm %s: %d values for a %dx%d grid", ik, len(field), g.nx, g.ny)
		}
		for i, c := range need {
			vals[i][li] = field[c]
		}
	}
	for i, c := range need {
		q := vals[i]
		// QMD's own percentiles are occasionally out of order by a little
		// (seen: 50% 1.458, 55% 1.262 mm); sorting them is the usual
		// repair. A NaN means no forecast at the point.
		for k := range q {
			if math.IsNaN(float64(q[k])) {
				return nil, fmt.Errorf("nbm %s cell %d: missing percentile", ik, c)
			}
		}
		sort.Slice(q, func(a, b int) bool { return q[a] < q[b] })
		out[c] = q
		n.store[storeKey(cycle, fh, c)] = q
		if n.storeW != nil {
			b, _ := json.Marshal(map[string]any{"k": storeKey(cycle, fh, c), "q": q})
			n.storeW.Write(append(b, '\n'))
		}
	}
	return out, nil
}

// percentileRanges finds the byte ranges of the 21 percentile messages for
// the 6-hour APCP ending at fh in a .idx file.
func percentileRanges(idx string, fh int) ([][2]int64, error) {
	type line struct {
		off  int64
		desc string
	}
	var ls []line
	sc := bufio.NewScanner(strings.NewReader(idx))
	for sc.Scan() {
		f := strings.SplitN(sc.Text(), ":", 3)
		if len(f) < 3 {
			continue
		}
		off, err := strconv.ParseInt(f[1], 10, 64)
		if err != nil {
			return nil, fmt.Errorf("idx: %q", sc.Text())
		}
		ls = append(ls, line{off, f[2]})
	}
	out := make([][2]int64, len(nbmLevels))
	found := 0
	for i, l := range ls {
		for li, p := range nbmLevels {
			want := fmt.Sprintf(":APCP:surface:%d-%d hour acc fcst:%d%% level", fh-6, fh, p)
			if strings.Contains(l.desc, want) && strings.HasSuffix(strings.TrimSpace(l.desc), fmt.Sprintf("%d%% level", p)) {
				if i+1 >= len(ls) {
					return nil, fmt.Errorf("idx: %s is the last message", want)
				}
				out[li] = [2]int64{l.off, ls[i+1].off}
				found++
			}
		}
	}
	if found != len(nbmLevels) {
		return nil, fmt.Errorf("idx: found %d of %d APCP %d-%d h percentiles", found, len(nbmLevels), fh-6, fh)
	}
	return out, nil
}

// rainBand is the window total, in mm, for which a rain-total market
// resolves Yes: [lo, hi) with hi = +Inf when unbounded. Totals round to
// 0.01 in with halves up, so "> 0.02 in" means >= 0.025 in.
func rainBand(m Market) (lo, hi float64) {
	in := func(hundredths float64) float64 { return hundredths * 0.254 }
	switch m.Kind {
	case 'G':
		return in(float64(m.Lo) + 0.5), math.Inf(1)
	case 'L':
		return math.Inf(-1), in(float64(m.Hi) - 0.5)
	default:
		return in(float64(m.Lo) - 0.5), in(float64(m.Hi) + 0.5)
	}
}

// quantileCDF is P(X <= x) for a distribution given by percentiles at
// 0, 5, ..., 100 %, linear between them.
func quantileCDF(q []float64, x float64) float64 {
	n := len(q) - 1
	if x < q[0] {
		return 0
	}
	if x >= q[n] {
		return 1
	}
	// Last k with q[k] <= x (flat stretches, e.g. many 0 mm percentiles,
	// count as at or below x).
	k := sort.Search(len(q), func(i int) bool { return q[i] > x }) - 1
	lo, hi := q[k], q[k+1]
	frac := 0.0
	if hi > lo {
		frac = (x - lo) / (hi - lo)
	}
	return (float64(k) + frac) / float64(n)
}

// quantileAt inverts quantileCDF: the value at probability u in [0, 1].
func quantileAt(q []float64, u float64) float64 {
	n := len(q) - 1
	pos := u * float64(n)
	k := int(pos)
	if k >= n {
		return q[n]
	}
	return q[k] + (pos-float64(k))*(q[k+1]-q[k])
}

// probBounds returns P(lo <= total < hi) under the comonotonic and the
// independent assumption, for periods with percentiles qs and weights ws.
func probBounds(qs [][]float64, ws []float64, lo, hi float64) (comono, indep float64) {
	n := len(qs[0])
	sum := make([]float64, n)
	for i, q := range qs {
		for k := range q {
			sum[k] += ws[i] * q[k]
		}
	}
	between := func(cdf func(float64) float64) float64 {
		p := 1.0
		if !math.IsInf(hi, 1) {
			p = cdf(hi)
		}
		if !math.IsInf(lo, -1) {
			p -= cdf(lo)
		}
		return math.Max(0, math.Min(1, p))
	}
	comono = between(func(x float64) float64 { return quantileCDF(sum, x) })

	const draws = 20000
	r := rand.New(rand.NewPCG(1, 2)) // fixed seed: reruns give the same number
	hits := 0
	for d := 0; d < draws; d++ {
		t := 0.0
		for i, q := range qs {
			t += ws[i] * quantileAt(q, r.Float64())
		}
		if t >= lo && t < hi {
			hits++
		}
	}
	return comono, float64(hits) / draws
}

// toBps rounds a probability to integer basis points.
func toBps(p float64) int { return int(math.Round(p * 10000)) }

// sameGrid compares two Lambert grids to the precision GRIB2 stores.
func sameGrid(a, b lambert) bool {
	near := func(x, y, tol float64) bool { return math.Abs(x-y) <= tol }
	return a.nx == b.nx && a.ny == b.ny && a.scanMode == b.scanMode &&
		near(a.la1, b.la1, 1e-6) && near(a.lo1, b.lo1, 1e-6) && near(a.lov, b.lov, 1e-6) &&
		near(a.latin1, b.latin1, 1e-6) && near(a.latin2, b.latin2, 1e-6) &&
		near(a.dx, b.dx, 1e-3) && near(a.dy, b.dy, 1e-3) && near(a.radius, b.radius, 1)
}
