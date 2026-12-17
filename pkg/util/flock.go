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
	"math"
	"os"
	"path/filepath"
	"strconv"
	"sync"
	"time"

	"golang.org/x/sys/unix"
)

// RecordLockTimeout caps the default wait for a shared-file record lock.
const RecordLockTimeout = 100 * time.Millisecond

var (
	ErrRecordLockTimeout = errors.New("record lock timed out")
	// ErrFlockTimeout reports contention past the caller's BSD flock budget.
	ErrFlockTimeout = errors.New("flock timed out")
	NilUnlock       = func() error { return nil }
	recordFcntl     = unix.FcntlFlock
)

// RecordRange is a byte range relative to the start of a file. A zero length
// extends the lock through EOF, including bytes added later.
type RecordRange struct {
	Offset int64
	Length int64
}

func (r RecordRange) flock(lockType int16) (unix.Flock_t, error) {
	if r.Offset < 0 || r.Length < 0 || (r.Length > 0 && r.Length-1 > math.MaxInt64-r.Offset) {
		return unix.Flock_t{}, fmt.Errorf("invalid record range %+v: %w", r, unix.EINVAL)
	}
	if lockType != unix.F_RDLCK && lockType != unix.F_WRLCK {
		return unix.Flock_t{}, fmt.Errorf("invalid record lock type %d: %w", lockType, unix.EINVAL)
	}
	return unix.Flock_t{Type: lockType, Whence: unix.SEEK_SET, Start: r.Offset, Len: r.Length}, nil
}

func recordOpenFlags(lockType int16) int {
	if lockType == unix.F_WRLCK {
		return os.O_RDWR
	}
	return os.O_RDONLY
}

// FcntlRecordLock sets or releases a one-byte OFD lock on a caller-owned fd.
// With wait set, acquisition uses the kernel's blocking operation. The caller
// owns the fd and must explicitly unlock before closing it if it backed a mmap.
// On systems without OFD support it returns EOPNOTSUPP. An fd-only interface
// cannot protect a POSIX lock from unrelated closes in this process.
//
// Deprecated: use WithRecordLock for a bounded wait and safe POSIX fallback.
func FcntlRecordLock(fd uintptr, lockType int16, wait bool, offset int64) error {
	acquireType := lockType
	if lockType == unix.F_UNLCK {
		acquireType = unix.F_RDLCK
	}
	fl, err := (RecordRange{Offset: offset, Length: 1}).flock(acquireType)
	if err != nil {
		return err
	}
	fl.Type = lockType
	cmd := unix.F_OFD_SETLK
	if wait && lockType != unix.F_UNLCK {
		cmd = unix.F_OFD_SETLKW
	}
	for {
		err = recordFcntl(fd, cmd, &fl)
		if err == unix.EINVAL {
			return errors.Join(unix.EOPNOTSUPP, err)
		}
		if err != unix.EINTR {
			return err
		}
	}
}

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
	// A separately opened mapping fd stays open until after F_UNLCK.
	mappingFile *os.File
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
	return &recordTarget{fd: fd, inode: inode, guard: pinGuard(inode)}, nil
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
	return waitFileLock(ctx, deadline, ErrRecordLockTimeout)
}

func waitFileLock(ctx context.Context, deadline time.Time, timeoutErr error) error {
	remaining := time.Until(deadline)
	if remaining <= 0 {
		return timeoutErr
	}
	timer := time.NewTimer(min(remaining, time.Millisecond))
	defer timer.Stop()
	select {
	case <-ctx.Done():
		return ctx.Err()
	case <-timer.C:
	}
	if !time.Now().Before(deadline) {
		return timeoutErr
	}
	return nil
}

// LockFlock acquires a BSD shared or exclusive flock on a caller-owned fd.
// This is the protocol used by pids.config. A nonpositive timeout tries once.
// The caller must own the fd until release. Closing a duplicate fd does not
// release this lock while another reference to its open description survives.
func LockFlock(ctx context.Context, fd int, lockType int, timeout time.Duration) (func() error, error) {
	if lockType != unix.LOCK_SH && lockType != unix.LOCK_EX {
		return NilUnlock, fmt.Errorf("invalid flock type %d: %w", lockType, unix.EINVAL)
	}
	deadline := time.Now().Add(timeout)
	for {
		if err := ctx.Err(); err != nil {
			return NilUnlock, err
		}
		err := unix.Flock(fd, lockType|unix.LOCK_NB)
		if err == nil {
			return sync.OnceValue(func() error {
				for {
					if err := unix.Flock(fd, unix.LOCK_UN); err != unix.EINTR {
						return err
					}
				}
			}), nil
		}
		if err != unix.EWOULDBLOCK && err != unix.EINTR {
			return NilUnlock, err
		}
		if waitErr := waitFileLock(ctx, deadline, ErrFlockTimeout); waitErr != nil {
			return NilUnlock, errors.Join(waitErr, err)
		}
	}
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
			// Keep the next Go holder behind this mutex until F_UNLCK
			// and close finish, so mapped accesses also synchronize in Go.
			if !guarded {
				t.guard.mutex.Lock()
			}
			for {
				err = recordFcntl(file.Fd(), cmd, &fl)
				if err != unix.EINTR {
					break
				}
			}
			err = errors.Join(err, file.Close())
			if t.mappingFile != nil {
				err = errors.Join(err, t.mappingFile.Close())
			}
			t.guard.mutex.Unlock()
			t.close()
		})
		return err
	}
}

