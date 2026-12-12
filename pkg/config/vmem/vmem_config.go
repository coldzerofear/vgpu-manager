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

package vmem

import (
	"context"
	"errors"
	"fmt"
	"os"
	"sync"
	"syscall"
	"time"
	"unsafe"

	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"k8s.io/klog/v2"
)

type ProcessUsedT struct {
	Pid  int32
	Used uint64
}

type DeviceVMemUsedT struct {
	Processes     [util.MaxDevicePids]ProcessUsedT
	ProcessesSize uint32
	LockByte      uint8
}

// Frozen header of the vmem_node region. Must match library/include/hook.h
// byte for byte: VMEM_NODE_MAGIC / VMEM_NODE_LAYOUT_VERSION, and the file size
// the library ftruncates to.
const (
	VMemNodeMagic         uint32 = 0x564D4E44 // "VMND"
	VMemNodeLayoutVersion uint32 = 1
	VMemNodeFileSize      int64  = 320 * 1024
)

// ErrUnknownLayout means the region was written by a library version this
// binary does not understand. The correct response is to treat the container
// as having no data for now, never to rebuild: the library may rebuild because
// a layout mismatch proves the file predates the running container, but the
// manager lives outside any container's lifecycle and would be erasing the
// ledger of a container that is very much alive.
var ErrUnknownLayout = fmt.Errorf("unknown vmem_node layout")

// DeviceVMemoryT mirrors device_vmemory_t. The 128-byte header is NOT
// decoration: it shifts Devices, and therefore every per-device lock offset,
// down by one cache line. See getVmemoryLockOffset.
type DeviceVMemoryT struct {
	Magic         uint32
	LayoutVersion uint32
	RegionSize    uint32
	DeviceCount   uint32
	_             [112]byte // pad the header to one 128B cache line
	Devices       [util.MaxDeviceCount]DeviceVMemUsedT
}

func (d *DeviceVMemUsedT) GetTotalUsed() uint64 {
	used := uint64(0)
	for index := uint32(0); index < min(d.ProcessesSize, uint32(len(d.Processes))); index++ {
		used += d.Processes[index].Used
	}
	return used
}

type MmapDeviceVMemory struct {
	mutex    sync.RWMutex
	vMemory  *DeviceVMemoryT
	mmapFile *util.MmapFile
	// closed guards against use-after-munmap, as in vgpu.MmapResourceData: the
	// metrics lister Close()s an entry (a file or directory that went away)
	// while a scrape may still hold this *MmapDeviceVMemory. The read lock
	// alone is not enough -- it is free again once the mapping is gone, so a
	// reader arriving after Close would dereference unmapped memory. RLock
	// therefore refuses a closed mapping, and accessors run under it.
	closed bool
}

func (m *MmapDeviceVMemory) Close() error {
	m.mutex.Lock()
	defer m.mutex.Unlock()
	if m.closed {
		return nil
	}
	m.closed = true
	return m.mmapFile.Close()
}

func (m *MmapDeviceVMemory) RLock(deviceIndex int) (unlock func() error, err error) {
	return m.RLockTimeout(deviceIndex, util.RecordLockTimeout)
}

func (m *MmapDeviceVMemory) RLockTimeout(deviceIndex int, timeout time.Duration) (func() error, error) {
	return m.RLockContext(context.Background(), deviceIndex, timeout)
}

// RLockContext acquires the C library's read lock for one physical device.
// The returned release must be called before Reload or Close.
func (m *MmapDeviceVMemory) RLockContext(ctx context.Context, deviceIndex int, timeout time.Duration) (func() error, error) {
	if err := ctx.Err(); err != nil {
		return util.NilUnlock, err
	}
	if deviceIndex < 0 || deviceIndex >= util.MaxDeviceCount {
		return util.NilUnlock, fmt.Errorf("device index %d out of range [0, %d)", deviceIndex, util.MaxDeviceCount)
	}
	if !m.mutex.TryRLock() {
		return util.NilUnlock, util.ErrRecordLockTimeout
	}
	if m.closed {
		m.mutex.RUnlock()
		return util.NilUnlock, os.ErrClosed
	}
	unlock, err := m.mmapFile.LockRecord(ctx, timeout, syscall.F_RDLCK, getVmemoryLockOffset(deviceIndex))
	if err != nil {
		m.mutex.RUnlock()
		return util.NilUnlock, err
	}
	var once sync.Once
	var unlockErr error
	return func() error {
		once.Do(func() {
			unlockErr = unlock()
			m.mutex.RUnlock()
		})
		return unlockErr
	}, nil
}

// SnapshotDeviceMemory returns a detached copy of one device's ledger.
func (m *MmapDeviceVMemory) SnapshotDeviceMemory(ctx context.Context, deviceIndex int, timeout time.Duration) (snapshot DeviceVMemUsedT, err error) {
	unlock, err := m.RLockContext(ctx, deviceIndex, timeout)
	if err != nil {
		return snapshot, err
	}
	defer func() { err = errors.Join(err, unlock()) }()
	return m.vMemory.Devices[deviceIndex], nil
}

