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
	"fmt"
	"io/fs"
	"math"
	"os"
	"syscall"
	"time"
	"unsafe"

	"golang.org/x/sys/unix"
)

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
	flags := os.O_RDONLY
	if opt.Prot&syscall.PROT_WRITE != 0 {
		flags = os.O_RDWR
	}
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
	f, err := t.open(flags)
	if err != nil {
		return nil, err
	}
	defer f.Close()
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
	return &MmapFile{Path: path, Data: data, FileInfo: fi, Inode: t.inode.ino, DevID: t.inode.dev}, nil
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
	if err := ctx.Err(); err != nil {
		return NilUnlock, err
	}
	flags := os.O_RDONLY
	if lockType == syscall.F_WRLCK {
		flags = os.O_RDWR
	}
	t, err := pinRecordTarget(mf.Path)
	if err != nil {
		return NilUnlock, err
	}
	if t.inode.dev != mf.DevID || t.inode.ino != mf.Inode {
		t.close()
		return NilUnlock, fmt.Errorf("mapped file %q was replaced: %w", mf.Path, syscall.ESTALE)
	}
	_, unlock, err := t.openLocked(ctx, timeout, flags, unix.Flock_t{Type: lockType, Whence: unix.SEEK_SET, Start: offset, Len: 1})
	if err != nil {
		t.close()
		return NilUnlock, fmt.Errorf("lock %q at offset %d: %w", mf.Path, offset, err)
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
