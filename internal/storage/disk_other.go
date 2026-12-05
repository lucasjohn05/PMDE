//go:build !unix

package storage

import "errors"

// DiskUsage is not implemented off Unix (PMDE runs on Linux; this lets
// it build and test elsewhere). Callers treat the error as "unknown".
func DiskUsage(path string) (size, free uint64, err error) {
	return 0, 0, errors.ErrUnsupported
}
