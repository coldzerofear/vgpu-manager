/*
Copyright 2024-2026 coldzerofear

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
	"io/fs"
	"math"
	"os"
	"syscall"
	"time"
	"unsafe"

	"golang.org/x/sys/unix"
)

// MmapFile owns a mapping. Coordinate uses of Data and FileInfo with Close.
// Use a typed mapping or externally synchronize the mapping's lifetime.
type MmapFile struct {
	Path     string
	Data     []byte
	FileInfo fs.FileInfo
	Inode    uint64
	DevID    uint64
}

func getPathInodeKey(path string) (dev uint64, inode uint64, err error) {
	var stat syscall.Stat_t
	if err = syscall.Stat(path, &stat); err != nil {
		return 0, 0, err
	}
	return stat.Dev, stat.Ino, nil
}

// MmapOption Used for customizing mmap behavior
type MmapOption struct {
	Prot  int // syscall.PROT_READ, PROT_WRITE, PROT_EXEC
	Flags int // syscall.MAP_SHARED, MAP_PRIVATE, MAP_ANONYMOUS
}

var DefaultReadOnlyMmap = MmapOption{
	Prot:  syscall.PROT_READ,
	Flags: syscall.MAP_SHARED,
}

var DefaultReadWriteMmap = MmapOption{
	Prot:  syscall.PROT_READ | syscall.PROT_WRITE,
	Flags: syscall.MAP_SHARED,
}

func OpenMmap(path string, opt MmapOption) (*MmapFile, error) {
	t, err := pinRecordTarget(path)
	if err != nil {
		return nil, err
	}
	defer t.close()

	deadline := time.Now().Add(RecordLockTimeout)
	for !t.guard.mutex.TryLock() {
		if err := waitRecordLock(context.Background(), deadline); err != nil {
			return nil, fmt.Errorf("open mapping %q: %w", path, err)
		}
	}
	defer t.guard.mutex.Unlock()
	f, err := t.open(mmapOpenFlags(opt))
	if err != nil {
		return nil, err
	}
	defer func() { _ = f.Close() }()
	return mmapRecordFile(path, f, t.inode, opt)
}

// OpenMmapWithRecordLock opens an existing file, maps it, and runs validate
// while holding a shared record lock. The mapping uses a different open file
// description, so its lifetime cannot pin the lock. validate may be nil.
func OpenMmapWithRecordLock(ctx context.Context, path string, opt MmapOption, timeout time.Duration, region RecordRange, validate func(*MmapFile) error) (m *MmapFile, err error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	fl, err := region.flock(unix.F_RDLCK)
	if err != nil {
		return nil, err
	}
	t, err := pinRecordTarget(path)
	if err != nil {
		return nil, err
	}
	_, unlock, err := t.openLocked(ctx, timeout, os.O_RDONLY, fl)
	if err != nil {
		t.close()
		return nil, fmt.Errorf("lock mapping %q: %w", path, err)
	}
	var mapping *MmapFile
	completed := false
	defer func() {
		if unlockErr := unlock(); unlockErr != nil {
			err = errors.Join(err, unlockErr)
		}
		if mapping != nil && (!completed || err != nil) {
			err = errors.Join(err, mapping.Close())
			m = nil
		}
	}()
	t.mappingFile, err = t.open(mmapOpenFlags(opt))
	if err != nil {
		return nil, err
	}
	mapping, err = mmapRecordFile(path, t.mappingFile, t.inode, opt)
	if err == nil && validate != nil {
		err = validate(mapping)
	}
	completed = true
	return mapping, err
}

func mmapOpenFlags(opt MmapOption) int {
	if opt.Prot&syscall.PROT_WRITE != 0 && opt.Flags&syscall.MAP_PRIVATE == 0 {
		return os.O_RDWR
	}
	return os.O_RDONLY
}

func mmapRecordFile(path string, f *os.File, inode recordInode, opt MmapOption) (*MmapFile, error) {
	fi, err := f.Stat()
	if err != nil {
		return nil, fmt.Errorf("FStat %q failed: %w", path, err)
	}
	size := fi.Size()
	if size == 0 {
		return nil, fmt.Errorf("FileSize of %q is 0", path)
	}
	if size > math.MaxInt {
		return nil, fmt.Errorf("file %q too large for mmap: %d bytes", path, size)
	}
	data, err := syscall.Mmap(int(f.Fd()), 0, int(size), opt.Prot, opt.Flags)
	if err != nil {
		return nil, fmt.Errorf("MmapFile %q failed: %w", path, err)
	}
	return &MmapFile{Path: path, Data: data, FileInfo: fi, Inode: inode.ino, DevID: inode.dev}, nil
}

func (mf *MmapFile) NeedsReload() (reload bool, err error) {
	dev, inode, err := getPathInodeKey(mf.Path)
	if err != nil {
		return false, err
	}
	return dev != mf.DevID || inode != mf.Inode, nil
}

// LockRecord locks one byte on a fresh fd and verifies that it protects the
// mapped inode. A zero timeout makes a single attempt without waiting.
func (mf *MmapFile) LockRecord(ctx context.Context, timeout time.Duration, lockType int16, offset int64) (func() error, error) {
	return mf.LockRecordRange(ctx, timeout, lockType, RecordRange{Offset: offset, Length: 1})
}

// LockRecordRange is LockRecord for a byte range, including whole-file locks.
func (mf *MmapFile) LockRecordRange(ctx context.Context, timeout time.Duration, lockType int16, region RecordRange) (func() error, error) {
	if err := ctx.Err(); err != nil {
		return NilUnlock, err
	}
	fl, err := region.flock(lockType)
	if err != nil {
		return NilUnlock, err
	}
	t, err := pinRecordTarget(mf.Path)
	if err != nil {
		return NilUnlock, err
	}
	if t.inode.dev != mf.DevID || t.inode.ino != mf.Inode {
		t.close()
		return NilUnlock, fmt.Errorf("mapped file %q was replaced: %w", mf.Path, syscall.ESTALE)
	}
	_, unlock, err := t.openLocked(ctx, timeout, recordOpenFlags(lockType), fl)
	if err != nil {
		t.close()
		return NilUnlock, fmt.Errorf("lock %q at offset %d: %w", mf.Path, region.Offset, err)
	}
	return unlock, nil
}

func (mf *MmapFile) Sync() error {
	if len(mf.Data) == 0 {
		return nil
	}
	_, _, errno := syscall.Syscall(
		syscall.SYS_MSYNC,
		uintptr(unsafe.Pointer(&mf.Data[0])),
		uintptr(len(mf.Data)),
		uintptr(syscall.MS_SYNC),
	)
	if errno != 0 {
		return errno
	}
	return nil
}

func (mf *MmapFile) Close() error {
	if mf.Data == nil {
		return nil
	}
	if err := syscall.Munmap(mf.Data); err != nil {
		return err
	}
	mf.Data = nil
	mf.FileInfo = nil
	return nil
}
