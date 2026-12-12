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
	deviceUtil *DeviceUtilT
	mmapFile   *util.MmapFile
}

// GetDeviceUtil Lock access should be added during use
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
	if deviceIndex < 0 || deviceIndex >= util.MaxDeviceCount {
		return util.NilUnlock, fmt.Errorf("device index %d out of range [0, %d)", deviceIndex, util.MaxDeviceCount)
	}
	d.mutex.RLock()
	if d.closed {
		d.mutex.RUnlock()
		return util.NilUnlock, os.ErrClosed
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
	return d.lock(context.Background(), deviceIndex, syscall.F_RDLCK)
}

func (d *MmapDeviceUtil) WLock(deviceIndex int) (func() error, error) {
	return d.WLockContext(context.Background(), deviceIndex)
}

func (d *MmapDeviceUtil) WLockContext(ctx context.Context, deviceIndex int) (func() error, error) {
	return d.lock(ctx, deviceIndex, syscall.F_WRLCK)
}

func (d *MmapDeviceUtil) Sync() error {
	d.mutex.RLock()
	defer d.mutex.RUnlock()
	return d.mmapFile.Sync()
}

func (d *MmapDeviceUtil) Close() error {
	d.mutex.Lock()
	defer d.mutex.Unlock()
	d.closed = true
	return d.mmapFile.Close()
}

func NewMmapDeviceUtil(filePath string) (*MmapDeviceUtil, error) {
	mmapFile, err := util.OpenMmap(filePath, util.DefaultReadWriteMmap)
	if err != nil {
		return nil, err
	}
	dataSize := int64(unsafe.Sizeof(DeviceUtilT{}))
	if mmapFile.FileInfo.Size() != dataSize {
		klog.Errorf("File size mismatch, expected: %d, actual: %d", dataSize, mmapFile.FileInfo.Size())
		_ = mmapFile.Close()
		return nil, fmt.Errorf("file size mismatch")
	}
	deviceUtil := (*DeviceUtilT)(unsafe.Pointer(&mmapFile.Data[0]))
	return &MmapDeviceUtil{
		deviceUtil: deviceUtil,
		mmapFile:   mmapFile,
	}, nil
}

func CreateDeviceUtilFile(filePath string) error {
	return util.WriteLockedRecordFile(filePath, 0666, func(f *os.File) error {
		dataSize := int64(unsafe.Sizeof(DeviceUtilT{}))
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
	dirPath := filepath.Dir(filePath)
	_ = os.MkdirAll(dirPath, 0755)
	fileInfo, err := os.Stat(filePath)
	if err != nil {
		if !os.IsNotExist(err) {
			return err
		}
		if err = CreateDeviceUtilFile(filePath); err != nil {
			return err
		}
		fileInfo, err = os.Stat(filePath)
		if err != nil {
			return err
		}
	}
	dataSize := int64(unsafe.Sizeof(DeviceUtilT{}))

	if fileInfo.Size() == dataSize {
		klog.Infof("File %s already exists with correct size", filePath)
		return nil
	}

	klog.Warningf("File %s exists but size mismatch (%d != %d), deleting",
		filePath, fileInfo.Size(), dataSize)
	if err = os.Remove(filePath); err != nil {
		klog.ErrorS(err, "Failed to remove old device util file", "filepath", filePath)
		return err
	}
	return CreateDeviceUtilFile(filePath)
}
