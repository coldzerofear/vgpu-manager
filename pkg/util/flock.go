/*
Copyright 2026 coldzerofear

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    https://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
*/

package util

import (
	"context"
	"errors"
	"fmt"
	"os"
	"strconv"
	"sync"
	"time"

	"golang.org/x/sys/unix"
)

// RecordLockTimeout caps the default wait for a shared-file record lock.
const RecordLockTimeout = 100 * time.Millisecond

var (
	ErrRecordLockTimeout = errors.New("record lock timed out")
	NilUnlock            = func() error { return nil }
	recordFcntl          = unix.FcntlFlock
)

type recordInode struct{ dev, ino uint64 }

type recordGuard struct {
	mutex sync.Mutex
	refs  int
	// Once selected, keep the lock family fixed while any fd uses this guard.
	command int
}

var recordGuards = struct {
	sync.Mutex
	files map[recordInode]*recordGuard
}{files: make(map[recordInode]*recordGuard)}

func pinGuard(inode recordInode) *recordGuard {
	recordGuards.Lock()
	defer recordGuards.Unlock()
	guard := recordGuards.files[inode]
	if guard == nil {
		guard = &recordGuard{}
		recordGuards.files[inode] = guard
	}
	guard.refs++
	return guard
}

func unpinGuard(inode recordInode, guard *recordGuard) {
	recordGuards.Lock()
	defer recordGuards.Unlock()
	guard.refs--
	if guard.refs == 0 {
		delete(recordGuards.files, inode)
	}
}

type recordTarget struct {
	fd    int
	inode recordInode
	guard *recordGuard
}

// An O_PATH fd pins the inode while we wait for the local POSIX guard.
// Linux does not remove POSIX locks when closing an O_PATH fd.
func pinRecordTarget(path string) (*recordTarget, error) {
	fd, err := unix.Open(path, unix.O_PATH|unix.O_CLOEXEC, 0)
	if err != nil {
		return nil, &os.PathError{Op: "open", Path: path, Err: err}
	}
	var st unix.Stat_t
	if err := unix.Fstat(fd, &st); err != nil {
		_ = unix.Close(fd)
		return nil, fmt.Errorf("identify %q: %w", path, err)
	}
	if st.Mode&unix.S_IFMT != unix.S_IFREG {
		_ = unix.Close(fd)
		return nil, fmt.Errorf("record file %q is not a regular file: %w", path, unix.EINVAL)
	}
	inode := recordInode{uint64(st.Dev), st.Ino}
	return &recordTarget{fd, inode, pinGuard(inode)}, nil
}

func (t *recordTarget) close() {
	_ = unix.Close(t.fd)
	unpinGuard(t.inode, t.guard)
}

// A fresh descriptor opened through the pin cannot be redirected to a new
// inode if the original path is replaced. Open and close it under the guard.
func (t *recordTarget) open(flags int) (*os.File, error) {
	return os.OpenFile("/proc/self/fd/"+strconv.Itoa(t.fd), flags, 0)
}

func waitRecordLock(ctx context.Context, deadline time.Time) error {
	remaining := time.Until(deadline)
	if remaining <= 0 {
		return ErrRecordLockTimeout
	}
	timer := time.NewTimer(min(remaining, time.Millisecond))
	defer timer.Stop()
	select {
	case <-ctx.Done():
		return ctx.Err()
	case <-timer.C:
	}
	if !time.Now().Before(deadline) {
		return ErrRecordLockTimeout
	}
	return nil
}

func (t *recordTarget) openLocked(ctx context.Context, timeout time.Duration, flags int, fl unix.Flock_t) (*os.File, func() error, error) {
	deadline := time.Now().Add(timeout)
	for {
		if err := ctx.Err(); err != nil {
			return nil, NilUnlock, err
		}
		if t.guard.mutex.TryLock() {
			file, err := t.open(flags)
			if err != nil {
				t.guard.mutex.Unlock()
				return nil, NilUnlock, err
			}
			cmd := t.guard.command
			if cmd == 0 {
				cmd = unix.F_OFD_SETLK
			}
			err = recordFcntl(file.Fd(), cmd, &fl)
			if t.guard.command == 0 && err == unix.EINVAL {
				cmd = unix.F_SETLK
				t.guard.command = cmd
				err = recordFcntl(file.Fd(), cmd, &fl)
			}
			if err == nil || err == unix.EACCES || err == unix.EAGAIN {
				t.guard.command = cmd
			}
			if err == nil {
				return file, t.unlocker(file, cmd, fl), nil
			}
			// Close before dropping the guard. No regular fd is left open
			// while waiting or returning a timeout behind a POSIX holder.
			closeErr := file.Close()
			t.guard.mutex.Unlock()
			if closeErr != nil || (err != unix.EACCES && err != unix.EAGAIN && err != unix.EINTR) {
				return nil, NilUnlock, errors.Join(err, closeErr)
			}
		}
		if err := waitRecordLock(ctx, deadline); err != nil {
			return nil, NilUnlock, err
		}
	}
}

func (t *recordTarget) unlocker(file *os.File, cmd int, fl unix.Flock_t) func() error {
	// Both lock families can conflict across processes, but only POSIX needs
	// the inode guard held across the caller's critical section.
	guarded := cmd == unix.F_SETLK
	if !guarded {
		t.guard.mutex.Unlock()
	}
	fl.Type = unix.F_UNLCK
	var once sync.Once
	var err error
	return func() error {
		once.Do(func() {
			for {
				err = recordFcntl(file.Fd(), cmd, &fl)
				if err != unix.EINTR {
					break
				}
			}
			if !guarded {
				t.guard.mutex.Lock()
			}
			err = errors.Join(err, file.Close())
			t.guard.mutex.Unlock()
			t.close()
		})
		return err
	}
}

func createRecordFile(path string, perm os.FileMode) error {
	// An exclusive create has no existing tracked inode. Keep other callers
	// from attaching a guard until the creation fd has been closed.
	recordGuards.Lock()
	defer recordGuards.Unlock()
	file, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_EXCL, perm)
	if err != nil {
		return err
	}
	return file.Close()
}

// WriteLockedRecordFile opens or creates a shared file and runs write under a
// whole-file lock. A caller can size the file after the lock has been acquired.
func WriteLockedRecordFile(path string, perm os.FileMode, write func(*os.File) error) (err error) {
	t, err := pinRecordTarget(path)
	if os.IsNotExist(err) {
		if createErr := createRecordFile(path, perm); createErr != nil && !os.IsExist(createErr) {
			return createErr
		}
		t, err = pinRecordTarget(path)
	}
	if err != nil {
		return err
	}
	f, unlock, err := t.openLocked(context.Background(), RecordLockTimeout, os.O_RDWR,
		unix.Flock_t{Type: unix.F_WRLCK, Whence: unix.SEEK_SET})
	if err != nil {
		t.close()
		return fmt.Errorf("lock %q for initialization: %w", path, err)
	}
	defer func() { err = errors.Join(err, unlock()) }()
	return write(f)
}
