//go:build unix

package storage

import "syscall"

// DiskUsage returns the size of the filesystem holding path and the
// space an unprivileged process can still write there (statfs: blocks
// times fragment size; available blocks exclude any root reserve).
func DiskUsage(path string) (size, free uint64, err error) {
	var st syscall.Statfs_t
	if err := syscall.Statfs(path, &st); err != nil {
		return 0, 0, err
	}
	bs := uint64(st.Bsize)
	return st.Blocks * bs, st.Bavail * bs, nil
}
