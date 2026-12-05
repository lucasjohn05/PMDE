package metrics

import "github.com/prometheus/client_golang/prometheus"

// Disk is the data volume's health: its size and free space (Grafana
// alerts at 80% and 90% used, deploy/monitoring/alerts.yaml) and what
// the compaction of old segments did. Methods are no-ops on nil.
type Disk struct {
	size, free          prometheus.Gauge
	compressed, skipped prometheus.Counter
	saved, deleted      prometheus.Counter
}

// NewDisk registers the data volume metrics on reg.
func NewDisk(reg prometheus.Registerer) *Disk {
	d := &Disk{
		size: prometheus.NewGauge(prometheus.GaugeOpts{
			Name: "data_dir_size_bytes",
			Help: "Size of the filesystem holding the data directory.",
		}),
		free: prometheus.NewGauge(prometheus.GaugeOpts{
			Name: "data_dir_free_bytes",
			Help: "Space an unprivileged process can still write on the filesystem holding the data directory.",
		}),
		compressed: prometheus.NewCounter(prometheus.CounterOpts{
			Name: "segments_compressed_total",
			Help: "Daily segments gzipped in place (x.jsonl -> x.jsonl.gz) once their day ended more than a day ago.",
		}),
		saved: prometheus.NewCounter(prometheus.CounterOpts{
			Name: "segments_compressed_saved_bytes_total",
			Help: "Bytes freed by compressing segments.",
		}),
		skipped: prometheus.NewCounter(prometheus.CounterOpts{
			Name: "segments_compress_skipped_total",
			Help: "Segments due for compression but left as they were (no room, a check failed); each is logged.",
		}),
		deleted: prometheus.NewCounter(prometheus.CounterOpts{
			Name: "segments_retention_deleted_total",
			Help: "Compressed segments deleted by the retention setting (0 unless -retain-days is set).",
		}),
	}
	reg.MustRegister(d.size, d.free, d.compressed, d.saved, d.skipped, d.deleted)
	return d
}

// Usage records the volume's size and free space.
func (d *Disk) Usage(size, free uint64) {
	if d != nil {
		d.size.Set(float64(size))
		d.free.Set(float64(free))
	}
}

// Compacted records one compaction pass.
func (d *Disk) Compacted(compressed, skipped, deleted int, savedBytes int64) {
	if d != nil {
		d.compressed.Add(float64(compressed))
		d.skipped.Add(float64(skipped))
		d.deleted.Add(float64(deleted))
		d.saved.Add(float64(max(savedBytes, 0)))
	}
}
