//go:build linux

package main

import (
	"syscall"
	"unsafe"
)

func monotonicMS() uint64 {
	var ts struct {
		Sec  int64
		Nsec int64
	}
	// CLOCK_MONOTONIC = 1 on Linux arm64
	_, _, _ = syscall.Syscall(syscall.SYS_CLOCK_GETTIME, 1, uintptr(unsafe.Pointer(&ts)), 0)
	return uint64(ts.Sec)*1000 + uint64(ts.Nsec)/1000000
}
