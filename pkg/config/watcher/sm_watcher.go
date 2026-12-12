/*
Copyright 2025-2026 coldzerofear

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

package watcher

import (
	"context"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"syscall"
	"time"
	"unsafe"

	"github.com/NVIDIA/go-nvml/pkg/nvml"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"k8s.io/klog/v2"
)

// MaxPids / MaxDeviceCount must stay identical to the writer/reader C side
// (library MAX_PIDS / MAX_DEVICE_COUNT). They are the shared-memory ABI and are
// asserted against the struct layout in sm_watcher_test.go.
const (
	MaxPids        = util.MaxDevicePids
	MaxDeviceCount = util.MaxDeviceCount
)

// DeviceProcessT mirrors C device_process_t. Field order, types and padding
// must match the writer/reader on the C side byte-for-byte.
type DeviceProcessT struct {
	ProcessUtilSamples     [MaxPids]nvml.ProcessUtilizationSample
	ProcessUtilSamplesSize uint32
	LastSeenTimeStamp      uint64
	ComputeProcesses       [MaxPids]nvml.ProcessInfo
	ComputeProcessesSize   uint32
	GraphicsProcesses      [MaxPids]nvml.ProcessInfo
	GraphicsProcessesSize  uint32
	LockByte               uint8
}

// DeviceUtilT mirrors C device_util_t.
type DeviceUtilT struct {
	Devices [MaxDeviceCount]DeviceProcessT
}

type MmapDeviceUtil struct {
	mutex      sync.RWMutex
	closed     bool
	readOnly   bool
	deviceUtil *DeviceUtilT
	mmapFile   *util.MmapFile
}

// GetDeviceUtil returns a borrowed slot. Hold its RLock or WLock until done
// with the pointer. Use SnapshotDeviceUtil for a copy that outlives the lock.
func (d *MmapDeviceUtil) GetDeviceUtil(deviceIndex int) (*DeviceProcessT, error) {
	if deviceIndex >= util.MaxDeviceCount || deviceIndex < 0 {
		return nil, fmt.Errorf("device index %d out of range [0, %v)", deviceIndex, util.MaxDeviceCount)
	}
	return &d.deviceUtil.Devices[deviceIndex], nil
}

// getDeviceLockOffset mirrors the writer side (library/src/lock.c
// GET_DEVICE_LOCK_OFFSET): offsetof(device_util_t, devices[deviceIndex].lock_byte).
// unsafe.Offsetof only yields the field offset within a single DeviceProcessT
// (the array index is a compile-time constant and is ignored), so the per-device
// stride must be added explicitly.
func getDeviceLockOffset(deviceIndex int) int64 {
	deviceSize := int64(unsafe.Sizeof(DeviceProcessT{}))
	lockByteOffset := int64(unsafe.Offsetof(DeviceProcessT{}.LockByte))
	return int64(deviceIndex)*deviceSize + lockByteOffset
}

// Keep one unavailable device from consuming the batch's sampling interval.
const watcherLockTimeout = 10 * time.Millisecond

func (d *MmapDeviceUtil) lock(ctx context.Context, deviceIndex int, lockType int16) (func() error, error) {
	if err := ctx.Err(); err != nil {
		return util.NilUnlock, err
	}
	if deviceIndex < 0 || deviceIndex >= util.MaxDeviceCount {
		return util.NilUnlock, fmt.Errorf("device index %d out of range [0, %d)", deviceIndex, util.MaxDeviceCount)
	}
	if !d.mutex.TryRLock() {
		return util.NilUnlock, util.ErrRecordLockTimeout
	}
	if d.closed {
		d.mutex.RUnlock()
		return util.NilUnlock, os.ErrClosed
	}
	if lockType == syscall.F_WRLCK && d.readOnly {
		d.mutex.RUnlock()
		return util.NilUnlock, os.ErrPermission
	}
	unlock, err := d.mmapFile.LockRecord(ctx, watcherLockTimeout, lockType, getDeviceLockOffset(deviceIndex))
	if err != nil {
		d.mutex.RUnlock()
		return util.NilUnlock, err
	}
	var once sync.Once
	var unlockErr error
	return func() error {
		once.Do(func() {
			unlockErr = unlock()
			d.mutex.RUnlock()
		})
		return unlockErr
	}, nil
}

func (d *MmapDeviceUtil) RLock(deviceIndex int) (func() error, error) {
	return d.RLockContext(context.Background(), deviceIndex)
}

// RLockContext acquires the C library's shared watcher lock for one card.
func (d *MmapDeviceUtil) RLockContext(ctx context.Context, deviceIndex int) (func() error, error) {
	return d.lock(ctx, deviceIndex, syscall.F_RDLCK)
}

func (d *MmapDeviceUtil) WLock(deviceIndex int) (func() error, error) {
	return d.WLockContext(context.Background(), deviceIndex)
}

func (d *MmapDeviceUtil) WLockContext(ctx context.Context, deviceIndex int) (func() error, error) {
	return d.lock(ctx, deviceIndex, syscall.F_WRLCK)
}

// SnapshotDeviceUtil returns a detached copy of one card's watcher data.
func (d *MmapDeviceUtil) SnapshotDeviceUtil(ctx context.Context, deviceIndex int) (snapshot DeviceProcessT, err error) {
	unlock, err := d.RLockContext(ctx, deviceIndex)
	if err != nil {
		return snapshot, err
	}
	defer func() { err = errors.Join(err, unlock()) }()
	return d.deviceUtil.Devices[deviceIndex], nil
}

func (d *MmapDeviceUtil) Sync() error {
	d.mutex.RLock()
	defer d.mutex.RUnlock()
	if d.closed {
		return os.ErrClosed
	}
	return d.mmapFile.Sync()
}

func (d *MmapDeviceUtil) Close() error {
	d.mutex.Lock()
	defer d.mutex.Unlock()
	d.closed = true
	return d.mmapFile.Close()
}

func NewMmapDeviceUtil(filePath string) (*MmapDeviceUtil, error) {
	return newMmapDeviceUtil(filePath, false)
}

// NewMmapDeviceUtilReadOnly opens a watcher mapping for monitoring.
func NewMmapDeviceUtilReadOnly(filePath string) (*MmapDeviceUtil, error) {
	return newMmapDeviceUtil(filePath, true)
}

func newMmapDeviceUtil(filePath string, readOnly bool) (*MmapDeviceUtil, error) {
	opt := util.DefaultReadWriteMmap
	if readOnly {
		opt = util.DefaultReadOnlyMmap
	}
	// Sizing or repairing the watcher takes a whole-file lock. Byte zero
	// excludes that operation without contending with live device slots.
	mmapFile, err := util.OpenMmapWithRecordLock(context.Background(), filePath, opt, util.RecordLockTimeout,
		util.RecordRange{Length: 1}, func(mmapFile *util.MmapFile) error {
			if size := mmapFile.FileInfo.Size(); size != int64(unsafe.Sizeof(DeviceUtilT{})) {
				return fmt.Errorf("watcher file size mismatch: got %d, want %d", size, unsafe.Sizeof(DeviceUtilT{}))
			}
			return nil
		})
	if err != nil {
		return nil, err
	}
	deviceUtil := (*DeviceUtilT)(unsafe.Pointer(&mmapFile.Data[0]))
	return &MmapDeviceUtil{
		deviceUtil: deviceUtil,
		mmapFile:   mmapFile,
		readOnly:   readOnly,
	}, nil
}

func CreateDeviceUtilFile(filePath string) error {
	return util.WriteLockedRecordFile(filePath, 0666, func(f *os.File) error {
		dataSize := int64(unsafe.Sizeof(DeviceUtilT{}))
		info, err := f.Stat()
		if err != nil {
			return err
		}
		if info.Size() == dataSize {
			return nil
		}
		if info.Size() != 0 {
			// Readers may still map this inode. Reset obsolete data without
			// replacing the inode or temporarily truncating it to zero.
			if _, err := f.WriteAt(make([]byte, int(min(info.Size(), dataSize))), 0); err != nil {
				return fmt.Errorf("reset device util file: %w", err)
			}
		}
		if err := f.Truncate(dataSize); err != nil {
			return fmt.Errorf("size device util file: %w", err)
		}
		if err := f.Sync(); err != nil {
			klog.Warningf("Failed to sync file: %s, error: %v", filePath, err)
		}
		return nil
	})
}

func PrepareDeviceUtilFile(filePath string) error {
	if err := os.MkdirAll(filepath.Dir(filePath), 0755); err != nil {
		return err
	}
	info, err := os.Stat(filePath)
	if err == nil && info.Size() == int64(unsafe.Sizeof(DeviceUtilT{})) {
		return nil
	}
	if err != nil && !os.IsNotExist(err) {
		return err
	}
	return CreateDeviceUtilFile(filePath)
}