func createRecordFile(path string, perm os.FileMode, exactMode bool) error {
	// An exclusive create has no existing tracked inode. Keep other callers
	// from attaching a guard until the creation fd has been closed.
	recordGuards.Lock()
	defer recordGuards.Unlock()
	file, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_EXCL, perm)
	if err != nil {
		return err
	}
	if exactMode {
		err = file.Chmod(perm)
	}
	return errors.Join(err, file.Close())
}

// WriteLockedRecordFile opens or creates a shared file and runs write under a
// whole-file lock. A caller can size the file after the lock has been acquired.
func WriteLockedRecordFile(path string, perm os.FileMode, write func(*os.File) error) error {
	return WriteLockedRecordFileContext(context.Background(), path, perm, RecordLockTimeout, RecordRange{}, write)
}

// WriteLockedRecordFileContext opens or creates path without truncating it,
// then runs write under an exclusive record lock for the requested range.
// The callback borrows the fd under the same rules as WithRecordLock.
func WriteLockedRecordFileContext(ctx context.Context, path string, perm os.FileMode, timeout time.Duration, region RecordRange, write func(*os.File) error) error {
	return withRecordLock(ctx, path, timeout, unix.F_WRLCK, region, &perm, false, write)
}

// WithRecordLock runs fn using a borrowed fd to an existing regular file.
// The fd is valid only within fn and must not be closed, duplicated, or passed
// to a child. In POSIX mode all regular opens and closes of the inode in this
// process must participate in the same guard. Do not reopen that inode inside
// fn. A nonpositive timeout tries once. Cancellation bounds acquisition only.
func WithRecordLock(ctx context.Context, path string, timeout time.Duration, lockType int16, region RecordRange, fn func(*os.File) error) error {
	return withRecordLock(ctx, path, timeout, lockType, region, nil, false, fn)
}

// WithGPUDeviceLock takes the C library's whole-file allocation lock for a
// physical GPU in an existing container or session lock directory. Acquire it
// before any per-device config, watcher or ledger lock. When taking several
// device locks, acquire them in increasing host index order.
func WithGPUDeviceLock(ctx context.Context, lockDir string, hostIndex int, timeout time.Duration, fn func() error) error {
	if lockDir == "" || hostIndex < 0 || hostIndex >= MaxDeviceCount || fn == nil {
		return fmt.Errorf("invalid GPU allocation lock request for device %d: %w", hostIndex, unix.EINVAL)
	}
	path := filepath.Join(lockDir, fmt.Sprintf("vgpu_%d.lock", hostIndex))
	// Match VGPU_SHARED_FILE_MODE so a newly created file works across the
	// UIDs sharing this directory even when this process has a strict umask.
	perm := os.FileMode(0666)
	return withRecordLock(ctx, path, timeout, unix.F_WRLCK, RecordRange{}, &perm, true, func(*os.File) error { return fn() })
}

func withRecordLock(ctx context.Context, path string, timeout time.Duration, lockType int16, region RecordRange, perm *os.FileMode, exactMode bool, fn func(*os.File) error) (err error) {
	if err := ctx.Err(); err != nil {
		return err
	}
	fl, err := region.flock(lockType)
	if err != nil {
		return err
	}
	if fn == nil {
		return fmt.Errorf("missing record lock callback: %w", unix.EINVAL)
	}
	t, err := pinRecordTarget(path)
	if os.IsNotExist(err) && perm != nil {
		if createErr := createRecordFile(path, *perm, exactMode); createErr != nil && !errors.Is(createErr, os.ErrExist) {
			return createErr
		}
		t, err = pinRecordTarget(path)
	}
	if err != nil {
		return err
	}
	f, unlock, err := t.openLocked(ctx, timeout, recordOpenFlags(lockType), fl)
	if err != nil {
		t.close()
		return fmt.Errorf("lock %q at offset %d: %w", path, region.Offset, err)
	}
	defer func() { err = errors.Join(err, unlock()) }()
	return fn(f)
}
