//go:build !linux

package main

import "time"

var monoStart = time.Now()

func monotonicMS() uint64 {
	return uint64(time.Since(monoStart).Milliseconds())
}