// GetDeviceMemory returns one device's slot of the ledger. It must be called
// while the RLock of that device is held: that is what keeps the mapping alive
// (and refuses a closed one) for as long as the returned pointer is read.
func (m *MmapDeviceVMemory) GetDeviceMemory(deviceIndex int) (*DeviceVMemUsedT, error) {
	if deviceIndex >= util.MaxDeviceCount || deviceIndex < 0 {
		return nil, fmt.Errorf("device index %d out of range [0, %v)", deviceIndex, util.MaxDeviceCount)
	}
	return &m.vMemory.Devices[deviceIndex], nil
}

func (m *MmapDeviceVMemory) NeedsReload() (reload bool, err error) {
	m.mutex.RLock()
	defer m.mutex.RUnlock()
	if m.closed {
		return false, os.ErrClosed
	}
	return m.mmapFile.NeedsReload()
}

func (m *MmapDeviceVMemory) Reload() error {
	m.mutex.Lock()
	defer m.mutex.Unlock()
	if m.closed {
		return os.ErrClosed
	}

	data, err := NewMmapDeviceVMemory(m.mmapFile.Path)
	if err != nil {
		return fmt.Errorf("reload %q failed: %w", m.mmapFile.Path, err)
	}
	_ = m.mmapFile.Close()
	m.vMemory = data.vMemory
	m.mmapFile = data.mmapFile
	return nil
}

func getVmemoryLockOffset(deviceIndex int) int64 {
	// Must mirror the writer side (library/src/lock.c GET_VMEMORY_LOCK_OFFSET):
	// offsetof(device_vmemory_t, devices[deviceIndex].lock_byte).
	// unsafe.Offsetof only yields the field offset within a single
	// DeviceVMemUsedT (the array index is ignored, it is a compile-time
	// constant), so the per-device stride must be added explicitly.
	// The base offset of the Devices array is REQUIRED and easy to forget.
	// unsafe.Offsetof(DeviceVMemUsedT{}.LockByte) is the offset within one
	// element; without adding where the array itself starts, every lock lands
	// 128 bytes short of the range C locks.
	//
	// Getting this wrong reports no error anywhere. Go and C would simply lock
	// disjoint byte ranges, each believing it holds the lock, and the manager
	// would read a ledger being mutated underneath it -- wrong numbers, no
	// warning. C is immune because GET_VMEMORY_LOCK_OFFSET uses offsetof() on
	// the whole struct, which accounts for the header automatically; this is
	// the only side computed by hand. TestVMemoryLockOffsetMatchesC pins it.
	base := int64(unsafe.Offsetof(DeviceVMemoryT{}.Devices))
	deviceSize := int64(unsafe.Sizeof(DeviceVMemUsedT{}))
	lockByteOffset := int64(unsafe.Offsetof(DeviceVMemUsedT{}.LockByte))
	return base + int64(deviceIndex)*deviceSize + lockByteOffset
}

func NewMmapDeviceVMemory(filePath string) (*MmapDeviceVMemory, error) {
	return NewMmapDeviceVMemoryContext(context.Background(), filePath, util.RecordLockTimeout)
}

// NewMmapDeviceVMemoryContext validates the ledger under its header read
// lock. The C initializer holds an exclusive lock on the same byte.
func NewMmapDeviceVMemoryContext(ctx context.Context, filePath string, timeout time.Duration) (*MmapDeviceVMemory, error) {
	var data *DeviceVMemoryT
	mmapFile, err := util.OpenMmapWithRecordLock(ctx, filePath, util.DefaultReadOnlyMmap, timeout,
		util.RecordRange{Length: 1}, func(mmapFile *util.MmapFile) error {
			// Check size before touching the mmap. The C initializer sizes
			// the region to a fixed length while it holds the header lock.
			if size := mmapFile.FileInfo.Size(); size != VMemNodeFileSize {
				klog.V(4).InfoS("vmem_node size mismatch", "expected", VMemNodeFileSize, "actual", size)
				return ErrUnknownLayout
			}
			data = (*DeviceVMemoryT)(unsafe.Pointer(&mmapFile.Data[0]))
			if data.Magic != VMemNodeMagic || data.LayoutVersion != VMemNodeLayoutVersion ||
				data.RegionSize != uint32(unsafe.Sizeof(DeviceVMemoryT{})) || data.DeviceCount != uint32(util.MaxDeviceCount) {
				klog.V(4).Infof("vmem_node layout not recognised (magic=%#x ver=%d size=%d count=%d)",
					data.Magic, data.LayoutVersion, data.RegionSize, data.DeviceCount)
				return ErrUnknownLayout
			}
			return nil
		})
	if err != nil {
		return nil, err
	}
	return &MmapDeviceVMemory{
		vMemory:  data,
		mmapFile: mmapFile,
	}, nil
}
