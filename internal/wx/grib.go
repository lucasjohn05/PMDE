package wx

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"image"
	"image/png"
	"math"
)

// A minimal GRIB2 reader for exactly two products, standard library only:
//
//   - MRMS MultiSensor_QPE_01H_Pass2: lat/lon grid (template 3.0), PNG
//     packing (template 5.41).
//   - NBM QMD precipitation percentiles: Lambert conformal grid (3.30),
//     complex packing with spatial differencing (5.3).
//
// Each message is checked against the layout these products use; anything
// else is an error rather than a guess.

// gribMessage holds the sections of one GRIB2 message.
type gribMessage struct {
	sec3, sec5, sec7 []byte // whole sections, including their 5-byte headers
	bitmap           bool
}

func parseGrib(b []byte) (*gribMessage, error) {
	if len(b) < 16 || string(b[:4]) != "GRIB" || b[7] != 2 {
		return nil, fmt.Errorf("grib: not a GRIB2 message")
	}
	total := binary.BigEndian.Uint64(b[8:16])
	if total > uint64(len(b)) {
		return nil, fmt.Errorf("grib: message is %d bytes, have %d", total, len(b))
	}
	m := &gribMessage{}
	p := 16
	for p+4 <= int(total) {
		if string(b[p:p+4]) == "7777" {
			break
		}
		if p+5 > len(b) {
			return nil, fmt.Errorf("grib: truncated at section header")
		}
		n := int(binary.BigEndian.Uint32(b[p : p+4]))
		if n < 5 || p+n > len(b) {
			return nil, fmt.Errorf("grib: bad section length %d", n)
		}
		sec := b[p : p+n]
		switch sec[4] {
		case 3:
			m.sec3 = sec
		case 5:
			m.sec5 = sec
		case 6:
			m.bitmap = sec[5] != 255
		case 7:
			m.sec7 = sec
			if m.sec3 == nil || m.sec5 == nil {
				return nil, fmt.Errorf("grib: data before grid/representation")
			}
			return m, nil // one field per message in both products
		}
		p += n
	}
	return nil, fmt.Errorf("grib: no data section")
}

// signMag reads an n-byte sign-and-magnitude integer, as GRIB2 stores
// signed values.
func signMag(b []byte) int64 {
	var v int64
	for i, c := range b {
		if i == 0 {
			c &= 0x7f
		}
		v = v<<8 | int64(c)
	}
	if b[0]&0x80 != 0 {
		v = -v
	}
	return v
}

func u16(b []byte) int { return int(binary.BigEndian.Uint16(b)) }
func u32(b []byte) int { return int(binary.BigEndian.Uint32(b)) }

// Section offsets below are GRIB2 octet numbers minus one.

// latLonGrid is a template 3.0 grid in micro-degrees.
type latLonGrid struct {
	ni, nj             int
	la1, lo1, la2, lo2 int
	di, dj             int
	scanMode           byte
}

func (m *gribMessage) latLon() (latLonGrid, error) {
	s := m.sec3
	if len(s) < 72 || u16(s[12:14]) != 0 {
		return latLonGrid{}, fmt.Errorf("grib: grid template %d, want 3.0", u16(s[12:14]))
	}
	g := latLonGrid{
		ni: u32(s[30:34]), nj: u32(s[34:38]),
		la1: int(signMag(s[46:50])), lo1: int(signMag(s[50:54])),
		la2: int(signMag(s[55:59])), lo2: int(signMag(s[59:63])),
		di: u32(s[63:67]), dj: u32(s[67:71]), scanMode: s[71],
	}
	return g, nil
}

// mrmsGrid is the MRMS CONUS grid every Pass 2 file has used: 0.01°,
// cell centres from 54.995N 230.005E, rows north to south.
var mrmsGrid = latLonGrid{ni: 7000, nj: 3500, la1: 54995000, lo1: 230005000, la2: 20005000, lo2: 299995000, di: 10000, dj: 10000, scanMode: 0}

