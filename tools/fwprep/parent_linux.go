// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"errors"
	"os"
	"runtime"
	"strconv"

	"golang.org/x/sys/unix"
)

// endWithParent ties `fwprep dmg` to the ikernel process that runs it: SIGKILL when that
// thread ends (the guest powered off or the asking program killed), so no extraction goes on
// with nobody left to publish or remove its volume. FWPREP_PARENT is the pid ikernel gave:
// a parent that ended before the signal was asked for is seen here. Firmware installs, run
// by the app, are not tied to anything.
func endWithParent() error {
	// The thread that asks keeps the request: this goroutine's, kept for good.
	runtime.LockOSThread()
	if err := unix.Prctl(unix.PR_SET_PDEATHSIG, uintptr(unix.SIGKILL), 0, 0, 0); err != nil {
		return err
	}
	if want := os.Getenv("FWPREP_PARENT"); want != "" && strconv.Itoa(os.Getppid()) != want {
		return errors.New("the kernel that asked for the disk image has ended")
	}
	return nil
}

// lowerPriority drops CPU priority so Horizon OS / Android compositors stay responsive.
func lowerPriority() {
	_ = unix.Setpriority(unix.PRIO_PROCESS, 0, 19)
}

// dropFileCache hints the kernel to evict a file's pages from page cache.
func dropFileCache(fd int) {
	_ = unix.Fadvise(fd, 0, 0, unix.FADV_DONTNEED)
}