// mrmsCell is the grid index of the MRMS cell containing a point given in
// thousandths of a degree. Cells span whole hundredths; a point on a
// boundary goes to the north cell, or the east cell on a north-south
// boundary (USPRECIPTOTAL2 contract terms). ok is false outside the grid.
func mrmsCell(latMilli, lonMilli int) (idx int, ok bool) {
	g := mrmsGrid
	top := g.la1/1000 + g.dj/2000 // north edge of row 0, thousandths: 55000
	left := g.lo1/1000 - g.di/2000
	step := g.dj / 1000 // 10
	lon := lonMilli
	if lon < 0 {
		lon += 360000
	}
	// Row r spans (top-step(r+1), top-step*r]: a boundary belongs to the
	// row below it in index, which is the cell to its north.
	d := top - latMilli
	if d <= 0 {
		return 0, false
	}
	row := (d+step-1)/step - 1
	col := (lon - left) / step
	if lon < left || row >= g.nj || col >= g.ni {
		return 0, false
	}
	return row*g.ni + col, true
}

// decodeMRMS returns each requested cell's 1-hour accumulation in tenths
// of a millimetre; -1 means no value (MRMS writes -3 mm for no coverage).
func decodeMRMS(msg []byte, cells []int) ([]int, error) {
	m, err := parseGrib(msg)
	if err != nil {
		return nil, err
	}
	g, err := m.latLon()
	if err != nil {
		return nil, err
	}
	// The last point (la2, lo2) carries rounding noise; the rest defines it.
	want := mrmsGrid
	if g.ni != want.ni || g.nj != want.nj || g.la1 != want.la1 || g.lo1 != want.lo1 ||
		g.di != want.di || g.dj != want.dj || g.scanMode != want.scanMode {
		return nil, fmt.Errorf("mrms: unexpected grid %+v", g)
	}
	s5 := m.sec5
	if len(s5) < 21 || u16(s5[9:11]) != 41 {
		return nil, fmt.Errorf("mrms: data template %d, want 5.41 (PNG)", u16(s5[9:11]))
	}
	ref := math.Float32frombits(binary.BigEndian.Uint32(s5[11:15]))
	e, d := signMag(s5[15:17]), signMag(s5[17:19])
	// Pass 2 has always been R = -30, E = 0, D = 1: value = (X - 30) / 10 mm.
	if ref != -30 || e != 0 || d != 1 || m.bitmap {
		return nil, fmt.Errorf("mrms: scaling R=%v E=%d D=%d bitmap=%v, want -30/0/1/none", ref, e, d, m.bitmap)
	}
	img, err := png.Decode(bytes.NewReader(m.sec7[5:]))
	if err != nil {
		return nil, fmt.Errorf("mrms: png: %w", err)
	}
	// The PNG's bit depth follows the hour's data range: 16-bit gray
	// usually, 8-bit when every value fits (section 5 says which).
	if b := img.Bounds(); b.Dx() != g.ni || b.Dy() != g.nj {
		return nil, fmt.Errorf("mrms: png is %v, want %dx%d", b, g.ni, g.nj)
	}
	var pixel func(x, y int) int
	switch im := img.(type) {
	case *image.Gray16:
		if s5[19] != 16 {
			return nil, fmt.Errorf("mrms: 16-bit png but %d bits per value", s5[19])
		}
		pixel = func(x, y int) int { o := y*im.Stride + 2*x; return int(im.Pix[o])<<8 | int(im.Pix[o+1]) }
	case *image.Gray:
		if s5[19] != 8 {
			return nil, fmt.Errorf("mrms: 8-bit png but %d bits per value", s5[19])
		}
		pixel = func(x, y int) int { return int(im.Pix[y*im.Stride+x]) }
	default:
		return nil, fmt.Errorf("mrms: png is %T, want 8- or 16-bit gray", img)
	}
	out := make([]int, len(cells))
	for i, c := range cells {
		out[i] = pixel(c%g.ni, c/g.ni) - 30
		if out[i] < 0 {
			out[i] = -1
		}
	}
	return out, nil
}

// lambert is a template 3.30 grid on a spherical earth.
type lambert struct {
	nx, ny              int
	la1, lo1            float64 // first grid point, degrees
	lov, latin1, latin2 float64
	dx, dy              float64 // metres
	radius              float64
	scanMode            byte
}

func (m *gribMessage) lambert() (lambert, error) {
	s := m.sec3
	if len(s) < 81 || u16(s[12:14]) != 30 {
		return lambert{}, fmt.Errorf("grib: grid template %d, want 3.30", u16(s[12:14]))
	}
	g := lambert{
		nx: u32(s[30:34]), ny: u32(s[34:38]),
		la1: float64(signMag(s[38:42])) / 1e6, lo1: float64(signMag(s[42:46])) / 1e6,
		lov: float64(signMag(s[51:55])) / 1e6,
		dx:  float64(u32(s[55:59])) / 1e3, dy: float64(u32(s[59:63])) / 1e3,
		scanMode: s[64],
		latin1:   float64(signMag(s[65:69])) / 1e6, latin2: float64(signMag(s[69:73])) / 1e6,
	}
	switch s[14] { // shape of the earth
	case 1: // sphere, radius given
		g.radius = float64(u32(s[16:20])) / math.Pow10(int(s[15]))
	case 6:
		g.radius = 6371229
	default:
		return lambert{}, fmt.Errorf("grib: earth shape %d not handled", s[14])
	}
	// 0x40: rows south to north, each west to east. 0x50 (NBM core): the
	// same but every other row runs east to west; unscan puts it in 0x40
	// order.
	if g.scanMode != 0x40 && g.scanMode != 0x50 {
		return lambert{}, fmt.Errorf("grib: scanning mode %#x, want 0x40 or 0x50", g.scanMode)
	}
	return g, nil
}

// unscan reorders a 0x50 (alternate rows reversed) field into 0x40 order
// in place and marks the grid 0x40. Rows 1, 3, 5, ... are the reversed ones.
func (g *lambert) unscan(v []float32) {
	if g.scanMode != 0x50 {
		return
	}
	for j := 1; j < g.ny; j += 2 {
		row := v[j*g.nx : (j+1)*g.nx]
		for a, b := 0, len(row)-1; a < b; a, b = a+1, b-1 {
			row[a], row[b] = row[b], row[a]
		}
	}
	g.scanMode = 0x40
}

// index is the grid point nearest a lat/lon (degrees), or ok=false outside.
func (g lambert) index(lat, lon float64) (int, bool) {
	rad := math.Pi / 180
	l1, l2 := g.latin1*rad, g.latin2*rad
	var n float64
	if math.Abs(l1-l2) < 1e-9 {
		n = math.Sin(l1)
	} else {
		n = math.Log(math.Cos(l1)/math.Cos(l2)) /
			math.Log(math.Tan(math.Pi/4+l2/2)/math.Tan(math.Pi/4+l1/2))
	}
	f := math.Cos(l1) * math.Pow(math.Tan(math.Pi/4+l1/2), n) / n
	xy := func(lat, lon float64) (x, y float64) {
		rho := g.radius * f / math.Pow(math.Tan(math.Pi/4+lat*rad/2), n)
		dl := lon - g.lov
		for dl > 180 {
			dl -= 360
		}
		for dl < -180 {
			dl += 360
		}
		th := n * dl * rad
		return rho * math.Sin(th), -rho * math.Cos(th)
	}
	x0, y0 := xy(g.la1, g.lo1)
	x, y := xy(lat, lon)
	i := int(math.Round((x - x0) / g.dx))
	j := int(math.Round((y - y0) / g.dy))
	if i < 0 || j < 0 || i >= g.nx || j >= g.ny {
		return 0, false
	}
	return j*g.nx + i, true // scan mode 0x40: rows south to north, i fastest
}

// bitReader reads big-endian bit fields.
type bitReader struct {
	b   []byte
	pos int // in bits
}

func (r *bitReader) read(n int) (uint64, error) {
	if n == 0 {
		return 0, nil
	}
	if r.pos+n > len(r.b)*8 {
		return 0, fmt.Errorf("grib: packed data runs out")
	}
	var v uint64
	for n > 0 {
		byteIdx, bit := r.pos/8, r.pos%8
		take := min(8-bit, n)
		c := uint64(r.b[byteIdx]>>(8-bit-take)) & (1<<take - 1)
		v = v<<take | c
		n -= take
		r.pos += take
	}
	return v, nil
}

func (r *bitReader) align() { r.pos = (r.pos + 7) / 8 * 8 }

// decodeComplex unpacks a template 5.3 field (complex packing with spatial
// differencing) into values; missing points are NaN.
func decodeComplex(m *gribMessage) ([]float32, error) {
	s := m.sec5
	if len(s) < 49 || u16(s[9:11]) != 3 {
		return nil, fmt.Errorf("grib: data template %d, want 5.3", u16(s[9:11]))
	}
	if m.bitmap {
		return nil, fmt.Errorf("grib: bitmap not handled")
	}
	npts := u32(s[5:9])
	ref := float64(math.Float32frombits(binary.BigEndian.Uint32(s[11:15])))
	e, d := signMag(s[15:17]), signMag(s[17:19])
	nbits := int(s[19])
	missMgmt := s[22]
	ng := u32(s[31:35])
	widthRef, widthBits := int(s[35]), int(s[36])
	lenRef, lenInc, lastLen, lenBits := u32(s[37:41]), int(s[41]), u32(s[42:46]), int(s[46])
	order, extra := int(s[47]), int(s[48])
	if order != 1 && order != 2 {
		return nil, fmt.Errorf("grib: spatial differencing order %d", order)
	}
	if missMgmt > 2 {
		return nil, fmt.Errorf("grib: missing value management %d", missMgmt)
	}
	data := m.sec7[5:]
	if len(data) < extra*(order+1) {
		return nil, fmt.Errorf("grib: data too short")
	}
	var first [2]int64
	for i := 0; i < order; i++ {
		first[i] = signMag(data[i*extra : (i+1)*extra])
	}
	minSD := signMag(data[order*extra : (order+1)*extra])
	r := &bitReader{b: data[(order+1)*extra:]}

	refs := make([]uint64, ng)
	for i := range refs {
		v, err := r.read(nbits)
		if err != nil {
			return nil, err
		}
		refs[i] = v
	}
	r.align()
	widths := make([]int, ng)
	for i := range widths {
		v, err := r.read(widthBits)
		if err != nil {
			return nil, err
		}
		widths[i] = widthRef + int(v)
	}
	r.align()
	lens := make([]int, ng)
	total := 0
	for i := range lens {
		v, err := r.read(lenBits)
		if err != nil {
			return nil, err
		}
		lens[i] = lenRef + int(v)*lenInc
		if i == ng-1 {
			lens[i] = lastLen
		}
		total += lens[i]
	}
	r.align()
	if total != npts {
		return nil, fmt.Errorf("grib: groups hold %d points, want %d", total, npts)
	}

	const missing = math.MinInt64
	vals := make([]int64, npts)
	k := 0
	for g := 0; g < ng; g++ {
		w := widths[g]
		allMiss := false
		if w == 0 && missMgmt > 0 {
			max := uint64(1)<<nbits - 1
			allMiss = refs[g] == max || (missMgmt == 2 && refs[g] == max-1)
		}
		for n := 0; n < lens[g]; n++ {
			v, err := r.read(w)
			if err != nil {
				return nil, err
			}
			switch {
			case allMiss:
				vals[k] = missing
			case w > 0 && missMgmt > 0 && (v == 1<<w-1 || (missMgmt == 2 && v == 1<<w-2)):
				vals[k] = missing
			default:
				vals[k] = int64(refs[g] + v)
			}
			k++
		}
	}

	// Undo spatial differencing over the non-missing values, in order.
	out := make([]float32, npts)
	scale := math.Pow(2, float64(e))
	div := math.Pow10(int(d))
	var prev1, prev2 int64
	seen := 0
	for i, v := range vals {
		if v == missing {
			out[i] = float32(math.NaN())
			continue
		}
		var x int64
		switch {
		case seen < order:
			x = first[seen]
		case order == 1:
			x = v + minSD + prev1
		default:
			x = v + minSD + 2*prev1 - prev2
		}
		prev2, prev1 = prev1, x
		seen++
		out[i] = float32((ref + float64(x)*scale) / div)
	}
	return out, nil
}
